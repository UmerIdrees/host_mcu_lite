#ifndef HML_RECEIVER_OP_HPP
#define HML_RECEIVER_OP_HPP

/*
 * hml_receiver_op.hpp -- Minimal single-file UDP Reference NVIDIA Holoscan
 * Operator for HML sensor streaming.
 *
 * NOTE: This header is a lightweight UDP-only teaching reference. For the full
 * pooled dual-transport (UDP + libibverbs RoCEv2) three-tier (CPU / GPU-Indirect
 * / GPU-Direct) operator and engine, see:
 *   examples/holoscan_operator/hml_receiver_op.hpp
 *
 * Architecture:
 *   MCU (Sensor) ---> UDP (T0)
 *       ---> HmlReceiverOp::compute()
 *       ---> hml_reasm (reassembly + CRC verification)
 *       ---> cudaMemcpyAsync (Host buffer -> CUDA device memory)
 *       ---> op_output.emit(holoscan::Tensor, "out_tensor")
 *       ---> Downstream Holoscan AI Operators (e.g. TensorRtInferenceOp)
 *
 * Note on Holoscan SDK integration:
 *   Stock Holoscan operators (RoceReceiverOp) require NVIDIA hololink (BOOTP + ECB).
 *   This custom operator allows Holoscan applications to directly ingest HML frames
 *   without requiring hololink reverse-engineering or ConnectX hardware.
 */

#include <hml/hml_protocol.h>
#include <hml/hml_reasm.h>
#include <hml/hml_sock.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

// Forward declarations if compiled without Holoscan SDK headers installed
#if __has_include(<holoscan/holoscan.hpp>)
#include <holoscan/holoscan.hpp>
#include <cuda_runtime.h>
#define HML_HAS_HOLOSCAN_HEADERS 1
#else
#define HML_HAS_HOLOSCAN_HEADERS 0
#endif

namespace holoscan::ops {

#if HML_HAS_HOLOSCAN_HEADERS

class HmlReceiverOp : public Operator {
 public:
  HOLOSCAN_OPERATOR_MEMBERS(HmlReceiverOp);

  void setup(OperatorSpec& spec) override {
    spec.param(port_, "port", "Port", "UDP data port to listen on", static_cast<uint16_t>(55101));
    spec.param(max_frame_bytes_, "max_frame_bytes", "Max Frame Bytes", "Max assembled frame size", static_cast<size_t>(1048576));
    spec.param(cuda_device_id_, "device_id", "CUDA Device ID", "Target CUDA device ID", 0);
    spec.output<Tensor>("out_tensor");
  }

  void initialize() override {
    Operator::initialize();

    // 1. Create UDP socket
    hml_status st = hml_sock_udp_create(&sock_, 0, port_.get(), false);
    if (st != HML_OK) {
      sock_ = nullptr;
      throw std::runtime_error("HmlReceiverOp: failed to bind UDP port " + std::to_string(port_.get()));
    }

    // 2. Open HML reassembler
    st = hml_reasm_open(&reasm_, max_frame_bytes_.get());
    if (st != HML_OK) {
      reasm_ = nullptr;
      hml_sock_close(sock_);
      sock_ = nullptr;
      throw std::runtime_error("HmlReceiverOp: failed to initialize reassembler");
    }

    // 3. Set EOF callback
    hml_reasm_set_eof_cb(reasm_, on_eof_static, this);

    // 4. Select CUDA device and create async transfer stream
    cudaError_t cu_st = cudaSetDevice(cuda_device_id_.get());
    if (cu_st != cudaSuccess) {
      cleanup_resources();
      throw std::runtime_error("HmlReceiverOp: cudaSetDevice failed");
    }
    cu_st = cudaStreamCreate(&cu_stream_);
    if (cu_st != cudaSuccess) {
      cu_stream_ = nullptr;
      cleanup_resources();
      throw std::runtime_error("HmlReceiverOp: cudaStreamCreate failed");
    }
  }

  void compute(InputContext&, OutputContext& op_output, ExecutionContext&) override {
    uint8_t rx_buf[HML_MAX_FRAG_SIZE];
    frame_ready_ = false;
    last_frame_data_ = nullptr;
    last_frame_size_ = 0;

    // Drain available UDP datagrams in a single compute() tick so multi-fragment
    // frames assemble without waiting one scheduler tick per fragment.
    constexpr int kMaxFragsPerTick = 256;
    for (int i = 0; i < kMaxFragsPerTick; ++i) {
      size_t rx_bytes = 0;
      const int wait_ms = (i == 0) ? 5 : 0;
      hml_status st = hml_sock_recv(sock_, rx_buf, sizeof(rx_buf), &rx_bytes, wait_ms);
      if (st == HML_ERR_TIMEOUT || st == HML_ERR_AGAIN) {
        break;
      }
      if (st != HML_OK || rx_bytes == 0) {
        break;
      }

      if (hml_reasm_feed_datagram(reasm_, rx_buf, rx_bytes) != HML_OK) {
        reasm_errors_++;
        continue;
      }

      if (frame_ready_ && last_frame_size_ > 0 && last_frame_data_ != nullptr) {
        // Allocate a dedicated per-frame GPU buffer owned by the emitted DLPack tensor
        // so subsequent frames never alias it and stop() never causes a use-after-free.
        const int dev_id = cuda_device_id_.get();
        if (cudaSetDevice(dev_id) != cudaSuccess) {
          frame_ready_ = false;
          throw std::runtime_error("HmlReceiverOp: cudaSetDevice failed in compute");
        }
        struct FrameCudaGuard {
          void* ptr = nullptr;
          int dev_id = 0;
          ~FrameCudaGuard() {
            if (ptr) {
              (void)cudaSetDevice(dev_id);
              cudaFree(ptr);
            }
          }
        };
        FrameCudaGuard gpu_guard{nullptr, dev_id};
        if (cudaMalloc(&gpu_guard.ptr, last_frame_size_) != cudaSuccess) {
          frame_ready_ = false;
          throw std::runtime_error("HmlReceiverOp: per-frame cudaMalloc failed");
        }
        cudaError_t cpy_st = cudaMemcpyAsync(gpu_guard.ptr, last_frame_data_, last_frame_size_,
                                             cudaMemcpyHostToDevice, cu_stream_);
        cudaError_t sync_st = (cpy_st == cudaSuccess) ? cudaStreamSynchronize(cu_stream_) : cpy_st;
        if (sync_st != cudaSuccess) {
          frame_ready_ = false;
          throw std::runtime_error("HmlReceiverOp: H2D CUDA copy failed");
        }

        struct OwnedCudaFrame {
          void* ptr = nullptr;
          int64_t shape[1] = {0};
          int dev_id = 0;
          ~OwnedCudaFrame() {
            if (ptr) {
              (void)cudaSetDevice(dev_id);
              cudaFree(ptr);
              ptr = nullptr;
            }
          }
        };
        auto frame_owner = std::make_unique<OwnedCudaFrame>();
        frame_owner->ptr = gpu_guard.ptr;
        frame_owner->shape[0] = static_cast<int64_t>(last_frame_size_);
        frame_owner->dev_id = dev_id;
        gpu_guard.ptr = nullptr; /* ownership moved to frame_owner */

        /* Bind GPU memory release to the std::shared_ptr<DLManagedTensorContext>
         * custom deleter (not tensor.deleter), because GXF's DLManagedTensorContext
         * destructor does not call tensor.deleter. Using auto& + version SFINAE
         * keeps this compatible with both Holoscan 2.x (DLManagedTensor) and
         * Holoscan 3.x+ (DLManagedTensorVersioned). */
        auto raw_ctx = std::make_unique<DLManagedTensorContext>();
        auto& dmt = raw_ctx->tensor;
        init_dlpack_version(dmt);
        dmt.dl_tensor.data = frame_owner->ptr;
        dmt.dl_tensor.device = DLDevice{kDLCUDA, dev_id};
        dmt.dl_tensor.ndim = 1;
        dmt.dl_tensor.dtype = DLDataType{kDLUInt, 8, 1};
        dmt.dl_tensor.shape = frame_owner->shape;
        dmt.dl_tensor.strides = nullptr;
        dmt.dl_tensor.byte_offset = 0;
        dmt.manager_ctx = nullptr;
        dmt.deleter = nullptr;

        OwnedCudaFrame* owned_raw = frame_owner.release();
        std::shared_ptr<DLManagedTensorContext> dl_ctx(
            raw_ctx.release(), [owned_raw](DLManagedTensorContext* ctx) {
              delete ctx;
              delete owned_raw;
            });

        auto tensor = std::make_shared<Tensor>(dl_ctx);
        op_output.emit(tensor, "out_tensor");

        frame_ready_ = false;
        last_frame_data_ = nullptr;
        last_frame_size_ = 0;
        break;
      }
    }
  }

  void stop() override {
    cleanup_resources();
  }

  uint64_t reasm_errors() const { return reasm_errors_; }

 private:
  template <typename T, typename = void>
  struct HasVersion : std::false_type {};
  template <typename T>
  struct HasVersion<T, std::void_t<decltype(std::declval<T&>().version),
                                   decltype(std::declval<T&>().flags)>> : std::true_type {};

  template <typename ManagedT>
  static void init_dlpack_version(ManagedT& dst) {
    if constexpr (HasVersion<ManagedT>::value) {
      dst.version.major = 1;
      dst.version.minor = 0;
      dst.flags = 0;
    }
  }

  void cleanup_resources() {
    if (cu_stream_) {
      (void)cudaSetDevice(cuda_device_id_.get());
      cudaStreamDestroy(cu_stream_);
      cu_stream_ = nullptr;
    }
    if (reasm_) {
      hml_reasm_close(reasm_);
      reasm_ = nullptr;
    }
    if (sock_) {
      hml_sock_close(sock_);
      sock_ = nullptr;
    }
  }

  static void on_eof_static(void* ctx, uint16_t stream_id, uint32_t seq,
                           const uint8_t* frame, size_t n, const hml_frame_hdr* hdr) {
    auto* self = static_cast<HmlReceiverOp*>(ctx);
    self->on_eof(stream_id, seq, frame, n, hdr);
  }

  void on_eof(uint16_t, uint32_t, const uint8_t* frame, size_t n, const hml_frame_hdr*) {
    last_frame_data_ = frame;
    last_frame_size_ = n;
    frame_ready_ = true;
  }

  Parameter<uint16_t> port_;
  Parameter<size_t> max_frame_bytes_;
  Parameter<int> cuda_device_id_;

  hml_sock_t* sock_{nullptr};
  hml_reasm_ctx_t* reasm_{nullptr};

  cudaStream_t cu_stream_{nullptr};

  const uint8_t* last_frame_data_{nullptr};
  uint64_t reasm_errors_{0};
  size_t last_frame_size_{0};
  bool frame_ready_{false};
};

#endif // HML_HAS_HOLOSCAN_HEADERS

} // namespace holoscan::ops

#endif // HML_RECEIVER_OP_HPP
