/*
 * NVIDIA Holoscan AI Pipeline Example with HML Multi-Tier Receiver.
 *
 * Demonstrates:
 *   - Task C.1: Dual-transport ingestion (UDP and verbs RoCEv2 with UC and RC QP)
 *   - Task C.2: Three-tier memory architecture (CPU, GPU-Indirect, GPU-Direct)
 *   - Task C.3: DLPack TensorMap generation and downstream processing
 */

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "examples/holoscan_operator/hml_receiver_op.hpp"

using hml::holoscan_bridge::HmlReceiverEngine;
using hml::holoscan_bridge::ReceiverConfig;
using hml::holoscan_bridge::TransportKind;
using hml::holoscan_bridge::MemoryTier;
using hml::dlpack::DLManagedTensor;
using hml::dlpack::kDLCPU;
using hml::dlpack::kDLCUDA;

// Downstream AI inference simulation operator
class MockInferenceOp {
 public:
  explicit MockInferenceOp(const std::string &model_name = "sensor_resnet18",
                           size_t expected_bytes = 0,
                           bool check_sample = false,
                           uint32_t expected_sample = 0)
      : model_name_(model_name),
        expected_bytes_(expected_bytes),
        check_sample_(check_sample),
        expected_sample_(expected_sample),
        processed_count_(0),
        mismatch_count_(0) {}

  bool process_tensor(DLManagedTensor *tensor, uint64_t frame_seq) {
    if (!tensor) return false;

    auto &dl = tensor->dl_tensor;
    const char *dev_name = (dl.device.device_type == kDLCUDA) ? "CUDA (GPU VRAM)" : "CPU (Host RAM)";
    size_t num_bytes = (dl.ndim > 0 && dl.shape && dl.shape[0] > 0)
                           ? static_cast<size_t>(dl.shape[0])
                           : 0u;

    // Safely inspect first 4 bytes (CPU direct or CUDA D2H when compiled with CUDA)
    uint32_t sample = 0;
    bool have_sample = false;
    if (dl.device.device_type == kDLCPU && dl.data && num_bytes >= sizeof(uint32_t)) {
      std::memcpy(&sample, dl.data, sizeof(sample));
      have_sample = true;
    } else if (dl.device.device_type == kDLCUDA && dl.data && num_bytes >= sizeof(uint32_t)) {
#if HML_HAVE_CUDA
      if (cudaSetDevice(dl.device.device_id) == cudaSuccess &&
          cudaMemcpy(&sample, dl.data, sizeof(sample), cudaMemcpyDeviceToHost) == cudaSuccess) {
        have_sample = true;
      }
#endif
    }

    bool ok = true;
    if (expected_bytes_ > 0 && num_bytes != expected_bytes_) {
      std::cerr << "  [InferenceOp] ERROR frame #" << frame_seq
                << ": expected " << expected_bytes_ << " B, got " << num_bytes << " B\n";
      mismatch_count_++;
      ok = false;
    }
    if (check_sample_) {
      if (!have_sample) {
        std::cerr << "  [InferenceOp] ERROR frame #" << frame_seq
                  << ": --expect-sample cannot inspect tensor (size=" << num_bytes
                  << " B, device=" << dev_name << ")\n";
        mismatch_count_++;
        ok = false;
      } else if (sample != expected_sample_) {
        std::cerr << "  [InferenceOp] ERROR frame #" << frame_seq
                  << ": expected sample 0x" << std::hex << expected_sample_
                  << ", got 0x" << sample << std::dec << "\n";
        mismatch_count_++;
        ok = false;
      }
    }

    std::cout << "  [InferenceOp] Processed frame #" << frame_seq
              << " | Device: " << dev_name
              << " (id: " << dl.device.device_id << ")"
              << " | Size: " << num_bytes << " B"
              << " | Sample: 0x" << std::hex << sample << std::dec << "\n";

    processed_count_++;
    return ok;
  }

  uint64_t processed_count() const { return processed_count_; }
  uint64_t mismatch_count() const { return mismatch_count_; }

 private:
  std::string model_name_;
  size_t expected_bytes_;
  bool check_sample_;
  uint32_t expected_sample_;
  uint64_t processed_count_;
  uint64_t mismatch_count_;
};

static void print_usage(const char *prog) {
  std::cout << "Usage: " << prog << " [options]\n"
            << "  --transport <udp|verbs>       Transport mode (default: udp)\n"
            << "  --tier <auto|cpu|gpu_indirect|gpu_direct>  Target memory tier (default: auto)\n"
            << "  --qp-type <rc|uc>             Verbs Queue Pair type (default: rc)\n"
            << "  --port <port>                 Data port (default: 55101)\n"
            << "  --frames <N>                  Frames to process (default: 10 in --test; 0 = unlimited in --live)\n"
            << "  --size <bytes>                Frame size in bytes for --test (default: 4096)\n"
            << "  --timeout-ms <ms>             Overall deadline in ms for --live (default: 0 = unlimited)\n"
            << "  --expected-bytes <bytes>      Assert each received tensor size matches <bytes> (0 = disabled)\n"
            << "  --expect-sample <hex>         Assert first 4 CPU bytes match little-endian u32 <hex>\n"
            << "  --test                        Run self-contained pipeline test (default)\n"
            << "  --live                        Listen for live incoming network frames\n"
            << "  --help                        Show this message\n";
}

static bool parse_u64(const char *s, uint64_t *out, int base = 10) {
  if (!s || !*s || s[0] == '-') return false;
  errno = 0;
  char *end = nullptr;
  unsigned long long v = std::strtoull(s, &end, base);
  if (errno != 0 || end == s || *end != '\0') return false;
  *out = static_cast<uint64_t>(v);
  return true;
}

static bool parse_nonneg_int(const char *s, int *out) {
  uint64_t v = 0;
  if (!parse_u64(s, &v, 10) || v > static_cast<uint64_t>(INT_MAX)) return false;
  *out = static_cast<int>(v);
  return true;
}

int main(int argc, char **argv) {
  ReceiverConfig cfg;
  cfg.transport = TransportKind::kUdp;
  cfg.tier = MemoryTier::kAuto;
  cfg.qp_type = HML_VERBS_QP_RC;
  cfg.udp_port = 55101;
  cfg.max_frame_bytes = 65536;

  int num_frames = 10;
  bool frames_explicit = false;
  size_t frame_size = 4096;
  int timeout_ms = 0;
  size_t expected_bytes = 0;
  bool check_sample = false;
  uint32_t expected_sample = 0;
  bool run_test = true;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto need_val = [&](const std::string &flag) -> const char * {
      if (i + 1 >= argc) {
        std::cerr << "Error: " << flag << " requires a value\n";
        return nullptr;
      }
      return argv[++i];
    };

    if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      return 0;
    } else if (arg == "--transport") {
      const char *val = need_val(arg);
      if (!val) return 2;
      std::string t = val;
      if (t == "verbs") cfg.transport = TransportKind::kVerbs;
      else if (t == "udp") cfg.transport = TransportKind::kUdp;
      else {
        std::cerr << "Error: invalid --transport '" << t << "' (expected udp or verbs)\n";
        return 2;
      }
    } else if (arg == "--tier") {
      const char *val = need_val(arg);
      if (!val) return 2;
      std::string m = val;
      if (m == "auto") cfg.tier = MemoryTier::kAuto;
      else if (m == "gpu_direct") cfg.tier = MemoryTier::kGpuDirect;
      else if (m == "gpu_indirect") cfg.tier = MemoryTier::kGpuIndirect;
      else if (m == "cpu") cfg.tier = MemoryTier::kCpu;
      else {
        std::cerr << "Error: invalid --tier '" << m
                  << "' (expected auto, cpu, gpu_indirect, or gpu_direct)\n";
        return 2;
      }
    } else if (arg == "--qp-type") {
      const char *val = need_val(arg);
      if (!val) return 2;
      std::string q = val;
      if (q == "uc" || q == "UC") cfg.qp_type = HML_VERBS_QP_UC;
      else if (q == "rc" || q == "RC") cfg.qp_type = HML_VERBS_QP_RC;
      else {
        std::cerr << "Error: invalid --qp-type '" << q << "' (expected rc or uc)\n";
        return 2;
      }
    } else if (arg == "--port") {
      const char *val = need_val(arg);
      uint64_t port = 0;
      if (!val || !parse_u64(val, &port) || port < 1 || port > 65535) {
        std::cerr << "Error: --port must be an integer in 1..65535\n";
        return 2;
      }
      cfg.udp_port = static_cast<uint16_t>(port);
    } else if (arg == "--frames") {
      const char *val = need_val(arg);
      if (!val || !parse_nonneg_int(val, &num_frames)) {
        std::cerr << "Error: --frames must be a non-negative integer\n";
        return 2;
      }
      frames_explicit = true;
    } else if (arg == "--size") {
      const char *val = need_val(arg);
      uint64_t sz = 0;
      if (!val || !parse_u64(val, &sz) || sz < 1 || sz > cfg.max_frame_bytes) {
        std::cerr << "Error: --size must be in 1.." << cfg.max_frame_bytes << "\n";
        return 2;
      }
      frame_size = static_cast<size_t>(sz);
    } else if (arg == "--timeout-ms") {
      const char *val = need_val(arg);
      if (!val || !parse_nonneg_int(val, &timeout_ms)) {
        std::cerr << "Error: --timeout-ms must be a non-negative integer\n";
        return 2;
      }
    } else if (arg == "--expected-bytes") {
      const char *val = need_val(arg);
      uint64_t eb = 0;
      if (!val || !parse_u64(val, &eb, 0)) {
        std::cerr << "Error: --expected-bytes must be a non-negative integer\n";
        return 2;
      }
      expected_bytes = static_cast<size_t>(eb);
    } else if (arg == "--expect-sample") {
      const char *val = need_val(arg);
      uint64_t es = 0;
      if (!val || !parse_u64(val, &es, 0) || es > 0xFFFFFFFFull) {
        std::cerr << "Error: --expect-sample must be a 32-bit unsigned integer\n";
        return 2;
      }
      expected_sample = static_cast<uint32_t>(es);
      check_sample = true;
    } else if (arg == "--test") {
      run_test = true;
    } else if (arg == "--live") {
      run_test = false;
    } else {
      std::cerr << "Error: unknown argument '" << arg << "'\n";
      print_usage(argv[0]);
      return 2;
    }
  }

  if (expected_bytes > cfg.max_frame_bytes) {
    std::cerr << "Error: --expected-bytes (" << expected_bytes
              << ") exceeds max_frame_bytes (" << cfg.max_frame_bytes << ")\n";
    return 2;
  }
  const int live_target_frames = frames_explicit ? num_frames : 0;
  if (cfg.transport == TransportKind::kVerbs && expected_bytes > 0) {
    cfg.expected_frame_bytes = expected_bytes;
  }

  std::cout << "========================================================\n"
            << "  NVIDIA Holoscan Multi-Tier Ingestion Bridge\n"
            << "========================================================\n"
            << " Transport : " << (cfg.transport == TransportKind::kVerbs ? "Verbs RoCEv2" : "Framed UDP (T0)") << "\n"
            << " TargetTier: " << (cfg.tier == MemoryTier::kAuto ? "Auto (Priority: GPU-Direct -> GPU-Indirect -> CPU)" :
                                 (cfg.tier == MemoryTier::kGpuDirect ? "Tier 3 (GPU-Direct)" :
                                 (cfg.tier == MemoryTier::kGpuIndirect ? "Tier 2 (GPU-Indirect)" : "Tier 1 (CPU-Only)"))) << "\n"
            << " QP Type   : " << (cfg.qp_type == HML_VERBS_QP_RC ? "Reliable Connected (RC)" : "Unreliable Connected (UC)") << "\n"
            << " Buffer Cap: " << cfg.max_frame_bytes << " B\n"
            << " Mode      : " << (run_test ? "Self-Test Pipeline" : "Live Ingestion Server") << "\n"
            << "========================================================\n";

  HmlReceiverEngine receiver(cfg);
  if (!receiver.initialize()) {
    std::cerr << "Failed to initialize HmlReceiverEngine!\n";
    return 1;
  }

  std::cout << " Negotiated Active Tier: "
            << (receiver.config().tier == MemoryTier::kGpuDirect ? "Tier 3 (GPU-Direct RDMA)" :
               (receiver.config().tier == MemoryTier::kGpuIndirect ? "Tier 2 (GPU-Indirect DMA)" : "Tier 1 (CPU-Only)")) << "\n\n";

  MockInferenceOp inference("holoscan_ai_pipeline", expected_bytes, check_sample, expected_sample);

  if (run_test) {
    std::cout << "Running end-to-end pipeline ingestion test with "
              << num_frames << " frames (" << frame_size << " bytes each)...\n\n";

    std::vector<uint8_t> payload(frame_size);
    auto start_time = std::chrono::steady_clock::now();

    for (int f = 0; f < num_frames; ++f) {
      // Create synthetic test frame with pattern
      for (size_t b = 0; b < frame_size; ++b) {
        payload[b] = static_cast<uint8_t>((f * 17 + b) & 0xFF);
      }

      DLManagedTensor *tensor = receiver.inject_test_frame(payload.data(), payload.size());
      if (!tensor) {
        std::cerr << "Error: Failed to ingest frame #" << f << "\n";
        continue;
      }

      // Execute downstream operator
      inference.process_tensor(tensor, f);

      // Release DLManagedTensor
      if (tensor->deleter) {
        tensor->deleter(tensor);
      }
    }

    auto end_time = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    double total_mb = static_cast<double>(receiver.stats().bytes_received) / (1024.0 * 1024.0);
    double throughput_mbps = (elapsed_ms > 0) ? (total_mb / (elapsed_ms / 1000.0)) : 0.0;

    bool passed = (receiver.stats().frames_received == static_cast<uint64_t>(num_frames)) &&
                  (receiver.stats().errors == 0) &&
                  (inference.mismatch_count() == 0);

    std::cout << "\n========================================================\n"
              << " Pipeline Execution Summary\n"
              << "========================================================\n"
              << " Frames Ingested : " << receiver.stats().frames_received << " / " << num_frames << "\n"
              << " Total Bytes     : " << receiver.stats().bytes_received << " B\n"
              << " Duration        : " << elapsed_ms << " ms\n"
              << " Throughput      : " << throughput_mbps << " MB/s\n"
              << " Errors          : " << (receiver.stats().errors + inference.mismatch_count()) << "\n"
              << " Status          : " << (passed ? "PASS (100% Zero-Drop)" : "FAIL") << "\n"
              << "========================================================\n";

    return passed ? 0 : 1;
  } else {
    std::cout << "Listening for incoming sensor frames on port " << cfg.udp_port;
    if (live_target_frames > 0) {
      std::cout << " (target: " << live_target_frames << " frames";
      if (timeout_ms > 0) std::cout << ", timeout: " << timeout_ms << " ms";
      std::cout << ")";
    } else if (timeout_ms > 0) {
      std::cout << " (timeout: " << timeout_ms << " ms)";
    } else {
      std::cout << "... (Ctrl+C to stop)";
    }
    std::cout << "\n" << std::flush;

    auto start_time = std::chrono::steady_clock::now();
    auto deadline = (timeout_ms > 0)
                        ? (start_time + std::chrono::milliseconds(timeout_ms))
                        : std::chrono::steady_clock::time_point::max();
    uint64_t frame_seq = 0;
    bool timed_out = false;

    while (live_target_frames <= 0 || frame_seq < static_cast<uint64_t>(live_target_frames)) {
      int poll_ms = 100;
      if (timeout_ms > 0) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          timed_out = true;
          break;
        }
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (rem < poll_ms) poll_ms = static_cast<int>(rem > 0 ? rem : 1);
      }

      DLManagedTensor *tensor = receiver.poll_frame(poll_ms);
      if (tensor) {
        inference.process_tensor(tensor, frame_seq++);
        if (tensor->deleter) {
          tensor->deleter(tensor);
        }
      }
    }

    auto end_time = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    double total_mb = static_cast<double>(receiver.stats().bytes_received) / (1024.0 * 1024.0);
    double throughput_mbps = (elapsed_ms > 0) ? (total_mb / (elapsed_ms / 1000.0)) : 0.0;

    bool missed_target = timed_out &&
                         (live_target_frames > 0 &&
                          receiver.stats().frames_received < static_cast<uint64_t>(live_target_frames));
    bool passed = !missed_target &&
                  (live_target_frames <= 0 ||
                   receiver.stats().frames_received >= static_cast<uint64_t>(live_target_frames)) &&
                  (receiver.stats().errors == 0) &&
                  (inference.mismatch_count() == 0);

    std::cout << "\n========================================================\n"
              << " Pipeline Execution Summary (Live Network)\n"
              << "========================================================\n"
              << " Frames Ingested : " << receiver.stats().frames_received;
    if (live_target_frames > 0) {
      std::cout << " / " << live_target_frames;
    }
    std::cout << "\n"
              << " Total Bytes     : " << receiver.stats().bytes_received << " B\n"
              << " Duration        : " << elapsed_ms << " ms\n"
              << " Throughput      : " << throughput_mbps << " MB/s\n"
              << " Errors          : " << (receiver.stats().errors + inference.mismatch_count()) << "\n"
              << " Status          : " << (passed ? "PASS (Live Network Verified)" :
                                           (missed_target ? "FAIL (Timeout)" : "FAIL")) << "\n"
              << "========================================================\n"
              << std::flush;

    return passed ? 0 : 1;
  }

  return 0;
}
