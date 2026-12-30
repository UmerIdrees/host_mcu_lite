# ESP32 Sensor Sender Example (`ESP-IDF v5.5.7` + Real Silicon Benchmarks)

Streams live `float32` sensor frames (dual CRC-16 + in-band EOF), raw UDP baselines, and **IBTA Annex A17 RoCEv2** packets from a physical **ESP-WROOM-32** (`ESP32-D0WD-V3`, dual-core Xtensa LX6 @ 240 MHz) over 2.4 GHz Wi-Fi straight into `hml_host`, `hml_host_roce`, `HmlDLPackReceiver` (PyTorch / NumPy), or Holoscan.

Links the **unmodified `host_mcu_lite` C11 core** (`src/core/`, `src/protocol/`, `src/transports/udp/`, `src/transports/rocev2/`) directly with the real **`ports/esp_idf/`** port (`esp_timer` + lwIP BSD sockets on FreeRTOS `1000 Hz`, zero compiler warnings under `-Werror`).

## Measured Footprint (Xtensa LX6 `-Os`, ESP-IDF v5.5.7)

| Object / Subsystem | `.text` (Flash) | `.bss` (RAM) |
| :--- | ---: | ---: |
| `hml_stream.o` + `hml_transport.o` + `hml_crc.o` + `hml_protocol.o` + `hml_udp.o` | **`2,335 B`** | **`32 B`** |
| `hml_port_esp.o` + `hml_port_esp_real.o` | **`1,284 B`** | **`2 B`** |
| **Total T0 Sender + Real ESP-IDF Port** | **`3,619 B`** | **`34 B`** |
| `hml_rocev2.o` *(incl. 1 KB CRC-32 LUT)* | **`4,038 B`** | **`12 B`** |
| `hml_control.o` + `hml_ctrl_codec.o` + `hml_discovery.o` | `2,862 B` | — |
| Full interactive benchmark image (`esp32_hml_sender.bin`, Wi-Fi + lwIP + FreeRTOS + CLI) | `757,520 B` (`28%` free in 1 MB) | `210,064 B` free heap on Wi-Fi (`5,948 B` stack HWM / `8,192 B`) |

## Verified Live Silicon Results (2026-12-30, 2.4 GHz Wi-Fi)

Full raw JSON: [data/esp32_wroom32_bench.json](data/esp32_wroom32_bench.json) · Full tables & 3-MCU comparison: [docs/hardware_benchmarks.md](../../docs/hardware_benchmarks.md) §9.

- **240 MHz Xtensa LX6 microbenchmarks:** `hml_proto_frame_fill()` = **`8.82–8.89 µs`**, `hml_crc16(1024 B)` = `320.4 µs` (`3.20 MB/s`), `hml_crc32_ieee(1024 B)` = `241.4 µs` (`4.24 MB/s`), **`hml_roce_build_datagram(1024 B)` = `98.0 µs` (`10.45 MB/s`)**.
- **Sensor E2E & Python DLPack:** C11 `hml_host` **`20/20`** (`gaps=0, crc_fail=0, max_abs_err=1.2e-5`); Python `HmlDLPackReceiver --live` **`PASS: frames=20 bytes=20480 errors=0 active_tier=cpu elapsed_ms=755.5`**.
- **T0 HML v1 UDP (`7,278` live frags, `0 crc_fail / 0 proto_fail`):** `1,024 B sl=0` **`950.21 KB/s` (`8.33 Mbps`, `0%` loss)** · `4,096 B sl=0` **`1,127.18 KB/s` (`9.72 Mbps`, `0%` loss)** · `9,000 B sl=10` **`508.08 KB/s` (`0%` loss)** · **`1,500`-frame `4,096 B sl=0` soak: `1,499/1,500` (`0.07%` loss, `1,187.23 KB/s` / `10.24 Mbps`, `890.6 pps`)**.
- **T1a IBTA Annex A17 RoCEv2 (`8,488` live pkts, `0 icrc_err / 0 proto_err / 0 bad_crc`):** `8/8` `.pcap` verified · `2,501 B sl=0` **`721.32 KB/s` (`6.87 Mbps`, `0%` loss)** · `4,096 B sl=0` **`917.01 KB/s` (`8.45 Mbps`, `0%` loss)** · `9,000 B sl=10` **`454.98 KB/s` (`0%` loss)** · **`1,000`-frame `4,096 B sl=0` soak: `997/1,000` (`0.30%` loss, `933.51 KB/s` / `8.60 Mbps`, `1,168.9 pps`)**.
- **Live `esp_restart()` reboot recovery:** `20/20` pre-reboot → hardware `esp_restart()` → Wi-Fi rejoin → `16/16` transmitted post-reboot recovered cleanly into a single `hml_host` process (`36/40`, `gaps=0, crc_fail=0, proto_fail=0`; `4` post-join lwIP TX errors while buffers warmed up).

## Build, Flash & Reproduce Benchmarks (ESP-IDF v5.5.x)

> **Security:** Wi-Fi credentials are **never** hardcoded, logged, or stored in NVS (`WIFI_STORAGE_RAM`). They are sent at runtime via UART `WIFI <ssid>\t<pass>` from environment variables only.

```bash
source /path/to/esp-idf/export.sh
cd examples/esp32_sender
idf.py set-target esp32        # or esp32s3 / esp32c3
idf.py build
idf.py -p /dev/ttyACM0 flash

# Run full live Wi-Fi benchmark suite from the repository root:
cd ../..
ESP32_WIFI_SSID="your-ssid" ESP32_WIFI_PASS="your-pass" \
  python3 examples/esp32_sender/flash_and_bench.py --connect-wifi --full
```

## Receive Directly on Your Linux Host

```bash
./build/host/hml_host/hml_host --port 55101 --max-frame 65536 --verbose
# Or RoCEv2 T1a receiver:
./build/host/roce_demux/hml_host_roce --port 14791 --window-base 0x100000 --frame-size 4096
# Or Python / PyTorch DLPack live receiver:
PYTHONPATH=python HML_PY_BRIDGE_LIB=build/examples/holoscan_operator/libhml_py_bridge.so \
  python3 -m host_mcu_lite --live --port 55101 --frames 20 --expect-bytes 1024
```

## Run in Wokwi (Free Simulator)

1. Build with `idf.py build`.
2. Open this folder in VS Code with the **Wokwi Simulator** extension (uses `diagram.json` and `wokwi.toml`), or run `wokwi-cli`.
