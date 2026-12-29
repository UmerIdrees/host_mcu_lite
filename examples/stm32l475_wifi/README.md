# STM32L475VGT6 (`B-L475E-IOT01A`) Bare-Metal C11 Wi-Fi Sender

Runs the **unmodified `host_mcu_lite` C11 core, protocol, T0 UDP, and T1a IBTA Annex A17 RoCEv2 sources** directly on a physical **STM32L475VGT6** (ARM Cortex-M4F @ 80 MHz, 1 MB Flash, 96 KB SRAM1) with the onboard **Inventek ISM43362-M3G-L44** 802.11 b/g/n Wi-Fi module over SPI3.

Zero vendor SDK/HAL dependencies and zero hardcoded Wi-Fi credentials.

## Files

| File | Purpose |
| :--- | :--- |
| `stm32l475.ld` | Linker script (1 MB Flash @ `0x08000000`, 96 KB SRAM1 @ `0x20000000`) |
| `stm32l475_hal_min.{h,c}` | Minimal CMSIS-free startup (FPU enable, 80 MHz PLL, SysTick/DWT, USART1, SPI3, GPIOs, newlib syscalls) |
| `ism43362.{h,c}` | 16-bit SPI3 driver for Inventek ISM43362 eS-WiFi (`CMD_DATA_RDY`, `S3=` UDP TX, `R0`/`P?` UDP RX) |
| `hml_sock_ism43362.c` | Implements `include/hml/hml_sock.h` on top of `ism43362.c` |
| `lsm6dsl_hts221.{h,c}` | Bare-metal `I2C2` (`PB10`/`PB11`, 400 kHz) driver for onboard `LSM6DSL` 6-axis IMU (`0x6A`) & `HTS221` temp/humidity (`0x5F`) |
| `main.c` | Interactive CLI (`INFO`, `CRC`, `IMU_TEST`, `WIFI`, `SPI`, `AT`, `DIRECT_HML`, `REBOOT`) + UDP trigger server (`55102`) |
| `Makefile` | Builds `build/stm32l475_hml_wifi.{elf,bin}` and prints isolated `arm-none-eabi-size` |
| `flash_and_bench.py` | Full-scale live Wi-Fi benchmark & `--imu-capture` harness (T0 HML, Raw UDP, real IMU, Python DLPack, T1a RoCEv2, PCAP, reboot) |
| `data/stm32_lsm6dsl_capture.{bin,json}` | Committed real physical IMU capture (`30 × 64 × 6 float32` = `46,080 B`, `0` CRC/I2C errors) replayed in Colab Cell 7 |

## Build

Requires `arm-none-eabi-gcc`:

```bash
make -C examples/stm32l475_wifi clean all
```

## Flash (ST-LINK/V2.1 Drag-and-Drop)

```bash
cp examples/stm32l475_wifi/build/stm32l475_hml_wifi.bin /run/media/$USER/DIS_L4IOT/
sync
```

## Run Full-Scale Wi-Fi Benchmark

Wi-Fi credentials are passed only via environment variables at runtime:

```bash
STM32_WIFI_SSID="your-ssid" STM32_WIFI_PASS="your-pass" \
  python3 examples/stm32l475_wifi/flash_and_bench.py --connect-wifi --full
```

Capture live physical `LSM6DSL` 6-axis IMU + `HTS221` readings over Wi-Fi into C11 `hml_host` and Python `HmlDLPackReceiver`:

```bash
STM32_WIFI_SSID="your-ssid" STM32_WIFI_PASS="your-pass" \
  python3 examples/stm32l475_wifi/flash_and_bench.py --connect-wifi --spi-br 1 --imu-capture --imu-frames 30 --imu-samples 64
```

Measured results are documented in [docs/hardware_benchmarks.md](../../docs/hardware_benchmarks.md).
