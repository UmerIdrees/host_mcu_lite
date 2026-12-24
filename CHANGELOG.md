# Changelog

All notable changes to **Host MCU Lite (`hml`)** are documented here.
The project uses semantic versioning; `0.x` releases have a pre-1.0 ABI.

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
