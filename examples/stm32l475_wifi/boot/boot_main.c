/*
 * Immutable 32 KB Dual-Bank Ed25519 Bootloader for STM32L475VGT6 (B-L475E-IOT01A).
 *
 * SAFETY GUARANTEES (BORROWED BOARD):
 *   - ZERO Option Bytes accesses (no OPTKEYR, OPTR, WRP, PCROP, BFB2).
 *   - ZERO SWD pin changes (PA13/PA14/PB3 untouched).
 *   - Verifies SHA-256 + RFC 8032 Ed25519 signature BEFORE jumping to any slot.
 *   - Arms hardware IWDG (~8.0 s) on trial boots -> automatic rollback on hang/crash.
 */

#include "ota_crypto.h"
#include "ota_format.h"
#include <ota_keys.h>
#include "stm32l4_flash.h"

#include <stdint.h>
#include <string.h>

#define REG32(addr) (*(volatile uint32_t *)(addr))

#define SCB_VTOR     REG32(0xE000ED08u)
#define SCB_CPACR    REG32(0xE000ED88u)
#define FLASH_ACR    REG32(0x40022000u)
#define RCC_CR       REG32(0x40021000u)
#define RCC_CFGR     REG32(0x40021008u)
#define RCC_PLLCFGR  REG32(0x4002100Cu)
#define RCC_AHB2ENR  REG32(0x4002104Cu)
#define RCC_APB2ENR  REG32(0x40021060u)
#define GPIOB_BASE   0x48000400u
#define GPIO_MODER(b)   REG32((b) + 0x00u)
#define GPIO_OSPEEDR(b) REG32((b) + 0x08u)
#define GPIO_AFRL(b)    REG32((b) + 0x20u)
#define USART1_BASE  0x40013800u
#define USART1_CR1   REG32(USART1_BASE + 0x00u)
#define USART1_BRR   REG32(USART1_BASE + 0x0Cu)
#define USART1_ISR   REG32(USART1_BASE + 0x1Cu)
#define USART1_TDR   REG32(USART1_BASE + 0x28u)

#define IWDG_KR      REG32(0x40003000u)
#define IWDG_PR      REG32(0x40003004u)
#define IWDG_RLR     REG32(0x40003008u)
#define IWDG_SR      REG32(0x4000300Cu)

#define BOOT_SYSCLK_HZ 80000000u

extern uint32_t _estack;
extern uint32_t _sidata, _sdata, _edata, _sbss, _ebss;

void Boot_Reset_Handler(void);
static void boot_default_handler(void) { while (1) {} }

__attribute__((section(".isr_vector"), used))
static void (*const g_boot_vectors[16])(void) = {
    [0] = (void (*)(void))(&_estack),
    [1] = Boot_Reset_Handler,
    [2] = boot_default_handler,
    [3] = boot_default_handler,
    [4] = boot_default_handler,
    [5] = boot_default_handler,
    [6] = boot_default_handler,
};

static void boot_putc(char c) {
  while ((USART1_ISR & (1u << 7)) == 0u) {}
  USART1_TDR = (uint32_t)(uint8_t)c;
}

static void boot_puts(const char *s) {
  while (*s) {
    if (*s == '\n') boot_putc('\r');
    boot_putc(*s++);
  }
}

static void boot_put_u32(uint32_t v) {
  char buf[12];
  int i = 0;
  if (v == 0u) { boot_putc('0'); return; }
  while (v > 0u) { buf[i++] = (char)('0' + (v % 10u)); v /= 10u; }
  while (i > 0) boot_putc(buf[--i]);
}

static void boot_init_hw(void) {
  FLASH_ACR = 4u | (1u << 8) | (1u << 9) | (1u << 10);
  while ((FLASH_ACR & 0x7u) != 4u) {}

  RCC_CR |= (1u << 8); /* HSI16 ON */
  while ((RCC_CR & (1u << 10)) == 0u) {}
  RCC_CR &= ~(1u << 24);
  while ((RCC_CR & (1u << 25)) != 0u) {}
  RCC_PLLCFGR = (2u << 0) | (0u << 4) | (10u << 8) | (1u << 24) | (0u << 25);
  RCC_CR |= (1u << 24);
  while ((RCC_CR & (1u << 25)) == 0u) {}
  RCC_CFGR = (RCC_CFGR & ~3u) | 3u;
  while (((RCC_CFGR >> 2) & 3u) != 3u) {}

  RCC_AHB2ENR |= (1u << 1);  /* GPIOB */
  RCC_APB2ENR |= (1u << 14); /* USART1 */
  (void)RCC_APB2ENR;

  /* PB6=TX AF7 @ 115200 8N1 */
  GPIO_MODER(GPIOB_BASE) = (GPIO_MODER(GPIOB_BASE) & ~(3u << 12)) | (2u << 12);
  GPIO_AFRL(GPIOB_BASE) = (GPIO_AFRL(GPIOB_BASE) & ~(0xFu << 24)) | (7u << 24);
  GPIO_OSPEEDR(GPIOB_BASE) |= (3u << 12);
  USART1_CR1 = 0u;
  USART1_BRR = (BOOT_SYSCLK_HZ + 57600u) / 115200u;
  USART1_CR1 = (1u << 0) | (1u << 3); /* UE | TE */
}

static void boot_arm_iwdg_8s(void) {
  /* LSI ~32 kHz / 256 = 125 Hz; RLR = 1000 -> ~8.0 s timeout. */
  IWDG_KR = 0xCCCCu;
  IWDG_KR = 0x5555u;
  IWDG_PR = 6u;
  IWDG_RLR = 1000u;
  for (volatile uint32_t t = 0u; t < 200000u; t++) {
    if ((IWDG_SR & 0x7u) == 0u) break;
  }
  IWDG_KR = 0xAAAAu;
}

static void jump_to_slot(uint32_t slot_id) {
  uint32_t vtor = ota_slot_base(slot_id) + HML_SLOT_HDR_SIZE;
  uint32_t app_msp = REG32(vtor + 0u);
  uint32_t app_reset = REG32(vtor + 4u);

  /* Drain USART1 TC before handing off. */
  while ((USART1_ISR & (1u << 6)) == 0u) {}

  __asm__ volatile("cpsid i" ::: "memory");
  SCB_VTOR = vtor;
  __asm__ volatile("dsb; isb" ::: "memory");
  __asm__ volatile("msr msp, %0" :: "r"(app_msp) : "memory");
  void (*entry)(void) = (void (*)(void))app_reset;
  entry();
  while (1) {}
}

void Boot_Reset_Handler(void) {
  SCB_CPACR |= (0xFu << 20);
  __asm__ volatile("dsb; isb" ::: "memory");
  uint32_t *src = &_sidata, *dst = &_sdata;
  while (dst < &_edata) *dst++ = *src++;
  dst = &_sbss;
  while (dst < &_ebss) *dst++ = 0u;

  boot_init_hw();
  boot_puts("\nHML_BOOT v1 Ed25519 Dual-Bank Bootloader\n");

  hml_ota_state_t st, next;
  (void)ota_state_load(&st);

  hml_ota_hdr_t hdr_a, hdr_b;
  bool a_ok = ota_verify_slot(HML_SLOT_A, HML_OTA_ED25519_PUBKEY, &hdr_a);
  bool b_ok = ota_verify_slot(HML_SLOT_B, HML_OTA_ED25519_PUBKEY, &hdr_b);

  boot_puts("HML_BOOT verify A=");
  boot_puts(a_ok ? "OK" : "NO");
  boot_puts(" B=");
  boot_puts(b_ok ? "OK" : "NO");
  boot_puts("\n");

  uint32_t boot_slot = HML_SLOT_NONE;
  bool save = false;
  ota_boot_action_t act = ota_decide_boot(&st, a_ok, b_ok, &next, &boot_slot, &save);
  if (save) {
    (void)ota_state_save(&next);
  }

  if (boot_slot == HML_SLOT_NONE) {
    boot_puts("HML_BOOT NO_VALID_SLOT (connect ST-LINK to recover)\n");
    while (1) {}
  }

  hml_ota_hdr_t *chosen = (boot_slot == HML_SLOT_A) ? &hdr_a : &hdr_b;
  if (act == OTA_BOOT_TRIAL) {
    boot_puts("HML_BOOT TRIAL slot=");
    boot_putc(boot_slot == HML_SLOT_A ? 'A' : 'B');
    boot_puts(" ver=");
    boot_put_u32(chosen->fw_version);
    boot_puts(" iwdg=8s\n");
    boot_arm_iwdg_8s();
  } else if (act == OTA_BOOT_ROLLBACK) {
    boot_puts("HML_BOOT ROLLBACK to slot=");
    boot_putc(boot_slot == HML_SLOT_A ? 'A' : 'B');
    boot_puts(" count=");
    boot_put_u32(next.rollback_count);
    boot_puts("\n");
  } else {
    boot_puts("HML_BOOT ACTIVE slot=");
    boot_putc(boot_slot == HML_SLOT_A ? 'A' : 'B');
    boot_puts(" ver=");
    boot_put_u32(chosen->fw_version);
    boot_puts(" rollbacks=");
    boot_put_u32(next.rollback_count);
    boot_puts("\n");
  }

  jump_to_slot(boot_slot);
}
