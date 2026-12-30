# Limitations and non-goals

What `v0.2.0` does **not** do, and why. This is the document to read before
you rely on anything in the [README](../README.md).

The project is an **independent, HSB-inspired library**, not a Holoscan port and
not a drop-in for anything. Two decisions shape most of what follows:

1. **Independent library (plan Path 1A).** We do not link the Holoscan SDK into
   the MCU library, and we do not clone hololink's wire protocols.
2. **Ship T0 + T1a, defer everything needing hardware.** There is no RoCE NIC and
   no GPU in the build/validation environment.

Anything below marked **not implemented** is a deliberate non-goal, not a bug.

---

## 1. Holoscan and hololink interop: **not implemented**

**The single most important limitation.** An HML device is **not** usable by a
stock Holoscan application.

| Expectation | Reality |
| --- | --- |
| `RoceReceiverOp` works out of the box | **No.** That operator expects hololink to have configured the bridge via BOOTP + ECB + `DataChannel`. We implement none of those. |
| `LinuxReceiverOperator` with a GPU path | **No.** We ship `hml_host`, a CPU UDP receiver speaking our own framed protocol. |
| BOOTP discovery | **Not implemented.** We ship our own 28-byte beacon on UDP 55100. Two discovery protocols would be two sources of truth for the same three values. |
| ECB register access | **Not implemented.** |
| `DataChannel` destination programming | **Not implemented.** We use our own `HML_OP_SET_DEST`. |
| HSB Emulator as a reference peer | **Not run.** |

**RoCEv2 packets alone do not unlock the stock operator.** Our T1a packets have
the right shape, but the control path that configures the bridge is the actual
gate, and it is not built. See [hololink_compat_notes.md](hololink_compat_notes.md)
for the gap analysis, and [ship_checklist.md](ship_checklist.md) §7.

The shipped host receiver is `hml_host`. Use it.

---

## 2. RoCEv2 wire format is verified live against Linux `rdma_rxe`, but **not yet hardware-validated on a ConnectX NIC**

`src/transports/rocev2/hml_rocev2.c` and `host/roce_demux/hml_roce_demux.c`
implement the **IBTA Volume 1 + Annex A17** IPv4 RoCEv2 packetizer (standard
12-byte BTH with `P_Key`/`DestQP`/`PadCnt`/`PSN`, 16-byte RETH, optional 4-byte
`ImmDt` for `0x2B`/`0x0B`, mandatory 4-byte alignment zero-padding, spec-exact
Annex A17 ICRC matching Linux `rxe_icrc.c`, real `--wire udp` / `--wire raw`
send modes, and `--pcap` export). Both `--wire udp` (unprivileged UDP socket +
`IP_PMTUDISC_DO` + `SO_NO_CHECK`) and `--wire raw` (`SOCK_RAW + IP_HDRINCL`)
are **verified live against the Linux 6.18 kernel `rdma_rxe` driver** via
`sudo ./host/soft_roce/run_lab.sh` (`3 x 2501 B`, `12` packets, `PMTU=1024`,
`PadCnt=3`, `0x2B` `ImmDt`, `3/3` `IBV_WC_RECV_RDMA_WITH_IMM` CQEs,
`7,503/7,503` DMA-written bytes with `0` byte errors).

Remaining hardware gaps:

* **No real ConnectX/Mellanox NIC capture.** No physical RoCE NIC is attached
  in CI; hardware NIC interop (flow control, PFC/ECN, congestion control, real
  RDMA switch fabrics) has not been tested.
* **Unprivileged CI cannot run `rdma_rxe`.** Live Soft-RoCE testing requires
  `libibverbs-dev` + root (`modprobe rdma_rxe`, `ip netns`), so GitHub Actions
  CI compiles `VERBS_NATIVE=1` with `libibverbs-dev` and runs the skip/mock
  paths only.
* **MCU RoCEv2 requires raw IP/MAC `wire_ops`.** IBTA Annex A17 ICRC covers IPv4
  `ip_id` and flags/`frag_off`. On Linux hosts, `hml_roce_wire_posix.c` sets
  `IP_PMTUDISC_DO` (`DF=1`, `ip_id=0`) and `SO_NO_CHECK`, so `--wire udp` works
  unprivileged against `rdma_rxe`. Embedded stacks such as stock lwIP emit
  `DF=0` or incrementing `ip_id` on `udp_sendto()`, so an MCU targeting live
  `rdma_rxe` / ConnectX interop must register a raw IP/MAC `hml_roce_wire_ops`
  backend via `hml_roce_set_wire_ops()`.
* **No GPU Direct RDMA (`nvidia-peermem`).** GPU ingestion on non-ConnectX hosts
  uses pinned host RAM + `cudaMemcpyAsync` -> DLPack (`gpu_indirect`).

---

## 3. MCU readiness: **STM32L475 + ESP-WROOM-32 silicon-verified; wired `freertos_lwip` cross-compiled**

### 3.1 Reassembly memory and static-buffer profile

* **`hml_reasm_open(r, 0)`** allocates **`2 * HML_MAX_FRAME_SIZE` = 2 MiB
  of heap** initially (gather + 1 inline slot) and lazily allocates private
  per-stream staging buffers up to `max_slots` (default 8, configurable up to
  64 via `hml_reasm_open_ex()`) — do **not** call it with `cap = 0` on a small
  MCU.
* **`hml_reasm_open_buffers()`** provides a zero-heap, caller-supplied
  static-buffer reassembly API (verified in `examples/hello/hello_hml.c`), and
  an MCU **sender** does not need the reassembler at all (**1,804 B Flash**
  sender-only core on ARM Cortex-M4 `-Os`, excluding RTOS/lwIP/Wi-Fi stack).
* Note that `capacity` is a hard ceiling: a frame larger than `capacity` is
  **poisoned and dropped whole** (`frames_dropped++`), never delivered. Pair it
  with `hml_stream_cfg.max_frame_bytes` at the sender.

### 3.2 Physical silicon coverage vs. cross-compiled RTOS ports

`ports/esp_idf` is **silicon-verified** on physical ESP-WROOM-32; `ports/freertos_lwip` has a real path **and** a host-buildable stub:

* **Real physical ESP-WROOM-32 (`ESP32-D0WD-V3`, rev `3.1`, ESP-IDF v5.5.7) + `ports/esp_idf/` proof is
  recorded** in [hardware_benchmarks.md](hardware_benchmarks.md) §9
  (`examples/esp32_sender/`, linking unmodified C11 `src/` with real
  `ports/esp_idf/hml_port_esp_real.c` over 2.4 GHz Wi-Fi: `2,335 B` T0 core +
  `1,284 B` ESP-IDF port = `3,619 B` Flash / `34 B` `.bss`, `4,038 B` RoCEv2,
  **`21,010` live Wi-Fi packets** including `7,278` T0 HML v1 frags with
  `0 crc_fail / 0 proto_fail` and `8,488` T1a Annex A17 RoCEv2 pkts with
  `0 icrc_err / 0 proto_err / 0 bad_crc`, peaking at **`1,187.2 KB/s`
  (`10.24 Mbps`, `0.07%` loss)** T0 HML soak and **`933.5 KB/s` (`8.60 Mbps`,
  `0.30%` loss)** RoCEv2 soak, plus live `esp_restart()` reboot recovery
  `36/40` with `0 gaps / 0 crc_fail`).
* **Real physical STM32L475VGT6 (`B-L475E-IOT01A`) native C11 Wi-Fi + onboard sensor proof is
  recorded** in [hardware_benchmarks.md](hardware_benchmarks.md) §7
  (`examples/stm32l475_wifi/`, linking the **6 unmodified `src/` C11 files**
  over ISM43362 SPI3 @ 20 MHz: `1,802 B` Flash / `32 B` `.bss` T0 sender,
  `3,711 B` RoCEv2, **`23,635` live Wi-Fi benchmark packets** including `8,719`
  T0 HML v1 frags with `0 crc_fail / 0 proto_fail` and `8,156` T1a Annex A17
  RoCEv2 pkts with `0 icrc_err / 0 proto_err / 0 bad_crc`, peaking at
  **`419.9 KB/s` (`3.59 Mbps`, `0.00%` loss)** T0 HML and **`409.7 KB/s`
  (`3.72 Mbps`)** RoCEv2, `0.13%`-loss `1,500`-frame soak, plus real onboard
  `LSM6DSL` IMU + `HTS221` `I2C2` Wi-Fi streaming: `30/30` C11 `hml_host` and
  `20/20` Python DLPack with `0` errors).
* **Real ESP8266EX (ESP-12F) Wi-Fi testing is recorded** in
  [hardware_benchmarks.md](hardware_benchmarks.md) §2–§6 (`examples/esp8266_micropython/`,
  MicroPython v1.29.0 + Viper CRC at 80 MHz: **`26,549` live T0 HML v1 datagrams**
  with `0 crc_fail / 0 proto_fail` and **`20,310` live T1a IBTA Annex A17 RoCEv2
  packets** with `0 icrc_err / 0 proto_err / 0 bad_crc`, plus `7,751` raw UDP
  baseline packets = `54,610` total).
* The FreeRTOS+lwIP real path (`HML_PORT_HAVE_FREERTOS=1` using lwIP raw UDP PCBs +
  `LOCK_TCPIP_CORE`) is cross-compiled cleanly with `arm-none-eabi-gcc -Os -Werror`
  by `tests/m5_ports/check_mcu_ports_compile.sh` (run in CI), alongside 5
  multi-vendor Cortex-M Renode ELFs.
* **The wired-Ethernet FreeRTOS C port (`ports/freertos_lwip/`) has not yet been
  flashed or benchmarked on physical Ethernet silicon**, so RTOS task stack
  depths and wired MCU Ethernet throughput remain unmeasured.

Also: the FreeRTOS raw-PCB RX queue defaults to **8 datagrams** (~11 KiB,
configurable at compile time via `HML_PORT_FREERTOS_RXQ_LEN`), locks all
`pbuf_alloc`/`pbuf_free`/drop-counter operations under `LOCK_TCPIP_CORE`,
extends 16/32-bit `TickType_t` across rollovers in `hml_clock_us()`, and
explicitly counts RX queue overflows via `hml_port_freertos_sock_rx_drops()`
and `hml_port_freertos_total_rx_drops()`.

See [porting.md](porting.md) §7 and [backpressure.md](backpressure.md) §2.4.

---

## 4. Security: **core control plane has no auth/encryption** *(reference auth+OTA in STM32L475 example)*

The core control plane (`src/control/hml_control.c`, UDP 55102) is **unauthenticated and unencrypted.**
The standalone `examples/stm32l475_wifi/` reference firmware layers `HMAC-SHA256` + replay protection onto `HMLC` and adds a `9.5 KB` Ed25519 dual-bank A/B OTA bootloader (`0` Option Bytes, verified live in [hardware_benchmarks.md](hardware_benchmarks.md) §7.8), but encryption (DTLS/Noise) and core-library authentication are **not** built into `src/control/`.
Anyone who can reach the port can `SET_DEST` (redirect the stream), `POKE`
(write a device register), `READBACK` (read one), and `START`/`STOP`/`RESET`.
Both the device and the client bind `HML_IP_ANY` (0.0.0.0), so there is no
loopback-only option.

* A tree-wide grep for `auth`, `token`, `tls`, `ssl`, `encrypt`, `hmac`,
  `nonce`, `secret` finds **no security mechanism of any kind.** The only
  "token" is a 32-bit PING echo value.
* The **CRC-16 is a corruption checksum, not a security control.** It has no
  key, provides no confidentiality and no sender authentication, and there is
  **no replay protection** — a captured `SET_DEST` replays forever.
* The control message carries **no sequence number or nonce**, and the client
  correlates responses on **the opcode byte alone**, so a stray or injected
  response to an earlier same-opcode request is accepted.
* Discovery broadcasts `uuid`, `caps` and `fw_ver` to the whole subnet.

**Suitable only for a physically controlled, trusted link.** Not suitable for any
untrusted network. Full inventory in [control_security.md](control_security.md).

---

## 5. Network and transport limits

| Limit | Detail |
| --- | --- |
| **IPv4 only** | No `AF_INET6`, no IPv6 anywhere in `src/`, `include/`, or `ports/`. |
| **No TSO/GSO** | No offload or segmentation offload. Every 1458-byte fragment is a separate `sendto`. |
| **No VLAN** | No 802.1Q tagging. |
| **MTU 1500 assumed** | `HML_DEFAULT_MTU` is 1500. The fragment payload is a fixed 1428 bytes. **No MTU discovery** — a path with a smaller MTU silently loses every frame unless you lower `max_frame_bytes`. |
| **Data plane is not confidential or authenticated** | Per-fragment CRC-16 only. Anyone on the path reads and can modify frames. |
| **No flow control** | Every overflow policy is drop-and-count. See [backpressure.md](backpressure.md). |
| **No IP fragmentation** | HML fragments at the application layer. |

---

## 6. Concurrency: **single-threaded per stream**

**The library is not thread-safe, and there is not a single mutex in it.**

* `hml_transport` is a fixed-capacity, register-once registry; the header says
  "v1: single-threaded per stream."
* The accel probe cache is "deliberately unlocked," to be probed once during
  single-threaded start-up.
* Each stream is owned by exactly one thread. Use one stream per thread, or
  serialise externally.

`pthread` appears only in `hml_bridge_demo.c`, the demo tool — not in the
library.

---

## 7. Protocol and reassembly limits

* **Configurable reassembly slots** (default `8`, up to `64` via `hml_reasm_open_ex()`, or `1` inline slot for zero-heap `hml_reasm_open_buffers()`). Each active stream owns a private staging buffer (lazily allocated on demand) and eviction uses a monotonic LRU tick preferring idle slots; exceeding `max_slots` concurrent streams still evicts the least-recently-used slot.
* **No non-uniform fragmentation.** All fragments but the last must share a
  payload length. v1 has no segment reassembly beyond that uniform case.
* **No pending-frame timeout.** A frame awaiting stragglers is held until the
  next frame's fragment proves the loss. On a stalled stream that is a retained
  buffer indefinitely.
* **Loss counters cannot distinguish causes.** `gaps` is raised by a dropped
  kernel datagram, real wire loss, late reordering, and MCU queue overflow
  alike. There are no per-cause counters.
* **No IPv4 header options, no DSCP, no fragmentation reassembly at the IP layer.**
* **Sequence space is 32-bit** and wraps. Signed 32-bit modular arithmetic
  handles wraparound and stale-fragment rejection cleanly, and per-stream
  `last_done_base` deduplication prevents duplicate frame delivery, though
  there is no extended timestamp for cross-epoch ordering.

---

## 8. Latency numbers: **loopback only**

The reference figures (`p50=150us p95=2750us p99=18224us`) are **loopback on
one machine.** Do not quote them for a two-machine or MCU deployment.

* No PTP, no NTP, no time sync. `hml_clock_us()` is per-device, so `hml_reasm`
  now defaults `clock_synced = false` and counts cross-machine timestamps into
  `skew_samples` (`verdict=TBD`) rather than recording bogus multi-second
  latencies. Same-host benchmarks explicitly opt in via
  `hml_reasm_set_clock_synced(r, true)` / `hml_host --clock-synced`. The honest
  answer for an unsynchronised two-board deployment is **"unmeasured."**
* **`p99` equals `max` in every observed run.** The 64-bucket, 50 µs histogram
  resolves only up to ~3150 µs; the tail is not resolved, so the reported p99 is
  a worst-case sample, not a percentile.
* The 40 ms `HML_LATENCY_BUDGET_US` gate is a **loopback smoke threshold on a
  shared VM**, not a hardware SLA. It is load-sensitive and does flake on a
  busy machine.

Full detail in [latency.md](latency.md) and [backpressure.md](backpressure.md) §4.

---

## 9. Explicit non-goals (from the plan)

Not started, not planned, and not to be inferred as oversights:

* Full ECB / BOOTP / hololink wire clone.
* Linking the **Holoscan SDK** into the MCU library.
* **AI on device.**
* **FPGA MIPI line-rate** on ESP/STM.
* **Safety certification.**
* **PTP grandmaster** (and see §8 — no time sync at all).
* **T2 hardware acceleration** as a shipped path: no NIC, no GPU, so it is
  deferred, not delivered.

---

## 10. Test and validation gaps

* **Multi-hour soaks not yet run.** Bounded soak tests (`tests/soak`) and 6
  parser/device fuzz targets (`tests/fuzz`) run in CTest (**72 CTest entries**:
  64 pass, 8 Renode smoke/E2E cleanly skip) and under ASan+UBSan+LSan in CI
  (**51/51 non-Renode tests** under `-fsanitize=address,undefined`). However, the
  plan's 72 h T0 soak, 24 h T1a soak, and a standalone 1M+ malformed-packet
  fuzz record have not been executed.
* **No ABI symbol freeze check** (pre-1.0 `0.2.0` ABI).
* **No porting-guide dry-run by a second engineer.**
* **No dual-host physical LAN or `aarch64` CI test** (Linux `rdma_rxe` live
  interop uses two network namespaces over `veth`).
* **Timing-sensitive test flakes under heavy VM load** (`test_loopback` p99
  budget, `test_roce_e2e` when kernel `rmem_max` is low, `test_bridge_lifecycle`
  discovery cadence race) — see [ship_checklist.md](ship_checklist.md) §4.

---

## 10a. Packaging and partitioning gaps

These are new, and they are gaps in the *distribution* of the library rather
than in the protocol.

* **`HML_NO_POSIX` is an install flavour, not a build switch.** It drops
  `port_posix` (and, because they link it, `control`, `udp` and `rocev2`) from
  both the shared arm and the export set, and stamps `HML_NO_POSIX` on the
  installed interface. It does **not** stop `ports/posix` being compiled: the
  in-tree host tools, adapters and tests are POSIX programs and link it. A build
  that never compiles socket code at all is `firmware/hml_object`, which never
  adds that directory. A `-DHML_NO_POSIX=ON` install is genuinely portless and
  consumable — verified with a consumer that supplies only the six contract
  symbols and links no socket code.
* **Transports are not installed by default.** `-DHML_INSTALL_TRANSPORTS=ON`
  adds `hml_udp` and `hml_rocev2`. They are off because their registration
  entry points are not `HML_API`-decorated, so a `-fvisibility=hidden` shared
  object would export nothing a consumer can call.
* **A portless install cannot carry the transports.** The static arm drops them
  under `HML_NO_POSIX` because an export set that references a target which does
  not exist is rejected at generate time. Embedded firmware that wants UDP gets
  it through `firmware/hml_object`, which is the supported path.
* **The generated port-contract object can be discarded** by a linker using
  `--gc-sections`, since it is unreferenced data. Force it with
  `-u hml_port_contract_check`.
* **`hml_firmware_contract_source` is a cache variable**, published from
  `hml_firmware_add()` so it survives the function boundary. A project adding
  `firmware/hml_object` twice, or expecting a normal variable, will be surprised.
* **Not installed at all**, host-side and deliberately so: `hml_bridge`,
  `hml_accel`, `hml_host`, `hml_roce_demux`, `hml_roce_gen`, `hml_synth`, the
  FreeRTOS/ESP ports, and every host tool.

---

## 11. If you only remember five things

1. **Not a Holoscan drop-in.** No BOOTP/ECB/hololink/`DataChannel`. Use `hml_host` or `HmlReceiverOp` / `hml_dlpack_receiver.py`.
2. **RoCEv2 is live-verified on Linux 6.18 `rdma_rxe`, not yet on ConnectX silicon.** Physical ConnectX NIC + `nvidia-peermem` GPUDirect RDMA remain hardware-deferred.
3. **Unmodified C11 `src/` is silicon-verified on both ESP-WROOM-32 (`ports/esp_idf/`, FreeRTOS + lwIP) and STM32L475VGT6 (bare-metal Wi-Fi + real onboard sensors), while `ports/freertos_lwip/` is cross-compiled only.** Sender-only profile is `1,802 B` Flash on Cortex-M4F (`2,335 B` + `1,284 B` port on Xtensa LX6) and `hml_reasm_open_buffers()` avoids heap allocation, but `hml_reasm_open(r, 0)` defaults to 2 MiB host heap and physical wired-Ethernet FreeRTOS silicon runs are still pending.
4. **Core control plane is open.** No auth/encryption in `src/control/hml_control.c`; trusted link only (benchtop `HMAC-SHA256` + Ed25519 A/B OTA reference lives in `examples/stm32l475_wifi/`).
5. **Latency is loopback-only**, and `p99` is really `max`.

---

## See also

* [ship_checklist.md](ship_checklist.md) — per-item verified/BLOCKED status.
* [hololink_compat_notes.md](hololink_compat_notes.md) — the interop gap in detail.
* [control_security.md](control_security.md) — the trust model.
* [backpressure.md](backpressure.md) — overflow policy and loss counters.
* [porting.md](porting.md) — bringing it to a new target.
* [final_partitioning.md](final_partitioning.md) — the component split and the six-symbol port contract.
* [gpu_host_pipeline.md](gpu_host_pipeline.md) — how a GPU consumer attaches, `hml_host_set_data_cb()`, and where hardware GPUDirect stops.
* [latency.md](latency.md) — the latency definition.
