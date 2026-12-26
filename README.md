# Host MCU Lite (`hml`)

[![CI](https://github.com/UmerIdrees/host_mcu_lite/actions/workflows/ci.yml/badge.svg)](https://github.com/UmerIdrees/host_mcu_lite/actions/workflows/ci.yml)
[![Open In Colab](https://colab.research.google.com/assets/colab-badge.svg)](https://colab.research.google.com/github/UmerIdrees/host_mcu_lite/blob/main/notebooks/hml_colab_gpu_demo.ipynb)
[![Open in GitHub Codespaces](https://github.com/codespaces/badge.svg)](https://codespaces.new/UmerIdrees/host_mcu_lite)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**Stream microcontroller sensor frames (`1,804 B` Flash, zero dependencies, pure C11) straight into CPU/CUDA-optional tensors (`PyTorch` / `NumPy` / NVIDIA Holoscan via ref-counted DLPack) over framed UDP — with dual CRC-16 checks, exact loss/gap counters, automatic reboot recovery, and an experimental Annex A17 RoCEv2 path for wired Ethernet MCU fleets.**

<p align="center">
  <img src="docs/assets/hml_overview.gif" alt="Host MCU Lite (hml): Problem, 28-byte HML v1 wire protocol in 1,804 B Flash, ref-counted DLPack pipeline, live Renode TAP + Linux rdma_rxe verification, planned Physical AI roadmap, and quickstart" width="900" />
</p>

```mermaid
flowchart LR
    MCU["MCU / Embedded Sensor\n(ESP32 / STM32 · 1,804 B Flash)"]
    WIRE["T0 Framed UDP (Wi-Fi / 5G / Eth)\nor Exp. T1a RoCEv2 (Wired LAN)"]
    REASM["C11 Core Reassembler\n(Zero #ifdef · Isolated Slots · Reboot-Safe)"]
    DMA["Ref-Counted Host Pool\n(Optional CUDA cudaHostAlloc + cudaMemcpyAsync)"]
    AI["DLPack Tensor Exchange\nPyTorch (kDLCPU; optional kDLCUDA) · NumPy · Holoscan"]
    MCU --> WIRE --> REASM --> DMA --> AI
```

### At a Glance

| Metric | Verified Value | How to Reproduce |
| :--- | :--- | :--- |
| **MCU Sender Flash (`-Os`, Cortex-M4)** | **1,804 B Flash** / **32 B `.bss`** (HML sender core only; excludes RTOS/lwIP/Wi-Fi stack) | `bash tests/m5_ports/check_mcu_ports_compile.sh` |
| **Full Embedded Library + Ports (`-Os`)** | **12,404 B core+RoCEv2** (3,691 B RoCEv2) + **756 B ESP-IDF** / **844 B FreeRTOS** | `bash tests/m5_ports/check_mcu_ports_compile.sh` |
| **Dependencies** | **None** for C11 core (default repo build also uses C++17 + CMake; optional CUDA / `libibverbs`) | `cmake -S . -B build -DHML_WARNINGS_AS_ERRORS=ON` |
| **RoCEv2 Wire Interop (Linux 6.18 `rdma_rxe`)** | **VERIFIED LIVE** (`--wire udp` & `--wire raw`, `7,503/7,503 B`, `0` errors) | `sudo ./host/soft_roce/run_lab.sh` |
| **Live Renode MCU -> `tap0` -> DLPack E2E** | **VERIFIED LIVE** (STM32F767ZI + lwIP -> `tap0` -> `4/4` C++ & `4/4` Py DLPack) | `./renode/scripts/run_renode_tap_live_e2e.sh` |
| **Test & Memory Safety Suite** | **72 CTest** (`64 pass, 8 Renode skip`) · **ASan+UBSan+LSan 100% pass** | `ctest --test-dir build --output-on-failure` |
| **Cloud GPU Demo Notebook (manual, untested in CI)** | Live UDP -> optional CUDA `kDLCUDA` -> DLPack -> PyTorch 1D-CNN (automated CI is CPU-only) | [Open in Google Colab](https://colab.research.google.com/github/UmerIdrees/host_mcu_lite/blob/main/notebooks/hml_colab_gpu_demo.ipynb) |

> **Scope & Transparency (v0.2.0, pre-1.0 ABI):** `hml` provides sensor-agnostic
> framing with a real EOF model, a UDP control plane, a zero-dependency C++/Python
> DLPack host bridge, and an experimental socket-crafted RoCEv2 data plane.
> Inspired by the [HSB Emulator](https://docs.nvidia.com/holoscan/sensor-bridge/latest/emulation.html)
> and [Holoscan SDK receive paths](https://github.com/nvidia-holoscan/holoscan-sensor-bridge),
> **it is an independent open-source library — not an NVIDIA product, not a stock
> Holoscan drop-in, and it implements none of hololink.** Read
> [What this is not](#what-this-is-not) before quoting any hardware capability.

Builds and tests with no RoCE NIC, no GPU, no RDMA, no root, and no network.

---

## Quickstart (5 minutes)

Nothing below needs hardware, root, or a network. Copy-paste it verbatim from
the repository root.

### 1. Build

```sh
cmake -S . -B build
cmake --build build -j
```

### 2. Run the test suite

```sh
ctest --test-dir build --output-on-failure
```

Expect `100% tests passed, 0 tests failed out of 72` (64 passed, 8 Renode smoke/E2E tests skipped with code 77 when Renode is not installed). The suite is timing
sensitive on a loaded machine; see [Test flakiness](#test-flakiness) before you
conclude the build is broken from one red run.

To try the minimal zero-heap static-buffer framing and reassembly example (`hml_reasm_open_buffers`):

```sh
./build/examples/hello/hello_hml
```

### 3. Send real data over T0 (framed UDP) on loopback

Two terminals. The receiver goes first:

```sh
./build/host/hml_host/hml_host --port 55101 --frames 3 --verbose --stats --clock-synced
```

(`--clock-synced` opts into same-host loopback latency reporting; cross-machine clocks default to unsynchronized `verdict=TBD` rather than emitting bogus skew latencies.)

Then the sender:

```sh
./build/adapters/synthetic/hml_gen --port 55101 --frames 3 --size 9000 --seed 1
```

Sender and receiver hashes must match, frame for frame:

```text
sent frame=0 bytes=9000 hash=0xb6bc71f8
sent frame=1 bytes=9000 hash=0xf1f38a8f
sent frame=2 bytes=9000 hash=0x652abe0a
sent frames=3 xport=udp port=55101
```

```text
frame seq=0 bytes=9000 hash=0xb6bc71f8
frame seq=7 bytes=9000 hash=0xf1f38a8f
frame seq=14 bytes=9000 hash=0x652abe0a
summary frames=3 bytes=27000 eof=3 last_hash=0x652abe0a
reasm frames_ok=3 frames_dropped=0 frags_recv=21 gaps=0 crc_fail=0 proto_fail=0
latency p50=150us p95=700us p99=700us max=731us n=3 skew=0 budget=unset verdict=TBD
```

That is the T0 tier working: real datagrams through the kernel's loopback, real
CRC checks, real end-of-frame detection.

### 4. Watch a full bridge lifecycle in one process

```sh
./build/src/bridge/hml_bridge_demo --lifecycle
```

Prints `lifecycle: 7/7 steps PASS, 0 FAIL`: capability check (`init (caps)`), a
GPIO reset poke, I2C register writes, packetizer-destination programming, start,
8 streamed frames, stop and configuration read-back.

### 5. (Optional) Try the IBTA Annex A17 RoCEv2 packetizer & PCAP export

```sh
# Loopback T1a exchange against host/roce_demux:
./build/host/roce_demux/hml_host_roce --port 14792 --frames 3 --verbose &
sleep 0.2
./build/host/roce_gen/hml_gen_roce --port 14792 --frames 3 --size 9000 --seed 1

# Export an IBTA Annex A17 RoCEv2 PCAP (PMTU 1024, 4-byte PadCnt, 0x2B ImmDt)
# for Wireshark / tcpdump inspection:
./build/host/roce_gen/hml_gen_roce --port 14795 --qp 0x1234 --psn 0x1000 \
  --frames 2 --size 2501 --pmtu 1024 --imm --no-meta --pcap /tmp/hml_roce.pcap
```

`src/transports/rocev2/hml_rocev2.c` (3,691 B Flash on ARM Cortex-M4 `-Os`)
emits standard IBTA Volume 1 + Annex A17 packets (12-byte BTH with
`P_Key`/`DestQP`/`PadCnt`/`PSN`, 16-byte RETH, optional 4-byte `ImmDt`,
4-byte alignment zero-padding, and spec-exact Annex A17 ICRC matching Linux
`rxe_icrc.c`) in three wire modes: `--wire encap` (loopback demux),
`--wire udp` (real RoCEv2 UDP payload to port 4791 with `IP_PMTUDISC_DO` +
`SO_NO_CHECK`, zero root), and `--wire raw` (`SOCK_RAW + IP_HDRINCL`).
To verify live against the Linux kernel Soft-RoCE (`rdma_rxe`) driver, install
`libibverbs-dev ibverbs-utils`, rebuild, and run `sudo ./host/soft_roce/run_lab.sh`.
See [docs/soft_roce_lab.md](docs/soft_roce_lab.md) and [What this is not](#what-this-is-not).

### 6. Run the Multi-Tier Receiver & Mock AI Pipeline

Run the C++ multi-tier receiver pipeline example (supporting `--transport udp|verbs`, `--qp-type rc|uc` [default: `rc`], and `--tier auto|gpu_direct|gpu_indirect|cpu` [default: `auto` with priority `gpu_direct` -> `gpu_indirect` -> `cpu`]; `--test` injects synthetic frames in-process into `MockInferenceOp`, while `--live` listens on UDP/Verbs and supports bounded `--frames N`, `--timeout-ms MS`, `--expected-bytes B`, and `--expect-sample HEX`):

```sh
# Run self-contained in-process pipeline test (falls back to CPU when CUDA/peermem are absent):
./build/examples/holoscan_ai_pipeline/holoscan_ai_pipeline --transport verbs --qp-type rc --tier gpu_indirect --frames 10 --test

# Run live UDP socket -> hml_reasm -> C++ & Python DLPack verification (loopback):
ctest --test-dir build --output-on-failure -R test_live_udp_pipeline

# Or run the complete server verbs receiver validation engine (114 checks):
./build/host/verbs_rx/hml_verbs_rx_demo
```

Or execute the automated 6-Way Matrix test script (5 in-process pipeline modes with automatic tier fallback + 1 live loopback control handshake):

```sh
./tests/matrix/test_6way_matrix.sh
```

### 7. Live Renode Cortex-M7 -> Linux TAP (`tap0`) -> Host DLPack E2E

Bridge Renode's emulated STM32F767ZI (Cortex-M7 + Synopsys Ethernet MAC + lwIP 2.2.1 + `hml_udp` at `10.0.0.1/24`) over a real Linux TAP interface (`tap0`, `10.0.0.2/24`) directly into both `holoscan_ai_pipeline --live` and Python `HmlDLPackReceiver --live` (real kernel ARP + real CRC-verified UDP frames into DLPack tensors, zero synthetic ARP injection):

```sh
# 1. Provision tap0 (10.0.0.2/24) once as root (no rdma_rxe required for T0 UDP):
sudo ./examples/renode_soft_roce_e2e/setup_tap_soft_roce.sh --udp-only

# 2. Run true live Renode -> tap0 -> C++ Holoscan & Python DLPack E2E
#    (requires arm-none-eabi-gcc, renode, and prebuilt hard-float liblwip.a;
#     exits 77 skipped if any prerequisite is absent):
./renode/scripts/run_renode_tap_live_e2e.sh

# 3. Or run via CTest (auto-runs live TAP stage when tap0 is up; cleanly skips
#    with code 77 when Renode/liblwip.a are absent):
ctest --test-dir build --output-on-failure -R "test_renode_tap_e2e_selfcheck|test_renode_tap_live_e2e|test_renode_holoscan_e2e"
```

### 8. Memory Safety & Sanitizer Verification (ASan + UBSan)

Build and verify the non-Renode test suite under AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
cmake -S . -B build_asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build_asan -j$(nproc)
ctest --test-dir build_asan --output-on-failure -E "renode"
```

Expect 100% pass across all 51 non-Renode unit, example, fuzz, soak, live-UDP, DLPack-safety, and matrix tests (`-E "renode"` excludes all 21 Renode-named tests: the 8 skipped smoke/E2E tests plus 13 `selfcheck`/`native_selftest` tests) with zero leaks, zero buffer overruns, and zero undefined behavior.

### 9. Python DLPack Bridge (`pip install` / `PyTorch` / `NumPy`) & Free Colab T4 GPU Demo

`python/host_mcu_lite/` (`pyproject.toml`) + `libhml_py_bridge.so` expose live HML UDP frames to Python via standard DLPack (`__dlpack__` / `PyCapsule("dltensor")`) backed by a thread-safe reference-counted buffer pool (zero aliasing across polls and safe after `close()`) with zero third-party Python runtime dependencies (builds with `setuptools`, `cmake`, and a C11/C++17 compiler; optional `torch` / `numpy` at runtime) — delivering zero-copy CPU (`kDLCPU`) tensors on all hosts, and conditionally compiling a pinned-RAM -> `cudaMemcpyAsync` -> `kDLCUDA` path when `<cuda_runtime.h>` is installed (no GPU was present on any local or CI test machine):

```sh
# Install directly from source (builds libhml_py_bridge.so via CMake):
pip install .
hml-dlpack-selftest

# Or run directly from a CMake build tree (self-test or bounded live UDP receiver):
python3 examples/holoscan_operator/hml_dlpack_receiver.py --selftest
PYTHONPATH=python python3 -m host_mcu_lite --live --port 55101 --frames 10 --timeout-ms 10000
```

```python
from host_mcu_lite import HmlDLPackReceiver

with HmlDLPackReceiver(port=55101, tier="auto") as rx:
    tensor = rx.poll_torch(timeout_ms=1000)  # kDLCPU (or optional kDLCUDA if built with CUDA) torch.Tensor
```

To run end-to-end live UDP ingestion into a **free NVIDIA T4 GPU** running a PyTorch 1D-CNN anomaly detector, open [`notebooks/hml_colab_gpu_demo.ipynb`](notebooks/hml_colab_gpu_demo.ipynb) in Google Colab (or open this repo directly in GitHub Codespaces via [`.devcontainer/devcontainer.json`](.devcontainer/devcontainer.json)).

### 10. MCU Cross-Compile Verification & ESP32 Sender

Verify the embedded C11 library and the real `HML_PORT_HAVE_ESP_IDF` / `HML_PORT_HAVE_FREERTOS` port paths with `arm-none-eabi-gcc -Os -Werror` (Cortex-M4 Thumb-2):

```sh
bash tests/m5_ports/check_mcu_ports_compile.sh
```

Measured ARM Cortex-M4 (`-Os`, `-Werror`) footprints:
- **Sender-only T0 profile** (`crc` + `protocol` + `stream` + `transport` + `udp`): **1,804 B Flash**, **32 B `.bss`** (0 B `.data`)
- **IBTA Annex A17 RoCEv2 packetizer** (`hml_rocev2.c`): **3,691 B Flash**, **12 B `.bss`** (0 B `.data`)
- **Full embedded library** (protocol + core + reasm + udp + rocev2 + control + discovery + bridge): **12,404 B Flash**, **44 B `.bss`** (0 B `.data`)
- **Real ESP-IDF port** (`HML_PORT_HAVE_ESP_IDF=1`, thread-safe `lwip/sockets.h` + `esp_timer`): **756 B Flash**, **0 B RAM**
- **Real FreeRTOS+lwIP port** (`HML_PORT_HAVE_FREERTOS=1`, raw UDP PCB + `LOCK_TCPIP_CORE` + 64-bit tick clock + drop counters): **844 B Flash**, **16 B `.bss`**

For an ESP-IDF v5 + Wokwi Wi-Fi UDP sensor sender project ready to configure and flash on ESP32 / ESP32-S3 / ESP32-C3, see [`examples/esp32_sender/`](examples/esp32_sender/README.md).

### 11. Install and consume

```sh
cmake --install build --prefix /tmp/hml
```

```cmake
find_package(hml 0.2.0 REQUIRED)
target_link_libraries(my_app PRIVATE hml::hml_core)
```

or with pkg-config: `pkg-config --cflags --libs hml`. Full, verified walkthrough
including a complete consumer project: [docs/install.md](docs/install.md).

---

## What works, and what does not

The most useful thing a repo can tell you is where it stops.

### Works, and is tested here

| Area | Evidence |
| --- | --- |
| Frame format, header CRC-16, payload CRC-16, big-endian wire | `test_frame_codec`, `test_crc`, `docs/protocol_v1.md` |
| End-of-frame semantics, including the zero-payload "EOF-only flush" | `test_reasm`, `test_stream` |
| Reassembly with loss, reorder and duplicate datagrams | `test_reasm`, `test_loopback` phases 2-3 |
| T0 framed UDP data plane, sender and receiver CLIs | `test_loopback`, `hml_gen` + `hml_host` quickstart above |
| Discovery beacon codec and the 11-opcode control plane | `test_discovery`, `test_ctrl_codec`, `test_lifecycle` |
| Bridge / peripheral window model and configure-then-stream phases | `test_bridge_periph`, `test_bridge_phase`, `test_bridge_lifecycle` |
| No platform `#ifdef` in `src/` (30 `.c`/`.h` files scanned, enforced) | `test_core_no_ifdef` |
| Port API surface of all three ports | `test_ports_api` |
| CMake install + `find_package(hml)` + `pkg-config` consumers | [docs/install.md](docs/install.md) |
| T2 capability probe, which honestly reports "no NIC, no GPU" | `test_accel_probe` |
| RoCEv2 IBTA Annex A17 packetizer (`--wire encap\|udp\|raw`, `--pcap`, `--pmtu`) & live Linux 6.18 `rdma_rxe` kernel wire interop | `test_roce_hdr`, `test_icrc`, `test_verbs_rx`, `host/soft_roce/hml_rxe_interop` (`--wire udp` & `--wire raw`: 3x2501 B, `IBV_WC_RECV_RDMA_WITH_IMM`, 0 byte errors) |
| Multi-Tier Receiver Engine (`HmlReceiverEngine` / `HmlReceiverOp`) & Mock Pipeline | `examples/holoscan_operator`, `examples/holoscan_ai_pipeline` |
| 6-Way Matrix & Live UDP-to-DLPack Tests (`hml_gen` -> real UDP -> C++ & Python DLPack) | `test_6way_matrix`, `test_live_udp_pipeline`, `tests/matrix/test_live_udp_pipeline.sh` |
| Live Renode STM32F767ZI -> Linux TAP (`tap0`) -> Host DLPack bridge (verified live on Renode 1.17.0 + lwIP 2.2.1: `4/4` C++ frames + `4/4` Python DLPack tensors; self-checked in CI, skips with 77 when Renode/`liblwip.a`/`tap0` absent) | `test_renode_tap_e2e_selfcheck`, `test_renode_tap_live_e2e`, `renode/scripts/run_renode_tap_live_e2e.sh` |
| Zero-heap static-buffer reassembly API (`hml_reasm_open_buffers`) | `examples/hello/hello_hml.c`, `example_hello_hml` |
| Python DLPack zero-copy bridge (`PyTorch` / `NumPy`) & Colab GPU notebook | `libhml_py_bridge.so`, `examples/holoscan_operator/hml_dlpack_receiver.py --selftest`, `notebooks/hml_colab_gpu_demo.ipynb` |
| ARM Cortex-M4 cross-compile of core + real ESP-IDF & FreeRTOS+lwIP ports | `tests/m5_ports/check_mcu_ports_compile.sh`, 5 Cortex-M Renode vendor ELFs, `.github/workflows/ci.yml` |
| ESP32 Wi-Fi UDP sensor sender (ESP-IDF v5 + Wokwi) | `examples/esp32_sender/` |
| Bounded soak, 6 parser/device fuzz targets, and ASan + UBSan CI | `tests/fuzz`, `tests/soak`, `.github/workflows/ci.yml` |

### Test flakiness

The POSIX port now requests a 2 MiB `SO_RCVBUF` (clamped by kernel `rmem_max`)
to prevent burst drops on loopback, and `hml_control.c` falls back to `127.0.0.1`
for discovery beacons if `255.255.255.255` has no route on an offline/loopback-only
host. Even so, timing-sensitive tests can still occasionally fail on a heavily
loaded machine:

| Test | Symptom under load | Root cause |
| --- | --- | --- |
| `test_loopback` | `p99 <= L_BUDGET_US` fails | p99 EOF latency over the 40 ms loopback budget; the tail is receiver-side scheduler delay, not wire time |
| `test_bridge_lifecycle` | `discovery beacon` returns `HML_ERR_TIMEOUT` (6) | only if the host VM stalls longer than the 1500 ms discovery window (the earlier 500 ms vs 1000 ms cadence race was fixed by setting `beacon_period_ms = 50`) |
| `test_roce_e2e` | `eof_frames` or loss-phase mismatch | kernel loopback UDP receive buffer overflowed when `rmem_max` is capped low |

See [docs/backpressure.md](docs/backpressure.md) and the open items in
[docs/ship_checklist.md](docs/ship_checklist.md).

### What this is not

Do not claim any of the following for this project.

* **Not a Holoscan drop-in.** Nothing here is recognised by stock Holoscan
  operators. There is no `RoceReceiverOp` compatibility, no `DataChannel`, and
  no way to point an unmodified Holoscan application at `hml`.
* **No BOOTP, no ECB, no hololink, no DataChannel.** Discovery and control are
  this library's own UDP protocols. `docs/hololink_compat_notes.md` records what
  M6b interop would actually cost; it has not been started.
* **RoCEv2 is IBTA Annex A17 verified against the live Linux 6.18 Soft-RoCE
  (`rdma_rxe`) kernel driver, but not yet validated on physical ConnectX
  silicon.** Both `--wire udp` (unprivileged `SOCK_DGRAM` + `IP_PMTUDISC_DO` +
  `SO_NO_CHECK`) and `--wire raw` (`SOCK_RAW + IP_HDRINCL`) have been verified
  live against a native `libibverbs` `IBV_QPT_UC` QP on Linux 6.18 `rdma_rxe`
  (`host/soft_roce/run_lab.sh`: `3 x 2501 B`, `12` packets, `PMTU=1024`,
  `PadCnt=3`, `0x2A`/`0x2B` + `ImmDt`, `3/3` `IBV_WC_RECV_RDMA_WITH_IMM` CQEs,
  `7,503/7,503` DMA-written bytes with `0` byte errors). However, physical
  ConnectX NIC + `nvidia-peermem` GPUDirect hardware testing has not been run
  (and unprivileged GitHub CI runs only the Soft-RoCE skip/mock paths).
* **No GPU was present on any local or CI test machine (T2 deferred).** The
  capability probe reports no RoCE NIC and no GPU/peermem peer on local or CI
  machines here. The Tier 2 CUDA GPU-Indirect path (`cudaHostAlloc` +
  `cudaMemcpyAsync` -> `kDLCUDA`) compiles conditionally when `<cuda_runtime.h>`
  is installed and is packaged in `notebooks/hml_colab_gpu_demo.ipynb` for
  manual runs, while all automated CTest and ASan/UBSan runs execute on CPU
  (`kDLCPU`).
* **MCU ports are cross-compiled, not yet hardware-benchmarked on silicon.** The
  real `HML_PORT_HAVE_ESP_IDF` (BSD lwIP sockets + `esp_timer`) and
  `HML_PORT_HAVE_FREERTOS` (raw lwIP UDP PCB + `LOCK_TCPIP_CORE`) paths now
  cross-compile cleanly under `arm-none-eabi-gcc -Os -Werror`
  (`tests/m5_ports/check_mcu_ports_compile.sh`, verified in CI), and
  `examples/esp32_sender/` ships an ESP-IDF v5 + Wokwi project — however, neither
  port has been flashed or benchmarked on physical ESP32/STM32 silicon, so there
  are no hardware throughput, latency, stack-depth, or power figures yet.
* **Default heap reassembly still assumes host RAM unless configured for MCUs.**
  `hml_reasm_open(..., 0)` allocates two 1 MiB heap buffers initially (gather +
  inline slot) and lazily allocates private per-stream staging buffers up to
  `max_slots` (default 8, configurable via `hml_reasm_open_ex()`).
  Constrained MCUs should either use the ~1.8 KB Flash sender-only profile or
  call `hml_reasm_open_buffers()` with caller-supplied static buffers (as shown
  in `examples/hello/hello_hml.c`). See [docs/porting.md](docs/porting.md) and
  [docs/limitations.md](docs/limitations.md).
* **The Soft-RoCE (`rdma_rxe`) lab has never been run on CI**, only its
  fail-closed skip path and mock path, which are tested in CTest.
* **Multi-hour soak and ABI freeze have not been done.** Bounded soak tests
  (`tests/soak`) and 6 fuzz targets (`tests/fuzz`) run in CTest and under
  ASan/UBSan in CI, but a 1-hour or 24-hour soak has not been run and the `0.x`
  ABI is not frozen.
* **No latency figure here is a network figure.** All latency data is loopback on
  one machine, where both ends stamp and read the same `CLOCK_MONOTONIC`. There
  is no clock discipline, so the number does not transfer to two machines. See
  [docs/latency.md](docs/latency.md).

---

## Install

[docs/install.md](docs/install.md) — build options, `cmake --install`, both
`find_package(hml)` / `hml::hml_core` and `pkg-config` consumption, `DESTDIR`,
relocation, and a minimal consumer program. Every command in that document was
run and its result recorded.

## Documents

| Document | Contents |
| --- | --- |
| [docs/architecture.md](docs/architecture.md) | **Start here for flow.** Complete end-to-end architecture with diagrams: layer map, startup/discovery, control plane, T0, T1a, reassembly and EOF, host receivers, acceleration tiers, Renode, test flow, failure/recovery, and the Holoscan comparison. Includes a reading order for all documents. |
| [docs/server_bringup_guide.md](docs/server_bringup_guide.md) | **Linux Server & Workstation Bring-Up Guide.** Bare-metal setup, Soft-RoCE (`rdma_rxe`), physical GPU memory verification (Tier 2 GPU-Indirect DMA), Renode Cortex-M7 emulation setup, and architectural notes. |
| [docs/gpu_host_pipeline.md](docs/gpu_host_pipeline.md) | How a GPU consumer attaches to the data path, and exactly where the current code stops. Read its section 1 before any GPU claim. |
| [docs/final_partitioning.md](docs/final_partitioning.md) | What lives in which directory, and why the split is where it is |
| [docs/renode.md](docs/renode.md) | Network-free Cortex-M4 Renode codec smoke harness, stub RTOS boundary, and memory map (see [docs/architecture.md](docs/architecture.md) §11 for the STM32F767ZI network/ARP test) |
| [docs/renode_multi_vendor.md](docs/renode_multi_vendor.md) | Multi-vendor Renode consistency setup and the selfcheck |
| [docs/soak.md](docs/soak.md) | Long-run soak procedure and budget |
| [docs/fuzzing.md](docs/fuzzing.md) | Malformed-input hardening and how to run the fuzzers |
| [docs/file_stream.md](docs/file_stream.md) | File-backed streaming adapter mode |
| [docs/cpu_only_e2e.md](docs/cpu_only_e2e.md) | CPU-only end-to-end 5-scene loopback suite (`tests/e2e_cpu`) |
| [docs/install.md](docs/install.md) | Build, install and consume, CMake and pkg-config, verified commands |
| [docs/ship_checklist.md](docs/ship_checklist.md) | Every checklist item as VERIFIED / PARTIAL / BLOCKED, with evidence, for `v0.2.0` |
| [docs/limitations.md](docs/limitations.md) | Non-goals and hard limits, in one place |
| [docs/public_api.md](docs/public_api.md) | Reference for every public header in `include/hml/` |
| [docs/backpressure.md](docs/backpressure.md) | What the send and receive paths actually do when buffers fill; the latency histogram and budget |
| [docs/control_security.md](docs/control_security.md) | The control/discovery surface, its trust assumptions, and the authentication and authorization gaps |
| [docs/porting.md](docs/porting.md) | Bringing up a new MCU port, the frozen port contract, and what is still stubbed |
| [docs/host_mcu_lite_Plan.md](docs/host_mcu_lite_Plan.md) | The approved plan, plus implementation status per milestone |
| [docs/physical_ai_agent_roadmap.md](docs/physical_ai_agent_roadmap.md) | **Planned roadmap (not implemented in `v0.2.0`):** Physical AI closed-loop architecture (ESP32/STM32 bring-up, AI-agent fast parameter control, sandboxed modules, signed A/B OTA rollback, and wired Ethernet RDMA fan-in) |
| [docs/protocol_v1.md](docs/protocol_v1.md) | Normative byte-level wire spec: frame, config, control, beacon, RoCEv2, CRC, and what each parser rejects |
| [docs/latency.md](docs/latency.md) | Latency definition, the clock-domain caveat, measurements, and the 40 ms loopback budget |
| [docs/testing.md](docs/testing.md) | Build, the test inventory, CLI reference, worked examples, fault injection, metrics, hardware gaps |
| [docs/capability_matrix.md](docs/capability_matrix.md) | Per-port capability rows |
| [docs/soft_roce_lab.md](docs/soft_roce_lab.md) | M3b Soft-RoCE (`rdma_rxe`) lab procedure |
| [docs/hololink_compat_notes.md](docs/hololink_compat_notes.md) | M6b / Path-B scoping and the decision gate for stock Holoscan interop |
| [docs/evaluation_and_roadmap_plan.md](docs/evaluation_and_roadmap_plan.md) | Historical technical evaluation and bridge roadmap (superseded by `v0.2.0`) |
| [docs/holoscan_custom_operator_bridge_plan.md](docs/holoscan_custom_operator_bridge_plan.md) | Historical design plan for the custom `HmlReceiverOp` bridge |
| [docs/holoscan_multi_tier_bridge_plan.md](docs/holoscan_multi_tier_bridge_plan.md) | Historical multi-tier ingestion bridge implementation plan |
| [docs/host_mcu_lite_complete_guide.html](docs/host_mcu_lite_complete_guide.html) | Self-contained HTML architecture, wire protocol, and deployment guide |
| [CHANGELOG.md](CHANGELOG.md) | Release notes for `v0.2.0` |
| [SECURITY.md](SECURITY.md) | Trust model and vulnerability reporting policy |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Engineering invariants, CI commands, and PR checklist |
| [refs/prior_art.md](refs/prior_art.md) | What was taken from each prior-art project, what was deliberately not, and why |

---

## Layout

```
include/hml/     public headers (installed): types, config, crc, protocol,
                 reasm, latency, port, sock, stream, transport, sensor, ctrl,
                 discovery, export, partition
src/core/        framer, reassembly (heap + static-buffer), latency histogram,
                 transport registry - no #ifdef anywhere in src/ (test_core_no_ifdef)
src/protocol/    frame/config codecs, CRC primitives
src/transports/  udp, rocev2 (IBTA Annex A17 socket-crafted)
src/control/     discovery beacon, control server + host client
src/bridge/      M4 bridge / peripheral windows
src/accel/       runtime capability probe for T2
ports/           posix (real + 2 MiB SO_RCVBUF), freertos_lwip, esp_idf
                 (real ARM-cross-compiled MCU paths + host stubs)
firmware/        bare-metal add_subdirectory drop-in (firmware/hml_object/)
cmake/           partitioned static/shared/firmware/install CMake modules
adapters/        synthetic sensor (hml_gen, T0 & T1a), filestream
host/            hml_host, hml_host_roce, hml_gen_roce, verbs_rx, soft_roce
python/          installable host_mcu_lite Python DLPack package (pyproject.toml, setup.py)
examples/        hello (zero-heap static reasm), esp32_sender (ESP-IDF + Wokwi),
                 firmware_dropin, holoscan_operator (C++ + Python DLPack bridge),
                 holoscan_ai_ingest, holoscan_ai_pipeline, renode_soft_roce_e2e
notebooks/       hml_colab_gpu_demo.ipynb (free Google Colab T4 GPU + PyTorch)
renode/          multi-vendor Cortex-M & RISC-V emulation scripts and demos
tests/           m0_m1, m2, m3, m4, m5_ports (+ ARM cross-compile script),
                 e2e_cpu, fuzz, soak, matrix
docs/ & refs/    architecture, normative wire spec, guides, and prior-art notes
.devcontainer/   GitHub Codespaces / VS Code Devcontainer configuration
.github/         GitHub Actions CI (Release -Werror, ASan/UBSan, ARM cross-compile)
```

---

## Design in one paragraph

On T0 UDP, a frame is a sequence of 1458-byte-max UDP datagrams (28-byte header
+ up to 1428 bytes of payload + 2-byte payload CRC, fitting inside a 1500-byte
MTU); **a frame ends where a fragment with `HML_FLAG_END` ends**, so there is no
length prefix and no trailer. Each fragment gets its own `seq`, and a frame is
reassembled by `base = seq - frag_idx`, which makes a lost first fragment
harmless and stops two frames silently merging when both boundaries are lost.
The header carries its own CRC-16 and the payload a second, so neither region is
trusted blind. On T1a RoCEv2, raw payload chunks are carried in IBTA Annex A17
BTH+RETH RDMA WRITE packets (protected by Annex A17 ICRC) without the 28-byte T0
header, and EOF is signalled either by a 20-byte RDMA write to a metadata slot
at `remote_addr + frame_size` (for `host/roce_demux`, no out-of-band state) or
by a 4-byte `ImmDt` on opcode `0x2B`/`0x0B` (`--imm --no-meta`, for native
`libibverbs` / `rdma_rxe` receivers). Exact bytes:
[docs/protocol_v1.md](docs/protocol_v1.md).

## Design notes worth knowing

* Ports 55100 discovery / 55101 data / 55102 control; RoCEv2's IANA port is
  4791 (unprivileged UDP, though `rdma_rxe` binds 4791 in the kernel when
  loaded), so loopback demux tests default to the separate mirror port 14791.
* The control plane has no sequence field, so responses are correlated by opcode
  and the control path is strictly serialised; the device must be told where to
  reply, since the socket API cannot learn a sender's address.
* Parsers fail closed on malformed input (bad magic, CRC mismatch, truncation,
  over-long payloads) without partially delivering frames; per-parser rules for
  trailing bytes, reserved fields, and beacon version filtering are specified in
  [docs/protocol_v1.md](docs/protocol_v1.md#10-rejected-on-parse).
* The control plane has **no authentication and no authorization** — anyone who
  can reach UDP 55102 can reprogram the destination and poke registers. Only
  deploy it on a link you fully trust. Details and the full threat surface:
  [docs/control_security.md](docs/control_security.md).

---

## Roadmap & Next Milestones (Planned — Not Yet Implemented in `v0.2.0`)

The core C11 library, Python DLPack bridge, and experimental Annex A17 RoCEv2 packetizer in this repository are **MIT-licensed and open source**. The planned progression from `v0.2.0` into a **closed-loop Physical AI runtime for field MCUs** is documented in full in [**docs/physical_ai_agent_roadmap.md**](docs/physical_ai_agent_roadmap.md):

1. **Phase 1 — Physical ESP32 & STM32 Silicon Benchmarks (Next):** Flash [examples/esp32_sender/](examples/esp32_sender/README.md) on real ESP32 Wi-Fi hardware (and `hml_port_freertos` on wired STM32 Ethernet), publish real throughput/loss/CPU/RAM/stack numbers, and benchmark directly against plain UDP and `zenoh-pico`.
2. **Phase 2 — Closed-Loop Physical AI PoC:** Connect live `HmlDLPackReceiver` PyTorch tensors to a server-side AI agent that reconfigures MCU sampling/DSP/audio in milliseconds (fast loop) or pushes **Renode-verified, Ed25519-signed dual-bank A/B OTA updates** with automatic watchdog rollback (and `hml_reasm` automatic reboot resync).
3. **Phase 3 — Production Security, Sandbox & Packaging:** Authenticated/encrypted control (DTLS / ChaCha20-Poly1305 + transaction IDs & replay protection), unbrickable on-device sandboxed logic (WAMR WebAssembly / bytecode), pending-frame timeout, dataset capture (`.npy`/HDF5), and PyPI / ESP-IDF Component Registry packages.
4. **Phase 4 — Wired Ethernet RDMA Fan-In & Holoscan Container:** Validate physical-switch STM32 Ethernet `hml_rocev2` (via a raw IP/MAC `hml_roce_wire_ops` backend emitting `ip_id=0, DF=1` to port 4791) fan-in into Linux `rdma_rxe` / ConnectX GPUDirect, 24–72h hardware soak, and official NVIDIA Holoscan SDK container builds.

---

## License

This project is licensed under the MIT License — see the [LICENSE](LICENSE) file for details.

---

## Trademark & Project Disclaimer

NVIDIA, Holoscan, and ConnectX are trademarks or registered trademarks of NVIDIA Corporation.
This project (**Host MCU Lite**) is an independent open-source library and is not affiliated with,
sponsored by, or endorsed by NVIDIA Corporation.

