# Host MCU Lite (`hml`)

[![CI](https://github.com/UmerIdrees/host_mcu_lite/actions/workflows/ci.yml/badge.svg)](https://github.com/UmerIdrees/host_mcu_lite/actions/workflows/ci.yml)
[![Open In Colab](https://colab.research.google.com/assets/colab-badge.svg)](https://colab.research.google.com/github/UmerIdrees/host_mcu_lite/blob/main/notebooks/hml_colab_gpu_demo.ipynb)
[![Open in GitHub Codespaces](https://github.com/codespaces/badge.svg)](https://codespaces.new/UmerIdrees/host_mcu_lite)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

Getting high-rate microcontroller sensor frames (IMU, audio, vibration, thermal) into PyTorch, NumPy, or NVIDIA Holoscan tensors usually means either heavy middleware or brittle raw UDP with silent drops and corruption. **Host MCU Lite** solves this with a `1,804 B` Flash pure-C11 sender, dual CRC-16 checks, exact loss/gap counters, automatic reboot recovery, a reference-counted DLPack zero-copy host bridge, and an experimental IBTA Annex A17 RoCEv2 path for wired Ethernet MCU fleets.

<p align="center">
  <img src="docs/assets/hml_overview.gif" alt="Host MCU Lite overview: 1,802 B C11 sender, 28-byte HML v1 protocol, real STM32L475 LSM6DSL IMU stream, 78,245 live Wi-Fi packets across two MCUs, experimental RoCEv2, zero-copy DLPack on Colab T4 GPU, and live STM32 Physical AI demo" width="900" />
</p>

<p align="center">
  <a href="docs/assets/hml_linkedin_demo.mp4"><strong>Watch 86-second 1080p Demo Video (MP4, burned-in subtitles)</strong></a> · <a href="docs/assets/hml_linkedin_demo.srt">SRT Captions</a>
</p>

## Architecture

```mermaid
flowchart LR
    MCU["MCU / Embedded Sensor\n(ESP32 / STM32 / ESP8266 · 1.8–3.6 KB)"]
    WIRE["T0 Framed UDP (Wi-Fi / 5G / Eth)\nor Exp. T1a RoCEv2 (Wired LAN)"]
    REASM["C11 Core Reassembler\n(Zero #ifdef · Isolated Slots · Reboot-Safe)"]
    DMA["Ref-Counted Host Pool\n(Optional CUDA cudaHostAlloc + cudaMemcpyAsync)"]
    AI["DLPack Tensor Exchange\nPyTorch (kDLCPU; optional kDLCUDA) · NumPy · Holoscan"]
    MCU --> WIRE --> REASM --> DMA --> AI
```

## Key Measurable Achievements

| Metric | Verified Result | Reproduce |
| :--- | :--- | :--- |
| **MCU Footprint (ARM Cortex-M4F `-Os`)** | **1,882–1,884 B Flash / 32 B `.bss`** sender core (`12,552 B` full lib + `836 B` FreeRTOS port; excludes RTOS/lwIP/Wi-Fi stack) | `bash tests/m5_ports/check_mcu_ports_compile.sh` |
| **Memory Safety & Test Suite** | **73 CTest** (`65 pass, 8 Renode skip`) · **ASan+UBSan+LSan 100% pass** · **17 fuzz/soak tests** · zero warnings under strict `-Wall -Wextra -Wpedantic -Wshadow -Wnull-dereference -Wformat=2 -Werror` | `ctest --test-dir build --output-on-failure` |
| **Real ESP-WROOM-32 (`ports/esp_idf/` + C11)** | **`21,010` live pkts** (`ESP32-D0WD-V3`, 240 MHz, ESP-IDF v5.5.7, `3,619 B` T0+port / `4,038 B` RoCEv2, `0` warnings) · **T0 UDP:** **`1,127.2 KB/s` (`9.72 Mbps`, `0%` loss)** burst & **`1,187.2 KB/s` (`10.24 Mbps`, `0.07%` loss)** `1,500`-frame soak (`0 crc_fail`) · **T1a RoCEv2:** **`8,488` Annex A17 pkts (`0 icrc_err / 0 bad_crc`)**, **`933.5 KB/s` (`8.60 Mbps`, `0.30%` loss)** soak · **DLPack:** `20/20` (`errors=0`) · **`esp_restart()` reboot recovery:** `36/40` (`0 gaps / 0 crc_fail`) | [examples/esp32_sender/](examples/esp32_sender/README.md) · [docs/hardware_benchmarks.md](docs/hardware_benchmarks.md) §9 |
| **Real STM32L475VGT6 C11 Wi-Fi, IMU & Signed OTA** | **`48,085` live pkts** (`23,635` UC + `24,450` post-opt RC; unmodified C11 `src/` on `B-L475E-IOT01A` + ISM43362 SPI3 20 MHz, `1,882 B` T0 / `3,761 B` RoCEv2 / `274 B` `hml_ctrl_codec`) · **T0 UDP:** **`619.0 KB/s` (`5.30 Mbps`, `0%` loss)** `9,000 B` burst & **`616.2 KB/s` (`1.13%` loss)** `1,500`-frame soak (`0 crc_fail`, **`+47–49%`** post-opt) · **T1a RoCEv2 RC (`0x0A`/`0x0B`):** **`9,165` Annex A17 pkts (`0 icrc_err / 0 bad_crc`)**, **`461.1 KB/s` (`0%` loss)** `9,000 B` & **`424.7 KB/s` (`2.70%` loss)** soak · **Real `LSM6DSL` IMU + `HTS221`:** **`30/30` C11 `hml_host` & `20/20` Python DLPack** (`0` errors) · **Full-Library Physical AI:** **`HMAC-SHA256` `HMLC` control** (`no_auth=0xa1`, `bad_mac=0xa2`, `replay=0xa3`, `ctrl1_xl=0x78`) + **`9.5 KB` Ed25519 bootloader** wireless **`HML1` A/B OTA** (`tamper=0xa4`, `wrong_key=0xa4`, `Slot B` `67.5 KB` confirmed in `4.59 s`, live **`IWDG` rollback** in `13.39 s`) | [examples/stm32l475_wifi/](examples/stm32l475_wifi/README.md) · [docs/hardware_benchmarks.md](docs/hardware_benchmarks.md) |
| **Real ESP8266EX Wi-Fi Benchmark** | **`54,610` live pkts** (80 MHz, MicroPython+Viper) · **T0 UDP:** `26,549` frags (`0 crc_fail`), **`332.7 KB/s` (`2.84 Mbps`)** burst vs. `543.0 KB/s` raw, CPU `1.1–3.5%` · **T1a RoCEv2:** **`20,310` Annex A17 pkts (`0 icrc_err`)**, **`145.7–154.3 KB/s`** burst, `126.7 KB/s` soak, CPU `1.0–1.8%` | [docs/hardware_benchmarks.md](docs/hardware_benchmarks.md) |
| **Live GPU DLPack (Manual Colab T4)** | **`200/200` frames** (`4,096 B`, `gpu_indirect`, `kDLCUDA`), **`errors=0`**, **`100.0%` CNN accuracy** (manual Colab run; automated CI is CPU-only) | [hml_colab_gpu_demo.ipynb](notebooks/hml_colab_gpu_demo.ipynb) |
| **Live Emulated MCU -> TAP -> DLPack E2E** | **STM32F767ZI** (Synopsys MAC + lwIP 2.2.1) -> Linux `tap0` -> **`4/4` C++ Holoscan & `4/4` Python DLPack** frames (real kernel ARP, zero mocks) | `./renode/scripts/run_renode_tap_live_e2e.sh` |
| **Experimental RoCEv2 Wire Interop** | Verified live against **Linux 6.18 `rdma_rxe`** (`--wire udp` & `--wire raw`, `7,503/7,503 B`, `0` errors) + Wireshark PCAP export | `sudo ./host/soft_roce/run_lab.sh` |

## Quickstart (2 minutes — no hardware, GPU, or root)

### 1. Build & run tests

```sh
cmake -S . -B build -DHML_WARNINGS_AS_ERRORS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 2. Stream UDP straight into Python / PyTorch (`HmlDLPackReceiver`)

```sh
pip install .
hml-dlpack-selftest
# Or from a source checkout: PYTHONPATH=python python3 -m host_mcu_lite --selftest
```

```python
from host_mcu_lite import HmlDLPackReceiver

with HmlDLPackReceiver(port=55101, tier="auto") as rx:
    tensor = rx.poll_torch(timeout_ms=1000)  # kDLCPU (or optional kDLCUDA when built with CUDA)
```

### 3. Loopback C sender -> receiver & more examples

Run the receiver and sender in two terminals (`--clock-synced` enables same-host loopback latency reporting):

```sh
# Terminal 1 (receiver)
./build/host/hml_host/hml_host --port 55101 --frames 3 --verbose --stats --clock-synced

# Terminal 2 (sender)
./build/adapters/synthetic/hml_gen --port 55101 --frames 3 --size 9000 --seed 1
```

Also included:
- **Zero-heap static-buffer reassembly:** `./build/examples/hello/hello_hml` ([examples/hello/hello_hml.c](examples/hello/hello_hml.c))
- **STM32L475VGT6 (`B-L475E-IOT01A`) bare-metal C11 Wi-Fi + LSM6DSL IMU + Physical AI benchtop demo:** [examples/stm32l475_wifi/](examples/stm32l475_wifi/README.md)
- **Colab T4 GPU notebook (verified manually 2026-12-27; CI is CPU-only):** [Open in Google Colab](https://colab.research.google.com/github/UmerIdrees/host_mcu_lite/blob/main/notebooks/hml_colab_gpu_demo.ipynb)
- **6-way matrix & bridge lifecycle:** `./tests/matrix/test_6way_matrix.sh` and `./build/src/bridge/hml_bridge_demo --lifecycle`

## What This Is Not

- **Independent MIT project** — not an NVIDIA product, not a stock Holoscan drop-in, and implements none of `hololink`, BOOTP, ECB, or `DataChannel`.
- **Wired-Ethernet FreeRTOS C port (`ports/freertos_lwip/`) is cross-compiled only** — the **unmodified C11 `src/` core, UDP, and RoCEv2 libraries are verified on physical silicon across both `ESP-WROOM-32` (`ports/esp_idf/` + FreeRTOS + lwIP, `21,010` live packets, [examples/esp32_sender/](examples/esp32_sender/README.md)) and `STM32L475VGT6` (`B-L475E-IOT01A`, `23,635` benchmark packets + real onboard `LSM6DSL` IMU / `HTS221` capture, [examples/stm32l475_wifi/](examples/stm32l475_wifi/README.md))**, alongside **ESP8266EX** MicroPython+Viper Wi-Fi runs (`54,610` live packets; **`99,255` combined** across 3 physical MCUs in [docs/hardware_benchmarks.md](docs/hardware_benchmarks.md)). `ports/freertos_lwip/` cross-compiles cleanly under `-Werror` and runs live in Renode.
- **No GPU or ConnectX RDMA NIC in CI** — automated CI is CPU-only (`kDLCPU`). CUDA GPU-Indirect (`kDLCUDA`) was verified manually on a Google Colab Tesla T4 (`200/200` frames, `0` errors), and RoCEv2 is verified live on Linux `rdma_rxe`, not physical ConnectX / `nvidia-peermem` GPUDirect RDMA.
- **No core-library control-plane auth/encryption yet** — `src/control/hml_control.c` is for trusted links only (the STM32L475 example in [examples/stm32l475_wifi/](examples/stm32l475_wifi/README.md) adds `HMAC-SHA256` + replay protection and Ed25519-signed dual-bank OTA as a benchtop reference; see [docs/control_security.md](docs/control_security.md)).
- **Default heap reassembly targets host RAM** — `hml_reasm_open()` allocates host-sized buffers; constrained MCUs should use the `1,804 B` sender profile or caller-supplied static buffers via `hml_reasm_open_buffers()`.

See [docs/limitations.md](docs/limitations.md) for the complete list of hard limits and non-goals.

## Detailed Documentation

| Topic | Documents |
| :--- | :--- |
| **Architecture & Repo Layout** | [docs/architecture.md](docs/architecture.md) · [docs/final_partitioning.md](docs/final_partitioning.md) |
| **Wire Protocol & Public API** | [docs/protocol_v1.md](docs/protocol_v1.md) · [docs/public_api.md](docs/public_api.md) |
| **Build, CLI, Testing, Fuzzing & Soak** | [docs/testing.md](docs/testing.md) · [docs/fuzzing.md](docs/fuzzing.md) · [docs/soak.md](docs/soak.md) |
| **Install & Packaging** | [docs/install.md](docs/install.md) |
| **Server Bring-Up, GPU Pipeline & Soft-RoCE Lab** | [docs/server_bringup_guide.md](docs/server_bringup_guide.md) · [docs/gpu_host_pipeline.md](docs/gpu_host_pipeline.md) · [docs/soft_roce_lab.md](docs/soft_roce_lab.md) |
| **Real Hardware Benchmarks** | [docs/hardware_benchmarks.md](docs/hardware_benchmarks.md) · [examples/esp32_sender/README.md](examples/esp32_sender/README.md) · [examples/stm32l475_wifi/README.md](examples/stm32l475_wifi/README.md) · [examples/esp8266_micropython/README.md](examples/esp8266_micropython/README.md) |
| **MCU Porting & Bare-Metal STM32** | [docs/porting.md](docs/porting.md) · [examples/stm32l475_wifi/README.md](examples/stm32l475_wifi/README.md) |
| **Renode Emulation** | [docs/renode.md](docs/renode.md) · [docs/renode_multi_vendor.md](docs/renode_multi_vendor.md) |
| **Limitations, Latency & Security** | [docs/limitations.md](docs/limitations.md) · [docs/latency.md](docs/latency.md) · [docs/control_security.md](docs/control_security.md) |
| **Release Status & History** | [docs/ship_checklist.md](docs/ship_checklist.md) · [CHANGELOG.md](CHANGELOG.md) |
| **Planned Physical AI Roadmap** | [docs/physical_ai_agent_roadmap.md](docs/physical_ai_agent_roadmap.md) |

---

**License:** MIT — see [LICENSE](LICENSE).
**Disclaimer:** NVIDIA, Holoscan, and ConnectX are trademarks of NVIDIA Corporation. Host MCU Lite is an independent open-source project and is not affiliated with, sponsored by, or endorsed by NVIDIA Corporation.
