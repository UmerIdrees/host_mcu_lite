#ifndef HML_RECEIVER_OP_HPP
#define HML_RECEIVER_OP_HPP

/*
 * hml_receiver_op.hpp -- Dual-Transport (UDP / Verbs RoCEv2), Three-Tier
 * (CPU-Only, GPU-Indirect, GPU-Direct) NVIDIA Holoscan Custom Operator.
 *
 * Implements:
 *   - Configurable transport ("udp" with hml_sock/hml_reasm vs "verbs" with libibverbs)
 *   - Three-tier memory architecture:
 *       Tier 1: CPU-only (Host RAM, DLDevice = kDLCPU)
 *       Tier 2: GPU-indirect (Pinned Host RAM -> cudaMemcpyAsync -> Device VRAM, DLDevice = kDLCUDA)
 *       Tier 3: GPU-direct (VRAM verbs MR via nvidia-peermem, DLDevice = kDLCUDA)
 *               with graceful probe fallback to GPU-indirect.
 *   - Reference-counted TensorBufferPool so every emitted DLManagedTensor owns
 *     an independent buffer that cannot be overwritten by subsequent polls and
 *     remains valid even after HmlReceiverEngine::shutdown() until its DLPack
 *     deleter executes.
 */

#include "hml_dlpack.hpp"

#include <hml/hml_protocol.h>
#include <hml/hml_reasm.h>
#include <hml/hml_sock.h>
#include <verbs_rx/hml_verbs_rx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if __has_include(<cuda_runtime.h>)
#include <cuda_runtime.h>
#define HML_HAVE_CUDA 1
#else
#define HML_HAVE_CUDA 0
#endif

#if __has_include(<holoscan/holoscan.hpp>)
#include <holoscan/holoscan.hpp>
#define HML_HAVE_HOLOSCAN 1
#else
#define HML_HAVE_HOLOSCAN 0
#endif

namespace hml::holoscan_bridge {

enum class TransportKind {
  kUdp,
  kVerbs
};

enum class MemoryTier {
  kAuto,
  kCpu,
  kGpuIndirect,
  kGpuDirect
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
   * reports ONLY the final packet's length (not the full frame written by prior
   * RDMA WRITE packets). Set expected_frame_bytes for fixed-size frames, or set
   * imm_is_frame_bytes=true if the sender places the total frame byte length in
   * the 32-bit Immediate Data field. When both are 0/false, wc.byte_len is used. */
  size_t expected_frame_bytes = 0;
  bool imm_is_frame_bytes = false;
  int cuda_device_id = 0;
  uint32_t remote_qp = 0;
  uint32_t remote_psn = 0x1000;
  uint8_t remote_gid[16] = {};
  bool allow_emulation = true;
  bool force_emulation = false;
};

/* Parse a RoCEv2 remote GID string into 16 raw bytes. Accepts:
 *   - IPv4 dotted quad ("10.200.1.1") -> IPv4-mapped IPv6 (::ffff:10.200.1.1)
 *   - IPv6 / GID notation ("fe80::1", "::ffff:10.200.1.1", "0000:...:0101")
 *   - 32 contiguous hex characters ("00000000000000000000ffff0ac80101") */
inline bool parse_gid_string(const std::string &s, uint8_t out[16]) {
  if (!out || s.empty()) return false;

  auto parse_ipv4 = [](const char *p, uint8_t v4[4]) -> bool {
    unsigned oct = 0;
    for (int i = 0; i < 4; ++i) {
      if (*p < '0' || *p > '9') return false;
      oct = 0;
      int digits = 0;
      while (*p >= '0' && *p <= '9') {
        oct = oct * 10u + static_cast<unsigned>(*p - '0');
        if (oct > 255u) return false;
        ++p;
        ++digits;
      }
      if (digits == 0) return false;
      v4[i] = static_cast<uint8_t>(oct);
      if (i < 3) {
        if (*p != '.') return false;
        ++p;
      }
    }
    return *p == '\0';
  };

  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };

  /* 1. Pure IPv4 dotted quad -> IPv4-mapped RoCEv2 GID */
  if (s.find(':') == std::string::npos && s.find('.') != std::string::npos) {
    uint8_t v4[4] = {};
    if (!parse_ipv4(s.c_str(), v4)) return false;
    std::memset(out, 0, 16);
    out[10] = 0xFFu;
    out[11] = 0xFFu;
    std::memcpy(out + 12, v4, 4);
    return true;
  }

  /* 2. Raw 32-hex-character GID */
  if (s.size() == 32 && s.find(':') == std::string::npos) {
    uint8_t tmp[16] = {};
    for (size_t i = 0; i < 16; ++i) {
      int hi = hex_val(s[2 * i]);
      int lo = hex_val(s[2 * i + 1]);
      if (hi < 0 || lo < 0) return false;
      tmp[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    std::memcpy(out, tmp, 16);
    return true;
  }

  /* 3. Standard IPv6 / colon-hex GID (supports :: compression and trailing IPv4) */
  if (s.find(':') == std::string::npos) return false;
  uint16_t head[8] = {}, tail[8] = {};
  int n_head = 0, n_tail = 0;
  bool seen_dd = false;
  const char *p = s.c_str();
  if (*p == ':') {
    if (p[1] != ':') return false;
    seen_dd = true;
    p += 2;
  }
  while (*p != '\0') {
    /* Check if remaining token is a trailing dotted IPv4 address */
    const char *colon = std::strchr(p, ':');
    const char *dot = std::strchr(p, '.');
    if (dot && (!colon || dot < colon)) {
      uint8_t v4[4] = {};
      if (!parse_ipv4(p, v4)) return false;
      uint16_t hi16 = static_cast<uint16_t>((static_cast<uint16_t>(v4[0]) << 8) | v4[1]);
      uint16_t lo16 = static_cast<uint16_t>((static_cast<uint16_t>(v4[2]) << 8) | v4[3]);
      if (!seen_dd) {
        if (n_head + 2 > 8) return false;
        head[n_head++] = hi16;
        head[n_head++] = lo16;
      } else {
        if (n_head + n_tail + 2 > 7) return false;
        tail[n_tail++] = hi16;
        tail[n_tail++] = lo16;
      }
      p += std::strlen(p);
      break;
    }

    uint32_t val = 0;
    int digits = 0;
    while (*p != '\0' && *p != ':') {
      int hv = hex_val(*p);
      if (hv < 0 || digits >= 4) return false;
      val = (val << 4) | static_cast<uint32_t>(hv);
      ++digits;
      ++p;
    }
    if (digits == 0) return false;
    if (!seen_dd) {
      if (n_head >= 8) return false;
      head[n_head++] = static_cast<uint16_t>(val);
    } else {
      if (n_head + n_tail >= 7) return false;
      tail[n_tail++] = static_cast<uint16_t>(val);
    }

    if (*p == ':') {
      if (p[1] == ':') {
        if (seen_dd) return false;
        seen_dd = true;
        p += 2;
      } else {
        ++p;
        if (*p == '\0') return false; /* trailing single ':' */
      }
    }
  }

  if (!seen_dd) {
    if (n_head != 8) return false;
  } else {
    if (n_head + n_tail > 7) return false;
  }

  uint16_t groups[8] = {};
  for (int i = 0; i < n_head; ++i) groups[i] = head[i];
  const int zero_groups = 8 - n_head - n_tail;
  for (int i = 0; i < n_tail; ++i) groups[n_head + zero_groups + i] = tail[i];
  for (int i = 0; i < 8; ++i) {
    out[2 * i] = static_cast<uint8_t>((groups[i] >> 8) & 0xFFu);
    out[2 * i + 1] = static_cast<uint8_t>(groups[i] & 0xFFu);
  }
  return true;
}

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
 * Compatible with both Holoscan 2.x (DLManagedTensor) and Holoscan 3.x+
 * (DLManagedTensorVersioned). Binds cleanup to the std::shared_ptr custom deleter
 * rather than tensor.deleter, because nvidia::gxf::DLManagedTensorContext's
 * destructor does NOT invoke tensor.deleter (preventing per-frame memory leaks). */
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

  /* std::shared_ptr(raw, deleter) guarantees deleter(raw) runs even if control
   * block allocation throws, preventing leaks of either raw_ctx or owned. */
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

struct ReceiverStats {
  uint64_t frames_received = 0;
  uint64_t bytes_received = 0;
  uint64_t errors = 0;
  uint64_t timeouts = 0;
  double last_latency_us = 0.0;
};

/*
 * Reference-counted buffer pool for DLManagedTensor backing storage.
 *
 * Each emitted DLManagedTensor owns its own TensorBufferBlock (host RAM or CUDA
 * VRAM). When the tensor's DLPack deleter runs:
 *   - If the originating pool is still alive and below max_cached_, the block
 *     is recycled for zero-allocation steady-state streaming.
 *   - If HmlReceiverEngine has already shut down, the block frees its own
 *     backing memory cleanly (zero use-after-free, zero leaks).
 */
class TensorBufferPool;

struct TensorBufferBlock {
  void *ptr = nullptr;
  size_t capacity = 0;
  hml::dlpack::DLDeviceType dev_type = hml::dlpack::kDLCPU;
  int dev_id = 0;
  bool cuda_pinned = false;
  std::weak_ptr<TensorBufferPool> pool;

  TensorBufferBlock() = default;
  TensorBufferBlock(const TensorBufferBlock &) = delete;
  TensorBufferBlock &operator=(const TensorBufferBlock &) = delete;

  ~TensorBufferBlock() {
    if (!ptr) return;
#if HML_HAVE_CUDA
    if (dev_type == hml::dlpack::kDLCUDA) {
      (void)cudaSetDevice(dev_id);
      cudaFree(ptr);
    } else if (cuda_pinned) {
      cudaFreeHost(ptr);
    } else {
      std::free(ptr);
    }
#else
    std::free(ptr);
#endif
    ptr = nullptr;
  }
};

class TensorBufferPool : public std::enable_shared_from_this<TensorBufferPool> {
 public:
  TensorBufferPool(size_t block_bytes, hml::dlpack::DLDeviceType dev_type, int dev_id = 0,
                   size_t max_cached = 16)
      : block_bytes_(block_bytes),
        dev_type_(dev_type),
        dev_id_(dev_id),
        max_cached_(max_cached) {}

  TensorBufferBlock *acquire() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!free_list_.empty()) {
        TensorBufferBlock *blk = free_list_.back().release();
        free_list_.pop_back();
        return blk;
      }
    }

    auto blk = std::make_unique<TensorBufferBlock>();
    blk->capacity = block_bytes_;
    blk->dev_type = dev_type_;
    blk->dev_id = dev_id_;
    blk->pool = weak_from_this();

#if HML_HAVE_CUDA
    if (dev_type_ == hml::dlpack::kDLCUDA) {
      if (cudaSetDevice(dev_id_) != cudaSuccess ||
          cudaMalloc(&blk->ptr, block_bytes_) != cudaSuccess || !blk->ptr) {
        return nullptr;
      }
    } else {
      blk->ptr = std::malloc(block_bytes_);
      if (!blk->ptr) return nullptr;
    }
#else
    if (dev_type_ == hml::dlpack::kDLCUDA) {
      return nullptr;
    }
    blk->ptr = std::malloc(block_bytes_);
    if (!blk->ptr) return nullptr;
#endif
    return blk.release();
  }

  static void release_block(void *raw) {
    auto *blk = static_cast<TensorBufferBlock *>(raw);
    if (!blk) return;
    auto pool = blk->pool.lock();
    if (pool) {
      std::lock_guard<std::mutex> lk(pool->mu_);
      if (pool->free_list_.size() < pool->max_cached_) {
        pool->free_list_.emplace_back(blk);
        return;
      }
    }
    delete blk;
  }

 private:
  size_t block_bytes_;
  hml::dlpack::DLDeviceType dev_type_;
  int dev_id_;
  size_t max_cached_;
  std::mutex mu_;
  std::vector<std::unique_ptr<TensorBufferBlock>> free_list_;
};

class HmlReceiverEngine {
 public:
  explicit HmlReceiverEngine(const ReceiverConfig &cfg = ReceiverConfig())
      : cfg_(cfg),
        udp_sock_(nullptr),
        reasm_(nullptr),
        verbs_rx_(nullptr),
        host_buffer_(nullptr),
        host_buffer_pinned_(false),
        d_gpu_buffer_(nullptr),
        pending_cpu_block_(nullptr),
        is_initialized_(false),
        frame_ready_(false),
        last_frame_bytes_(0),
        cuda_available_(false) {
#if HML_HAVE_CUDA
    int dev_count = 0;
    if (cudaGetDeviceCount(&dev_count) == cudaSuccess && dev_count > 0) {
      cuda_available_ = true;
    }
#endif
  }

  HmlReceiverEngine(const HmlReceiverEngine &) = delete;
  HmlReceiverEngine &operator=(const HmlReceiverEngine &) = delete;
  HmlReceiverEngine(HmlReceiverEngine &&) = delete;
  HmlReceiverEngine &operator=(HmlReceiverEngine &&) = delete;

  ~HmlReceiverEngine() {
    shutdown();
  }

  bool initialize() {
    if (is_initialized_) return true;
    if (cfg_.max_frame_bytes == 0u ||
        (cfg_.transport == TransportKind::kUdp && cfg_.max_frame_bytes > HML_MAX_FRAME_SIZE)) {
      return false;
    }

    cpu_pool_ = std::make_shared<TensorBufferPool>(cfg_.max_frame_bytes, hml::dlpack::kDLCPU, 0);

    bool try_direct = (cfg_.tier == MemoryTier::kGpuDirect || cfg_.tier == MemoryTier::kAuto);
    bool try_indirect = (cfg_.tier == MemoryTier::kGpuIndirect || cfg_.tier == MemoryTier::kAuto || cfg_.tier == MemoryTier::kGpuDirect);
    bool host_xport_failed = false;

    // -------------------------------------------------------------
    // PRIORITY 1: GPU-Direct
    // -------------------------------------------------------------
    if (try_direct && cfg_.transport == TransportKind::kVerbs) {
#if HML_HAVE_CUDA
      if (cuda_available_) {
        if (cudaSetDevice(cfg_.cuda_device_id) == cudaSuccess &&
            cudaMalloc(&d_gpu_buffer_, cfg_.max_frame_bytes) == cudaSuccess &&
            cudaStreamCreate(&cu_stream_) == cudaSuccess) {
          hml_verbs_cfg vcfg;
          hml_verbs_cfg_default(&vcfg);
          vcfg.dev_name = cfg_.dev_name.empty() ? nullptr : cfg_.dev_name.c_str();
          vcfg.buffer_size = cfg_.max_frame_bytes;
          vcfg.qp_type = cfg_.qp_type;
          vcfg.remote_qp = cfg_.remote_qp;
          vcfg.remote_psn = cfg_.remote_psn;
          std::memcpy(vcfg.remote_gid, cfg_.remote_gid, sizeof(vcfg.remote_gid));
          vcfg.allow_emulation = cfg_.allow_emulation;
          vcfg.force_emulation = cfg_.force_emulation;
          vcfg.user_buffer = d_gpu_buffer_;

          hml_status vst = hml_verbs_rx_open(&verbs_rx_, &vcfg);
          if (vst == HML_OK && verbs_rx_) {
            hml_verbs_info info{};
            if (hml_verbs_rx_get_info(verbs_rx_, &info) == HML_OK && !info.is_emulated) {
              gpu_pool_ = std::make_shared<TensorBufferPool>(
                  cfg_.max_frame_bytes, hml::dlpack::kDLCUDA, cfg_.cuda_device_id);
              std::cout << "[HmlReceiver] Priority 1 (GPU-Direct RDMA) active on CUDA device "
                        << cfg_.cuda_device_id << " (BAR1 VRAM: " << d_gpu_buffer_ << ")\n";
              cfg_.tier = MemoryTier::kGpuDirect;
              is_initialized_ = true;
              return true;
            } else {
              std::cout << "[HmlReceiver] GPU-Direct RDMA: verbs running in software emulation (nvidia-peermem/NIC P2P unavailable); falling back to Tier 2 (GPU-Indirect)\n";
              hml_verbs_rx_close(verbs_rx_);
              verbs_rx_ = nullptr;
            }
          } else {
            std::cout << "[HmlReceiver] GPU-Direct verbs registration failed; falling back to Tier 2 (GPU-Indirect)\n";
          }
          if (d_gpu_buffer_) { cudaFree(d_gpu_buffer_); d_gpu_buffer_ = nullptr; }
        } else {
          if (d_gpu_buffer_) { cudaFree(d_gpu_buffer_); d_gpu_buffer_ = nullptr; }
          if (cu_stream_) { cudaStreamDestroy(cu_stream_); cu_stream_ = nullptr; }
        }
      } else {
        std::cout << "[HmlReceiver] GPU-Direct requested but CUDA hardware/driver unavailable; falling back to Tier 2/3\n";
      }
#else
      std::cout << "[HmlReceiver] GPU-Direct requested but compiled without CUDA support; falling back to CPU\n";
#endif
    }

    // -------------------------------------------------------------
    // PRIORITY 2: GPU-Indirect
    // -------------------------------------------------------------
    if (try_indirect) {
#if HML_HAVE_CUDA
      if (cuda_available_) {
        /* GPU-Indirect copies from host_buffer_ directly into gpu_pool_ blocks
         * and does not need a persistent d_gpu_buffer_ MR; only cu_stream_ is
         * required here. */
        if (d_gpu_buffer_) {
          cudaFree(d_gpu_buffer_);
          d_gpu_buffer_ = nullptr;
        }
        if (cudaSetDevice(cfg_.cuda_device_id) == cudaSuccess) {
          if (!cu_stream_) {
            if (cudaStreamCreate(&cu_stream_) != cudaSuccess) {
              cu_stream_ = nullptr;
            }
          }
        }
        if (cu_stream_) {
          if (!host_buffer_) {
            void *pinned = nullptr;
            if (cudaHostAlloc(&pinned, cfg_.max_frame_bytes, cudaHostAllocDefault) == cudaSuccess && pinned) {
              host_buffer_ = static_cast<uint8_t *>(pinned);
              host_buffer_pinned_ = true;
            } else {
              host_buffer_ = static_cast<uint8_t *>(std::malloc(cfg_.max_frame_bytes));
              host_buffer_pinned_ = false;
            }
            if (host_buffer_) std::memset(host_buffer_, 0, cfg_.max_frame_bytes);
          }
          if (host_buffer_) {
            bool xport_ok = (cfg_.transport == TransportKind::kVerbs) ?
                            init_verbs_transport(host_buffer_) : init_udp_transport();
            if (xport_ok) {
              gpu_pool_ = std::make_shared<TensorBufferPool>(
                  cfg_.max_frame_bytes, hml::dlpack::kDLCUDA, cfg_.cuda_device_id);
              std::cout << "[HmlReceiver] Priority 2 (GPU-Indirect) active. Staged "
                        << (host_buffer_pinned_ ? "pinned " : "")
                        << "host RAM -> CUDA VRAM via async copy\n";
              cfg_.tier = MemoryTier::kGpuIndirect;
              is_initialized_ = true;
              return true;
            }
            host_xport_failed = true;
          }
        }
        /* Release unused CUDA resources before falling back to CPU-only tier. */
        if (cu_stream_) { cudaStreamDestroy(cu_stream_); cu_stream_ = nullptr; }
      }
      std::cout << "[HmlReceiver] GPU-Indirect fallback failed (CUDA/device unavailable); falling back to Tier 1 (CPU-Only)\n";
#endif
    }

    // -------------------------------------------------------------
    // PRIORITY 3: CPU-Only
    // -------------------------------------------------------------
    cfg_.tier = MemoryTier::kCpu;
    if (host_xport_failed) {
      shutdown();
      return false;
    }
    if (!host_buffer_) {
      host_buffer_ = static_cast<uint8_t *>(std::malloc(cfg_.max_frame_bytes));
      if (host_buffer_) std::memset(host_buffer_, 0, cfg_.max_frame_bytes);
    }
    if (!host_buffer_) return false;

    bool xport_ok = (cfg_.transport == TransportKind::kVerbs) ?
                    init_verbs_transport(host_buffer_) : init_udp_transport();
    if (!xport_ok) {
      shutdown();
      return false;
    }

    std::cout << "[HmlReceiver] Priority 3 (CPU-Only) active. Buffer: Host RAM\n";
    is_initialized_ = true;
    return true;
  }

  void shutdown() {
    if (pending_cpu_block_) {
      TensorBufferPool::release_block(pending_cpu_block_);
      pending_cpu_block_ = nullptr;
    }

    if (udp_sock_) {
      hml_sock_close(udp_sock_);
      udp_sock_ = nullptr;
    }
    if (reasm_) {
      hml_reasm_close(reasm_);
      reasm_ = nullptr;
    }
    if (verbs_rx_) {
      hml_verbs_rx_close(verbs_rx_);
      verbs_rx_ = nullptr;
    }

#if HML_HAVE_CUDA
    if (d_gpu_buffer_) {
      cudaFree(d_gpu_buffer_);
      d_gpu_buffer_ = nullptr;
    }
    if (cu_stream_) {
      cudaStreamDestroy(cu_stream_);
      cu_stream_ = nullptr;
    }
#endif

    if (host_buffer_) {
#if HML_HAVE_CUDA
      if (host_buffer_pinned_) {
        cudaFreeHost(host_buffer_);
      } else {
        std::free(host_buffer_);
      }
#else
      std::free(host_buffer_);
#endif
      host_buffer_ = nullptr;
      host_buffer_pinned_ = false;
    }

    /* Drop our pool references; any live DLManagedTensor still holding a
       TensorBufferBlock keeps its backing memory alive until its deleter runs. */
    gpu_pool_.reset();
    cpu_pool_.reset();

    is_initialized_ = false;
  }

  // Non-blocking or timed poll for next assembled frame
  hml::dlpack::DLManagedTensor *poll_frame(int timeout_ms = 5) {
    if (!is_initialized_) return nullptr;

    auto t0 = std::chrono::steady_clock::now();

    if (cfg_.transport == TransportKind::kVerbs) {
      const auto deadline = (timeout_ms > 0)
                                ? (t0 + std::chrono::milliseconds(timeout_ms))
                                : t0;
      for (;;) {
        hml_verbs_wc wc{};
        int n = hml_verbs_poll_cq(verbs_rx_, 1, &wc);
        if (n > 0 && wc.status == HML_VERBS_WC_SUCCESS) {
          size_t frame_bytes = 0;
          if (cfg_.expected_frame_bytes > 0u) {
            frame_bytes = std::min(cfg_.expected_frame_bytes, cfg_.max_frame_bytes);
          } else if (cfg_.imm_is_frame_bytes && wc.imm_data > 0u) {
            frame_bytes = std::min(static_cast<size_t>(wc.imm_data), cfg_.max_frame_bytes);
          } else if (wc.byte_len > 0u) {
            frame_bytes = std::min(static_cast<size_t>(wc.byte_len), cfg_.max_frame_bytes);
          } else {
            stats_.errors++;
            return nullptr;
          }
          auto *tensor = package_tensor(hml_verbs_rx_get_buffer(verbs_rx_), frame_bytes);
          if (!tensor) {
            stats_.errors++;
            return nullptr;
          }
          stats_.frames_received++;
          stats_.bytes_received += frame_bytes;

          auto t1 = std::chrono::steady_clock::now();
          stats_.last_latency_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
          return tensor;
        }
        if (n < 0 || (n > 0 && wc.status != HML_VERBS_WC_SUCCESS)) {
          stats_.errors++;
          return nullptr;
        }
        if (timeout_ms == 0) {
          stats_.timeouts++;
          return nullptr;
        }
        if (timeout_ms > 0) {
          auto now = std::chrono::steady_clock::now();
          if (now >= deadline) {
            stats_.timeouts++;
            return nullptr;
          }
          auto rem = deadline - now;
          const auto nap = std::chrono::microseconds(200);
          std::this_thread::sleep_for(rem < nap ? rem : nap);
        } else {
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
      }
    }

    // UDP Transport: drain fragments within timeout_ms until a complete EOF frame arrives
    uint8_t rx_buf[HML_MAX_FRAG_SIZE];
    frame_ready_ = false;
    last_frame_bytes_ = 0;
    if (pending_cpu_block_) {
      TensorBufferPool::release_block(pending_cpu_block_);
      pending_cpu_block_ = nullptr;
    }

    auto deadline = (timeout_ms > 0)
                        ? (t0 + std::chrono::milliseconds(timeout_ms))
                        : t0;
    for (;;) {
      int wait_ms = timeout_ms;
      if (timeout_ms > 0) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          stats_.timeouts++;
          return nullptr;
        }
        wait_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (wait_ms <= 0) wait_ms = 1;
      }

      size_t rx_bytes = 0;
      hml_status st = hml_sock_recv(udp_sock_, rx_buf, sizeof(rx_buf), &rx_bytes, wait_ms);
      if (st == HML_OK && rx_bytes > 0) {
        hml_status rst = hml_reasm_feed_datagram(reasm_, rx_buf, rx_bytes);
        if (rst != HML_OK) {
          stats_.errors++;
        }
        if (frame_ready_ && last_frame_bytes_ > 0) {
          hml::dlpack::DLManagedTensor *tensor = nullptr;
          if (cfg_.tier == MemoryTier::kCpu && pending_cpu_block_) {
            TensorBufferBlock *blk = pending_cpu_block_;
            pending_cpu_block_ = nullptr;
            tensor = hml::dlpack::wrap_owned_buffer(
                blk->ptr, last_frame_bytes_, hml::dlpack::kDLCPU, 0,
                blk, &TensorBufferPool::release_block);
            if (!tensor) {
              TensorBufferPool::release_block(blk);
            }
          } else {
            tensor = package_tensor(host_buffer_, last_frame_bytes_);
          }
          if (!tensor) {
            stats_.errors++;
            return nullptr;
          }
          stats_.frames_received++;
          stats_.bytes_received += last_frame_bytes_;

          auto t1 = std::chrono::steady_clock::now();
          stats_.last_latency_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
          return tensor;
        }
        if (timeout_ms == 0) continue; /* keep draining already-queued fragments */
        continue;
      } else if (st == HML_ERR_TIMEOUT) {
        stats_.timeouts++;
        return nullptr;
      } else if (st == HML_ERR_AGAIN) {
        if (timeout_ms == 0) return nullptr;
        continue;
      } else {
        stats_.errors++;
        return nullptr;
      }
    }
  }

  // Inject a synthetic frame (for verification testing across all tiers)
  hml::dlpack::DLManagedTensor *inject_test_frame(const void *data, size_t size) {
    if (!is_initialized_ || !data || size == 0) return nullptr;
    size = std::min(size, cfg_.max_frame_bytes);

    if (cfg_.transport == TransportKind::kVerbs) {
      const uint32_t imm = cfg_.imm_is_frame_bytes ? static_cast<uint32_t>(size) : 0x1234u;
#if HML_HAVE_CUDA
      if (cuda_available_ && cfg_.tier == MemoryTier::kGpuDirect && d_gpu_buffer_) {
        cudaMemcpy(d_gpu_buffer_, data, size, cudaMemcpyHostToDevice);
        (void)hml_verbs_simulate_write_imm(verbs_rx_, 0, nullptr, size, imm);
        return poll_frame(1);
      }
#endif
      (void)hml_verbs_simulate_write_imm(verbs_rx_, 0, data, size, imm);
      return poll_frame(1);
    } else {
      stats_.frames_received++;
      stats_.bytes_received += size;
      return package_tensor(data, size);
    }
  }

  /* Simulate one chunk of a multi-packet RDMA WRITE sequence in Verbs mode.
   * Non-final chunks copy into the MR without generating a CQE; the final chunk
   * (even len == 0 for a 0-byte RDMA_WRITE_WITH_IMM doorbell) posts the CQE. */
  bool simulate_verbs_rdma_chunk(size_t offset, const void *data, size_t len, bool is_final,
                                 uint32_t imm_data = 0x1234u) {
    if (!is_initialized_ || cfg_.transport != TransportKind::kVerbs || !verbs_rx_) return false;
    if (offset > cfg_.max_frame_bytes || len > cfg_.max_frame_bytes - offset) return false;
    if (len > 0u && !data) return false;

    if (!is_final) {
      if (len == 0u) return true;
      void *buf = hml_verbs_rx_get_buffer(verbs_rx_);
      if (!buf) return false;
#if HML_HAVE_CUDA
      if (cuda_available_ && cfg_.tier == MemoryTier::kGpuDirect && d_gpu_buffer_) {
        return cudaMemcpy(static_cast<uint8_t *>(d_gpu_buffer_) + offset, data, len,
                          cudaMemcpyHostToDevice) == cudaSuccess;
      }
#endif
      std::memcpy(static_cast<uint8_t *>(buf) + offset, data, len);
      return true;
    }

#if HML_HAVE_CUDA
    if (cuda_available_ && cfg_.tier == MemoryTier::kGpuDirect && d_gpu_buffer_) {
      if (len > 0u && cudaMemcpy(static_cast<uint8_t *>(d_gpu_buffer_) + offset, data, len,
                                 cudaMemcpyHostToDevice) != cudaSuccess) {
        return false;
      }
      return hml_verbs_simulate_write_imm(verbs_rx_, offset, nullptr, len, imm_data) == HML_OK;
    }
#endif
    return hml_verbs_simulate_write_imm(verbs_rx_, offset, data, len, imm_data) == HML_OK;
  }

  const ReceiverStats &stats() const { return stats_; }
  const ReceiverConfig &config() const { return cfg_; }
  bool is_cuda_active() const { return cuda_available_ && (cfg_.tier != MemoryTier::kCpu); }

  bool connect_verbs_qp(uint32_t remote_qp, const uint8_t *remote_gid, uint32_t remote_psn) {
    if (!is_initialized_ || !verbs_rx_) return false;
    return hml_verbs_rx_connect(verbs_rx_, remote_qp, remote_gid, remote_psn) == HML_OK;
  }

  bool get_verbs_info(hml_verbs_info *info) const {
    if (!is_initialized_ || !verbs_rx_ || !info) return false;
    return hml_verbs_rx_get_info(verbs_rx_, info) == HML_OK;
  }

 private:
  bool init_verbs_transport(void *user_buffer) {
    hml_verbs_cfg vcfg;
    hml_verbs_cfg_default(&vcfg);
    vcfg.dev_name = cfg_.dev_name.empty() ? nullptr : cfg_.dev_name.c_str();
    vcfg.buffer_size = cfg_.max_frame_bytes;
    vcfg.qp_type = cfg_.qp_type;
    vcfg.remote_qp = cfg_.remote_qp;
    vcfg.remote_psn = cfg_.remote_psn;
    std::memcpy(vcfg.remote_gid, cfg_.remote_gid, sizeof(vcfg.remote_gid));
    vcfg.allow_emulation = cfg_.allow_emulation;
    vcfg.force_emulation = cfg_.force_emulation;
    vcfg.user_buffer = user_buffer;

    hml_status st = hml_verbs_rx_open(&verbs_rx_, &vcfg);
    if (st != HML_OK) {
      std::cerr << "[HmlReceiver] hml_verbs_rx_open failed: " << static_cast<int>(st) << "\n";
      return false;
    }
    return true;
  }

  bool init_udp_transport() {
    hml_status st = hml_sock_udp_create(&udp_sock_, 0, cfg_.udp_port, false);
    if (st != HML_OK) {
      std::cerr << "[HmlReceiver] Failed to bind UDP port " << cfg_.udp_port << "\n";
      return false;
    }

    st = hml_reasm_open(&reasm_, cfg_.max_frame_bytes);
    if (st != HML_OK) {
      std::cerr << "[HmlReceiver] Failed to open reassembler\n";
      hml_sock_close(udp_sock_);
      udp_sock_ = nullptr;
      return false;
    }

    hml_reasm_set_eof_cb(reasm_, &HmlReceiverEngine::on_eof_static, this);
    return true;
  }

  static void on_eof_static(void *ctx, uint16_t stream_id, uint32_t seq,
                            const uint8_t *frame, size_t size, const hml_frame_hdr *hdr) {
    auto *self = static_cast<HmlReceiverEngine *>(ctx);
    self->on_reasm_eof(stream_id, seq, frame, size, hdr);
  }

  void on_reasm_eof(uint16_t stream_id, uint32_t seq, const uint8_t *frame,
                    size_t size, const hml_frame_hdr *hdr) {
    (void)stream_id;
    (void)seq;
    (void)hdr;
    if (frame && size > 0 && size <= cfg_.max_frame_bytes) {
      if (cfg_.tier == MemoryTier::kCpu && cpu_pool_) {
        /* Copy once directly into an owned pooled block (skipping intermediate host_buffer_). */
        if (pending_cpu_block_) {
          TensorBufferPool::release_block(pending_cpu_block_);
          pending_cpu_block_ = nullptr;
        }
        TensorBufferBlock *blk = cpu_pool_->acquire();
        if (blk && blk->ptr) {
          std::memcpy(blk->ptr, frame, size);
          pending_cpu_block_ = blk;
          last_frame_bytes_ = size;
          frame_ready_ = true;
          return;
        }
      }
      std::memcpy(host_buffer_, frame, size);
      last_frame_bytes_ = size;
      frame_ready_ = true;
    }
  }

  hml::dlpack::DLManagedTensor *package_tensor(const void *src_data, size_t size) {
    if (!src_data || size == 0 || size > cfg_.max_frame_bytes) return nullptr;

#if HML_HAVE_CUDA
    if (cuda_available_ && cfg_.tier != MemoryTier::kCpu && gpu_pool_) {
      if (cudaSetDevice(cfg_.cuda_device_id) == cudaSuccess) {
        TensorBufferBlock *gblk = gpu_pool_->acquire();
        if (gblk && gblk->ptr) {
          cudaError_t cpy_st = cudaSuccess;
          if (cfg_.tier == MemoryTier::kGpuDirect) {
            cpy_st = cudaMemcpyAsync(gblk->ptr, src_data, size, cudaMemcpyDeviceToDevice, cu_stream_);
          } else {
            if (src_data != host_buffer_ && host_buffer_) {
              std::memcpy(host_buffer_, src_data, size);
              src_data = host_buffer_;
            }
            cpy_st = cudaMemcpyAsync(gblk->ptr, src_data, size, cudaMemcpyHostToDevice, cu_stream_);
          }
          cudaError_t sync_st = (cpy_st == cudaSuccess) ? cudaStreamSynchronize(cu_stream_) : cpy_st;
          if (sync_st == cudaSuccess) {
            auto *t = hml::dlpack::wrap_owned_buffer(
                gblk->ptr, size, hml::dlpack::kDLCUDA, cfg_.cuda_device_id,
                gblk, &TensorBufferPool::release_block);
            if (t) return t;
          }
          TensorBufferPool::release_block(gblk);
        }
      }
      /* Never fall through to host std::memcpy when src_data is a CUDA VRAM pointer! */
      if (cfg_.tier == MemoryTier::kGpuDirect) {
        return nullptr;
      }
    }
#endif

    if (cfg_.tier == MemoryTier::kGpuDirect) return nullptr;
    if (!cpu_pool_) return nullptr;
    TensorBufferBlock *blk = cpu_pool_->acquire();
    if (!blk || !blk->ptr) return nullptr;
    std::memcpy(blk->ptr, src_data, size);
    auto *t = hml::dlpack::wrap_owned_buffer(
        blk->ptr, size, hml::dlpack::kDLCPU, 0,
        blk, &TensorBufferPool::release_block);
    if (!t) {
      TensorBufferPool::release_block(blk);
      return nullptr;
    }
    return t;
  }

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

#if HML_HAVE_HOLOSCAN
// NVIDIA Holoscan Operator declaration for native Holoscan SDK integration
class HmlReceiverOp : public ::holoscan::Operator {
 public:
  HOLOSCAN_OPERATOR_MEMBERS(HmlReceiverOp);

  void setup(::holoscan::OperatorSpec &spec) override {
    spec.param(transport_str_, "transport", "Transport", "verbs or udp", std::string("udp"));
    spec.param(tier_str_, "tier", "Tier", "auto, cpu, gpu_indirect, or gpu_direct", std::string("auto"));
    spec.param(qp_type_str_, "qp_type", "QP Type", "rc or uc", std::string("rc"));
    spec.param(port_, "port", "Port", "Data port", static_cast<uint16_t>(55101));
    spec.param(max_frame_bytes_, "max_frame_bytes", "Max Frame Bytes", static_cast<size_t>(65536));
    spec.param(expected_frame_bytes_, "expected_frame_bytes", "Expected Frame Bytes",
               "Fixed frame size for multi-packet RDMA WRITE_WITH_IMM (0 = dynamic)",
               static_cast<size_t>(0));
    spec.param(imm_is_frame_bytes_, "imm_is_frame_bytes", "Immediate Data Is Frame Bytes",
               "Interpret RDMA Immediate Data as total frame byte length", false);
    spec.param(cuda_device_id_, "device_id", "CUDA Device ID", 0);
    spec.param(dev_name_, "dev_name", "RDMA Device Name", "InfiniBand/RoCE HCA name (empty = auto)",
               std::string(""));
    spec.param(remote_qp_, "remote_qp", "Remote QP Number", "Peer 24-bit QP number for RDMA connect",
               static_cast<uint32_t>(0));
    spec.param(remote_psn_, "remote_psn", "Remote PSN", "Peer initial 24-bit PSN",
               static_cast<uint32_t>(0x1000));
    spec.param(remote_gid_, "remote_gid", "Remote GID",
               "Peer IPv4/IPv6/RoCEv2 GID string for RDMA connect", std::string(""));
    spec.param(allow_emulation_, "allow_emulation", "Allow Verbs Emulation",
               "Fall back to in-memory Verbs emulation if no HCA is present", true);
    spec.param(force_emulation_, "force_emulation", "Force Verbs Emulation",
               "Force in-memory Verbs emulation", false);
    spec.output<::holoscan::Tensor>("out_tensor");
  }

  void initialize() override {
    ::holoscan::Operator::initialize();
    ReceiverConfig cfg;
    cfg.transport = (transport_str_.get() == "verbs") ? TransportKind::kVerbs : TransportKind::kUdp;
    if (tier_str_.get() == "gpu_direct") cfg.tier = MemoryTier::kGpuDirect;
    else if (tier_str_.get() == "gpu_indirect") cfg.tier = MemoryTier::kGpuIndirect;
    else if (tier_str_.get() == "cpu") cfg.tier = MemoryTier::kCpu;
    else cfg.tier = MemoryTier::kAuto;

    if (qp_type_str_.get() == "uc") cfg.qp_type = HML_VERBS_QP_UC;
    else cfg.qp_type = HML_VERBS_QP_RC;

    cfg.udp_port = port_.get();
    cfg.max_frame_bytes = max_frame_bytes_.get();
    cfg.expected_frame_bytes = expected_frame_bytes_.get();
    cfg.imm_is_frame_bytes = imm_is_frame_bytes_.get();
    cfg.cuda_device_id = cuda_device_id_.get();
    cfg.dev_name = dev_name_.get();
    cfg.remote_qp = remote_qp_.get();
    cfg.remote_psn = remote_psn_.get();
    cfg.allow_emulation = allow_emulation_.get();
    cfg.force_emulation = force_emulation_.get();

    const std::string gid_str = remote_gid_.get();
    if (!gid_str.empty()) {
      if (!parse_gid_string(gid_str, cfg.remote_gid)) {
        throw std::invalid_argument("HmlReceiverOp: invalid remote_gid '" + gid_str + "'");
      }
    }

    engine_ = std::make_unique<HmlReceiverEngine>(cfg);
    if (!engine_->initialize()) {
      throw std::runtime_error("HmlReceiverOp: Failed to initialize receiver engine");
    }
  }

  void stop() override {
    if (engine_) {
      engine_->shutdown();
    }
  }

  bool connect_verbs_qp(uint32_t remote_qp, const uint8_t *remote_gid, uint32_t remote_psn) {
    return engine_ ? engine_->connect_verbs_qp(remote_qp, remote_gid, remote_psn) : false;
  }

  bool get_verbs_info(hml_verbs_info *info) const {
    return engine_ ? engine_->get_verbs_info(info) : false;
  }

  void compute(::holoscan::InputContext&, ::holoscan::OutputContext &op_output, ::holoscan::ExecutionContext&) override {
    auto *dl_tensor = engine_->poll_frame(10);
    if (dl_tensor) {
      auto dl_ctx = detail::make_holoscan_dl_context<::holoscan::DLManagedTensorContext>(dl_tensor);
      auto tensor = std::make_shared<::holoscan::Tensor>(dl_ctx);
      op_output.emit(tensor, "out_tensor");
    }
  }

 private:
  ::holoscan::Parameter<std::string> transport_str_;
  ::holoscan::Parameter<std::string> tier_str_;
  ::holoscan::Parameter<std::string> qp_type_str_;
  ::holoscan::Parameter<uint16_t> port_;
  ::holoscan::Parameter<size_t> max_frame_bytes_;
  ::holoscan::Parameter<size_t> expected_frame_bytes_;
  ::holoscan::Parameter<bool> imm_is_frame_bytes_;
  ::holoscan::Parameter<int> cuda_device_id_;
  ::holoscan::Parameter<std::string> dev_name_;
  ::holoscan::Parameter<uint32_t> remote_qp_;
  ::holoscan::Parameter<uint32_t> remote_psn_;
  ::holoscan::Parameter<std::string> remote_gid_;
  ::holoscan::Parameter<bool> allow_emulation_;
  ::holoscan::Parameter<bool> force_emulation_;
  std::unique_ptr<HmlReceiverEngine> engine_;
};
#endif

}  // namespace hml::holoscan_bridge

#endif  // HML_RECEIVER_OP_HPP
