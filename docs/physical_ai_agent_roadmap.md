# Host MCU Lite (`hml`) — Physical AI & Software-Defined Field MCU Roadmap

> [!IMPORTANT]
> **STATUS: BENCHTOP FULL-LOOP PROTOTYPE VERIFIED ON STM32L475VGT6; FLEET SECURITY/SANDBOX IS ROADMAP.**
> Both **Choice 2 (authenticated binary `HMLC` control with `HMAC-SHA256` + replay protection)**
> and **Choice 3 (wireless Ed25519-signed dual-bank A/B OTA over `HML1` framed UDP with `8 s` `IWDG` auto-rollback)**
> are now implemented and **live-verified on physical `B-L475E-IOT01A` (`STM32L475VGT6`) silicon** in
> [examples/stm32l475_wifi/](../examples/stm32l475_wifi/README.md) (`9,536 B` bootloader, `0` Option Bytes,
> `no_auth=0xa1`, `bad_mac=0xa2`, `replay=0xa3`, `tamper=0xa4`, `wrong_key=0xa4`, wireless Bank 2 `Slot B` OTA
> `67,544 B` confirmed in `4.59 s`, live `IWDG` auto-rollback to `Slot B` in `13.39 s`; sanitized transcript in
> [physical_ai_ota_demo_log.json](../examples/stm32l475_wifi/data/physical_ai_ota_demo_log.json)).
> Fleet-scale items (DTLS encryption, WAMR/bytecode hot-reload sandbox, hardware key provisioning, and core
> `src/control/hml_control.c` authentication) remain **planned future architecture**. For hard limits,
> see [ship_checklist.md](ship_checklist.md) and [limitations.md](limitations.md).

---

## 1. Strategic Vision & Honest Positioning

`host_mcu_lite` (`hml`) is **not** a drop-in replacement for a $3,000+ FPGA
MIPI/100GbE sensor bridge, and a standalone UDP framing library is rarely a
product on its own. Instead, `hml` serves as the **high-speed binary data and
control backbone** for two technically defensible, high-value use cases:

1. **Software-Defined Physical AI on Field MCUs (T0 UDP — Wi-Fi / 5G / Ethernet):**
   - Stream high-rate sensor or audio frames from existing $5–$20 field MCUs
     (ESP32, STM32) directly into a server GPU (`PyTorch` / `NumPy` / Holoscan
     via zero-copy DLPack) with exact CRC-16 and packet-loss accounting.
   - Pair the live tensor stream with a **server-side AI agent** that can inspect
     sensor behavior and dynamically reconfigure sensor responses, DSP/audio
     output, actuator thresholds, or field firmware from natural-language
     commands — **without replacing hardware or dispatching a technician**.
2. **High-Fan-In Wired Ethernet MCU Fleets (Experimental T1a RoCEv2):**
   - On clean L2/L3 wired Ethernet LANs (100 Mbps – 1 Gbps MCUs such as
     STM32H7/F7, NXP i.MX RT1170, ESP32-P4), emit IBTA Annex A17 UC RDMA WRITE +
     `ImmDt` packets straight into a ConnectX/GPU server (`nvidia-peermem`),
     allowing **dozens of low-cost wired MCUs to fan into one GPU server with
     minimal host CPU overhead**.
   - *Transport boundary rule:* Raw RoCEv2 (`T1a`) applies strictly to controlled
     wired L2/L3 Ethernet LANs (carrier NAT on 5G/WAN rewrites IP/ports and
     invalidates Annex A17 ICRC). Wi-Fi, 5G cellular, and WAN links always use
     **T0 framed UDP** (`hml_reasm` -> pinned host RAM -> `cudaMemcpyAsync` -> DLPack).

---

## 2. Closed-Loop Physical AI Architecture

```mermaid
flowchart TB
    subgraph MCU["Field MCU (ESP32 / STM32 · Immutable Base Firmware)"]
        BASE["Immutable Base OS + Hardware Safety Guardrails\n(Wi-Fi/ETH · hml_udp · Watchdog · Pin/PWM/Current Limits)"]
        SANDBOX["Tier 2: Hot-Swappable Sandbox\n(WAMR WebAssembly / Bytecode / DSP Params)"]
        OTA["Tier 3: Dual-Bank A/B OTA\n(ESP-IDF esp_ota_ops / STM32 MCUboot + Auto-Rollback)"]
        SENSORS["Sensors / Mic / IMU / Actuators / Audio Out"]
        SENSORS <--> BASE
        BASE <--> SANDBOX
        BASE <--> OTA
    end

    subgraph WIRE["Network Link (Wi-Fi / 5G / Wired Ethernet)"]
        DATA["Uplink: hml T0 Framed UDP (or T1a RoCEv2 on wired LAN)\nDual CRC-16 · Out-of-Order Safe · Auto Reboot Recovery"]
        CTRL["Downlink: Secured Control & Signed OTA/Bytecode\n(DTLS / ChaCha20-Poly1305 + Ed25519 Signatures + Nonces)"]
    end

    subgraph SERVER["GPU / AI Agent Server"]
        RX["HmlDLPackReceiver / HmlReceiverEngine\n(Ref-Counted Buffer Pool -> kDLCUDA / kDLCPU DLPack)"]
        AI["AI Models + Physical AI Agent\n(PyTorch Inference · Anomaly Detection · Natural-Language Commands)"]
        PIPE["Pre-Flight Verification Pipeline\n(Cross-Compile -> Renode Emulation Check -> Ed25519 Sign)"]
        RX --> AI
        AI -->|"Fast Loop (5–20 ms): params / DSP / audio / GPIO"| CTRL
        AI -->|"Slow Loop: new logic / firmware"| PIPE --> CTRL
    end

    BASE --> DATA --> RX
    CTRL --> BASE
```

### What `host_mcu_lite` (`v0.2.0`) Already Contributes
- **1,804 B Flash** pure C11 T0 sender core (zero `#ifdef` in `src/`, zero-heap static reassembly option).
- **Automatic sender-reboot recovery** in `hml_reasm.c` — when a field MCU reboots after an OTA update or watchdog reset and restarts sequence numbering at `0`, the host receiver automatically resyncs instead of dropping post-reboot frames.
- **Zero-alias, post-close-safe DLPack bridge** (`HmlReceiverEngine`, `HmlDLPackReceiver`, Holoscan 2.x/3.x+ `DLManagedTensorContext` compatibility, pure-Python zero-deps fallback).
- **Renode Cortex-M / RISC-V emulation harness** (`renode/`) — directly reusable as a pre-flight automated verification gate before pushing AI-generated firmware to physical field devices.
- **Linux 6.18 `rdma_rxe` live-verified Annex A17 RoCEv2 packetizer** (`hml_rocev2.c`) and multi-packet Verbs receiver sizing (`expected_frame_bytes` / `imm_is_frame_bytes`).

---

## 3. Three-Tier Unbrickable Reprogramming Model

Directly letting an LLM generate C firmware and flash field MCUs without
isolation will brick devices on the first hallucinated clock config, Wi-Fi bug,
or infinite loop. Updates are therefore split into **three tiers**:

| Tier | Latency | Reboot? | Mechanism | Best Used For | Failure Recovery |
| :--- | :---: | :---: | :--- | :--- | :--- |
| **Loop 1: Live Parameter / Register RPC** | **5 – 20 ms** | No | Authenticated `hml` control plane (typed parameter table / DSP coefficients / actuator setpoints) | Sample rate, gain, audio tone/filter coeffs, trigger thresholds, LED/PWM/relay states | Invalid values rejected against immutable bounds; zero downtime |
| **Loop 2: Sandboxed Logic Module** | **~100 ms** | No | Frozen base firmware + tiny sandbox (**WAMR WebAssembly**, **Lua**, **MicroPython**, or custom DSP bytecode VM) | Custom edge filters, event triggers, audio synthesis, local state machines | Watchdog kills only the sandbox task; Wi-Fi/ETH + `hml` stay online |
| **Loop 3: Dual-Bank A/B Native OTA** | **5 – 30 s** | Yes | Server cross-compiles -> **Renode smoke test** -> Ed25519 sign -> write inactive flash partition (ESP-IDF `esp_ota_ops` / STM32 **MCUboot**) | New peripheral drivers, protocol upgrades, deep native DSP optimizations | Bootloader auto-rolls back to Partition A if Partition B fails health-check handshake within 30 s; `hml_reasm` auto-resyncs after reboot |

---

## 4. Non-Negotiable Safety & Security Gates (Before Any Field Deployment)

Because remote reprogramming and actuator control create physical-world risk,
**none** of Loops 1–3 should ever be deployed outside an isolated bench without:

1. **Cryptographic Update Verification (Ed25519):** Public key burned into the
   immutable bootloader/base firmware; unsigned or tampered bytecode/OTA images
   are rejected before execution or flash commit.
2. **Authenticated & Encrypted Control Channel:** Replace open UDP 55102 with
   DTLS 1.3 or Noise / ChaCha20-Poly1305 + monotonic transaction IDs and replay
   protection (closes the gaps documented in [control_security.md](control_security.md)).
3. **Immutable Hardware Safety Guardrails:** Pin-allowlists, max PWM duty cycle,
   thermal/current cutoffs, and audio volume ceilings live in the **read-only
   base firmware** — AI-generated commands and sandboxes cannot bypass them.
4. **Hardware Watchdog + Health-Check Commit:** A newly booted OTA image must
   reconnect to the server, pass self-diagnostics, and explicitly call
   `esp_ota_mark_app_valid_cancel_rollback()` (or MCUboot `boot_set_confirmed()`)
   before the watchdog expires.

---

## 5. Phased Execution Plan & Go/No-Go Decision Gates

Do **not** build cloud infrastructure until Phase 1 and Phase 2 prove real value
on physical silicon.

### Phase 1 — Real ESP32 Silicon Bring-Up & Comparative Benchmark (Highest Priority)
- **Hardware:** Physical ESP32 / ESP32-S3 over real Wi-Fi + host PC (CPU or GPU).
- **Deliverables:**
  1. Flash [examples/esp32_sender/](../examples/esp32_sender/README.md) with a real sensor (IMU / accelerometer / microphone) or high-rate deterministic waveform into `HmlDLPackReceiver` -> PyTorch.
  2. Measure and publish **real hardware numbers**: sustained Mbps & fps, Wi-Fi loss/jitter curves, ESP32 CPU/RAM/FreeRTOS task stack watermarks (`uxTaskGetStackHighWaterMark`), reboot recovery time, and a 1–12h stability run.
  3. **Benchmark side-by-side** against:
     - a minimal 50-line plain UDP + 12-byte header script, and
     - `zenoh-pico` (or `micro-ROS`).
- **Decision Gate 1:** Verify where `hml` provides a clear, measurable win (code size, exact loss masks, zero-copy DLPack ergonomics, or sustained frame rate).

### Phase 2 — 90-Second Physical AI Closed-Loop PoC on ESP32
- **Deliverables:**
  1. Enable ESP-IDF **dual-bank A/B OTA with automatic rollback** (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`) + immutable safety bounds in `examples/esp32_sender/`.
  2. Wire a server-side AI agent script reading live `HmlDLPackReceiver` PyTorch tensors and accepting natural-language commands:
     - *Fast-loop command:* dynamically adjust sampling rate / threshold / audio buzzer or filter response in <20 ms over control plane.
     - *OTA-loop command:* generate a small firmware change (e.g., on-device 200 Hz high-pass filter), cross-compile + sign on server, push A/B OTA to ESP32, confirm automatic reboot + `hml_reasm` resync + live filtered tensor output in PyTorch.
  3. Record one crisp **90-second real-hardware demo video** and trim [README.md](../README.md) around the real hardware proof (removing premature commercial/FPGA claims).

### Phase 3 — Security, Sandbox & Ecosystem Packaging
- **Deliverables:**
  1. Add monotonic transaction IDs, replay protection, and authenticated encryption to the control channel (and Ed25519 signature verification to OTA/modules).
  2. Add a **pending-frame timeout** in `hml_reasm` so stalled streams do not pin buffers indefinitely.
  3. Prototype Loop 2 (**WAMR WebAssembly** or compact DSP bytecode sandbox) on ESP32 so 90% of AI-agent edits require **zero reflashing**.
  4. Add dataset recording (`.npy` / HDF5 / Parquet with exact gap masks) for ML training workflows.
  5. Publish installable packages: PyPI wheels (`pip install host-mcu-lite`), ESP-IDF Component Registry (`idf.py add-dependency`), and PlatformIO library.

### Phase 4 — Wired Ethernet Industrial & RDMA Fan-In (STM32 + Holoscan SDK)
- **Deliverables:**
  1. Bring up `ports/freertos_lwip/hml_port_freertos.c` on a physical **STM32F7 / STM32H7 Nucleo** over wired 100 Mbps RMII Ethernet (validating Cortex-M7 D-Cache coherency, ETH DMA, `HML_PORT_FREERTOS_RXQ_LEN` / drop counters, and 24–72h overnight soak).
  2. Validate physical-switch **STM32 Ethernet `hml_rocev2` (via a raw IP/MAC `hml_roce_wire_ops` backend emitting `ip_id=0, DF=1` to port 4791) -> Linux `rdma_rxe` / ConnectX NIC** to prove the multi-MCU fan-in RDMA path on real hardware.
  3. Compile and run `HmlReceiverOp` inside an official **NVIDIA Holoscan SDK container** (verifying real SDK headers beyond the unit-tested 2.x/3.x mocks).

---

## 6. Projected Readiness Progression

| Milestone | Code Quality | Testing | Production Readiness | Portfolio / Adoption Impact |
| :--- | :---: | :---: | :---: | :--- |
| **Baseline (`v0.2.0`, `16a1ba6`)** | 8.2 / 10 | 7.8 / 10 | 4.5 / 10 | Strong C11/RDMA/DLPack systems portfolio; zero silicon proof yet |
| **After Phase 1 (Real ESP32 + Benchmarks)** | 8.5 / 10 | 8.6 / 10 | 5.5 / 10 | Real Wi-Fi silicon numbers + comparative proof vs. plain UDP / `zenoh-pico` |
| **After Phase 2 (ESP32 Physical AI PoC + Demo)** | 8.6 / 10 | 8.8 / 10 | 6.0 / 10 | Differentiated Physical AI wedge + 90s real-hardware proof |
| **After Phase 3 (Security + Sandbox + Packaging)** | 9.0 / 10 | 9.0 / 10 | 7.5 – 8.0 / 10 | Safe for real external users and field pilots |
| **After Phase 4 (STM32 Ethernet + 24h Soak + Holoscan Container)** | 9.2 / 10 | 9.3 / 10 | 8.5 / 10 | Industrial wired Ethernet + RDMA fan-in proven end-to-end |
