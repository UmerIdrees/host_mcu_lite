/*
 * hml_py_bridge.cpp -- C-ABI shared library exposing HmlReceiverEngine and
 * standard DLPack tensors to Python (PyTorch / NumPy / JAX) with zero Python
 * header dependencies at compile time.
 */
#include "hml_receiver_op.hpp"

#include <cstddef>
#include <cstdint>

#if defined(__GNUC__) || defined(__clang__)
#define HML_PY_EXPORT __attribute__((visibility("default")))
#else
#define HML_PY_EXPORT
#endif

extern "C" {

HML_PY_EXPORT void *hml_py_open(uint16_t udp_port, size_t max_frame_bytes, int tier_mode) {
  if (max_frame_bytes > HML_MAX_FRAME_SIZE) return nullptr;
  hml::holoscan_bridge::ReceiverConfig cfg;
  cfg.transport = hml::holoscan_bridge::TransportKind::kUdp;
  cfg.udp_port = udp_port ? udp_port : static_cast<uint16_t>(HML_DATA_PORT);
  cfg.max_frame_bytes = max_frame_bytes ? max_frame_bytes : 65536u;

  switch (tier_mode) {
    case 1:
      cfg.tier = hml::holoscan_bridge::MemoryTier::kCpu;
      break;
    case 2:
      cfg.tier = hml::holoscan_bridge::MemoryTier::kGpuIndirect;
      break;
    case 3:
      cfg.tier = hml::holoscan_bridge::MemoryTier::kGpuDirect;
      break;
    default:
      cfg.tier = hml::holoscan_bridge::MemoryTier::kAuto;
      break;
  }

  auto *engine = new (std::nothrow) hml::holoscan_bridge::HmlReceiverEngine(cfg);
  if (!engine) return nullptr;
  if (!engine->initialize()) {
    delete engine;
    return nullptr;
  }
  return engine;
}

HML_PY_EXPORT void *hml_py_poll_dlpack(void *handle, int timeout_ms) {
  if (!handle) return nullptr;
  auto *engine = static_cast<hml::holoscan_bridge::HmlReceiverEngine *>(handle);
  return engine->poll_frame(timeout_ms);
}

HML_PY_EXPORT void hml_py_release_dlpack(void *dl_tensor) {
  auto *t = static_cast<hml::dlpack::DLManagedTensor *>(dl_tensor);
  if (t && t->deleter) {
    t->deleter(t);
  }
}

HML_PY_EXPORT int hml_py_active_tier(void *handle) {
  if (!handle) return 0;
  auto *engine = static_cast<hml::holoscan_bridge::HmlReceiverEngine *>(handle);
  switch (engine->config().tier) {
    case hml::holoscan_bridge::MemoryTier::kCpu:
      return 1;
    case hml::holoscan_bridge::MemoryTier::kGpuIndirect:
      return 2;
    case hml::holoscan_bridge::MemoryTier::kGpuDirect:
      return 3;
    default:
      return 0;
  }
}

HML_PY_EXPORT int hml_py_is_cuda(void *handle) {
  if (!handle) return 0;
  auto *engine = static_cast<hml::holoscan_bridge::HmlReceiverEngine *>(handle);
  return engine->is_cuda_active() ? 1 : 0;
}

HML_PY_EXPORT void hml_py_get_stats(void *handle, uint64_t *frames, uint64_t *bytes,
                                    uint64_t *errors, double *last_latency_us) {
  if (!handle) return;
  auto *engine = static_cast<hml::holoscan_bridge::HmlReceiverEngine *>(handle);
  const auto &st = engine->stats();
  if (frames) *frames = st.frames_received;
  if (bytes) *bytes = st.bytes_received;
  if (errors) *errors = st.errors;
  if (last_latency_us) *last_latency_us = st.last_latency_us;
}

HML_PY_EXPORT void hml_py_close(void *handle) {
  if (!handle) return;
  auto *engine = static_cast<hml::holoscan_bridge::HmlReceiverEngine *>(handle);
  engine->shutdown();
  delete engine;
}

}  // extern "C"
