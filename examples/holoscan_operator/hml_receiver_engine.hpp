#ifndef HML_RECEIVER_ENGINE_HPP
#define HML_RECEIVER_ENGINE_HPP

/*
 * hml_receiver_engine.hpp -- Dual-transport (UDP / Verbs RoCEv2), three-tier
 * (CPU-Only, GPU-Indirect, GPU-Direct) host receiver engine producing DLPack
 * tensors backed by TensorBufferPool.
 *
 * Tier fallback order when tier == MemoryTier::kAuto:
 *   1. GPU-Direct   (VRAM verbs MR via nvidia-peermem, kDLCUDA)
 *   2. GPU-Indirect (pinned host RAM -> cudaMemcpyAsync -> VRAM, kDLCUDA)
 *   3. CPU-Only     (pooled host RAM, kDLCPU)
 */

#include "hml_tensor_pool.hpp"

#include <hml/hml_protocol.h>
#include <hml/hml_reasm.h>
#include <hml/hml_sock.h>
#include <verbs_rx/hml_verbs_rx.h>

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace hml::holoscan_bridge {

enum class TransportKind {
  kUdp,
  kVerbs
};

struct ReceiverConfig {
  TransportKind transport = TransportKind::kUdp;
  MemoryTier tier = MemoryTier::kAuto;
  hml_verbs_qp_type_t qp_type = HML_VERBS_QP_RC;  // RC (default) or UC
  uint16_t udp_port = 55101;
  uint16_t roce_port = 4791;
  std::string dev_name = "";
  size_t max_frame_bytes = 65536;
  /* For multi-packet Verbs RDMA WRITE + WRITE_WITH_IMM frames, ibv_wc.byte_len
   * reports ONLY the final packet's length. Set expected_frame_bytes for
   * fixed-size frames, or imm_is_frame_bytes=true if the sender carries total
   * frame length in Immediate Data. When both are 0/false, wc.byte_len is used. */
  size_t expected_frame_bytes = 0;
  bool imm_is_frame_bytes = false;
  int cuda_device_id = 0;
  uint32_t remote_qp = 0;
  uint32_t remote_psn = 0x1000;
  uint8_t remote_gid[16] = {};
  bool allow_emulation = true;
  bool force_emulation = false;
};

struct ReceiverStats {
  uint64_t frames_received = 0;
  uint64_t bytes_received = 0;
  uint64_t errors = 0;
  uint64_t timeouts = 0;
  double last_latency_us = 0.0;
};

/* Parse a RoCEv2 GID from IPv4 dotted quad, 32-hex string, or IPv6 notation. */
bool parse_gid_string(const std::string &s, uint8_t out[16]);

const char *transport_kind_to_string(TransportKind k);
const char *memory_tier_to_string(MemoryTier t);

namespace detail {

template <typename T, typename = void>
struct HasDlpackVersion : std::false_type {};

template <typename T>
struct HasDlpackVersion<T, std::void_t<decltype(std::declval<T &>().version),
                                       decltype(std::declval<T &>().flags)>> : std::true_type {};

template <typename ManagedT>
inline void init_managed_version_fields(ManagedT &dst) {
  if constexpr (HasDlpackVersion<ManagedT>::value) {
    dst.version.major = 1;
    dst.version.minor = 0;
    dst.flags = 0;
  }
}

/* Wrap an owned hml::dlpack::DLManagedTensor into a Holoscan DLManagedTensorContext.
 * Compatible with Holoscan 2.x (DLManagedTensor) and 3.x+ (DLManagedTensorVersioned).
 * Binds cleanup to std::shared_ptr's custom deleter rather than tensor.deleter,
 * because nvidia::gxf::DLManagedTensorContext does not invoke tensor.deleter. */
template <typename DlCtxT>
inline std::shared_ptr<DlCtxT> make_holoscan_dl_context(
    hml::dlpack::DLManagedTensor *dl_tensor) {
  if (!dl_tensor) return nullptr;
  struct RawGuard {
    hml::dlpack::DLManagedTensor *ptr;
    ~RawGuard() {
      if (ptr && ptr->deleter) ptr->deleter(ptr);
    }
  };
  RawGuard guard{dl_tensor};

  auto raw_ctx = std::make_unique<DlCtxT>();
  auto &dst = raw_ctx->tensor;
  init_managed_version_fields(dst);
  dst.dl_tensor.data = dl_tensor->dl_tensor.data;
  dst.dl_tensor.device.device_type =
      static_cast<decltype(dst.dl_tensor.device.device_type)>(
          dl_tensor->dl_tensor.device.device_type);
  dst.dl_tensor.device.device_id = dl_tensor->dl_tensor.device.device_id;
  dst.dl_tensor.ndim = dl_tensor->dl_tensor.ndim;
  dst.dl_tensor.dtype.code = dl_tensor->dl_tensor.dtype.code;
  dst.dl_tensor.dtype.bits = dl_tensor->dl_tensor.dtype.bits;
  dst.dl_tensor.dtype.lanes = dl_tensor->dl_tensor.dtype.lanes;
  dst.dl_tensor.shape = dl_tensor->dl_tensor.shape;
  dst.dl_tensor.strides = dl_tensor->dl_tensor.strides;
  dst.dl_tensor.byte_offset = dl_tensor->dl_tensor.byte_offset;
  dst.manager_ctx = nullptr;
  dst.deleter = nullptr;

  /* std::shared_ptr(raw, deleter) runs deleter even if control-block alloc throws. */
  hml::dlpack::DLManagedTensor *owned = guard.ptr;
  guard.ptr = nullptr;
  return std::shared_ptr<DlCtxT>(raw_ctx.release(), [owned](DlCtxT *ctx) {
    delete ctx;
    if (owned && owned->deleter) {
      owned->deleter(owned);
    }
  });
}

}  // namespace detail

class HmlReceiverEngine {
 public:
  explicit HmlReceiverEngine(const ReceiverConfig &cfg = ReceiverConfig());
  HmlReceiverEngine(const HmlReceiverEngine &) = delete;
  HmlReceiverEngine &operator=(const HmlReceiverEngine &) = delete;
  HmlReceiverEngine(HmlReceiverEngine &&) = delete;
  HmlReceiverEngine &operator=(HmlReceiverEngine &&) = delete;
  ~HmlReceiverEngine();

  bool initialize();
  void shutdown();

  // Non-blocking (timeout_ms == 0) or timed poll for the next assembled frame.
  hml::dlpack::DLManagedTensor *poll_frame(int timeout_ms = 5);

  // Inject a synthetic frame for verification across all memory tiers.
  hml::dlpack::DLManagedTensor *inject_test_frame(const void *data, size_t size);

  /* Simulate one chunk of a multi-packet RDMA WRITE sequence in Verbs mode.
   * Non-final chunks copy into the MR silently; the final chunk posts a CQE
   * (including 0-byte RDMA_WRITE_WITH_IMM doorbells). */
  bool simulate_verbs_rdma_chunk(size_t offset, const void *data, size_t len, bool is_final,
                                 uint32_t imm_data = 0x1234u);

  const ReceiverStats &stats() const { return stats_; }
  const ReceiverConfig &config() const { return cfg_; }
  bool is_cuda_active() const { return cuda_available_ && (cfg_.tier != MemoryTier::kCpu); }

  bool connect_verbs_qp(uint32_t remote_qp, const uint8_t *remote_gid, uint32_t remote_psn);
  bool get_verbs_info(hml_verbs_info *info) const;

 private:
  bool try_init_gpu_direct();
  bool try_init_gpu_indirect(bool *host_xport_failed);
  bool init_verbs_transport(void *user_buffer);
  bool init_udp_transport();
  hml::dlpack::DLManagedTensor *poll_verbs_frame(int timeout_ms);
  hml::dlpack::DLManagedTensor *poll_udp_frame(int timeout_ms);
  hml::dlpack::DLManagedTensor *package_tensor(const void *src_data, size_t size);

  static void on_eof_static(void *ctx, uint16_t stream_id, uint32_t seq,
                            const uint8_t *frame, size_t size, const hml_frame_hdr *hdr);
  void on_reasm_eof(uint16_t stream_id, uint32_t seq, const uint8_t *frame,
                    size_t size, const hml_frame_hdr *hdr);

  ReceiverConfig cfg_;
  hml_sock_t *udp_sock_;
  hml_reasm_ctx_t *reasm_;
  hml_verbs_rx_t *verbs_rx_;
  uint8_t *host_buffer_;
  bool host_buffer_pinned_;
  void *d_gpu_buffer_;
#if HML_HAVE_CUDA
  cudaStream_t cu_stream_ = nullptr;
#else
  void *cu_stream_ = nullptr;
#endif
  std::shared_ptr<TensorBufferPool> cpu_pool_;
  std::shared_ptr<TensorBufferPool> gpu_pool_;
  TensorBufferBlock *pending_cpu_block_;

  bool is_initialized_;
  bool frame_ready_;
  size_t last_frame_bytes_;
  bool cuda_available_;
  ReceiverStats stats_;
};

}  // namespace hml::holoscan_bridge

#endif  // HML_RECEIVER_ENGINE_HPP
