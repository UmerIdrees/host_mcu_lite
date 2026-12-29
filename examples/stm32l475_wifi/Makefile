# Bare-metal C11 firmware for STMicroelectronics B-L475E-IOT01A (STM32L475VGT6 + ISM43362 Wi-Fi)
# Links the UNMODIFIED host_mcu_lite C11 core + protocol + UDP + RoCEv2 sources.

CC      := arm-none-eabi-gcc
OBJCOPY := arm-none-eabi-objcopy
SIZE    := arm-none-eabi-size

ROOT    := ../..
BUILD   := build
TARGET  := $(BUILD)/stm32l475_hml_wifi

CPU_FLAGS := -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
CFLAGS    := $(CPU_FLAGS) -Os -std=c11 -Wall -Wextra -Wno-unused-parameter \
             -ffunction-sections -fdata-sections -DHML_NO_POSIX \
             -I$(ROOT)/include \
             -I$(ROOT)/src/transports/udp \
             -I$(ROOT)/src/transports/rocev2 \
             -I.

LDFLAGS   := $(CPU_FLAGS) -Tstm32l475.ld -Wl,--gc-sections -Wl,-Map=$(TARGET).map \
             --specs=nano.specs --specs=nosys.specs -u _printf_float -lm

HML_SRCS := \
  $(ROOT)/src/core/hml_stream.c \
  $(ROOT)/src/core/hml_transport.c \
  $(ROOT)/src/protocol/hml_protocol.c \
  $(ROOT)/src/protocol/hml_crc.c \
  $(ROOT)/src/transports/udp/hml_udp.c \
  $(ROOT)/src/transports/rocev2/hml_rocev2.c

APP_SRCS := \
  stm32l475_hal_min.c \
  ism43362.c \
  hml_sock_ism43362.c \
  lsm6dsl_hts221.c \
  main.c

HML_OBJS := $(patsubst $(ROOT)/%.c,$(BUILD)/hml/%.o,$(HML_SRCS))
APP_OBJS := $(patsubst %.c,$(BUILD)/app/%.o,$(APP_SRCS))

.PHONY: all clean size

all: $(TARGET).bin size

$(BUILD)/hml/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/app/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/app/main.o: main.c physical_ai_policy.h lsm6dsl_hts221.h stm32l475_hal_min.h

$(TARGET).elf: $(HML_OBJS) $(APP_OBJS) stm32l475.ld
	@mkdir -p $(BUILD)
	$(CC) $(HML_OBJS) $(APP_OBJS) $(LDFLAGS) -o $@

$(TARGET).bin: $(TARGET).elf
	$(OBJCOPY) -O binary $< $@

size: $(TARGET).elf
	@echo "--- Isolated host_mcu_lite C11 object sizes (ARM Cortex-M4F, -Os) ---"
	$(SIZE) $(HML_OBJS)
	@echo "--- Total STM32L475VGT6 firmware ELF size ---"
	$(SIZE) $(TARGET).elf

clean:
	rm -rf $(BUILD)
