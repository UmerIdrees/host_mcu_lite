# ESP32 Sensor Sender Example (ESP-IDF + Wokwi)

Streams live `float32` sensor frames (with dual CRC-16 + in-band EOF) from an **ESP32** over Wi-Fi UDP (`T0`) straight into `hml_host`, `holoscan_ai_pipeline --live`, or the Google Colab PyTorch GPU notebook.

## Footprint (ARM Cortex-M4 `-Os` reference; ESP32 Xtensa/RISC-V silicon not yet measured)
- **HML Library Flash (`-Os`):** 1,790 B T0 sender core (+ 640 B ESP-IDF port = **2,430 B**); **4,530 B** with control plane + discovery
- **HML Static RAM:** 32 B `.bss` (0 B `.data`) plus a single 1,458 B datagram buffer (plus lwIP/FreeRTOS task stack)

## Build & Flash (ESP-IDF v5.x)

```bash
cd examples/esp32_sender
idf.py set-target esp32        # or esp32s3 / esp32c3
idf.py menuconfig              # Host MCU Lite (HML) ESP32 Sender -> set Wi-Fi & host IP
idf.py build flash monitor
```

## Receive on Your Linux Host

```bash
./build/host/hml_host/hml_host --port 55101 --verbose --stats
# Or GPU-Indirect / Holoscan receiver:
./build/examples/holoscan_ai_pipeline/holoscan_ai_pipeline --transport udp --tier auto --live
```

## Run in Wokwi (Free Simulator)

1. Build with `idf.py build` (default SSID is already `Wokwi-GUEST` with empty password).
2. Open this folder in VS Code with the **Wokwi Simulator** extension (uses `diagram.json` and `wokwi.toml`), or run `wokwi-cli`.
