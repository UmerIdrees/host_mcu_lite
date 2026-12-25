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
  - Added 3 CTest entries (`test_live_udp_pipeline`, `test_renode_tap_e2e_selfcheck`, `test_renode_tap_live_e2e`), bringing the suite to 70 CTest entries (62 pass, 8 Renode smoke/E2E cleanly skip; 49/49 non-Renode under ASan + UBSan).

### Fixed
- **STM32F767ZI lwIP UDP wire compatibility (`renode/vendors/stm32f767zi/firmware/`):**
  - Removed double byte-swap (`lwip_htons(s->dest_port)`) in `hml_sock_lwip.c` when calling lwIP's host-order `udp_sendto()`, which previously emitted UDP port `34835` (`0x8813`) on the wire instead of `5000` (`0x1388`).
  - Set `HML_FLAG_START | HML_FLAG_END` on emitted single-fragment frames in `hml_mcu_net_demo.c` so `hml_reasm` fires its EOF callback on live host reception; added optional `--frames` and `--port` flags to `renode/scripts/build_vendor_net.sh`.
- **Alignment/short-frame safety in `MockInferenceOp` (`examples/holoscan_ai_pipeline/main.cpp`):**
  - Replaced unaligned pointer dereference with bounds-checked `std::memcpy` for 4-byte sample extraction.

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
