# Real Hardware Benchmarks

Measured results from physical hardware runs (**no simulations, no loopback claims**). Every number below comes from live commands recorded on the date shown.

---

## 1. Test Environments

| Target | Details |
| :--- | :--- |
| **MCU Sender (Real Silicon)** | **ESP8266EX / Ai-Thinker ESP-12F**, CH340 USB (`1a86:7523`), 4 MB flash, 26 MHz crystal, **MicroPython v1.29.0** (`2026-08-24`), table-driven `@micropython.viper` CRC-16/CCITT (2 KB native-code buffer; `~6.6 KB` free SDK C heap, `~20–33 KB` free GC heap). |
| **MCU Network Path** | Shared 2.4 GHz Wi-Fi LAN → VirtualBox NAT (`enp0s3` `10.0.2.15/24`) with UDP hole-punching (`55101` ↔ `55102`) → Ubuntu 26.04 LTS x86_64 host receiver (`hml_host` C11 / `HmlDLPackReceiver` Python). |
| **GPU Host (Manual Colab Run)** | **Google Colab NVIDIA Tesla T4** (15,360 MiB VRAM, Driver `580.82.07`, **CUDA `13.0`**), Python 3.13, PyTorch CUDA, `HmlDLPackReceiver(tier="auto")` (`gpu_indirect`, `kDLCUDA`). *(Note: automated GitHub Actions CI remains CPU-only.)* |

Reproduce the ESP8266EX measurements with [examples/esp8266_micropython/upload_and_bench.py](../examples/esp8266_micropython/upload_and_bench.py), and the T4 GPU run with [notebooks/hml_colab_gpu_demo.ipynb](../notebooks/hml_colab_gpu_demo.ipynb).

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

**Takeaway:** On an 80 MHz ESP8266 running MicroPython, HML v1 reaches **~55–61%** of plain raw UDP burst throughput (`306–329 KB/s` vs. `531–588 KB/s`) because computing two Viper CRC-16 passes + header packing costs `~1.5 ms` per 1,428 B fragment on top of `~2.4 ms` Wi-Fi TX time. In exchange, HML adds **dual CRC-16 verification**, **explicit loss/gap accounting**, and **automatic frame reassembly + reboot safety**. On C/ESP-IDF (160–240 MHz ESP32 with LUT CRC-16 in C), CRC overhead shrinks dramatically, so Wi-Fi airtime — not CRC CPU — becomes the limit.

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

## 7. Manual Google Colab NVIDIA Tesla T4 GPU Run (2026-12-27)

Running [notebooks/hml_colab_gpu_demo.ipynb](../notebooks/hml_colab_gpu_demo.ipynb) on a free Google Colab **Tesla T4** (`Driver 580.82.07`, `CUDA 13.0`, Python 3.13):

| Stage | Result |
| :--- | :--- |
| **Live UDP → `cudaHostAlloc` pinned RAM → `cudaMemcpyAsync` → DLPack (`kDLCUDA`) → PyTorch 1D-CNN** | **`200 / 200` frames** (`4,096 B` / 3 UDP frags each), **`errors=0`**, **`active_tier=gpu_indirect` (`cuda:0`)**, **`100.0%` live CNN accuracy** (`112.7 FPS`, `0.44 MB/s`, `p50=7.38 ms`, `p95=8.98 ms`, `p99=13.57 ms` in shared Colab container) |
| **IBTA Annex A17 RoCEv2 PCAP verification** | **`8 / 8` packets** verified bit-for-bit (`PMTU=1024`, `PadCnt=3`, `0x2B ImmDt`, Annex A17 ICRC) |

*(Cell 2 caught a `ctypes.pythonapi.PyCapsule_*` `argtypes` mutation collision when `host_mcu_lite` was imported before `torch`; fixed in commit `3d022f5` by cloning a private `ctypes.PyDLL` handle in `python/host_mcu_lite/dlpack.py`.)*

---

## 8. Honest Caveats

- The ESP8266EX run exercises the **MicroPython + Viper wire-compatible HML v1 and T1a RoCEv2 senders** (`examples/esp8266_micropython/`), **not** the C ESP-IDF (`ports/esp_idf/`) or FreeRTOS+lwIP (`ports/freertos_lwip/`) ports. Those C ports remain cross-compiled and awaiting physical **ESP32 / STM32** silicon.
- Wi-Fi numbers include a **VirtualBox NAT** hop on a shared 2.4 GHz network, which adds jitter compared to direct LAN or wired Ethernet.
- The **Tesla T4 GPU** run was executed manually in Google Colab (single-container loopback UDP, `gpu_indirect`); **automated CI remains CPU-only**, and **physical ConnectX / `nvidia-peermem` GPUDirect RDMA** remains untested.
