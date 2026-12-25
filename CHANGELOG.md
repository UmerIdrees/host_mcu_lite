# Changelog

All notable changes to **Host MCU Lite (`hml`)** are documented here.
The project uses semantic versioning; `0.x` releases have a pre-1.0 ABI.

## [Unreleased]

### Added
- **Live Renode STM32F767ZI -> Linux TAP (`tap0`) -> Host DLPack E2E Bridge:**
  - Added `renode/scripts/run_renode_tap_live_e2e.sh` and `renode/scripts/stm32f767_tap_live.resc` to bridge emulated STM32F767ZI Ethernet frames (`10.0.0.1`, Synopsys MAC + lwIP 2.2.1 + `hml_udp`) over real Linux `tap0` (`10.0.0.2`) directly into both C++ `holoscan_ai_pipeline --live` and Python `HmlDLPackReceiver --live` (real kernel ARP, zero mocked frames; fail-closed exit 77 when Renode/`liblwip.a`/`tap0` are absent).
  - Updated `tests/matrix/test_renode_holoscan_e2e.sh` to run the live Renode `tap0` stage automatically when `tap0` (`10.0.0.2/24`) is provisioned (falling back explicitly to live UDP loopback `hml_gen -> holoscan_ai_pipeline --live` when `tap0` is absent).
  - Added `--udp-only` mode to `examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh` for provisioning `tap0` without requiring `rdma_rxe`.
  - Added bounded `--live` verification flags (`--frames`, `--timeout-ms`, `--expected-bytes`, `--expect-sample`) to `holoscan_ai_pipeline` and `--live` CLI mode to `python3 -m host_mcu_lite`.
  - Added 5 CTest entries (`test_live_udp_pipeline`, `test_renode_tap_e2e_selfcheck`, `test_renode_tap_live_e2e`, `test_dlpack_safety`, `test_filestream`), bringing the suite to 72 CTest entries (64 pass, 8 Renode smoke/E2E cleanly skip; 51 non-Renode tests).
- **Reassembly & Host API Enhancements:**
  - Added `hml_reasm_open_ex(out, max_frame_bytes, max_slots)` (default 8 slots, max 64) and `hml_reasm_set_clock_synced(r, synced)` / `hml_host_set_clock_synced()` / `hml_host --clock-synced`.
  - Added `connect_verbs_qp()` / `get_verbs_info()` and `ReceiverConfig` peer QP parameters (`remote_qp`, `remote_psn`, `remote_gid`) on `HmlReceiverEngine`.

### Fixed
- **Reassembly correctness & clock-skew safety (`src/core/hml_reasm.c`):**
  - Eliminated silent cross-stream data corruption by giving each stream slot its own private staging buffer (`inline_slot` + lazy heap growth; zero-heap `hml_reasm_open_buffers()` remains 1-slot with no aliasing).
  - Added per-stream completed-frame deduplication (`last_done_base`) so duplicate single-fragment and completed frames are never delivered twice.
  - Added signed 32-bit modular stale-fragment guard so late duplicates from prior frames never destroy an in-flight frame.
  - Replaced cross-stream sequence-number eviction with true monotonic `lru_tick` eviction preferring idle slots, and raised default slots from 2 to 8 (configurable up to 64).
  - Fixed mid-frame `hml_stream_flush_eof()` (`HML_FLAG_END` zero-payload flush) so staged fragments are delivered instead of dropped, and deduplicated repeated trailing EOF flushes via `last_done_end_seq`.
  - Enforced `_Alignof(hml_reasm_ctx_t)` alignment in `hml_reasm_open_buffers()` (returning `HML_ERR_ARG` on misaligned backing memory) and aligned `g_reasm_ctx_mem` with `_Alignas(max_align_t)` in `examples/hello/hello_hml.c`.
  - Defaulted `clock_synced = false` so unsynchronized cross-machine timestamps increment `skew_samples` rather than recording bogus multi-second latency values; added fast path avoiding extra gather copy on in-order multi-fragment frames.
- **DLPack tensor ownership safety (`examples/holoscan_operator/`, `examples/holoscan_ai_ingest/`, `python/host_mcu_lite/`):**
  - Replaced shared single-buffer `DLManagedTensor` emission with a thread-safe reference-counted `TensorBufferPool` (Host RAM & CUDA VRAM) so multiple live tensors never alias and remain readable after `HmlReceiverEngine::shutdown()` / `rx.close()` until their DLPack deleter runs.
  - Added closed-handle guards and strict `ValueError` validation (`port`, `max_frame_bytes`, `tier`) in `HmlDLPackReceiver`, clean timed-listening exit in `host_mcu_lite.__main__`, fixed partial-init resource leaks in `init_udp_transport()` / `shutdown()`, replaced the stale `examples/holoscan_operator/hml_dlpack_receiver.py` duplicate with a compatibility shim, and added `test_dlpack_safety` verified under ASan + LSan + UBSan.
  - Hardened reference `examples/holoscan_ai_ingest/hml_receiver_op.hpp` to clean up socket/reasm on CUDA initialization failure, drain queued UDP fragments per `compute()` tick, and allocate per-frame `DLManagedTensor`-owned GPU buffers instead of aliasing a single shared buffer.
- **Core, Adapter, Control, Bridge, RoCE & Verbs fixes:**
  - Fixed silent stale-tail corruption in `adapters/filestream/hml_filestream.c` by separating `buf_cap` from `buf_len` so shorter records following longer records report and deliver exact lengths (`test_filestream`).
  - Fixed `host/verbs_rx/hml_verbs_rx.c` returning positive `HML_ERR_*` values instead of negative error codes from `hml_verbs_poll_cq()`, and guarded `uint64_t` `offset + len` wraparound in `hml_verbs_simulate_write_imm()`.
  - Fixed `src/control/hml_control.c` overwriting `cb_ctx` when `hml_control_set_read_cb()` was called (now uses dedicated `read_ctx`), and fixed non-blocking `hml_control_poll(c, 0)` and `hml_client` `timeout_ms == 0` / `INT_MAX` clamping edge cases (`src/control/hml_client.c`).
  - Made `src/transports/rocev2/hml_rocev2.c` fragment/flush retries idempotent across `HML_ERR_AGAIN` mid-PMTU splits and trailing EOF metadata writes (`test_retry_idempotency`).
  - Fixed `uint32_t` wraparound in `src/bridge/hml_bridge.c` peripheral window overlap checks for windows ending at `0x100000000`, and serialized `d->bridge` accesses across threads with a `pthread_mutex_t` in `src/bridge/hml_bridge_demo.c`.
  - Fixed `host/roce_demux/hml_roce_demux.c` failing to ignore exact duplicate PSNs (`fwd == 0`), which previously incremented `psn_gaps` and re-executed the RDMA write.
  - Fixed big-endian byte-order swap bug in `hml_ipv4_ne_to_host()` (`src/transports/udp/hml_udp_priv.h`).
- **MCU Port & ESP32 Sender hardening:**
  - Mapped lwIP `ERR_MEM` / `ERR_RTE` in `ports/freertos_lwip/hml_port_freertos.c` to retryable `HML_ERR_AGAIN`.
  - Guarded `s->fd >= FD_SETSIZE` before `FD_SET()` in `ports/esp_idf/hml_port_esp.c`.
  - Added invalid IPv4 validation and `HML_ERR_AGAIN` TX backoff retries in `examples/esp32_sender/main/esp32_hml_sender.c`.
- **Renode firmware & vendor startup fixes (`renode/`):**
  - Fixed `_sbrk()` byte-accurate 8-byte-aligned heap accounting (previously truncated by `uint32_t*` division/4x shrink) and `hml_clock_us()` tick-to-microsecond multiplication (`ticks * portTICK_PERIOD_MS * 1000`) across all 7 vendor/generic startup files.
  - Fixed `freertos_stub.c` to advance `g_ticks` on SysTick stall fallback so elapsed time never freezes at 0.
  - Fixed ARMv7-M `SCB_CCSIDR` ways/sets extraction and `SCB_DCISW` way shift (`bits [31:30]`) in `startup_stm32f767zi.c`.
  - Added `len > HML_ETH_FRAME_STRIDE` RX bounds rejection in `hml_eth_synopsys.c`, multi-frame `HML_ERR_AGAIN` retries in `hml_mcu_net_demo.c`, and dynamic `hml_reasm_ctx_size()` reporting in `hml_mcu_demo.c`.
- **STM32F767ZI lwIP UDP wire compatibility (`renode/vendors/stm32f767zi/firmware/`):**
  - Removed double byte-swap (`lwip_htons(s->dest_port)`) in `hml_sock_lwip.c` when calling lwIP's host-order `udp_sendto()`, which previously emitted UDP port `34835` (`0x8813`) on the wire instead of `5000` (`0x1388`).
  - Set `HML_FLAG_START | HML_FLAG_END` on emitted single-fragment frames in `hml_mcu_net_demo.c` so `hml_reasm` fires its EOF callback on live host reception; added optional `--frames` and `--port` flags to `renode/scripts/build_vendor_net.sh`.
- **Pipeline CLI & example fixes (`examples/`):**
  - Replaced unaligned pointer dereference with bounds-checked `std::memcpy` in `MockInferenceOp`, added strict CLI argument validation (exit 2 on invalid values/flags), computed `--test` throughput from `bytes_received`, and treated timed `--live --frames 0 --timeout-ms N` exit as clean pass in `examples/holoscan_ai_pipeline/main.cpp`.
  - Fixed `examples/firmware_dropin/linux/linux_main.c` `pump()` returning positive `hml_status` codes instead of negative error codes.

## [0.2.0] - 2026-12-24

### Added
- **Pure C11 Core & Protocol v1 (`src/protocol/`, `src/core/`):**
  - 28-byte big-endian frame header with dual header/payload CRC-16/CCITT, in-band `HML_FLAG_END` / EOF-only flush, out-of-order reassembly (`base = seq - frag_idx`), gap/drop counters, and `hml_latency` histogram.
  - Zero-heap static-buffer reassembly API (`hml_reasm_open_buffers()` + `hml_reasm_ctx_size()`) and minimal `examples/hello/hello_hml.c`.
  - Strict portability invariant enforced by `test_core_no_ifdef` (zero platform `#ifdef` across all 30 `.c`/`.h` files in `src/`).
- **IBTA Volume 1 + Annex A17 RoCEv2 Packetizer (`src/transports/rocev2/`):**
  - 3,291 B Flash on ARM Cortex-M4 (`-Os`), supporting standard 12-byte BTH (`P_Key`/`DestQP`/`PadCnt`/`PSN`), 16-byte RETH, optional 4-byte `ImmDt` (`0x2B`/`0x0B`), 4-byte alignment padding, spec-exact Annex A17 ICRC matching Linux `rxe_icrc.c`, `--wire encap|udp|raw`, `--pmtu`, and `--pcap` export.
  - Live wire-interop verifier `host/soft_roce/hml_rxe_interop` verified against Linux 6.18 kernel `rdma_rxe` (`--wire udp` and `--wire raw`: `7,503/7,503 B`, `3/3` `IBV_WC_RECV_RDMA_WITH_IMM` CQEs, `0` byte errors).
- **Discovery, Control & Bridge Mode (`src/control/`, `src/bridge/`):**
  - 28-byte UDP discovery beacon (port 55100) with offline loopback fallback, 11-opcode control plane (port 55102), and peripheral window lifecycle (`INIT -> CONFIG -> STREAM`).
- **Multi-Tier Host Bridge, Python DLPack Package & Colab T4 Demo:**
  - `HmlReceiverEngine` / `HmlReceiverOp` (`examples/holoscan_operator/`) supporting UDP and Verbs (`RC`/`UC`) across CPU, GPU-Indirect (`cudaHostAlloc` + `cudaMemcpyAsync`), and GPU-Direct probe fallback tiers.
  - Zero-dependency Python DLPack bridge (`libhml_py_bridge.so`, `pyproject.toml` / `python/host_mcu_lite/`) delivering `kDLCUDA` / `kDLCPU` tensors to PyTorch and NumPy.
  - 1-click Google Colab NVIDIA T4 GPU + PyTorch 1D-CNN notebook (`notebooks/hml_colab_gpu_demo.ipynb`).
- **MCU Cross-Compilation, ESP32 Sender & Renode Emulation:**
  - Real `HML_PORT_HAVE_ESP_IDF` (640 B Flash) and `HML_PORT_HAVE_FREERTOS` (616 B Flash) port paths verified under `arm-none-eabi-gcc -Os -Werror` (`tests/m5_ports/check_mcu_ports_compile.sh`); sender-only T0 core fits in 1,790 B Flash / 32 B `.bss` (10,418 B full embedded library).
  - ESP-IDF v5 + Wokwi Wi-Fi UDP sensor sender project (`examples/esp32_sender/`).
  - Multi-vendor Cortex-M & RISC-V Renode smoke harnesses (`renode/`).
- **CI, Packaging & Memory Safety:**
  - 67 CTest entries (60 pass, 7 Renode cleanly skip when Renode is absent), 48/48 pass under ASan + UBSan with native `libibverbs-dev`, 6 fuzz targets, bounded soak tests, CMake `find_package(hml)`, `pkg-config`, and bare-metal `firmware/hml_object` drop-in packaging.
