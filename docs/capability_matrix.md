# Host MCU Lite (`hml`) — Capability Matrix (M5)

What each platform can actually do today, and how to prove it on your own
hardware. This file is deliberately boring: every cell is either backed by a
command you can paste, or it says `TBD (not measured)`. No cell contains a
number nobody ran.

- Rows are *platforms*, not tiers. A cell says whether that platform has been
  **verified** on that tier, or is **not present** (the platform cannot do it),
  or is **TBD (not measured)** (it might, nobody has shown it).
- Tier names follow the plan: **T0** framed UDP, **T1a** socket-crafted RoCEv2
  over a normal UDP socket, **T2** real RDMA hardware RoCE, **GPU Direct** GPU
  memory reachable by the NIC.
- "verified" always names the test or the command that produced it.

Measured host for the POSIX x86_64 row: Intel Core i5-1334U (8 vCPU), Linux
6.18.0 x86_64, VMware guest, `CMAKE_BUILD_TYPE=Debug`, MTU 1500, loopback
(127.0.0.1) only — **no NIC, no ConnectX, no GPU on this machine.**

## The matrix

| Platform | T0 UDP | T1a socket RoCEv2 | T2 HW RoCE | GPU Direct | control plane | max stable Mbps (measured) | loss at that rate | notes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| POSIX x86_64 | **verified (CPU-only CI + manual T4 GPU)** — `test_loopback`, `hml_gen` -> `hml_host`, `hml_dlpack_receiver.py --selftest` (`kDLCPU`); CUDA `gpu_indirect` (`kDLCUDA`) verified manually on Google Colab Tesla T4 (`200/200` frames, `0` errors, `100.0%` CNN accuracy, [hardware_benchmarks.md](hardware_benchmarks.md) §7) | **verified live on Linux 6.18 `rdma_rxe`** — `test_roce_e2e` (loopback) + `sudo ./host/soft_roce/run_lab.sh` (`--wire udp` & `--wire raw`, `3 x 2501 B`, `0x2B` `ImmDt`, `0` byte errors); no physical ConnectX capture yet | **not present** — no physical ConnectX NIC in CI (`hml_accel_probe()` reports `have_ibverbs=false` without `rdma_rxe`) | **not present** — no `nvidia-peermem` GPUDirect on any local, CI, or Colab host (Colab verified `gpu_indirect`, not GPUDirect RDMA) | **verified** — M2 discovery + control + M4 bridge lifecycle tests | **TBD (not measured)** for the max *stable* rate. Measured *ceiling* on Debug loopback VM: **≈71 Mbps wire, ≈6000 pps, 0.46% frame loss** (above stable rate) | 0.46% frame loss at the 71 Mbps Debug loopback ceiling; loss at max stable rate: **TBD (not measured)** | Single-host loopback / netns numbers are sanity checks, **not** physical NIC figures. End-to-end loopback latency (`hml_host --latency`): `p50=150us`, `p95=2750us`, `p99=18224us` (clock-domain loopback only; see [latency.md](latency.md)). |
| ESP8266EX (ESP-12F, MicroPython v1.29.0 + Viper, 2.4 GHz Wi-Fi) | **verified on physical silicon** — `examples/esp8266_micropython/upload_and_bench.py` (`20/20` C11 `hml_host` & `20/20` Python `HmlDLPackReceiver --live`, `0` `crc_fail` / `0` `proto_fail` across `12,903` live fragments; see [hardware_benchmarks.md](hardware_benchmarks.md)) | **verified on physical silicon (T1a -> `hml_host_roce`, NOT `rdma_rxe`)** — `338/338` IBTA Annex A17 packets (`20×2,501 B` `PadCnt=3` + `25×4,096 B` at `89.8` & `154.3 KB/s` + `8/8` `.pcap` verified), `0.00%` loss, `icrc_err=0`, `proto_err=0`, `bad_crc=0` ([hardware_benchmarks.md](hardware_benchmarks.md) §6) | **not present** — MCU class | **not present** — MCU class | **TBD (not measured)** — uses trigger port `55102` for VirtualBox NAT hole-punch | **TBD (not measured)** for ≥60 s `0.00%`-loss rate. Measured peak burst (`sleep=0 ms`): **306–329 KB/s** HML v1 vs. **531–588 KB/s** raw UDP (**154.3 KB/s** T1a RoCEv2 burst). Sustained `4,096 B` runs: **155.7 KB/s** RX (`1.330 Mbps` wire, `50.57 s`, `1.01%` loss) & **108.9 KB/s** RX (`0.931 Mbps` wire, `66.04 s`, `2.81%` loss) | `1.01%` (`50.57 s`) / `2.81%` (`66.04 s`), driven by back-to-back intra-frame TX `ENOMEM` on `~6.6 KB` SDK C heap (`crc_fail=0`) | Table-driven `@micropython.viper` CRC-16/CCITT (2 KB native buffer): **264–286× faster** than pure Python (`1,103–1,169 µs` vs. `308.5–309.1 ms` for `1,024 B`). Direct `rdma_rxe` requires Bridged networking + raw-IP C firmware (`ip_id=0, DF=1`). |
| POSIX aarch64 | **TBD (not measured)** — no aarch64 build or run on this track | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | Same code as x86_64 and expected to behave the same, but "expected" is not "measured". Needs an aarch64 host or an aarch64 CI runner with the loopback tests enabled. |
| Linux SBC (e.g. Raspberry Pi / Jetson class) | **TBD (not measured)** | **TBD (not measured)** — a Pi without a ConnectX NIC can still do T1a over Ethernet, that is the interesting case | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | **TBD (not measured)** | Uses the *same* `hml_port_posix` as x86_64; nothing in `src/` changes, so the only thing to measure is the platform. On a Jetson, add the GPU Direct row: a Tegra GPU is not necessarily reachable by the NIC. |
| FreeRTOS + lwIP, control-first | **cross-compiled (`-Os -Werror`), not silicon-measured** — `check_mcu_ports_compile.sh` (844 B Flash, 16 B `.bss`) + 5 Cortex-M Renode ELFs | **cross-compiled (`-Os -Werror`, 3,691 B Flash), not silicon-measured** | **not present** — MCU class, no RDMA hardware | **not present** | **cross-compiled, not silicon-measured** — API surface verified by `test_ports_api`; real `HML_PORT_HAVE_FREERTOS` path verified by ARM Cortex-M4 CI cross-compile | **TBD (not measured)** | **TBD (not measured)** | Real path is behind `HML_PORT_HAVE_FREERTOS`: `xTaskGetTickCount()` clock, lwIP raw UDP PCBs + `LOCK_TCPIP_CORE`, FreeRTOS queue bridging lwIP's callback into polling `hml_sock_recv()`. **Cross-compiled in CI; not yet flashed on physical silicon.** |
| ESP-IDF, control-first | **cross-compiled (`-Os -Werror`), not silicon-measured** — `check_mcu_ports_compile.sh` (756 B Flash, 0 B RAM) + `examples/esp32_sender/` | **cross-compiled (`-Os -Werror`, 3,691 B Flash), not silicon-measured** | **not present** — MCU class | **not present** | **cross-compiled, not silicon-measured** — API surface verified by `test_ports_api`; real `HML_PORT_HAVE_ESP_IDF` path verified by ARM Cortex-M4 CI cross-compile | **TBD (not measured)** | **TBD (not measured)** | Real path is behind `HML_PORT_HAVE_ESP_IDF`: `esp_timer_get_time()` + thread-safe `lwip/sockets.h`. ESP-IDF v5 + Wokwi project ships in `examples/esp32_sender/`. **Cross-compiled in CI; not yet flashed on physical ESP32 silicon.** |

Legend: **verified** = a named test or command in this repo produced it ·
**not present** = the platform cannot do it, and the code says so at runtime ·
**TBD (not measured)** = unknown, and nobody has run the experiment.

## Measurement method

Every row that says "measured" was produced with the same procedure, so two
measurements are comparable. Anything not in this list is not a measurement.

**What is recorded, always**

| Metric | Where it comes from | Meaning |
| --- | --- | --- |
| `pps` | receiver fragment counter ÷ wall time | wire datagrams per second |
| `Mbps` | (fragments × 1486 B × 8) ÷ wall time | 1486 B = 1458 B HML datagram + 20 B IPv4 + 8 B UDP, the MTU-1500 worst case |
| `frame_ok` | `reasm frames_ok=N` from `hml_host` | complete, correctly reassembled frames |
| `frame_gap` | `reasm gaps=N` from `hml_host` | missing fragment sequence numbers, i.e. loss seen on the wire |
| `pkt_loss_%` | (frames sent − `frames_ok`) / frames sent × 100 | end-to-end frame loss, the number that decides the tier |
| `crc_fail` / `proto_fail` | `reasm crc_fail`, `proto_fail` | must stay 0; a non-zero CRC rate means a broken path, not a slow one |
| p50 / p99 latency | `hml_latency` (`ts_us` in frame header, receiver clock − source `ts_us`) | **Instrumented** (`hml_host --latency`, `test_loopback`, `docs/latency.md`). 64 × 50 µs buckets (ceiling ~3.15 ms); valid on shared-clock loopback only (`skew_samples` guards multi-host skew). |
| CPU% | `top -b -n1 -p <pid>` or `/proc/<pid>/stat` sampled over the run | sender and receiver separately |
| drop-policy hits | `reasm frames_dropped=N` plus the transport's drop counter | how often the drop-oldest / stop-stream policy fired; a non-zero value under nominal conditions is a bug, not a tuning result |

**Rules**

1. Loss is measured, not modelled. If `pkt_loss_% > 0`, the rate is not stable
   and the row must say so.
2. A rate only counts as *max stable* when `pkt_loss_% == 0` for a sustained run
   (≥60 s) after a warm-up. A number where loss is already visible is a
   *ceiling*, and it is labelled that way.
3. One variable at a time: frame size, fragment count and stream count are held
   fixed while the rate ramps, and the ramp is recorded.
4. Loopback results never become a network claim. Loopback proves the wire
   format and the reassembly path; it says nothing about a NIC, a switch, or a
   link budget.

## How to fill this row

Run these on the machine you are standing at. They are the commands that produced
the POSIX x86_64 numbers above, and they work unchanged for any Linux host.

```sh
# 1. Configure and build (Debug, as measured).
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j"$(nproc)"

# 2. T0, UDP, loopback. Sender:
./build/adapters/synthetic/hml_gen --port 55101 --frames 5000 --size 9000 --rate 0 --xport udp
# 3. Receiver, in the other terminal (Ctrl-C prints the summary):
./build/host/hml_host/hml_host --port 55101
#    -> "summary frames=... " and "reasm frames_ok=N frames_dropped=N gaps=N crc_fail=N proto_fail=N"
#    Fill pps / Mbps / pkt_loss_% / frame_gap from those two lines plus the
#    sender's own elapsed time.

# 4. T1a, socket-crafted RoCEv2 over loopback, with the demux in the loop:
./build/tests/m3/test_roce_e2e      # emit + demux, clean / 2% loss / misconfig phases

# 5. T0 and T1a as repeatable regression, all platforms that can build it:
cd build && ctest --output-on-failure

# 6. What this host could accelerate (M6 capability probe; prints
#    "PASS test_accel_probe: 48 checks"):
./build/tests/m5_ports/test_accel_probe
#    have_ibverbs / have_gpu / have_peermem decide the T2 and GPU Direct cells.

# 7. T2 and GPU Direct, only on a ConnectX box:
ibv_devinfo                                   # device present? active port? link layer = InfiniBand (RoCE)
lsmod | grep nvidia-peermem                    # GPU Direct reachable by RDMA hardware?
#    Then open HML_ACCEL_HOST_MR and post sends; compare CPU% against T0 for the
#    same Mbps. Until that runs, both cells stay "not present"/"TBD".

# 8. RTOS rows. Build with the real toolchain; the host build only proves the stub.
#    FreeRTOS:  add -DHML_PORT_HAVE_FREERTOS and put FreeRTOS + lwIP on the include path
#    ESP-IDF:   idf.py build with REQUIRES esp_timer lwip freertos
#    Then run the same hml_gen/hml_host example against the device and repeat steps 2-3.
```

Per-row extras:

- **POSIX aarch64** — the same steps 1-5 on an aarch64 host or aarch64 CI runner
  (`cmake -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc` plus a runner/emulator that
  can bind a UDP socket).
- **Linux SBC** — steps 1-5 on the SBC, then step 6 to see whether the NIC is
  RDMA-capable. Expect a 1 GbE ceiling; measure it, do not assume it.
- **FreeRTOS/lwIP** — build with `HML_PORT_HAVE_FREERTOS`, then run the same
  synthetic frame generator against the MCU and read `gaps`/`frames_dropped` from
  the device. The first real number will be dominated by tick resolution
  (`CONFIG_FREERTOS_HZ`): if it is 100 Hz, the protocol timestamps are 10 ms
  apart and per-frame latency cannot be measured at all until that is raised.
- **ESP-IDF** — `idf.py build flash monitor`, same generator, same counters, and
  read the `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE` / `CONFIG_LWIP_SO_RCVBUF` knobs in
  `ports/esp_idf/hml_port_esp.c` before concluding the port is slow.

## Portability statement: no `#ifdef` in `src/`

The plan's portability rule is *portability lives in `ports/`, not in the shared
source*. A preprocessor conditional in `src/` is how one platform's idea of the
world leaks into every other platform, and it is the single most expensive
defect this project can grow, because it is invisible until someone builds for
the second platform.

The rule is enforced mechanically, not by good intentions:

- `tests/m5_ports/test_core_no_ifdef.c` walks **every `.c` and `.h` under
  `src/`** and fails with `file:line` on `#if`, `#ifdef`, `#ifndef`, on an
  include of `unistd.h`, `sys/socket.h`, `lwip/…`, `freertos/…` or `esp_…`, and
  on the strings `"posix"` / `"FreeRTOS"` inside `src/core`.
- The only two things it allows are the two universal C idioms that are not
  platform conditionals: an include guard (`#ifndef X` followed by `#define X`)
  and `__cplusplus` around `extern "C" {`.
- Optional features are chosen by the **build system**, not by the source.
  `src/accel/` is the pattern: `CMakeLists.txt` picks exactly one backend
  translation unit (`hml_accel_ibverbs.c` or `hml_accel_backend_stub.c`), so
  neither file needs a conditional. The same approach is what the RTOS ports
  use, with `HML_PORT_HAVE_FREERTOS` / `HML_PORT_HAVE_ESP_IDF` set by the target
  that actually has the headers.

Current status: **passing**, 30 `.c`/`.h` files scanned, 0 violations.

Adding a platform means adding a `ports/<platform>/` directory and nothing else.
If you find yourself wanting an `#if` in `src/`, the answer is a new port or a
function pointer that the port fills in — not a conditional.
