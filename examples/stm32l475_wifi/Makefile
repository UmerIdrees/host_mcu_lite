# Bare-metal C11 firmware for STMicroelectronics B-L475E-IOT01A (STM32L475VGT6 + ISM43362 Wi-Fi)
# Links the UNMODIFIED host_mcu_lite C11 core + protocol + control codec + UDP + RoCEv2 sources.

CC      := arm-none-eabi-gcc
OBJCOPY := arm-none-eabi-objcopy
SIZE    := arm-none-eabi-size

ROOT    := ../..
BUILD   := build
TARGET  := $(BUILD)/stm32l475_hml_wifi
BOOT_TGT := $(BUILD)/hml_boot

# Prefer generated gitignored keys in .keys/ when present.
KEY_INC := $(if $(wildcard .keys/ota_keys.h),-I.keys,)

APP_EXTRA_CFLAGS :=
ifdef FAULT_INJECT_HANG
  APP_EXTRA_CFLAGS += -DPAI_FAULT_INJECT_HANG=1
endif
ifdef FW_VERSION
  APP_EXTRA_CFLAGS += -DAPP_FW_VERSION=$(FW_VERSION)u
endif

CPU_FLAGS := -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
CFLAGS    := $(CPU_FLAGS) -Os -std=c11 -Wall -Wextra -Wno-unused-parameter \
             -ffunction-sections -fdata-sections -DHML_NO_POSIX \
             $(KEY_INC) \
             -I$(ROOT)/include \
             -I$(ROOT)/src/transports/udp \
             -I$(ROOT)/src/transports/rocev2 \
             -I.

LDFLAGS_BASE := $(CPU_FLAGS) -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs -u _printf_float -lm
LDFLAGS_BOOT := $(CPU_FLAGS) -Tboot/stm32l475_boot.ld -Wl,--gc-sections -Wl,-Map=$(BOOT_TGT).map \
                --specs=nano.specs --specs=nosys.specs

HML_SRCS := \
  $(ROOT)/src/core/hml_stream.c \
  $(ROOT)/src/core/hml_transport.c \
  $(ROOT)/src/protocol/hml_protocol.c \
  $(ROOT)/src/protocol/hml_crc.c \
  $(ROOT)/src/control/hml_ctrl_codec.c \
  $(ROOT)/src/transports/udp/hml_udp.c \
  $(ROOT)/src/transports/rocev2/hml_rocev2.c

APP_SRCS := \
  stm32l475_hal_min.c \
  ism43362.c \
  hml_sock_ism43362.c \
  lsm6dsl_hts221.c \
  ota_crypto.c \
  stm32l4_flash.c \
  main.c

BOOT_SRCS := \
  boot/boot_main.c \
  ota_crypto.c \
  stm32l4_flash.c

HML_OBJS  := $(patsubst $(ROOT)/%.c,$(BUILD)/hml/%.o,$(HML_SRCS))
APP_OBJS  := $(patsubst %.c,$(BUILD)/app/%.o,$(APP_SRCS))
BOOT_OBJS := $(patsubst %.c,$(BUILD)/boot/%.o,$(BOOT_SRCS))

.PHONY: all clean size ota-boot slot-a slot-b

all: $(TARGET).bin size

$(BUILD)/hml/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/app/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/boot/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/app/main.o: main.c physical_ai_policy.h lsm6dsl_hts221.h stm32l475_hal_min.h ota_format.h ota_crypto.h stm32l4_flash.h

$(TARGET).elf: $(HML_OBJS) $(APP_OBJS) stm32l475.ld
	@mkdir -p $(BUILD)
	$(CC) $(HML_OBJS) $(APP_OBJS) $(LDFLAGS_BASE) -Tstm32l475.ld -Wl,-Map=$(TARGET).map -o $@

$(TARGET).bin: $(TARGET).elf
	$(OBJCOPY) -O binary $< $@

ota-boot: $(BOOT_OBJS) boot/stm32l475_boot.ld
	@mkdir -p $(BUILD)
	$(CC) $(BOOT_OBJS) $(LDFLAGS_BOOT) -o $(BOOT_TGT).elf
	$(OBJCOPY) -O binary $(BOOT_TGT).elf $(BOOT_TGT).bin
	$(SIZE) $(BOOT_TGT).elf
	@sz=$$(stat -c%s $(BOOT_TGT).bin); \
	 echo "Bootloader binary size: $$sz / 32768 B"; \
	 test $$sz -le 32768

slot-a: $(HML_OBJS) $(patsubst %.c,$(BUILD)/slot_a/%.o,$(APP_SRCS)) stm32l475_slot_a.ld
	@mkdir -p $(BUILD)
	$(CC) $(HML_OBJS) $(patsubst %.c,$(BUILD)/slot_a/%.o,$(APP_SRCS)) $(LDFLAGS_BASE) -Tstm32l475_slot_a.ld -Wl,-Map=$(BUILD)/stm32l475_slot_a.map -o $(BUILD)/stm32l475_slot_a.elf
	$(OBJCOPY) -O binary $(BUILD)/stm32l475_slot_a.elf $(BUILD)/stm32l475_slot_a.bin
	$(SIZE) $(BUILD)/stm32l475_slot_a.elf

slot-b: $(HML_OBJS) $(patsubst %.c,$(BUILD)/slot_b/%.o,$(APP_SRCS)) stm32l475_slot_b.ld
	@mkdir -p $(BUILD)
	$(CC) $(HML_OBJS) $(patsubst %.c,$(BUILD)/slot_b/%.o,$(APP_SRCS)) $(LDFLAGS_BASE) -Tstm32l475_slot_b.ld -Wl,-Map=$(BUILD)/stm32l475_slot_b.map -o $(BUILD)/stm32l475_slot_b.elf
	$(OBJCOPY) -O binary $(BUILD)/stm32l475_slot_b.elf $(BUILD)/stm32l475_slot_b.bin
	$(SIZE) $(BUILD)/stm32l475_slot_b.elf

$(BUILD)/slot_a/%.o: %.c physical_ai_policy.h ota_format.h ota_crypto.h stm32l4_flash.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DAPP_SLOT_ID=1u $(APP_EXTRA_CFLAGS) -c $< -o $@

$(BUILD)/slot_b/%.o: %.c physical_ai_policy.h ota_format.h ota_crypto.h stm32l4_flash.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DAPP_SLOT_ID=2u $(APP_EXTRA_CFLAGS) -c $< -o $@

size: $(TARGET).elf
	@echo "--- Isolated host_mcu_lite C11 object sizes (ARM Cortex-M4F, -Os) ---"
	$(SIZE) $(HML_OBJS)
	@echo "--- Total STM32L475VGT6 firmware ELF size ---"
	$(SIZE) $(TARGET).elf

clean:
	rm -rf $(BUILD)
