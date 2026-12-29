# ESP8266EX (ESP-12F) MicroPython + Viper Wi-Fi Benchmark

Reusable **MicroPython v1.29.0** wire-exact HML v1 T0 (UDP) sender and host benchmark harness for real **ESP8266EX / Ai-Thinker ESP-12F** hardware over 2.4 GHz Wi-Fi.

This directory complements the C/ESP-IDF v5 project in [../esp32_sender/](../esp32_sender/README.md) by providing real physical-hardware Wi-Fi measurements against the C11 receiver (`hml_host`), Python `HmlDLPackReceiver`, and a matched plain raw UDP baseline.

## Files

| File | Runs on | Purpose |
| :--- | :--- | :--- |
| [hml_crc_viper.py](hml_crc_viper.py) | ESP8266 MicroPython | Pure-Python reference + 2 KB native-buffer table-driven `@micropython.viper` CRC-16/CCITT (264–286×) and nibble-LUT IEEE CRC-32 / Annex A17 ICRC |
| [hml_esp8266_bench.py](hml_esp8266_bench.py) | ESP8266 MicroPython | Preallocated UDP benchmark server on port `55102` (`PING`, `SENSOR`, `HML`, `RAW`, `ROCE`) |
| [upload_and_bench.py](upload_and_bench.py) | Host Python 3 | Base64 REPL uploader, VirtualBox NAT hole-punch trigger, C11 `hml_host` / `hml_host_roce` / Python DLPack / raw UDP runner, `.pcap` verifier & ≥65 s soak harness |

## ESP8266 C Heap Caveat

On ESP8266EX running MicroPython v1.29.0, only **~8.7 KB** of free SDK C heap (`esp.freemem()`) is available and shared with lwIP TX `pbuf`s. Allocating an 8 KB native-code buffer via `esp.malloc(8192)` leaves ~504 B and triggers `OSError: [Errno 12] ENOMEM` on UDP datagrams ≥256 B. `hml_crc_viper.py` intentionally allocates only **2,048 B**, leaving **~6.6 KB** free so full MTU-safe **1,458 B** HML v1 datagrams transmit cleanly.

## Quickstart

### 1. Prerequisites
- ESP8266 / ESP-12F flashed with MicroPython (`v1.29.0` tested).
- Host built with `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j`.
- `pyserial` installed on the host (`pip install pyserial`).
- User in the `dialout` group (or appropriate `/dev/ttyUSB0` permissions).

### 2. Connect Wi-Fi & upload scripts

Credentials are read strictly from environment variables and never written to disk:

```sh
ESP_WIFI_SSID="<your-ssid>" ESP_WIFI_PASS="<your-password>" \
  python3 -u examples/esp8266_micropython/upload_and_bench.py --connect-wifi --upload-only
```

### 3. Run the full benchmark suite

```sh
python3 -u examples/esp8266_micropython/upload_and_bench.py --no-upload --bench --soak-seconds 65
```

Or run a dedicated sustained soak at a chosen frame size and inter-frame pacing:

```sh
python3 -u examples/esp8266_micropython/upload_and_bench.py \
  --no-upload --soak-only --soak-size 4096 --soak-sleep 15 --soak-seconds 65
```

*(If running inside a VirtualBox NAT VM, the harness automatically binds UDP `55101`, sends a hole-punch trigger to `<ESP_IP>:55102` with a 1.5 s start delay, and launches the host receiver on `55101` before the ESP begins streaming.)*

## Summary of Measured Results (2026-12-29, 80 MHz ESP8266EX)

- **Viper CRC-16/CCITT (golden `0x29B1`):** `1,103–1,169 µs` vs. `308.5–309.1 ms` pure Python (**264–280×**) for 1,024 B; `1,503–1,556 µs` vs. `429.0–429.6 ms` (**276–286×**) for 1,428 B.
- **T0 HML v1 UDP (`26,549` live datagrams, `0 crc_fail / 0 proto_fail`):**
  - Peak `4,096 B` burst: **`332.7 KB/s` (`2.84 Mbps` wire, `250.6 pps`)** HML v1 vs. **`543.0 KB/s` (`4.54 Mbps` wire, `407.3 pps`)** raw UDP.
  - Sustained `4,096 B` (`sl=0`): **`197.71 KB/s` (`16.53%` loss)** HML v1 vs. **`318.09 KB/s` (`15.05%` loss)** raw UDP — host CPU `1.10–3.45%`, RSS `22.5 MB`.
  - Sensor E2E: `20/20` C11 `hml_host` & `20/20` Python `HmlDLPackReceiver --live` (`0%` loss).
- **T1a IBTA Annex A17 RoCEv2 (`20,310` live packets, `0 icrc_err / 0 proto_err / 0 bad_crc / 0 bad_len`):**
  - Peak `4,096 B`: **`145.7–154.3 KB/s` (`1.32 Mbps` wire, `184.3 pps`)**; `8/8` live Wireshark `.pcap` packets verified.
  - Sustained `4,096 B` soaks: `7,291/7,500` pkts (`54.79 s`, `101.49 KB/s`, `7.33%` loss) & `7,219/7,500` pkts (`43.38 s`, `126.69 KB/s`, `8.40%` loss) — host CPU `1.02–1.75%`, RSS `23.0 MB`.
- **ESP8266EX GC heap:** `20,480 B` → `20,368 B` across `41,369` live packets (6m 21s, zero leak).

Use `--wifi-only --esp-ip <ip>` to re-run the full `41,369`-packet campaign without serial access. Full tables live in [docs/hardware_benchmarks.md](../../docs/hardware_benchmarks.md).
