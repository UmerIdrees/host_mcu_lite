#include "hml_receiver_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>

namespace hml::holoscan_bridge {

// ---- GID parsing helper ---------------------------------------------------

bool parse_gid_string(const std::string &s, uint8_t out[16]) {
  if (!out || s.empty()) return false;

  auto parse_ipv4 = [](const char *p, uint8_t v4[4]) -> bool {
    for (int i = 0; i < 4; ++i) {
      if (*p < '0' || *p > '9') return false;
      unsigned oct = 0;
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

  // 1. Dotted IPv4 -> IPv4-mapped RoCEv2 GID (::ffff:a.b.c.d).
  if (s.find(':') == std::string::npos && s.find('.') != std::string::npos) {
    uint8_t v4[4] = {};
    if (!parse_ipv4(s.c_str(), v4)) return false;
    std::memset(out, 0, 16);
    out[10] = 0xFFu;
    out[11] = 0xFFu;
    std::memcpy(out + 12, v4, 4);
    return true;
  }

  // 2. Contiguous 32-hex-character GID.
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

  // 3. Standard IPv6 / colon-hex GID (supports '::' compression and trailing IPv4).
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
        if (*p == '\0') return false;
      }
    }
  }

  if ((!seen_dd && n_head != 8) || (seen_dd && n_head + n_tail > 7)) return false;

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

// ---- HmlReceiverEngine lifecycle ------------------------------------------

HmlReceiverEngine::HmlReceiverEngine(const ReceiverConfig &cfg)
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

HmlReceiverEngine::~HmlReceiverEngine() {
  shutdown();
}

bool HmlReceiverEngine::try_init_gpu_direct() {
#if HML_HAVE_CUDA
  if (!cuda_available_) {
    std::cout << "[HmlReceiver] GPU-Direct requested but CUDA hardware/driver unavailable; "
                 "falling back to Tier 2/3\n";
    return false;
  }
  if (cudaSetDevice(cfg_.cuda_device_id) != cudaSuccess ||
      cudaMalloc(&d_gpu_buffer_, cfg_.max_frame_bytes) != cudaSuccess ||
      cudaStreamCreate(&cu_stream_) != cudaSuccess) {
    if (d_gpu_buffer_) { cudaFree(d_gpu_buffer_); d_gpu_buffer_ = nullptr; }
    if (cu_stream_) { cudaStreamDestroy(cu_stream_); cu_stream_ = nullptr; }
    return false;
  }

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

  if (hml_verbs_rx_open(&verbs_rx_, &vcfg) == HML_OK && verbs_rx_) {
    hml_verbs_info info{};
    if (hml_verbs_rx_get_info(verbs_rx_, &info) == HML_OK && !info.is_emulated) {
      gpu_pool_ = std::make_shared<TensorBufferPool>(
          cfg_.max_frame_bytes, hml::dlpack::kDLCUDA, cfg_.cuda_device_id);
      std::cout << "[HmlReceiver] Priority 1 (GPU-Direct RDMA) active on CUDA device "
                << cfg_.cuda_device_id << " (BAR1 VRAM: " << d_gpu_buffer_ << ")\n";
      cfg_.tier = MemoryTier::kGpuDirect;
      is_initialized_ = true;
      return true;
    }
    std::cout << "[HmlReceiver] GPU-Direct RDMA: verbs running in software emulation "
                 "(nvidia-peermem/NIC P2P unavailable); falling back to Tier 2 (GPU-Indirect)\n";
    hml_verbs_rx_close(verbs_rx_);
    verbs_rx_ = nullptr;
  } else {
    std::cout << "[HmlReceiver] GPU-Direct verbs registration failed; "
                 "falling back to Tier 2 (GPU-Indirect)\n";
  }

  if (d_gpu_buffer_) { cudaFree(d_gpu_buffer_); d_gpu_buffer_ = nullptr; }
  return false;
#else
  std::cout << "[HmlReceiver] GPU-Direct requested but compiled without CUDA support; "
               "falling back to CPU\n";
  return false;
#endif
}

bool HmlReceiverEngine::try_init_gpu_indirect(bool *host_xport_failed) {
#if HML_HAVE_CUDA
  if (cuda_available_) {
    // GPU-Indirect copies from host_buffer_ into gpu_pool_ blocks and needs only cu_stream_.
    if (d_gpu_buffer_) {
      cudaFree(d_gpu_buffer_);
      d_gpu_buffer_ = nullptr;
    }
    if (cudaSetDevice(cfg_.cuda_device_id) == cudaSuccess && !cu_stream_) {
      if (cudaStreamCreate(&cu_stream_) != cudaSuccess) {
        cu_stream_ = nullptr;
      }
    }
    if (cu_stream_) {
      if (!host_buffer_) {
        void *pinned = nullptr;
        if (cudaHostAlloc(&pinned, cfg_.max_frame_bytes, cudaHostAllocDefault) == cudaSuccess &&
            pinned) {
          host_buffer_ = static_cast<uint8_t *>(pinned);
          host_buffer_pinned_ = true;
        } else {
          host_buffer_ = static_cast<uint8_t *>(std::malloc(cfg_.max_frame_bytes));
          host_buffer_pinned_ = false;
        }
        if (host_buffer_) std::memset(host_buffer_, 0, cfg_.max_frame_bytes);
      }
      if (host_buffer_) {
        bool xport_ok = (cfg_.transport == TransportKind::kVerbs)
                            ? init_verbs_transport(host_buffer_)
                            : init_udp_transport();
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
        if (host_xport_failed) *host_xport_failed = true;
      }
    }
    if (cu_stream_) {
      cudaStreamDestroy(cu_stream_);
      cu_stream_ = nullptr;
    }
  }
  std::cout << "[HmlReceiver] GPU-Indirect fallback failed (CUDA/device unavailable); "
               "falling back to Tier 1 (CPU-Only)\n";
#else
  (void)host_xport_failed;
#endif
  return false;
}

bool HmlReceiverEngine::initialize() {
  if (is_initialized_) return true;
  if (cfg_.max_frame_bytes == 0u ||
      (cfg_.transport == TransportKind::kUdp && cfg_.max_frame_bytes > HML_MAX_FRAME_SIZE)) {
    return false;
  }

  cpu_pool_ = std::make_shared<TensorBufferPool>(cfg_.max_frame_bytes, hml::dlpack::kDLCPU, 0);

  const bool try_direct = (cfg_.tier == MemoryTier::kGpuDirect || cfg_.tier == MemoryTier::kAuto);
  const bool try_indirect = (cfg_.tier == MemoryTier::kGpuIndirect ||
                             cfg_.tier == MemoryTier::kAuto ||
                             cfg_.tier == MemoryTier::kGpuDirect);
  bool host_xport_failed = false;

  if (try_direct && cfg_.transport == TransportKind::kVerbs && try_init_gpu_direct()) {
    return true;
  }
  if (try_indirect && try_init_gpu_indirect(&host_xport_failed)) {
    return true;
  }

  // Tier 1: CPU-only fallback.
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

  const bool xport_ok = (cfg_.transport == TransportKind::kVerbs)
                            ? init_verbs_transport(host_buffer_)
                            : init_udp_transport();
  if (!xport_ok) {
    shutdown();
    return false;
  }

  std::cout << "[HmlReceiver] Priority 3 (CPU-Only) active. Buffer: Host RAM\n";
  is_initialized_ = true;
  return true;
}

void HmlReceiverEngine::shutdown() {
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

  // Drop pool references; live DLManagedTensors keep their own blocks alive.
  gpu_pool_.reset();
  cpu_pool_.reset();
  is_initialized_ = false;
}

// ---- Polling & frame packaging --------------------------------------------

hml::dlpack::DLManagedTensor *HmlReceiverEngine::poll_verbs_frame(int timeout_ms) {
  const auto t0 = std::chrono::steady_clock::now();
  const auto deadline = (timeout_ms > 0) ? (t0 + std::chrono::milliseconds(timeout_ms)) : t0;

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
      const auto t1 = std::chrono::steady_clock::now();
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
    const auto nap = std::chrono::microseconds(200);
    if (timeout_ms > 0) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        stats_.timeouts++;
        return nullptr;
      }
      const auto rem = deadline - now;
      std::this_thread::sleep_for(rem < nap ? rem : nap);
    } else {
      std::this_thread::sleep_for(nap);
    }
  }
}

hml::dlpack::DLManagedTensor *HmlReceiverEngine::poll_udp_frame(int timeout_ms) {
  const auto t0 = std::chrono::steady_clock::now();
  const auto deadline = (timeout_ms > 0) ? (t0 + std::chrono::milliseconds(timeout_ms)) : t0;

  uint8_t rx_buf[HML_MAX_FRAG_SIZE];
  frame_ready_ = false;
  last_frame_bytes_ = 0;
  if (pending_cpu_block_) {
    TensorBufferPool::release_block(pending_cpu_block_);
    pending_cpu_block_ = nullptr;
  }

  for (;;) {
    int wait_ms = timeout_ms;
    if (timeout_ms > 0) {
      const auto now = std::chrono::steady_clock::now();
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
      if (hml_reasm_feed_datagram(reasm_, rx_buf, rx_bytes) != HML_OK) {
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
          if (!tensor) TensorBufferPool::release_block(blk);
        } else {
          tensor = package_tensor(host_buffer_, last_frame_bytes_);
        }
        if (!tensor) {
          stats_.errors++;
          return nullptr;
        }
        stats_.frames_received++;
        stats_.bytes_received += last_frame_bytes_;
        const auto t1 = std::chrono::steady_clock::now();
        stats_.last_latency_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        return tensor;
      }
      continue;
    }
    if (st == HML_ERR_TIMEOUT) {
      stats_.timeouts++;
      return nullptr;
    }
    if (st == HML_ERR_AGAIN) {
      if (timeout_ms == 0) return nullptr;
      continue;
    }
    stats_.errors++;
    return nullptr;
  }
}

hml::dlpack::DLManagedTensor *HmlReceiverEngine::poll_frame(int timeout_ms) {
  if (!is_initialized_) return nullptr;
  return (cfg_.transport == TransportKind::kVerbs)
             ? poll_verbs_frame(timeout_ms)
             : poll_udp_frame(timeout_ms);
}

hml::dlpack::DLManagedTensor *HmlReceiverEngine::inject_test_frame(const void *data, size_t size) {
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
  }

  stats_.frames_received++;
  stats_.bytes_received += size;
  return package_tensor(data, size);
}

bool HmlReceiverEngine::simulate_verbs_rdma_chunk(size_t offset, const void *data, size_t len,
                                                  bool is_final, uint32_t imm_data) {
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

bool HmlReceiverEngine::connect_verbs_qp(uint32_t remote_qp, const uint8_t *remote_gid,
                                         uint32_t remote_psn) {
  if (!is_initialized_ || !verbs_rx_) return false;
  return hml_verbs_rx_connect(verbs_rx_, remote_qp, remote_gid, remote_psn) == HML_OK;
}

bool HmlReceiverEngine::get_verbs_info(hml_verbs_info *info) const {
  if (!is_initialized_ || !verbs_rx_ || !info) return false;
  return hml_verbs_rx_get_info(verbs_rx_, info) == HML_OK;
}

// ---- Private transport & callback helpers ---------------------------------

bool HmlReceiverEngine::init_verbs_transport(void *user_buffer) {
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

bool HmlReceiverEngine::init_udp_transport() {
  if (hml_sock_udp_create(&udp_sock_, 0, cfg_.udp_port, false) != HML_OK) {
    std::cerr << "[HmlReceiver] Failed to bind UDP port " << cfg_.udp_port << "\n";
    return false;
  }
  if (hml_reasm_open(&reasm_, cfg_.max_frame_bytes) != HML_OK) {
    std::cerr << "[HmlReceiver] Failed to open reassembler\n";
    hml_sock_close(udp_sock_);
    udp_sock_ = nullptr;
    return false;
  }
  hml_reasm_set_eof_cb(reasm_, &HmlReceiverEngine::on_eof_static, this);
  return true;
}

void HmlReceiverEngine::on_eof_static(void *ctx, uint16_t stream_id, uint32_t seq,
                                      const uint8_t *frame, size_t size,
                                      const hml_frame_hdr *hdr) {
  static_cast<HmlReceiverEngine *>(ctx)->on_reasm_eof(stream_id, seq, frame, size, hdr);
}

void HmlReceiverEngine::on_reasm_eof(uint16_t stream_id, uint32_t seq, const uint8_t *frame,
                                     size_t size, const hml_frame_hdr *hdr) {
  (void)stream_id;
  (void)seq;
  (void)hdr;
  if (!frame || size == 0 || size > cfg_.max_frame_bytes) return;

  if (cfg_.tier == MemoryTier::kCpu && cpu_pool_) {
    // Copy once directly into an owned pooled block (skipping host_buffer_).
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

hml::dlpack::DLManagedTensor *HmlReceiverEngine::package_tensor(const void *src_data, size_t size) {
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
    // Never fall through to host std::memcpy when src_data is a CUDA VRAM pointer.
    if (cfg_.tier == MemoryTier::kGpuDirect) {
      return nullptr;
    }
  }
#endif

  if (cfg_.tier == MemoryTier::kGpuDirect || !cpu_pool_) return nullptr;
  TensorBufferBlock *blk = cpu_pool_->acquire();
  if (!blk || !blk->ptr) return nullptr;
  std::memcpy(blk->ptr, src_data, size);
  auto *t = hml::dlpack::wrap_owned_buffer(
      blk->ptr, size, hml::dlpack::kDLCPU, 0, blk, &TensorBufferPool::release_block);
  if (!t) {
    TensorBufferPool::release_block(blk);
    return nullptr;
  }
  return t;
}

}  // namespace hml::holoscan_bridge
