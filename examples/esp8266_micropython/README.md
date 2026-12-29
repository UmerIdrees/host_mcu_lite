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

## Summary of Measured Results (2026-12-29)

- **Viper CRC-16/CCITT (golden `0x29B1`):** `1,103–1,169 µs` vs. `308.5–309.1 ms` pure Python (**264–280×**) for 1,024 B; `1,503–1,556 µs` vs. `429.0–429.6 ms` (**276–286×**) for 1,428 B.
- **Sensor E2E → C11 `hml_host`:** `20/20` frames (`1,024 B`), **0.00% loss**, `gaps=0`, `crc_fail=0`, `proto_fail=0`, `waveform_ok=True` (`max_abs_err=0.000076`, `anom_peak=3.492`).
- **Sensor E2E → Python `HmlDLPackReceiver --live`:** `PASS: frames=20 bytes=20480 errors=0 active_tier=cpu`.
- **Peak burst goodput (`sleep=0 ms`):** `306–329 KB/s` HML v1 vs. `531–588 KB/s` plain raw UDP (CRC-CPU-bound in MicroPython).
- **Sustained multi-fragment Wi-Fi runs (`4,096 B`, 3 frags/frame):**
  - `50.57 s` (`sleep=15 ms`): `1,968/1,988` (**1.01% loss**), `155.66 KB/s` RX (`1.330 Mbps` wire), `crc_fail=0`, `proto_fail=0`.
  - `66.04 s` (`sleep=25 ms`): `1,798/1,850` (**2.81% loss**), `108.91 KB/s` RX (`0.931 Mbps` wire), `crc_fail=0`, `proto_fail=0`.

Full tables and analysis live in [docs/hardware_benchmarks.md](../../docs/hardware_benchmarks.md).
