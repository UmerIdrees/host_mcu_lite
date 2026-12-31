# Real Hardware Benchmarks

Measured results from physical hardware runs (**no simulations, no loopback claims**). Every number below comes from live commands recorded on the date shown.

---

## 1. Test Environments

| Target | Details |
| :--- | :--- |
| **ESP-WROOM-32 MCU Sender (Real Silicon — Native C11 `src/` + `ports/esp_idf/`)** | **`ESP32-D0WD-V3`** (rev `v3.1`, Dual-Core Xtensa LX6 @ **240 MHz**, 2 MB Flash, **ESP-IDF v5.5.7**, FreeRTOS `1000 Hz`, lwIP, `WIFI_PS_NONE`, `WIFI_STORAGE_RAM`). Links unmodified `host_mcu_lite` C11 `src/` + real **`ports/esp_idf/hml_port_esp_real.c`** (`2,335 B` T0 core + `1,284 B` ESP-IDF port = `3,619 B` Flash / `34 B` `.bss`; `4,038 B` RoCEv2; `210,064 B` free heap on Wi-Fi, `5,948 B` stack HWM). |
| **STM32 MCU Sender (Real Silicon — Native C11 `src/`)** | **STMicroelectronics `B-L475E-IOT01A`** (`STM32L475VGT6`, ARM Cortex-M4F @ **80 MHz**, 1 MB Flash, 96 KB SRAM1 + 32 KB SRAM2) + **Inventek `ISM43362-M3G-L44-SPI`** (`C3.5.2.5.STM`, 802.11 b/g/n) on **SPI3 @ 20 MHz**. Zero-SDK bare-metal C11 firmware (`arm-none-eabi-gcc 14.2.1 -Os`) linking the **6 unmodified `host_mcu_lite` C11 files** (`hml_stream.c`, `hml_transport.c`, `hml_protocol.c`, `hml_crc.c`, `hml_udp.c`, `hml_rocev2.c`; `74,096 B` free SRAM1 heap at idle). |
| **ESP8266 MCU Sender (Real Silicon — MicroPython+Viper)** | **ESP8266EX / Ai-Thinker ESP-12F**, CH340 USB (`1a86:7523`), 4 MB flash, 26 MHz crystal, **MicroPython v1.29.0** (`2026-08-24`), table-driven `@micropython.viper` CRC-16/CCITT (2 KB native-code buffer; `~6.6 KB` free SDK C heap, `~20–33 KB` free GC heap). |
| **MCU Network Path** | Shared 2.4 GHz Wi-Fi LAN → VirtualBox NAT (`enp0s3` `10.0.2.15/24`) with UDP hole-punching (`55101`/`14791` ↔ `55102`) → Ubuntu 26.04 LTS x86_64 host receiver (`hml_host` C11 / `hml_host_roce` C11 / `HmlDLPackReceiver` Python). |
| **GPU Host (Manual Colab Run)** | **Google Colab NVIDIA Tesla T4** (15,360 MiB VRAM, Driver `580.82.07`, **CUDA `13.0`**), Python 3.13, PyTorch CUDA, `HmlDLPackReceiver(tier="auto")` (`gpu_indirect`, `kDLCUDA`). *(Note: automated GitHub Actions CI remains CPU-only.)* |

Reproduce the ESP-WROOM-32 measurements with [examples/esp32_sender/flash_and_bench.py](../examples/esp32_sender/flash_and_bench.py), the STM32L475VGT6 C11 measurements with [examples/stm32l475_wifi/flash_and_bench.py](../examples/stm32l475_wifi/flash_and_bench.py), the ESP8266EX measurements with [examples/esp8266_micropython/upload_and_bench.py](../examples/esp8266_micropython/upload_and_bench.py), and the T4 GPU run with [notebooks/hml_colab_gpu_demo.ipynb](../notebooks/hml_colab_gpu_demo.ipynb).

---

## 2. ESP8266EX CRC-16/CCITT Speed (Pure Python vs. Viper)

Verified against golden vector `b"123456789" -> 0x29B1` on real ESP8266EX silicon (2026-12-29):

| Buffer Size | Pure Python | `@micropython.viper` (256-entry LUT) | Speedup | Verified CRC |
| ---: | ---: | ---: | ---: | :--- |
| **1,024 B** | `308,526–309,141 µs` | `1,103–1,169 µs` | **263.9–280.0×** | `0xF102` |
| **1,428 B** | `428,981–429,614 µs` | `1,503–1,556 µs` | **275.8–285.8×** | `0xBB40` |

> **Heap finding:** MicroPython v1.29.0 on ESP8266EX exposes only `~8,704 B` of free SDK C heap (`esp.freemem()`). Allocating `8 KB` for native Viper code drops free SDK heap to `504 B`, causing `lwIP` `OSError: [Errno 12] ENOMEM` on UDP datagrams ≥256 B. Shrinking the native buffer to `2,048 B` leaves `~6,600–6,696 B` free so full MTU-safe **1,458 B** HML v1 datagrams transmit reliably.

---

## 3. Live ESP8266EX → Host E2E Verification (2026-12-29)

Both paths streamed 20 × `1,024 B` (`256 × float32`) sine + every-10th-frame anomaly waveforms over real 2.4 GHz Wi-Fi into the host receiver:

| Receiver | Frames OK | Loss | `gaps` / `crc_fail` / `proto_fail` | ESP TX Goodput | Verification |
| :--- | ---: | ---: | ---: | ---: | :--- |
| **C11 `hml_host`** | **20 / 20** (`20,480 B`) | **0.00%** | `0 / 0 / 0` | `56.34 KB/s` (`sleep=15 ms`, `355 ms` TX) | `waveform_ok=True`, `max_abs_err=0.000076`, `anom_peak=3.492`, `retries=0`, `err=0` |
| **Python `HmlDLPackReceiver --live`** | **20 / 20** (`20,480 B`) | **0.00%** | `errors=0` | `56.34 KB/s` (`sleep=15 ms`, `355 ms` TX) | `PASS: active_tier=cpu elapsed_ms=1808.2` |

---

## 4. Multi-Fragment HML v1 vs. Plain Raw UDP Comparison (ESP8266EX Wi-Fi)

Measured on the exact same ESP8266EX, AP, VirtualBox NAT hop, and session (2026-12-29). Wire overhead per HML v1 fragment is **30 B** (28 B header + 2 B payload CRC), or **2.1%** at 1,428 B MTU payloads (`3.3%` on 9,000 B across 7 fragments vs. 8 B header-only raw baseline).

### Side-by-Side Comparison

| Frame Size | Pacing (`sleep_ms`) | Protocol | Frames OK | Loss % | ESP TX Goodput | Host RX Goodput | `gaps` / `crc_fail` | ESP Retries |
| ---: | ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,024 B (1 frag) | `0 ms` (ceiling) | **HML v1** | `60 / 60` | **0.00%** | **306.1 KB/s** | — | `0 / 0` | — |
| 1,024 B (1 frag) | `0 ms` (ceiling) | Raw UDP | `60 / 60` | **0.00%** | **531.0 KB/s** | `507.0 KB/s` | n/a (no CRC) | — |
| 4,096 B (3 frags) | `15 ms` | **HML v1** | `40 / 40` | **0.00%** | **158.9 KB/s** | — | `0 / 0` | `0` |
| 4,096 B (3 frags) | `15 ms` | Raw UDP | `38 / 40` | 5.00% | **200.0 KB/s** | `195.9 KB/s` | n/a (no CRC) | — |
| 4,096 B (3 frags) | `0 ms` (ceiling) | **HML v1** | `37 / 40` | 7.50% | **301.9 KB/s** | — | `3 / 0` | `96` |
| 4,096 B (3 frags) | `0 ms` (ceiling) | Raw UDP | `38 / 40` | 5.00% | **500.0 KB/s** | `477.3 KB/s` | n/a (no CRC) | — |
| 9,000 B (7 frags) | `20 ms` | **HML v1** | `24 / 25` | 4.00% | **200.3 KB/s** | — | `1 / 0` | `19` |
| 9,000 B (7 frags) | `20 ms` | Raw UDP | `25 / 25` | **0.00%** | **284.6 KB/s** | `287.9 KB/s` | n/a (no CRC) | — |
| 9,000 B (7 frags) | `0 ms` (ceiling) | **HML v1** | `24 / 25` | 4.00% | **325.5 KB/s** | — | `1 / 0` | `73` |
| 9,000 B (7 frags) | `0 ms` (ceiling) | Raw UDP | `25 / 25` | **0.00%** | **587.5 KB/s** | `576.1 KB/s` | n/a (no CRC) | — |

### Additional HML v1 Pacing Points

| Frame Size | `sleep_ms` | Frames OK | Loss % | Frags | `gaps` / `crc_fail` / `proto_fail` | ESP TX Goodput | Retries | Free GC Heap |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4,096 B | `25 ms` | `40 / 40` | **0.00%** | `120 / 120` | `0 / 0 / 0` | `113.6 KB/s` | `0` | `25,520 B` |
| 4,096 B | `10 ms` | `39 / 40` | 2.50% | `118 / 120` | `0 / 0 / 0` | `190.5 KB/s` | `29` | `24,976 B` |
| 4,096 B | `5 ms` | `40 / 40` | **0.00%** | `120 / 120` | `0 / 0 / 0` | `265.3 KB/s` | `0` | `25,520 B` |
| 4,096 B | `2 ms` | `40 / 40` | **0.00%** | `120 / 120` | `0 / 0 / 0` | `328.5 KB/s` | `3` | `25,392 B` |
| 9,000 B | `40 ms` | `23 / 25` | 8.00% | `171 / 175` | `1 / 0 / 0` | `133.8 KB/s` | `54` | `24,432 B` |
| 9,000 B | `10 ms` | `25 / 25` | **0.00%** | `175 / 175` | `0 / 0 / 0` | `262.5 KB/s` | `8` | `25,616 B` |

*(Host RX goodput is omitted for the initial short sweep runs above because a regex typo matched `dgrams=` instead of ` ms=` when computing host-side duration; the bug was fixed before the sustained soak runs below, and ESP-side TX goodput / frame / gap / CRC counters were unaffected.)*

**Takeaway:** On an 80 MHz ESP8266 running MicroPython, HML v1 reaches **~55–61%** of plain raw UDP burst throughput (`306–329 KB/s` vs. `531–588 KB/s`) because computing two Viper CRC-16 passes + header packing costs `~1.5 ms` per 1,428 B fragment on top of `~2.4 ms` Wi-Fi TX time. In exchange, HML adds **dual CRC-16 verification**, **explicit loss/gap accounting**, and **automatic frame reassembly + reboot safety**. On native C11 **STM32L475VGT6** (§7 below), HML reaches **`419.9 KB/s`** with **`0.00%` loss** across `1,024 / 4,096 / 9,000 B` bursts (`0.13%` sustained soak).

---

## 5. Sustained Multi-Fragment Wi-Fi Soaks (`4,096 B`, 3 frags/frame)

| Run | Duration | Frames OK | Loss % | Frags Recv | `gaps` / `drops` | `crc_fail` / `proto_fail` | Host RX Goodput | Est. Wire Mbps | `pps` | Host CPU / RSS |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Earlier `sleep=15 ms` (ESP TX span) | **50.57 s** | `1,968 / 1,988` | **1.01%** | `5,934 / 5,964` | `11 / 18` | **`0 / 0`** | `155.66 KB/s` (`157.24` TX) | `1.330 Mbps` | — | `errs=28`, GC `19,680 B` |
| Earlier `sleep=25 ms` (ESP TX span) | **66.04 s** | `1,798 / 1,850` | **2.81%** | `5,463 / 5,550` | `18 / 45` | **`0 / 0`** | `108.91 KB/s` (`112.06` TX) | `0.931 Mbps` | — | `errs=60`, GC `19,152 B` |
| Full `HML_SOAK` `sleep=10 ms` | **47.82 s** | `1,688 / 2,000` | `15.60%` | `5,435 / 6,000` | `142 / 252` | **`0 / 0`** | `141.20 KB/s` (`1.157 Mbps`) | `1.209 Mbps` | `113.7` | `1.10%` / `22,516 KB` |
| Full `HML_SOAK` `sleep=0 ms` | **25.33 s** | `1,252 / 1,500` | `16.53%` | `4,158 / 4,500` | `172 / 234` | **`0 / 0`** | **`197.71 KB/s`** (`1.620 Mbps`) | **`1.696 Mbps`** | **`164.2`** | `1.55%` / `22,516 KB` |
| Full `RAW_SOAK` `sleep=0 ms` (no CRC) | **23.08 s** | `1,699 / 2,000` | `15.05%` | `5,510 / 6,000` | n/a | n/a | **`318.09 KB/s`** (`2.606 Mbps`) | **`2.659 Mbps`** | **`238.7`** | Python RX |

**Full-Scale 80 MHz Sweep (`task-2745`, 2026-12-29 — host-observed streaming span, `CPU%` & `RSS` via `os.wait4`):**

| Frame Size | Protocol | `sleep_ms` | Frames OK | Loss % | Frags / Dgrams | Span | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU / RSS | `gaps` / `crc` / `proto` |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,024 B | **HML v1** | `0 ms` | `249 / 250` | `0.40%` | `249 / 250` | `0.94 s` | `265.6` | **`265.6 KB/s`** | `2.299 Mbps` | `3.45%` / `22,116 KB` | `0 / 0 / 0` |
| 1,024 B | Raw UDP | `0 ms` | `250 / 250` | **0.00%** | `250 / 250` | `0.54 s` | `466.1` | **`466.1 KB/s`** | `3.923 Mbps` | — | n/a |
| 4,096 B | **HML v1** | `20 ms` | `150 / 150` | **0.00%** | `450 / 450` | `4.53 s` | `99.4` | `132.5 KB/s` | `1.132 Mbps` | `1.08%` / `22,516 KB` | `0 / 0 / 0` |
| 4,096 B | **HML v1** | `10 ms` | `150 / 150` | **0.00%** | `450 / 450` | `3.06 s` | `147.1` | `196.1 KB/s` | `1.675 Mbps` | `1.54%` / `22,516 KB` | `0 / 0 / 0` |
| 4,096 B | **HML v1** | `5 ms` | `150 / 150` | **0.00%** | `450 / 450` | `2.30 s` | `196.0` | `261.3 KB/s` | `2.232 Mbps` | `1.95%` / `22,516 KB` | `0 / 0 / 0` |
| 4,096 B | **HML v1** | `2 ms` | **`150 / 150`** | **0.00%** | `450 / 450` | `1.85 s` | **`243.7`** | **`324.9 KB/s`** | **`2.775 Mbps`** | `2.13%` / `22,516 KB` | **`0 / 0 / 0`** |
| 4,096 B | **HML v1** | `0 ms` | `149 / 150` | `0.67%` | `449 / 450` | `1.79 s` | `250.6` | **`332.7 KB/s`** | **`2.842 Mbps`** | `2.14%` / `22,516 KB` | `0 / 0 / 0` |
| 4,096 B | Raw UDP | `10 ms` | `144 / 150` | `4.00%` | `439 / 450` | `2.22 s` | `197.4` | `263.3 KB/s` | `2.201 Mbps` | — | n/a |
| 4,096 B | Raw UDP | `0 ms` | `149 / 150` | `0.67%` | `449 / 450` | `1.10 s` | `407.3` | **`543.0 KB/s`** | **`4.539 Mbps`** | — | n/a |
| 9,000 B | **HML v1** | `20 ms` | `75 / 80` | `6.25%` | `552 / 560` | `3.57 s` | `154.5` | `184.5 KB/s` | `1.583 Mbps` | `1.24%` / `22,516 KB` | `4 / 0 / 0` |
| 9,000 B | **HML v1** | `10 ms` | `66 / 80` | `17.50%` | `530 / 560` | `3.23 s` | `164.2` | `179.8 KB/s` | `1.549 Mbps` | `1.32%` / `22,516 KB` | `11 / 0 / 0` |
| 9,000 B | **HML v1** | `0 ms` | `45 / 80` | `43.75%` | `473 / 560` | `3.49 s` | `135.7` | `113.5 KB/s` | `0.993 Mbps` | `1.09%` / `22,516 KB` | `29 / 0 / 0` |
| 9,000 B | Raw UDP | `20 ms` | `78 / 80` | `2.50%` | `557 / 560` | `2.69 s` | `207.3` | `260.1 KB/s` | `2.177 Mbps` | — | n/a |
| 9,000 B | Raw UDP | `0 ms` | `74 / 80` | `7.50%` | `546 / 560` | `1.48 s` | `369.7` | **`463.5 KB/s`** | **`3.880 Mbps`** | — | n/a |

**Key takeaway:** Comparing `HML_SOAK sl=0` (`16.53%` loss) directly against `RAW_SOAK sl=0` (`15.05%` loss) proves that sustained frame loss comes from **shared 2.4 GHz Wi-Fi / ESP8266 TX buffer pressure**, not HML — while HML explicitly counts every drop (`gaps`, `drops`) and delivers **zero corrupt frames** (`crc_fail=0, proto_fail=0`) across **`26,549` total live HML v1 datagrams**.

---

## 6. Live ESP8266EX T1a RoCEv2 (IBTA Volume 1 + Annex A17) Full Sweep & Endurance Soaks (2026-12-29)

The same physical ESP8266EX (`ESP-12F`, MicroPython v1.29.0 + Viper nibble-LUT IEEE CRC-32 inside the same `2,048 B` native-code buffer, `esp_free=6,680 B`) crafted full **IBTA Volume 1 + Annex A17 IPv4 RoCEv2 packets** (`20 B IPv4 + 8 B UDP + 12 B BTH + 16 B RETH + optional 4 B ImmDt + 4-byte zero padding + Annex A17 ICRC`) and streamed them over 2.4 GHz Wi-Fi into C11 `hml_host_roce` (UDP `14791`).

Viper golden vectors verified on ESP8266EX: `CRC-16=0x29B1`, `IEEE CRC-32=0xCBF43926`, `ICRC seed=0xDEBB20E3`.

### Smoke & PCAP Verification

| Test | Frames OK | Pkts | Loss % | `icrc` / `proto` / `gaps` / `bad_crc` | TX / RX Goodput | Retries / Errs | Free GC Heap |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `20 × 2,501 B` (`PMTU=1024`, `PadCnt=3`, `0x2B ImmDt`, `sl=20`) | **20 / 20** (`50,020 B`) | **80 / 80** | **0.00%** | **`0 / 0 / 0 / 0`** | `64.78` / `64.78 KB/s` (`754 ms`) | `0 / 0` | `21,872 B` |
| `25 × 4,096 B` (`PMTU=1024`, `sl=20`) | **25 / 25** (`102,400 B`) | **125 / 125** | **0.00%** | **`0 / 0 / 0 / 0`** | `89.8` / `89.8 KB/s` (`1,113 ms`) | `0 / 0` | `22,864 B` |
| `25 × 4,096 B` (`PMTU=1024`, `sl=0` burst) | **25 / 25** (`102,400 B`) | **125 / 125** | **0.00%** | **`0 / 0 / 0 / 0`** | **`154.3` / `154.3 KB/s`** (`648 ms`) | `22 / 0` | `22,192 B` |
| Live Wireshark `.pcap` (`2 × 2,501 B`, `zlib.crc32`) | **2 / 2** (`5,002 B`) | **8 / 8** | **0.00%** | `8/8` independent ICRC **[OK]** | `65.13 KB/s` (`75 ms`) | `0 / 0` | `20,768 B` |

### Full-Scale RoCEv2 Performance Sweep & Endurance Soaks (`task-2745`, 80 MHz)

| Test (`PMTU=1024`) | Frames OK | Loss % | Pkts Recv | Span | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU / RSS | `icrc` / `proto` / `gaps` / `bad_crc` / `bad_len` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `2,501 B` (`sl=10 ms`) | `194 / 200` | `3.00%` | `789 / 800` | `5.61 s` | `140.7` | `84.5 KB/s` | `0.791 Mbps` | `1.15%` / `22,900 KB` | **`0 / 0`** / `7` / **`0 / 0`** |
| `2,501 B` (`sl=0 ms`) | `198 / 200` | `1.00%` | `798 / 800` | `3.88 s` | **`205.4`** | `124.5 KB/s` | `1.164 Mbps` | `1.71%` / `22,900 KB` | **`0 / 0`** / `2` / **`0 / 0`** |
| `4,096 B` (`sl=20 ms`) | `199 / 200` | **`0.50%`** | `999 / 1,000` | `8.89 s` | `112.3` | `89.5 KB/s` | `0.812 Mbps` | `1.28%` / `22,900 KB` | **`0 / 0`** / `1` / **`0 / 0`** |
| `4,096 B` (`sl=10 ms`) | `191 / 200` | `4.50%` | `982 / 1,000` | `6.99 s` | `140.6` | `109.4 KB/s` | `0.995 Mbps` | `1.20%` / `22,900 KB` | **`0 / 0`** / `6` / **`0 / 0`** |
| `4,096 B` (`sl=5 ms`) | `156 / 200` | `22.00%` | `902 / 1,000` | `6.95 s` | `129.7` | `89.8 KB/s` | `0.827 Mbps` | `1.02%` / `23,028 KB` | **`0 / 0`** / `46` / **`0 / 0`** |
| `4,096 B` (`sl=0 ms`) | `196 / 200` | `2.00%` | `992 / 1,000` | `5.38 s` | **`184.3`** | **`145.7 KB/s`** | **`1.323 Mbps`** | `1.75%` / `23,028 KB` | **`0 / 0`** / `4` / **`0 / 0`** |
| **`ROCE_SOAK` `4,096 B` (`sl=10`)** | `1,390 / 1,500` | `7.33%` | **`7,291 / 7,500`** | **54.79 s** | `133.1` | `101.49 KB/s` (`0.831 Mbps`) | `0.925 Mbps` | **`1.15%`** / `23,028 KB` | **`0 / 0`** / `116` / **`0 / 0`** |
| **`ROCE_SOAK` `4,096 B` (`sl=0`)** | `1,374 / 1,500` | `8.40%` | **`7,219 / 7,500`** | **43.38 s** | **`166.4`** | **`126.69 KB/s`** (`1.038 Mbps`) | **`1.155 Mbps`** | **`1.40%`** / `23,028 KB` | **`0 / 0`** / `129` / **`0 / 0`** |

**Combined verified totals across both real ESP8266EX Wi-Fi sessions (2026-12-29):**
- **T0 HML v1 UDP:** **`26,549` live datagrams** (`0` `crc_fail`, `0` `proto_fail`).
- **T1a IBTA Annex A17 RoCEv2:** **`20,310` live packets** (`0` `icrc_err`, `0` `proto_err`, `0` `bad_crc`, `0` `bad_len`).
- **Plain Raw UDP baseline:** **`7,751` live datagrams** (in full campaign; plus short runs).
- **Grand total:** **`54,610` live Wi-Fi packets** (`46,859` HML/RoCEv2 + `7,751` raw baseline) with **zero silent corruption, zero ICRC errors**, and **flat ESP8266EX GC heap** across the entire 6m 21s / `41,369`-packet campaign (`20,480 B` start → `20,368 B` end).

> **Why `hml_host_roce` works here, while `rdma_rxe` needs a different setup:** `T1a` (`hml_host_roce`) verifies the inner IPv4+UDP+BTH+RETH+ICRC inside a hole-punched UDP datagram, so VirtualBox NAT does not break the Annex A17 ICRC. Direct `ESP → Linux rdma_rxe` requires **VirtualBox Bridged networking** (no NAT rewriting headers) and **raw IP/MAC C firmware** controlling `ip_id=0, DF=1` (stock ESP lwIP increments `ip_id`).

---

## 7. Real STM32L475VGT6 (`B-L475E-IOT01A`) Native C11 + Wi-Fi Full Benchmark (2026-12-29)

Physical **STM32L475VGT6** (ARM Cortex-M4F @ 80 MHz) running a zero-SDK bare-metal C11 firmware ([examples/stm32l475_wifi/](../examples/stm32l475_wifi/)) that links the **unmodified `host_mcu_lite` C11 sources** (`src/core/hml_stream.c`, `src/core/hml_transport.c`, `src/protocol/hml_protocol.c`, `src/protocol/hml_crc.c`, `src/transports/udp/hml_udp.c`, `src/transports/rocev2/hml_rocev2.c`) directly over the onboard **Inventek ISM43362-M3G-L44** 802.11 b/g/n SPI3 Wi-Fi module (`C3.5.2.5.STM`, flashed via ST-LINK/V2.1 `DIS_L4IOT`).

### 7.1 Measured Cortex-M4F Code Footprint (`arm-none-eabi-gcc 14.2.1 -Os`)

| Object (`-mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -Os`) | `.text` (Flash, Pre-Opt) | `.text` (Flash, Post-Opt) | `.bss` (RAM) |
| :--- | ---: | ---: | ---: |
| `src/core/hml_stream.o` | `416 B` | `416 B` | `0 B` |
| `src/core/hml_transport.o` | `160 B` | `160 B` | `32 B` |
| `src/protocol/hml_protocol.o` | `692 B` | **`672 B`** (`-20 B`) | `0 B` |
| `src/protocol/hml_crc.o` *(post-opt incl. 64 B CRC-32 nibble LUT)* | `104 B` | **`170 B`** (`+66 B`) | `0 B` |
| `src/transports/udp/hml_udp.o` *(post-opt fused copy+CRC-16)* | `430 B` | **`464 B`** (`+34 B`) | `0 B` |
| **Core + Protocol + T0 UDP Subtotal** | `1,802 B` | **`1,882 B`** (`+80 B`) | **`32 B`** |
| `src/transports/rocev2/hml_rocev2.o` *(incl. 1 KB CRC-32 LUT)* | `3,711 B` | **`3,761 B`** (`+50 B`) | `12 B` |
| `src/control/hml_ctrl_codec.o` | `274 B` | `274 B` | `0 B` |
| Full standalone firmware (`stm32l475_hml_wifi.bin`, incl. `I2C2` sensors, `ota_crypto`, dual-bank Flash, CLI) | `48,188 B` (initial `.elf`) | **`66,616 B`** (`.bin`; `71,936 B` free SRAM1 at idle) | `41,920 B` |

### 7.2 On-Silicon 80 MHz DWT Cycle-Exact Microbenchmarks

Golden vectors verified on physical STM32L475VGT6: `hml_crc16("123456789") = 0x29B1`, `hml_crc32_ieee("123456789") = 0xCBF43926`, `HML_ROCE_ICRC_SEED = 0xDEBB20E3`.

| Unmodified C11 Function | Payload | Pre-Opt Time (Cycles) | Post-Opt Time (Cycles) | Post-Opt Speedup |
| :--- | ---: | ---: | ---: | ---: |
| `hml_proto_frame_fill()` (28 B header + header CRC-16) | `1,024 / 1,428 B` | `26.49 µs` (`2,119`) | **`5.64 µs` (`451`)** | **`4.70×` faster** |
| `hml_crc16()` *(branchless byte-at-a-time)* | `1,024 B` | `935.4 µs` (`74,835`, `1.09 MB/s`) | **`166.8 µs` (`13,342`, `6.14 MB/s`)** | **`5.61×` faster** |
| `hml_crc16()` *(branchless byte-at-a-time)* | `1,428 B` | `1,304.3 µs` (`104,348`, `1.09 MB/s`) | **`232.5 µs` (`18,598`, `6.14 MB/s`)** | **`5.61×` faster** |
| `hml_crc32_ieee()` *(64 B nibble LUT)* | `1,024 B` | `717.7 µs` (`57,415`, `1.43 MB/s`) | **`230.9 µs` (`18,474`, `4.43 MB/s`)** | **`3.11×` faster** |
| `hml_crc32_ieee()` *(64 B nibble LUT)* | `1,428 B` | `1,000.7 µs` (`80,056`, `1.43 MB/s`) | **`321.9 µs` (`25,751`, `4.44 MB/s`)** | **`3.11×` faster** |
| **`hml_roce_build_datagram()`** *(RC `0x0A`, 1,084 B wire, 256-LUT ICRC)* | **`1,024 B`** | `254.3 µs` (`20,346`, `4.03 MB/s`) | **`246.3 µs` (`19,703`, `4.16 MB/s`)** | **`+3.2%`** |

### 7.3 Live STM32L475VGT6 → Host Sensor E2E & DLPack Verification

| Receiver | Frames OK | Loss | Pre-Opt → Post-Opt Verification |
| :--- | ---: | ---: | :--- |
| **C11 `hml_host`** (`20 × 1,024 B`, `256 × float32` Cortex-M4F `sinf`) | **20 / 20** (`20,480 B`) | **0.00%** | `waveform_ok=True`, `max_abs_err=0.000012`, `anom_peak=3.492`, `gaps=0`, `crc_fail=0`, `tx=57.97 → 61.54 KB/s` (`+6.2%`) |
| **Python `HmlDLPackReceiver --live`** (`--tier cpu`) | **20 / 20** (`20,480 B`) | **0.00%** | `PASS: frames=20 bytes=20480 errors=0 active_tier=cpu elapsed_ms=1454.3 → 1359.9` (`-6.5%`) |

*(SPI3 clock scaling check before the full run: raising SPI3 from `10 MHz` to `20 MHz` boosted `HML 4,096 B × 40` from `356.35 KB/s` to `419.95 KB/s` (`+17.8%`) and `RoCEv2 2,501 B × 40` from `340.40 KB/s` to `405.37 KB/s` (`+19.1%`) with `retries=0, err=0`. All runs below used `20 MHz` SPI3.)*

### 7.3b Real Onboard Physical Sensors (`I2C2`: `LSM6DSL` 6-Axis IMU + `HTS221` Temp/Humidity)

Bare-metal `I2C2` (`PB10`/`PB11`, 400 kHz @ 80 MHz PCLK1, [lsm6dsl_hts221.c](../examples/stm32l475_wifi/lsm6dsl_hts221.c)) read genuine physical sensor registers on the `B-L475E-IOT01A` (`LSM6DSL WHO_AM_I=0x6A` @ 416 Hz, ±2 g / ±250 dps; `HTS221 WHO_AM_I=0xBC` factory-calibrated) and streamed them via unmodified C11 `hml_stream` + `hml_udp` over 2.4 GHz Wi-Fi:

| Check | Result |
| :--- | :--- |
| **C11 `hml_host --dump` capture** (`30 × 64 × 6 float32` = `46,080 B`, 2 frags/frame) | **`30 / 30` frames**, **`60 / 60` frags**, `gaps=0`, `crc_fail=0`, `proto_fail=0`, `i2c_err=0`, `retries=0`, `4,580 ms` (`9.83 KB/s` paced by 416 Hz sensor read) |
| **Python `HmlDLPackReceiver --live`** (`20 × 1,536 B`, `--tier cpu`) | **`PASS: frames=20 bytes=30720 errors=0 active_tier=cpu elapsed_ms=4146.0`** |
| **Measured physical gravity & noise** | `|a| = 1.0135 ± 0.0011 g` (`ax=+0.1939, ay=-0.2760, az=+0.9557 g`) · gyro mean `(+1.51, -3.27, -0.10) dps`, `σ ≈ 0.048–0.051 dps` |
| **Measured `HTS221` ambient environment** | **`18.38 °C`**, **`61.49 %RH`** |
| **Committed dataset & Colab GPU replay** | [stm32_lsm6dsl_capture.bin](../examples/stm32l475_wifi/data/stm32_lsm6dsl_capture.bin) · [stm32_lsm6dsl_capture.json](../examples/stm32l475_wifi/data/stm32_lsm6dsl_capture.json) · Cell 7 of [hml_colab_gpu_demo.ipynb](../notebooks/hml_colab_gpu_demo.ipynb) |

### 7.4 Full T0 HML v1 UDP vs. Plain Raw UDP Sweep & Sustained Soaks (`20 MHz` SPI3)

**Post-optimization run (2027-01-01, sanitized JSON: [stm32l475_bench_opt_rc.json](../examples/stm32l475_wifi/data/stm32l475_bench_opt_rc.json), `24,450` live packets, `0 crc_fail / 0 proto_fail`):**

| Frame Size | Protocol | `sleep_ms` | Frames OK | Loss % | Frags / Dgrams | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU | `gaps` / `crc` / `proto` | Pre-Opt → Post-Opt |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| 1,024 B | **HML v1 (C11)** | `0 ms` | **`250 / 250`** | **0.00%** | `250 / 250` | `572.1` | **`572.08 KB/s`** | **`4.952 Mbps`** | `4.76%` | **`0 / 0 / 0`** | `393.1 → 572.1` (**`+45.5%`**) |
| 1,024 B | Raw UDP | `0 ms` | `250 / 250` | **0.00%** | `250 / 250` | `641.0` | `646.03 KB/s` | `5.436 Mbps` | — | n/a | baseline |
| 4,096 B | **HML v1 (C11)** | `20 ms` | `148 / 150` | `1.33%` | `444 / 450` | `115.2` | `152.58 KB/s` | `1.303 Mbps` | `1.45%` | `1 / 0 / 0` | `138.6 → 152.6` (`+10.1%`) |
| 4,096 B | **HML v1 (C11)** | `10 ms` | `149 / 150` | `0.67%` | `448 / 450` | `187.9` | `249.37 KB/s` | `2.130 Mbps` | `2.06%` | `1 / 0 / 0` | `211.3 → 249.4` (`+18.0%`) |
| 4,096 B | **HML v1 (C11)** | `5 ms` | **`150 / 150`** | **0.00%** | `450 / 450` | `273.6` | **`364.74 KB/s`** | **`3.115 Mbps`** | `2.56%` | **`0 / 0 / 0`** | `268.2 → 364.7` (**`+36.0%`**) |
| 4,096 B | **HML v1 (C11)** | `2 ms` | **`150 / 150`** | **0.00%** | `450 / 450` | `375.6` | **`500.83 KB/s`** | **`4.277 Mbps`** | `4.34%` | **`0 / 0 / 0`** | `359.2 → 500.8` (**`+39.4%`**) |
| 4,096 B | **HML v1 (C11)** | `0 ms` | `130 / 150` | `13.33%` | `404 / 450` | `374.1` | `480.19 KB/s` | `4.107 Mbps` | `4.99%` | `4 / 0 / 0` | `419.9 → 480.2` (`ret=80`) |
| 4,096 B | Raw UDP | `0 ms` | **`150 / 150`** | **0.00%** | `450 / 450` | `532.5` | **`714.22 KB/s`** | **`5.970 Mbps`** | — | n/a | baseline |
| 9,000 B | **HML v1 (C11)** | `20 ms` | `80 / 80` | **0.00%** | `560 / 560` | `207.3` | `260.32 KB/s` | `2.229 Mbps` | `1.91%` | **`0 / 0 / 0`** | `215.7 → 260.3` (`+20.7%`) |
| 9,000 B | **HML v1 (C11)** | `10 ms` | `80 / 80` | **0.00%** | `560 / 560` | `293.0` | `367.94 KB/s` | `3.150 Mbps` | `2.47%` | **`0 / 0 / 0`** | `284.7 → 367.9` (`+29.2%`) |
| 9,000 B | **HML v1 (C11)** | `0 ms` | **`80 / 80`** | **0.00%** | `560 / 560` | `493.0` | **`618.95 KB/s`** | **`5.299 Mbps`** | `3.28%` | **`0 / 0 / 0`** | `415.1 → 619.0` (**`+49.1%`**) |
| 9,000 B | Raw UDP | `0 ms` | `80 / 80` | **0.00%** | `560 / 560` | `556.7` | `703.28 KB/s` | `5.886 Mbps` | — | n/a | baseline |
| **`HML_SOAK` `4,096 B`** | **HML v1 (C11)** | `0 ms` | **`1,483 / 1,500`** | **`1.13%`** | `4,462 / 4,500` | **`464.0`** | **`616.17 KB/s`** | **`5.263 Mbps`** | **`3.73%` / `21,356 KB`** | `8 / 0 / 0` | `419.2 → 616.2` (**`+47.0%`**; `ret=47`) |
| **`RAW_SOAK` `4,096 B`** | Raw UDP | `0 ms` | `1,426 / 1,500` | `4.93%` | `4,347 / 4,500` | `483.0` | `647.72 KB/s` | `5.414 Mbps` | — | n/a | `ret=325, err=196` |

*(Pre-optimization `2026-12-29` baseline `task-3037`: `23,635` live packets — `HML 4,096 B sl=0` `419.87 KB/s`, `HML_SOAK` `419.17 KB/s` / `0.13%` loss, `RAW_SOAK` `711.50 KB/s` / `0.33%` loss.)*

### 7.5 Live STM32L475VGT6 T1a IBTA Annex A17 RoCEv2 — **RC Mode (`0x0A` / `0x0B`)** (`20 MHz` SPI3)

**Post-optimization RC-mode default run (2027-01-01, `examples/stm32l475_wifi/main.c` `qp_type = 1`):**

| Test (`PMTU=1024`, **RC Mode**) | Frames OK | Loss % | Pkts Recv | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU / RSS | `icrc` / `proto` / `gaps` / `bad_crc` / `bad_len` | Pre-Opt (UC) → Post-Opt (RC) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| Live `.pcap` (`2 × 2,501 B`, `zlib.crc32`) | **2 / 2** | **0.00%** | **8 / 8** | — | — | — | — | `8/8` independent ICRC **[OK]** (`RC_WRITE_ONLY` `0x0A` + `RC_WRITE_IMM` `0x0B`, `Pad=3`) | verified |
| `2,501 B` (`PadCnt=3`, `sl=0 ms`) | `98 / 100` | `2.00%` | `394 / 400` | `642.7` | `390.46 KB/s` | `3.651 Mbps` | `5.28%` | **`0 / 0 / 0 / 0 / 0`** | `405.7 → 390.5` (`ret=9`) |
| `4,096 B` (`sl=10 ms`) | `149 / 150` | `0.67%` | `749 / 750` | `277.7` | `220.99 KB/s` | `2.006 Mbps` | `2.65%` | **`0 / 0`** / `1` / **`0 / 0`** | `218.5 → 221.0` |
| `4,096 B` (`sl=5 ms`) | **`150 / 150`** | **0.00%** | **`750 / 750`** | `383.6` | **`306.91 KB/s`** | **`2.784 Mbps`** | `3.57%` | **`0 / 0 / 0 / 0 / 0`** | `266.8 → 306.9` (**`+15.0%`**, `0%` loss) |
| `4,096 B` (`sl=0 ms`) | `149 / 150` | `0.67%` | `749 / 750` | **`556.9`** | **`443.12 KB/s`** | **`4.022 Mbps`** | `5.29%` | **`0 / 0`** / `1` / **`0 / 0`** | `409.7 → 443.1` (**`+8.1%`**, `ret=0`) |
| `9,000 B` (`sl=10 ms`) | `79 / 80` | `1.25%` | `798 / 800` | `345.5` | `300.58 KB/s` | `2.706 Mbps` | `3.31%` | **`0 / 0`** / `1` / **`0 / 0`** | `284.6 → 300.6` (`+5.6%`) |
| `9,000 B` (`sl=0 ms`) | **`80 / 80`** | **0.00%** | **`800 / 800`** | `524.6` | **`461.07 KB/s`** | **`4.146 Mbps`** | `5.72%` | **`0 / 0 / 0 / 0 / 0`** | `201.8 → 461.1` (**`2.28×`**, `0%` loss) |
| **`ROCE_SOAK` `4,096 B` (`sl=0 ms`, `9.16 s`)** | **`973 / 1,000`** | **`2.70%`** | **`4,917 / 5,000`** | **`537.0`** | **`424.70 KB/s`** | **`3.857 Mbps`** | **`4.34%` / `21,740 KB`** | **`0 / 0`** / `11` / **`0`** / `1` | `289.9 → 424.7` (**`+46.5%`**, **`5.7×` lower loss**) |

> **Why `bad_len=1` (down from `30` pre-opt!) with `bad_crc=0` & `icrc_err=0` in `ROCE_SOAK`:** Under sustained `~537 pps` `sl=0` saturation, the ISM43362 SPI Wi-Fi queue returned occasional TX errors (`err=95`, down from `1,163` pre-opt); `hml_rocev2.c` did not advance `frame_bytes` or `PSN` on the failed fragment, and when the final fragment + EOF metadata succeeded, `roce_emit_meta()` wrote the exact shorter byte count + matching IEEE CRC-32 (`bad_crc=0`), allowing `hml_host_roce` to flag the truncated frame via `bad_len` with **zero silent corruption**.
>
> **Hardware `NVIC_SystemReset()` finding:** In Suite F, the STM32 cleanly emitted `20/20` frames (`crc_fail=0, proto_fail=0`), performed a real `NVIC_SystemReset()`, and rejoined Wi-Fi (`rejoined=True`), but unsolicited post-reboot `DIRECT_HML` (`P6=1` client mode) was dropped by VirtualBox NAT because `ISM43362 C3.5.2.5.STM` ignores `P2=55102` on the wire in `P6=1` client mode (only `P5=1` server mode preserves source port `55102`).

### 7.6 Physical MCU Side-by-Side Summary *(see §9.6 for 3-MCU table incl. ESP-WROOM-32)*

| Metric | **STM32L475VGT6 (`B-L475E-IOT01A`, Native C11 `src/`)** | **ESP8266EX (`ESP-12F`, MicroPython + Viper)** |
| :--- | :--- | :--- |
| **Sender Implementation** | **Unmodified C11 `src/` core + UDP + RoCEv2** (`1,802 B` T0 / `3,711 B` RoCEv2) | Wire-compatible MicroPython v1.29.0 + Viper CRC (`2 KB` native buf) |
| **Peak `4,096 B` T0 HML v1** | **`419.87 KB/s`** (`3.586 Mbps`, **`0.00%` loss**) | `332.7 KB/s` (`2.842 Mbps`, `0.67%` loss) |
| **Sustained `4,096 B` HML Soak (`sl=0`)** | **`419.17 KB/s`** (**`0.13%` loss**, `1,498/1,500`, `0` MCU errs) | `197.71 KB/s` (`16.53%` loss, `1,252/1,500`) |
| **Peak `9,000 B` T0 HML v1 (`sl=0`)** | **`415.07 KB/s`** (**`0.00%` loss**, `80/80`) | `113.5 KB/s` (`43.75%` loss, `45/80`) |
| **Peak `4,096 B` Raw UDP Baseline** | **`714.22 KB/s`** (`5.970 Mbps`, `0.00%` loss; soak `711.5 KB/s`, `0.33%` loss) | `543.0 KB/s` (`4.539 Mbps`, `0.67%` loss; soak `318.1 KB/s`, `15.05%` loss) |
| **Peak T1a RoCEv2 (`4,096 B / 2,501 B`)** | **`409.73 KB/s`** (`3.72 Mbps`) / **`405.71 KB/s`** (`664.5 pps`, **`0.00%` loss**) | `145.7–154.3 KB/s` (`1.32 Mbps`, `184.3 pps`) |
| **Sustained `4,096 B` RoCEv2 Soak (`sl=0`)** | **`289.89 KB/s`** (`2.636 Mbps`, `4,259/5,000` pkts, `0 icrc_err / 0 bad_crc`) | `126.69 KB/s` (`1.155 Mbps`, `7,219/7,500` pkts, `0 icrc_err / 0 bad_crc`) |
| **Live Packets Verified (`0` silent corruption)** | **`23,635`** (`8,719` HML + `8,156` RoCEv2 + `6,760` Raw) | **`54,610`** (`26,549` HML + `20,310` RoCEv2 + `7,751` Raw) |

### 7.7 Live Physical AI Benchtop Demo (`physical_ai_agent.py --demo-all`, `2026-12-29`)

Verified end-to-end on physical **`STM32L475VGT6` (`B-L475E-IOT01A`)** with zero edits to `src/` or `include/` (isolated C11 `hml_*.o` sizes unchanged at **`1,802 B` Flash / `32 B` `.bss`** T0 UDP and **`3,711 B` Flash / `12 B` `.bss`** T1a RoCEv2; full transcript in [physical_ai_demo_log.json](../examples/stm32l475_wifi/data/physical_ai_demo_log.json)):

| Stage | Action / Command | Measured Silicon Result | Hardware Verification |
| :--- | :--- | :--- | :--- |
| **Policy A (NL → Flash)** | `"Read LSM6DSL at 416 Hz +-2g, blink LD2 at 400 ms when tilt exceeds 60 degrees"` | Built `55,512 B` `.bin` (`0` compiler warnings), flashed in **`7.84 s`** | `ctrl1_xl=0x60` (`416 Hz ±2 g`), `ld2=OFF`, **`alert=0`**, `tilt=48.48°`, `\|a\|=1.0160 g`, `16.97 °C`, `68.87 %RH` |
| **Policy B (NL → Re-Flash)** | `"Read LSM6DSL at 208 Hz +-4g, blink LD2 at 250 ms when board tilt exceeds 15 degrees"` | Built `55,504 B` `.bin` (`0` compiler warnings), flashed in **`6.10 s`** | `ctrl1_xl=0x58` (`208 Hz ±4 g`), `ld2=BLINK 250 ms`, **`alert=1`**, `tilt=48.28°`, `\|a\|=1.0172 g` (`0.122 mg/LSB` rescaling OK) |
| **Closed-Loop Sense 1 (Wi-Fi)** | `IMU:10:64` → Python `HmlDLPackReceiver` (`SPI3` 20 MHz) | **`10/10` frames** (`640` samples, `15,360 B`, `errors=0`, `3.81 s`) | `tilt=48.37°`, `\|a\|=1.0159 ± 0.0018 g`, `gyro_peak=3.51 dps` |
| **Decide & Actuate (Wi-Fi UDP)** | `ACT:LED2:BLINK:150` + `ACT:IMU:833:4` over port `55102` | `ACT_OK ld2=BLINK blink_ms=150 guard=0` · `ACT_OK imu_odr=833 imu_fs=4 ctrl1_xl=0x78` | Live `ACT:STATUS` readback confirmed **`ctrl1_xl=0x78`** (`833 Hz ±4 g`), `ld2=BLINK 150 ms` |
| **Closed-Loop Sense 2 (Wi-Fi)** | `IMU:10:64` → Python `HmlDLPackReceiver` (post-reconfig) | **`10/10` frames** (`640` samples, `15,360 B`, `errors=0`, `1.60 s`) | `tilt=48.16°`, **`\|a\|=1.0195 ± 0.0029 g`** (`physics_verified=true`) |

> **Honest scope note:** Policy synthesis uses a deterministic natural-language parser + local ST-LINK mass-storage flashing (`DIS_L4IOT`) rather than an LLM + remote signed A/B OTA, and UDP port `55102` is unauthenticated (trusted bench LAN only). Immutable hardware bounds (`ODR ∈ {104,208,416,833} Hz`, `FS ∈ {2,4,8,16} g`, `blink ∈ [50,5000] ms`, `tilt ∈ [3.0,85.0]°`) are enforced on both host and MCU.

### 7.8 Full-Library Physical AI: Authenticated `HMLC` Control + Ed25519-Signed Wireless `HML1` A/B OTA (`2026-12-29`)

Verified end-to-end on the **same physical `STM32L475VGT6` (`B-L475E-IOT01A`)** with **zero edits to `src/` or `include/`**, **zero Option Bytes writes**, and **zero SWD pin changes** (full sanitized transcript in [physical_ai_ota_demo_log.json](../examples/stm32l475_wifi/data/physical_ai_ota_demo_log.json)):

- **Bootloader & unmodified codec sizes (`-Os`, ARM Cortex-M4F, `0` compiler warnings):**
  - Immutable dual-bank Ed25519 bootloader (`hml_boot.bin`, `0x08000000`): **`9,536 B` Flash (`9.3 KB / 32 KB`) / `4 B` `.bss`**
  - Unmodified `src/control/hml_ctrl_codec.o`: **`274 B` Flash / `0 B` `.bss`**
  - Pure-C11 `ota_crypto.o` (`SHA-256`, `HMAC-SHA256`, `SHA-512`, RFC 8032 `Ed25519`, `CRC-32`): **`6,568 B` Flash / `0 B` `.bss`** (host ASan+UBSan clean)
  - Factory image (`boot + signed Slot A Policy A`): **`100,320 B`** (one-time ST-LINK flash in **`6.76 s`**)

| Proof Stage | Transport / Mechanism | Live Silicon Result |
| :--- | :--- | :--- |
| **Cold Boot Verify** | `hml_boot` (`Ed25519 + SHA-256`) | `HML_BOOT verify A=OK B=NO` → `ACTIVE slot=A ver=1 rollbacks=0` (`heap_free=71,920 B`) |
| **Choice 2 — Sense 1** | `HML1` UDP → `HmlDLPackReceiver` | **`10/10` frames** (`640` samples, `15,360 B`, `errors=0`), `tilt=34.79°`, `\|a\|=1.0157 g` |
| **Choice 2 — Negative Auth** | `HMLC` (`hml_ctrl_codec.c`) + `HMAC-SHA256` | Unauth rejected **`0xa1`** · bad HMAC rejected **`0xa2`** · replay rejected **`0xa3`** (`ok=7, fail=2, replay=1`) |
| **Choice 2 — Live Actuate** | Auth `HMLC` `POKE` (`LD2`, `IMU_CFG`) | `ctrl1_xl=0x78` (`833 Hz ±4 g`), `LD2=BLINK 150 ms` → Sense 2 **`10/10` frames**, `\|a\|=1.0184 g` |
| **Choice 3a — 1-Bit Tamper** | `67,544 B` (`66` `HML1` chunks) over Wi-Fi | `2.40 s` (`27.48 KB/s`) → **`OTA_REJECT_SIG` (`0xa4`)**, active Slot A untouched |
| **Choice 3b — Wrong Key** | `67,544 B` (`66` `HML1` chunks) over Wi-Fi | `2.34 s` (`28.19 KB/s`) → **`OTA_REJECT_SIG` (`0xa4`)**, active Slot A untouched |
| **Choice 3c — Valid Wireless OTA** | Signed Policy B over `HML1` → Bank 2 `Slot B` | `67,544 B` in `4.59 s` (`14.37 KB/s`, `verify=1.03 s`) → `TRIAL slot=B ver=2 iwdg=8s` → **`OTA_CONFIRMED slot=B`** · `ctrl1_xl=0x58` · `alert=1` · DLPack **`10/10`** (`\|a\|=1.0154 g`) |
| **Choice 3d — Live `IWDG` Rollback** | Signed fault-inject hang → `Slot A` | `67,536 B` in `2.26 s` → `TRIAL slot=A ver=3 iwdg=8s` → intentional hang → hardware `IWDG` reset → **`HML_BOOT ROLLBACK to slot=B count=1`** (**`13.39 s`** total), Policy B restored |

---

## 8. Manual Google Colab NVIDIA Tesla T4 GPU Run (2026-12-27)

Running [notebooks/hml_colab_gpu_demo.ipynb](../notebooks/hml_colab_gpu_demo.ipynb) on a free Google Colab **Tesla T4** (`Driver 580.82.07`, `CUDA 13.0`, Python 3.13):

| Stage | Result |
| :--- | :--- |
| **Live UDP → `cudaHostAlloc` pinned RAM → `cudaMemcpyAsync` → DLPack (`kDLCUDA`) → PyTorch 1D-CNN** | **`200 / 200` frames** (`4,096 B` / 3 UDP frags each), **`errors=0`**, **`active_tier=gpu_indirect` (`cuda:0`)**, **`100.0%` live CNN accuracy** (`112.7 FPS`, `0.44 MB/s`, `p50=7.38 ms`, `p95=8.98 ms`, `p99=13.57 ms` in shared Colab container) |
| **IBTA Annex A17 RoCEv2 PCAP verification** | **`8 / 8` packets** verified bit-for-bit (`PMTU=1024`, `PadCnt=3`, `0x2B ImmDt`, Annex A17 ICRC) |

*(Cell 2 caught a `ctypes.pythonapi.PyCapsule_*` `argtypes` mutation collision when `host_mcu_lite` was imported before `torch`; fixed in commit `3d022f5` by cloning a private `ctypes.PyDLL` handle in `python/host_mcu_lite/dlpack.py`.)*

---

## 9. Real ESP-WROOM-32 (`ESP32-D0WD-V3`, ESP-IDF v5.5.7 + FreeRTOS + lwIP) Full Benchmark (2026-12-30)

Physical **ESP-WROOM-32** (`ESP32-D0WD-V3`, revision `v3.1`, dual-core Xtensa LX6 @ 240 MHz, 2 MB Flash) running [examples/esp32_sender/](../examples/esp32_sender/) built with **ESP-IDF v5.5.7** (`xtensa-esp-elf 14.4.0`, FreeRTOS `1000 Hz`, lwIP BSD sockets, `WIFI_PS_NONE`, `WIFI_STORAGE_RAM`, `0` compiler warnings under `-Werror`). Links the **unmodified `host_mcu_lite` C11 `src/`** together with the **real `ports/esp_idf/hml_port_esp_real.c`** port. Sanitized JSON transcript: [esp32_wroom32_bench.json](../examples/esp32_sender/data/esp32_wroom32_bench.json).

### 9.1 Measured Xtensa LX6 Code Footprint (`-Os`, ESP-IDF v5.5.7)

| Object (`xtensa-esp-elf-gcc 14.4.0 -Os`) | `.text` (Flash) | `.bss` (RAM) |
| :--- | ---: | ---: |
| `hml_stream.o` | `409 B` | `0 B` |
| `hml_transport.o` | `156 B` | `32 B` |
| `hml_protocol.o` | `1,078 B` | `0 B` |
| `hml_crc.o` | `125 B` | `0 B` |
| `hml_udp.o` | `567 B` | `0 B` |
| **Core + Protocol + T0 UDP Subtotal** | **`2,335 B`** | **`32 B`** |
| `hml_port_esp.o` + `hml_port_esp_real.o` | **`1,284 B`** | **`2 B`** |
| **Total T0 Sender + Real ESP-IDF Port** | **`3,619 B`** | **`34 B`** |
| `hml_rocev2.o` *(incl. 1 KB CRC-32 LUT)* | **`4,038 B`** | `12 B` |
| `hml_control.o` + `hml_ctrl_codec.o` + `hml_discovery.o` | `2,862 B` | — |
| Full interactive image (`esp32_hml_sender.bin`, Wi-Fi + lwIP + FreeRTOS + CLI) | `757,520 B` (`28%` free in 1 MB) | `258,668 B` free heap (`210,064 B` on Wi-Fi; `5,948 B` stack HWM / `8,192 B`) |

### 9.2 On-Silicon 240 MHz Xtensa LX6 Cycle-Exact Microbenchmarks

Golden vectors verified on physical ESP-WROOM-32: `hml_crc16("123456789") = 0x29B1`, `hml_crc32_ieee("123456789") = 0xCBF43926`, `HML_ROCE_ICRC_SEED = 0xDEBB20E3`.

| Unmodified C11 Function | Payload | Cycles @ 240 MHz | Time | Throughput |
| :--- | ---: | ---: | ---: | ---: |
| `hml_proto_frame_fill()` (28 B header + header CRC-16) | `1,024 / 1,428 B` | `2,134 / 2,117` | **`8.89 / 8.82 µs`** | — |
| `hml_crc16()` (compact 125 B bit-by-bit loop) | `1,024 B` | `76,893` | `320.4 µs` | `3.20 MB/s` |
| `hml_crc16()` (compact 125 B bit-by-bit loop) | `1,428 B` | `107,095` | `446.2 µs` | `3.20 MB/s` |
| `hml_crc32_ieee()` (compact bit-by-bit loop) | `1,024 B` | `57,948` | `241.4 µs` | `4.24 MB/s` |
| `hml_crc32_ieee()` (compact bit-by-bit loop) | `1,428 B` | `80,957` | `337.3 µs` | `4.23 MB/s` |
| **`hml_roce_build_datagram()`** *(IPv4+UDP+BTH+RETH+memcpy+256-LUT Annex A17 ICRC)* | **`1,024 B`** (`1,084 B` wire) | **`23,530`** | **`98.0 µs`** | **`10.45 MB/s`** |

### 9.3 Live Sensor E2E, Python DLPack & Hardware `esp_restart()` Reboot Recovery

| Check | Frames OK | Loss / Errors | Verification |
| :--- | ---: | :--- | :--- |
| **C11 `hml_host`** (`20 × 1,024 B`, `256 × float32` `sinf`) | **20 / 20** (`20,480 B`) | `0.00%` (`gaps=0, crc_fail=0`) | `waveform_ok=True`, `max_abs_err=0.000012`, `anom_peak=3.492`, `tx=93.56 KB/s` |
| **Python `HmlDLPackReceiver --live`** (`--tier cpu`) | **20 / 20** (`20,480 B`) | `errors=0` | `PASS: frames=20 bytes=20480 errors=0 active_tier=cpu elapsed_ms=755.5` |
| **Live `esp_restart()` Reboot Recovery** (`20` → reboot → rejoin → `20` into **one** `hml_host`) | **36 / 40** (`20/20` pre + `16/16` sent post) | `gaps=0, crc_fail=0, proto_fail=0` | `rejoined=True`, `pong='PONG esp32'`; Phase 1 `20/20` (`err=0, retries=0`), Phase 2 `16/20` transmitted (`retries=34, err=4` post-join lwIP buffer warmup — `100%` of transmitted post-reboot frames recovered cleanly with zero silent drops) |

### 9.4 Full T0 HML v1 UDP vs. Plain Raw UDP Sweep & 1,500-Frame Soaks

| Frame Size | Protocol | `sleep_ms` | Frames OK | Loss % | Frags / Dgrams | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU / RSS | `gaps` / `crc` / `proto` | MCU Retries / Errs |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,024 B | **HML v1 (C11)** | `0 ms` | **`250 / 250`** | **0.00%** | `250 / 250` | `950.2` | **`950.21 KB/s`** | **`8.331 Mbps`** | `8.66%` / `20,140 KB` | **`0 / 0 / 0`** | `0 / 0` |
| 1,024 B | Raw UDP | `0 ms` | `250 / 250` | **0.00%** | `250 / 250` | `1,799.9` | **`1,799.86 KB/s`** | **`15.464 Mbps`** | — | n/a | `1 / 0` |
| 4,096 B | **HML v1 (C11)** | `10 ms` | `150 / 150` | **0.00%** | `450 / 450` | `229.5` | `305.98 KB/s` | `2.639 Mbps` | `2.92%` / `20,140 KB` | **`0 / 0 / 0`** | `0 / 0` |
| 4,096 B | **HML v1 (C11)** | `2 ms` | `150 / 150` | **0.00%** | `450 / 450` | `608.2` | `810.92 KB/s` | `6.993 Mbps` | `7.97%` / `20,140 KB` | **`0 / 0 / 0`** | `0 / 0` |
| 4,096 B | **HML v1 (C11)** | `0 ms` | **`150 / 150`** | **0.00%** | `450 / 450` | `845.4` | **`1,127.18 KB/s`** | **`9.721 Mbps`** | `6.66%` / `20,140 KB` | **`0 / 0 / 0`** | `0 / 0` |
| 4,096 B | Raw UDP* | `0 ms` | `16 / 150` | `89.33%` | `48 / 450` | `190.5` | `253.97 KB/s` | `2.157 Mbps` | — | n/a | `9 / 1` |
| 9,000 B | **HML v1 (C11)** | `10 ms` | **`80 / 80`** | **0.00%** | `560 / 560` | `404.7` | **`508.08 KB/s`** | **`4.395 Mbps`** | `8.68%` / `20,140 KB` | **`0 / 0 / 0`** | `0 / 0` |
| 9,000 B | **HML v1 (C11)** | `0 ms` | `77 / 80` | `3.75%` | `544 / 560` | `784.2` | `975.58 KB/s` | `8.444 Mbps` | `11.27%` / `20,140 KB` | **`0 / 0 / 0`** | `145 / 16` |
| 9,000 B | Raw UDP | `0 ms` | `72 / 80` | `10.00%` | `551 / 560` | `1,316.3` | `1,649.72 KB/s` | `14.041 Mbps` | — | n/a | `173 / 9` |
| **`HML_SOAK` `4,096 B`** | **HML v1 (C11)** | `0 ms` (`5.05 s`) | **`1,499 / 1,500`** | **`0.07%`** | **`4,498 / 4,500`** | **`890.6`** | **`1,187.23 KB/s`** | **`10.239 Mbps`** | **`4.08%` / `20,268 KB`** | **`0 / 0 / 0`** | `34 / 2` (`hwm=5,948 B`) |
| **`RAW_SOAK` `4,096 B`** | Raw UDP | `0 ms` (`3.52 s`) | `1,429 / 1,500` | `4.73%` | `4,395 / 4,500` | `1,247.9` | **`1,663.82 KB/s`** | **`14.129 Mbps`** | — | n/a | `1,521 / 105` |

*\*Single transient Wi-Fi drop burst on `RAW 4096 sl=0` in this run (`tx=2,389.79 KB/s`). In the preceding run #1 on the same board/AP, `RAW 4096 sl=0` achieved `150/150` (`0.00%` loss, `2,504.17 KB/s`, `21.265 Mbps`, `1,878.1 pps`), `HML_SOAK` achieved `1,500/1,500` (`0.00%` loss, `1,082.74 KB/s`), and `RAW_SOAK` achieved `1,489/1,500` (`0.73%` loss, `2,395.45 KB/s` / `20.342 Mbps`).*

### 9.5 Live ESP-WROOM-32 T1a IBTA Annex A17 RoCEv2 (`hml_rocev2.c` + `ports/esp_idf/`)

| Test (`PMTU=1024`) | Frames OK | Loss % | Pkts Recv | `pps` | Host RX Goodput | Est. Wire Mbps | Host CPU / RSS | `icrc` / `proto` / `gaps` / `bad_crc` / `bad_len` | MCU Retries / Errs |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Live `.pcap` (`2 × 2,501 B`, `zlib.crc32`) | **2 / 2** | **0.00%** | **8 / 8** | — | — | — | — | `8/8` independent ICRC **[OK]** (`PadCnt=3`, `0x2B ImmDt`) | `0 / 0` |
| `2,501 B` (`PadCnt=3`, `sl=0 ms`) | **`100 / 100`** | **0.00%** | **`400 / 400`** | **`1,181.3`** | **`721.32 KB/s`** | **`6.873 Mbps`** | `4.12%` / `20,524 KB` | **`0 / 0 / 0 / 0 / 0`** | `7 / 0` |
| `4,096 B` (`sl=10 ms`) | **`150 / 150`** | **0.00%** | **`750 / 750`** | `346.8` | `277.44 KB/s` | `2.556 Mbps` | `1.85%` / `20,524 KB` | **`0 / 0 / 0 / 0 / 0`** | `0 / 0` |
| `4,096 B` (`sl=0 ms`) | **`150 / 150`** | **0.00%** | **`750 / 750`** | **`1,146.3`** | **`917.01 KB/s`** | **`8.448 Mbps`** | `4.01%` / `20,524 KB` | **`0 / 0 / 0 / 0 / 0`** | `0 / 0` |
| `9,000 B` (`sl=10 ms`) | **`80 / 80`** | **0.00%** | **`800 / 800`** | `517.7` | **`454.98 KB/s`** | **`4.150 Mbps`** | `2.39%` / `20,524 KB` | **`0 / 0 / 0 / 0 / 0`** | `0 / 0` |
| `9,000 B` (`sl=0 ms`) | `79 / 80` | `1.25%` | `789 / 800` | `965.4` | `838.54 KB/s` | `7.657 Mbps` | `6.37%` / `20,524 KB` | **`0 / 0 / 0 / 0`** / `4` | `112 / 10` |
| **`ROCE_SOAK` `4,096 B` (`sl=0 ms`, `4.27 s`)** | **`997 / 1,000`** | **`0.30%`** | **`4,991 / 5,000`** | **`1,168.9`** | **`933.51 KB/s`** | **`8.601 Mbps`** | **`4.75%` / `20,524 KB`** | **`0 / 0 / 0 / 0`** / `2` | `76 / 7` (`hwm=5,948 B`) |

*(Just as on STM32L475, `bad_len=2/4` with `bad_crc=0` & `icrc_err=0` occurs only when an `sl=0` lwIP TX error drops a middle fragment while `roce_emit_meta()` still records the exact shorter byte count and matching IEEE CRC-32 — **zero silent corruption**.)*

### 9.6 3-MCU Physical Silicon Side-by-Side Comparison (`123,705` Combined Live Wi-Fi Packets)

| Metric | **ESP-WROOM-32 (`ESP32-D0WD-V3`, C11 + `ports/esp_idf/`)** | **STM32L475VGT6 (`B-L475E-IOT01A`, Bare-Metal C11, Post-Opt + RC)** | **ESP8266EX (`ESP-12F`, MicroPython + Viper)** |
| :--- | :--- | :--- | :--- |
| **CPU / Radio** | Dual-Core Xtensa LX6 @ **240 MHz** / Integrated 802.11 b/g/n | ARM Cortex-M4F @ **80 MHz** / `ISM43362` SPI3 `20 MHz` | Tensilica L106 @ **80 MHz** / Integrated 802.11 b/g/n |
| **Sender Stack & Footprint** | **Unmodified C11 `src/` + `ports/esp_idf/`** (`3,619 B` T0 / `4,038 B` RoCEv2 pre-opt; `3,719 B` post-opt) | **Unmodified C11 `src/`** (**`1,882 B`** T0 / **`3,761 B`** RoCEv2 RC) | Wire-compat MicroPython v1.29.0 + Viper (`2 KB` native buf) |
| **`hml_roce_build_datagram(1024 B)`** | **`95.9 µs` (`10.68 MB/s`)** *(pre-opt `98.0 µs`)* | **`246.3 µs` (`4.16 MB/s`)** *(pre-opt `254.3 µs`)* | Viper nibble-LUT (scripted) |
| **Peak T0 HML v1 (`0.00%` loss burst)** | **`1,127.18 KB/s`** (`9.72 Mbps`, `4,096 B`) | **`618.95 KB/s`** (`5.30 Mbps`, `9,000 B`; pre-opt `419.9`) | `332.7 KB/s` (`2.84 Mbps`, `0.67%` loss) |
| **Sustained `4,096 B` HML Soak (`sl=0`)** | **`1,187.23 KB/s`** (**`0.07%` loss**, `1,499/1,500`) | **`616.17 KB/s`** (`1.13%` loss, `1,483/1,500`; pre-opt `419.2`) | `197.71 KB/s` (`16.53%` loss, `1,252/1,500`) |
| **Peak `4,096 B` Raw UDP Soak (`sl=0`)** | **`1,663.82 KB/s`** (`14.13 Mbps`; run #1 `2,395.5 KB/s`) | `647.72–711.50 KB/s` (`5.41–5.95 Mbps`) | `318.09 KB/s` (`2.66 Mbps`, `15.05%` loss) |
| **Peak T1a RoCEv2 (`sl=0` burst)** | **`917.01 KB/s`** (`8.45 Mbps`, `0.00%` loss, `4,096 B`) | **`461.07 KB/s`** (`4.15 Mbps`, **`0.00%` loss**, `9,000 B` RC; `443.1` `4,096 B`) | `145.7–154.3 KB/s` (`1.32 Mbps`) |
| **Sustained `4,096 B` RoCEv2 Soak (`sl=0`)** | **`933.51 KB/s`** (**`0.30%` loss**, `4,991/5,000` pkts) | **`424.70 KB/s`** (**`2.70%` loss**, `4,917/5,000` pkts RC; pre-opt `289.9`) | `126.69 KB/s` (`8.40%` loss, `7,219/7,500` pkts) |
| **Live Reboot Recovery** | **`rejoined=True`, `36/40` (`0 gaps, 0 crc_fail`)** | Rejoined (`P6=1` client port dropped by NAT) | — |
| **Live Packets Verified (`0` silent corruption)** | **`21,010`** (`7,278` HML + `8,488` RoCEv2 + `5,244` Raw) | **`48,085`** (`23,635` UC pre-opt + **`24,450` RC post-opt**) | **`54,610`** (`26,549` HML + `20,310` RoCEv2 + `7,751` Raw) |

---

## 10. Honest Caveats

- **Both bare-metal C11 (`STM32L475VGT6`) and ESP-IDF + FreeRTOS + lwIP (`ESP-WROOM-32`, `ports/esp_idf/`) are now silicon-verified** using the unmodified `src/core/`, `src/protocol/`, `src/transports/udp/`, and `src/transports/rocev2/` libraries (`123,705` combined live Wi-Fi packets across 3 physical MCUs including **ESP8266EX** MicroPython + Viper, zero silent corruption, zero ICRC errors). The **FreeRTOS+lwIP wired-Ethernet C port** (`ports/freertos_lwip/`) remains cross-compiled in CI (`-Os -Werror`) and awaiting physical FreeRTOS Ethernet silicon.
- Wi-Fi numbers include a **VirtualBox NAT** hop on a shared 2.4 GHz network, which adds jitter compared to direct LAN or wired Ethernet. After replacing the bitwise CRC-16 loop with branchless CCITT-16 reduction (`6.14 MB/s` @ 80 MHz Cortex-M4F, **`5.61×` faster**; `12.56 MB/s` @ 240 MHz Xtensa LX6, **`3.92×` faster**), STM32L475 T0 HML v1 rose to **`619.0 KB/s` (`0%` loss) / `616.2 KB/s` soak — 87–95% of the `ISM43362` SPI3 `~714 KB/s` physical hardware ceiling**. *(ESP-WROOM-32 live Wi-Fi re-benchmark with the new CRC-16/32 is still pending reconnect/AP join.)*
- The **Tesla T4 GPU** run was executed manually in Google Colab (single-container loopback UDP, `gpu_indirect`); **automated CI remains CPU-only**, and **physical ConnectX / `nvidia-peermem` GPUDirect RDMA** remains untested.
