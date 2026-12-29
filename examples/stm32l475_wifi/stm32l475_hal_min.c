#include "stm32l475_hal_min.h"

#include "hml/hml_port.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>

/* ---- STM32L475VGT6 Register Definitions (RM0351) ------------------------ */

#define REG32(addr) (*(volatile uint32_t *)(addr))
#define REG16(addr) (*(volatile uint16_t *)(addr))

/* Cortex-M4 Core Peripherals */
#define SCB_VTOR        REG32(0xE000ED08u)
#define SCB_AIRCR       REG32(0xE000ED0Cu)
#define SCB_CPACR       REG32(0xE000ED88u)
#define IWDG_KR         REG32(0x40003000u)
#define SYSTICK_CTRL    REG32(0xE000E010u)
#define SYSTICK_LOAD    REG32(0xE000E014u)
#define SYSTICK_VAL     REG32(0xE000E018u)
#define DEMCR           REG32(0xE000EDFCu)
#define DWT_CTRL        REG32(0xE0001000u)
#define DWT_CYCCNT      REG32(0xE0001004u)

#define NVIC_ISER1      REG32(0xE000E104u)

/* Flash */
#define FLASH_ACR       REG32(0x40022000u)

/* RCC */
#define RCC_BASE        0x40021000u
#define RCC_CR          REG32(RCC_BASE + 0x00u)
#define RCC_CFGR        REG32(RCC_BASE + 0x08u)
#define RCC_PLLCFGR     REG32(RCC_BASE + 0x0Cu)
#define RCC_AHB2ENR     REG32(RCC_BASE + 0x4Cu)
#define RCC_APB1ENR1    REG32(RCC_BASE + 0x58u)
#define RCC_APB2ENR     REG32(RCC_BASE + 0x60u)

/* GPIO */
#define GPIOA_BASE      0x48000000u
#define GPIOB_BASE      0x48000400u
#define GPIOC_BASE      0x48000800u
#define GPIOD_BASE      0x48000C00u
#define GPIOE_BASE      0x48001000u

#define GPIO_MODER(b)   REG32((b) + 0x00u)
#define GPIO_OTYPER(b)  REG32((b) + 0x04u)
#define GPIO_OSPEEDR(b) REG32((b) + 0x08u)
#define GPIO_PUPDR(b)   REG32((b) + 0x0Cu)
#define GPIO_IDR(b)     REG32((b) + 0x10u)
#define GPIO_BSRR(b)    REG32((b) + 0x18u)
#define GPIO_AFRL(b)    REG32((b) + 0x20u)
#define GPIO_AFRH(b)    REG32((b) + 0x24u)

/* USART1 (PB6=TX AF7, PB7=RX AF7) */
#define USART1_BASE     0x40013800u
#define USART1_CR1      REG32(USART1_BASE + 0x00u)
#define USART1_BRR      REG32(USART1_BASE + 0x0Cu)
#define USART1_ISR      REG32(USART1_BASE + 0x1Cu)
#define USART1_ICR      REG32(USART1_BASE + 0x20u)
#define USART1_RDR      REG32(USART1_BASE + 0x24u)
#define USART1_TDR      REG32(USART1_BASE + 0x28u)

/* SPI3 (PC10=SCK, PC11=MISO, PC12=MOSI, AF6) */
#define SPI3_BASE       0x40003C00u
#define SPI3_CR1        REG32(SPI3_BASE + 0x00u)
#define SPI3_CR2        REG32(SPI3_BASE + 0x04u)
#define SPI3_SR         REG32(SPI3_BASE + 0x08u)
#define SPI3_DR16       REG16(SPI3_BASE + 0x0Cu)

/* I2C2 (PB10=SCL, PB11=SDA, AF4 — onboard LSM6DSL & HTS221 sensors) */
#define I2C2_BASE       0x40005800u
#define I2C2_CR1        REG32(I2C2_BASE + 0x00u)
#define I2C2_CR2        REG32(I2C2_BASE + 0x04u)
#define I2C2_TIMINGR    REG32(I2C2_BASE + 0x10u)
#define I2C2_ISR        REG32(I2C2_BASE + 0x18u)
#define I2C2_ICR        REG32(I2C2_BASE + 0x1Cu)
#define I2C2_RXDR       REG32(I2C2_BASE + 0x24u)
#define I2C2_TXDR       REG32(I2C2_BASE + 0x28u)

/* ---- Linker symbols & runtime state ------------------------------------- */

extern uint32_t _estack;
extern uint32_t _sidata;
extern uint32_t _sdata;
extern uint32_t _edata;
extern uint32_t _sbss;
extern uint32_t _ebss;
extern char _end;

extern int main(void);

static volatile uint32_t g_ms_ticks = 0;
static volatile uint32_t g_dwt_last = 0;
static volatile uint64_t g_cyc64 = 0;
static uint32_t g_spi3_br = 2u; /* default /8 = 10 MHz */
static char *g_heap_end = NULL;

/* ---- Vector Table & Startup --------------------------------------------- */

void Reset_Handler(void);
void SysTick_Handler(void);
void USART1_IRQHandler(void);
void HardFault_Handler(void);
void Default_Handler(void);

static volatile uint8_t g_uart_rx_ring[256];
static volatile uint8_t g_uart_rx_head = 0u;
static volatile uint8_t g_uart_rx_tail = 0u;

__attribute__((section(".isr_vector"), used))
static void (*const g_vectors[54])(void) = {
    [0]  = (void (*)(void))(&_estack), /* Initial MSP */
    [1]  = Reset_Handler,              /* Reset */
    [2]  = Default_Handler,            /* NMI */
    [3]  = HardFault_Handler,          /* HardFault */
    [4]  = HardFault_Handler,          /* MemManage */
    [5]  = HardFault_Handler,          /* BusFault */
    [6]  = HardFault_Handler,          /* UsageFault */
    [11] = Default_Handler,            /* SVCall */
    [12] = Default_Handler,            /* DebugMon */
    [14] = Default_Handler,            /* PendSV */
    [15] = SysTick_Handler,            /* SysTick */
    [16 + 37] = USART1_IRQHandler      /* USART1_IRQn = 37 (STM32L475 RM0351) */
};

void USART1_IRQHandler(void) {
  uint32_t isr = USART1_ISR;
  if (isr & (1u << 3)) USART1_ICR = (1u << 3); /* ORE */
  if (isr & (1u << 1)) USART1_ICR = (1u << 1); /* FE */
  if (isr & (1u << 2)) USART1_ICR = (1u << 2); /* NE */
  if (isr & (1u << 5)) {
    uint8_t c = (uint8_t)(USART1_RDR & 0xFFu);
    uint8_t next = (uint8_t)(g_uart_rx_head + 1u);
    if (next != g_uart_rx_tail) {
      g_uart_rx_ring[g_uart_rx_head] = c;
      g_uart_rx_head = next;
    }
  }
}

static void fault_putc(char c) {
  while ((USART1_ISR & (1u << 7)) == 0u) {}
  USART1_TDR = (uint32_t)(uint8_t)c;
}

static void fault_puts(const char *s) {
  while (*s) {
    if (*s == '\n') fault_putc('\r');
    fault_putc(*s++);
  }
}

static void fault_put_hex32(uint32_t v) {
  static const char hx[] = "0123456789abcdef";
  fault_puts("0x");
  for (int i = 7; i >= 0; i--) {
    fault_putc(hx[(v >> (i * 4)) & 0xFu]);
  }
}

void HardFault_Handler(void) {
  uint32_t cfsr = REG32(0xE000ED28u);
  uint32_t hfsr = REG32(0xE000ED2Cu);
  uint32_t mmfar = REG32(0xE000ED34u);
  uint32_t bfar = REG32(0xE000ED38u);
  fault_puts("\nFAULT CFSR=");
  fault_put_hex32(cfsr);
  fault_puts(" HFSR=");
  fault_put_hex32(hfsr);
  fault_puts(" MMFAR=");
  fault_put_hex32(mmfar);
  fault_puts(" BFAR=");
  fault_put_hex32(bfar);
  fault_puts("\n");
  while (1) {}
}

void Default_Handler(void) {
  while (1) {
    /* Hang for debugger / reset */
  }
}

void SysTick_Handler(void) {
  g_ms_ticks++;
  uint32_t now = DWT_CYCCNT;
  g_cyc64 += (uint32_t)(now - g_dwt_last);
  g_dwt_last = now;
}

void Reset_Handler(void) {
  /* Point VTOR at this image's vector table (works at 0x08000000, Slot A, or Slot B). */
  SCB_VTOR = (uint32_t)(uintptr_t)&g_vectors[0];
  /* CRITICAL: enable FPU (CP10, CP11 full access) BEFORE any C code uses VFP. */
  SCB_CPACR |= (0xFu << 20);
  __asm__ volatile("dsb; isb" ::: "memory");

  /* Copy .data from FLASH to RAM. */
  uint32_t *src = &_sidata;
  uint32_t *dst = &_sdata;
  while (dst < &_edata) {
    *dst++ = *src++;
  }

  /* Zero .bss. */
  dst = &_sbss;
  while (dst < &_ebss) {
    *dst++ = 0u;
  }

  stm32_board_init();
  (void)main();
  while (1) {
  }
}

/* ---- GPIO helpers ------------------------------------------------------- */

static void gpio_set_mode(uint32_t base, uint32_t pin, uint32_t mode) {
  uint32_t m = GPIO_MODER(base);
  m &= ~(3u << (pin * 2u));
  m |= (mode << (pin * 2u));
  GPIO_MODER(base) = m;
}

static void gpio_set_af(uint32_t base, uint32_t pin, uint32_t af) {
  if (pin < 8u) {
    uint32_t v = GPIO_AFRL(base);
    v &= ~(0xFu << (pin * 4u));
    v |= (af << (pin * 4u));
    GPIO_AFRL(base) = v;
  } else {
    uint32_t s = (pin - 8u) * 4u;
    uint32_t v = GPIO_AFRH(base);
    v &= ~(0xFu << s);
    v |= (af << s);
    GPIO_AFRH(base) = v;
  }
}

static void gpio_set_speed(uint32_t base, uint32_t pin, uint32_t spd) {
  uint32_t v = GPIO_OSPEEDR(base);
  v &= ~(3u << (pin * 2u));
  v |= (spd << (pin * 2u));
  GPIO_OSPEEDR(base) = v;
}

static void gpio_set_pull(uint32_t base, uint32_t pin, uint32_t pull) {
  uint32_t v = GPIO_PUPDR(base);
  v &= ~(3u << (pin * 2u));
  v |= (pull << (pin * 2u));
  GPIO_PUPDR(base) = v;
}

/* ---- Board Init --------------------------------------------------------- */

void stm32_board_init(void) {
  /* 1. Flash latency: 4 WS + Prefetch + I-cache + D-cache for 80 MHz @ Range 1. */
  FLASH_ACR = 4u | (1u << 8) | (1u << 9) | (1u << 10);
  while ((FLASH_ACR & 0x7u) != 4u) {
  }

  /* 2. Enable HSI16 (16 MHz) and wait until ready. */
  RCC_CR |= (1u << 8);
  while ((RCC_CR & (1u << 10)) == 0u) {
  }

  /* 2b. Switch SYSCLK back to HSI16 if a bootloader already enabled PLL. */
  RCC_CFGR = (RCC_CFGR & ~3u) | 1u; /* SW = HSI16 (01b) */
  while (((RCC_CFGR >> 2) & 3u) != 1u) {
  }

  /* 3. Disable PLL before reconfiguring (if active). */
  RCC_CR &= ~(1u << 24);
  while ((RCC_CR & (1u << 25)) != 0u) {
  }

  /* 4. PLL: HSI16 / 1 * 10 / 2 = 80 MHz SYSCLK.
   *    PLLSRC=2 (HSI16), PLLM=0 (/1), PLLN=10, PLLREN=1, PLLR=0 (/2). */
  RCC_PLLCFGR = (2u << 0) | (0u << 4) | (10u << 8) | (1u << 24) | (0u << 25);
  RCC_CR |= (1u << 24);
  while ((RCC_CR & (1u << 25)) == 0u) {
  }

  /* 5. Switch SYSCLK to PLL. */
  RCC_CFGR = (RCC_CFGR & ~3u) | 3u;
  while (((RCC_CFGR >> 2) & 3u) != 3u) {
  }

  /* 6. Enable peripheral clocks: GPIOA..E, SPI3, I2C2, USART1. */
  RCC_AHB2ENR |= 0x1Fu;
  RCC_APB1ENR1 |= (1u << 15) | (1u << 22); /* SPI3 | I2C2 */
  RCC_APB2ENR |= (1u << 14);               /* USART1 */
  (void)RCC_APB2ENR;

  /* 7. Enable DWT cycle counter (12.5 ns resolution @ 80 MHz). */
  DEMCR |= (1u << 24);
  DWT_CYCCNT = 0u;
  DWT_CTRL |= 1u;
  g_dwt_last = DWT_CYCCNT;
  g_cyc64 = 0u;

  /* 8. SysTick 1 kHz interrupt. */
  SYSTICK_LOAD = (STM32_SYSCLK_HZ / 1000u) - 1u;
  SYSTICK_VAL = 0u;
  SYSTICK_CTRL = 7u; /* CLKSOURCE=CPU | TICKINT | ENABLE */

  /* 9. Status LEDs: LD1=PA5, LD2=PB14 (output push-pull, off). */
  gpio_set_mode(GPIOA_BASE, 5u, 1u);
  GPIO_BSRR(GPIOA_BASE) = (1u << (5u + 16u));
  gpio_set_mode(GPIOB_BASE, 14u, 1u);
  GPIO_BSRR(GPIOB_BASE) = (1u << (14u + 16u));

  /* 10. USART1: PB6=TX (AF7), PB7=RX (AF7, pull-up), 115200 8N1 @ 80 MHz. */
  gpio_set_mode(GPIOB_BASE, 6u, 2u);
  gpio_set_af(GPIOB_BASE, 6u, 7u);
  gpio_set_speed(GPIOB_BASE, 6u, 3u);
  gpio_set_mode(GPIOB_BASE, 7u, 2u);
  gpio_set_af(GPIOB_BASE, 7u, 7u);
  gpio_set_pull(GPIOB_BASE, 7u, 1u);
  gpio_set_speed(GPIOB_BASE, 7u, 3u);

  USART1_CR1 = 0u;
  USART1_BRR = (STM32_SYSCLK_HZ + 57600u) / 115200u; /* 694 */
  USART1_CR1 = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 5); /* UE|RE|TE|RXNEIE */
  NVIC_ISER1 = (1u << (37u - 32u)); /* Enable USART1_IRQn */

  /* 11. ISM43362 control GPIOs:
   *     PE0 = NSS (output push-pull, idle HIGH)
   *     PE1 = CMD_DATA_RDY (input, pull-down)
   *     PE8 = RST (output push-pull, idle HIGH)
   *     PB13 = WAKEUP (output push-pull, LOW) */
  GPIO_BSRR(GPIOE_BASE) = (1u << 0); /* NSS HIGH before output enable */
  gpio_set_mode(GPIOE_BASE, 0u, 1u);
  gpio_set_speed(GPIOE_BASE, 0u, 3u);
  GPIO_OTYPER(GPIOE_BASE) &= ~(1u << 0);

  gpio_set_mode(GPIOE_BASE, 1u, 0u); /* input */
  gpio_set_pull(GPIOE_BASE, 1u, 2u); /* pull-down */

  GPIO_BSRR(GPIOE_BASE) = (1u << 8); /* RST HIGH before output enable */
  gpio_set_mode(GPIOE_BASE, 8u, 1u);
  gpio_set_speed(GPIOE_BASE, 8u, 1u);

  GPIO_BSRR(GPIOB_BASE) = (1u << (13u + 16u)); /* WAKEUP LOW */
  gpio_set_mode(GPIOB_BASE, 13u, 1u);
  gpio_set_speed(GPIOB_BASE, 13u, 1u);

  /* 12. SPI3: PC10=SCK, PC11=MISO, PC12=MOSI (AF6, very high speed). */
  for (uint32_t pin = 10u; pin <= 12u; pin++) {
    gpio_set_mode(GPIOC_BASE, pin, 2u);
    gpio_set_af(GPIOC_BASE, pin, 6u);
    gpio_set_speed(GPIOC_BASE, pin, 3u);
  }
  gpio_set_pull(GPIOC_BASE, 11u, 2u); /* MISO pull-down */

  spi3_set_br(2u); /* /8 = 10 MHz (ISM43362 max spec is 20 MHz) */

  /* 13. I2C2: PB10=SCL, PB11=SDA (AF4, open-drain, pull-up, high speed). */
  for (uint32_t pin = 10u; pin <= 11u; pin++) {
    gpio_set_mode(GPIOB_BASE, pin, 2u);
    gpio_set_af(GPIOB_BASE, pin, 4u);
    GPIO_OTYPER(GPIOB_BASE) |= (1u << pin);
    gpio_set_pull(GPIOB_BASE, pin, 1u);
    gpio_set_speed(GPIOB_BASE, pin, 3u);
  }
  i2c2_set_fast_mode(true); /* 400 kHz @ 80 MHz PCLK1 */

  /* Re-enable interrupts (bootloader masks PRIMASK around VTOR/MSP handoff). */
  __asm__ volatile("cpsie i" ::: "memory");
}

/* ---- Timing & hml_clock_us() -------------------------------------------- */

uint32_t stm32_millis(void) { return g_ms_ticks; }

uint32_t stm32_dwt_cycles(void) { return DWT_CYCCNT; }

uint64_t stm32_micros(void) {
  uint64_t base;
  uint32_t last;
  uint32_t now;
  do {
    base = g_cyc64;
    last = g_dwt_last;
    now = DWT_CYCCNT;
  } while (base != g_cyc64 || last != g_dwt_last);
  uint64_t total = base + (uint32_t)(now - last);
  return total / (STM32_SYSCLK_HZ / 1000000u);
}

uint64_t hml_clock_us(void) { return stm32_micros(); }

void stm32_delay_us(uint32_t us) {
  uint32_t start = DWT_CYCCNT;
  uint32_t ticks = us * (STM32_SYSCLK_HZ / 1000000u);
  while ((uint32_t)(DWT_CYCCNT - start) < ticks) {
  }
}

void stm32_delay_ms(uint32_t ms) {
  uint32_t start = g_ms_ticks;
  while ((uint32_t)(g_ms_ticks - start) < ms) {
    stm32_iwdg_kick();
  }
}

/* ---- USART1 I/O --------------------------------------------------------- */

void uart_putc(char c) {
  while ((USART1_ISR & (1u << 7)) == 0u) {
  }
  USART1_TDR = (uint32_t)(uint8_t)c;
}

void uart_puts(const char *s) {
  if (!s) return;
  while (*s) {
    if (*s == '\n') uart_putc('\r');
    uart_putc(*s++);
  }
}

int uart_printf(const char *fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) uart_puts(buf);
  return n;
}

bool uart_readline_nb(char *buf, size_t cap, size_t *len_io) {
  if (!buf || cap < 2u || !len_io) return false;
  while (g_uart_rx_tail != g_uart_rx_head) {
    char c = (char)g_uart_rx_ring[g_uart_rx_tail];
    g_uart_rx_tail = (uint8_t)(g_uart_rx_tail + 1u);
    if (c == '\r' || c == '\n') {
      if (*len_io == 0u) continue;
      buf[*len_io] = '\0';
      *len_io = 0u;
      return true;
    }
    if (c == '\b' || c == 0x7F) {
      if (*len_io > 0u) (*len_io)--;
      continue;
    }
    if (*len_io + 1u < cap) {
      buf[(*len_io)++] = c;
    }
  }
  return false;
}

/* ---- SPI3 (16-bit Mode 0) ----------------------------------------------- */

void spi3_set_br(uint32_t br_bits) {
  if (br_bits > 7u) br_bits = 7u;
  g_spi3_br = br_bits;
  SPI3_CR1 = 0u;
  /* 16-bit data frame (DS = 0xF), FRXTH = 0 (16-bit RXNE threshold). */
  SPI3_CR2 = (0xFu << 8);
  /* Master, CPOL=0, CPHA=0, SSM=1, SSI=1, BR=br_bits, SPE=1. */
  SPI3_CR1 = (1u << 2) | (br_bits << 3) | (1u << 8) | (1u << 9) | (1u << 6);
  while (SPI3_SR & (1u << 0)) (void)SPI3_DR16;
}

uint32_t spi3_get_br(void) { return g_spi3_br; }

uint32_t spi3_get_hz(void) { return STM32_SYSCLK_HZ >> (g_spi3_br + 1u); }

uint16_t spi3_xfer16(uint16_t out) {
  while ((SPI3_SR & (1u << 1)) == 0u) {
  }
  SPI3_DR16 = out;
  while ((SPI3_SR & (1u << 0)) == 0u) {
  }
  return SPI3_DR16;
}

/* ---- ISM43362 Control Pins & LEDs --------------------------------------- */

void ism_pin_nss(bool low) {
  if (low) GPIO_BSRR(GPIOE_BASE) = (1u << (0u + 16u));
  else GPIO_BSRR(GPIOE_BASE) = (1u << 0u);
}

void ism_pin_rst(bool low) {
  if (low) GPIO_BSRR(GPIOE_BASE) = (1u << (8u + 16u));
  else GPIO_BSRR(GPIOE_BASE) = (1u << 8u);
}

void ism_pin_wakeup(bool high) {
  if (high) GPIO_BSRR(GPIOB_BASE) = (1u << 13u);
  else GPIO_BSRR(GPIOB_BASE) = (1u << (13u + 16u));
}

bool ism_pin_drdy(void) { return (GPIO_IDR(GPIOE_BASE) & (1u << 1u)) != 0u; }

void led1_set(bool on) {
  GPIO_BSRR(GPIOA_BASE) = on ? (1u << 5u) : (1u << (5u + 16u));
}

void led2_set(bool on) {
  GPIO_BSRR(GPIOB_BASE) = on ? (1u << 14u) : (1u << (14u + 16u));
}

void led2_toggle(void) {
  static bool st = false;
  st = !st;
  led2_set(st);
}

/* ---- I2C2 Polling Master (onboard LSM6DSL / HTS221) --------------------- */

void i2c2_set_fast_mode(bool fast_400k) {
  I2C2_CR1 = 0u;
  /* RM0351 TIMINGR @ 80 MHz PCLK1: 400 kHz = 0x00702991, 100 kHz = 0x10909CEC. */
  I2C2_TIMINGR = fast_400k ? 0x00702991u : 0x10909CECu;
  I2C2_CR1 = 1u; /* PE */
}

static bool i2c2_wait_flag(uint32_t mask, uint32_t timeout_ms) {
  uint32_t t0 = stm32_millis();
  while ((uint32_t)(stm32_millis() - t0) < timeout_ms) {
    uint32_t isr = I2C2_ISR;
    if (isr & (1u << 4)) { /* NACKF */
      I2C2_ICR = (1u << 4) | (1u << 5);
      return false;
    }
    if (isr & mask) return true;
  }
  return false;
}

static void i2c2_reset_bus_state(void) {
  I2C2_ICR = (1u << 4) | (1u << 5) | (1u << 8) | (1u << 9);
  if (I2C2_ISR & (1u << 15)) {
    I2C2_CR1 &= ~1u;
    stm32_delay_us(10u);
    I2C2_CR1 |= 1u;
  }
}

bool i2c2_write_reg(uint8_t addr7, uint8_t reg, uint8_t val) {
  i2c2_reset_bus_state();
  I2C2_CR2 = ((uint32_t)addr7 << 1) | (2u << 16) | (1u << 25) | (1u << 13); /* AUTOEND | START */
  if (!i2c2_wait_flag(1u << 1, 10u)) return false; /* TXIS */
  I2C2_TXDR = reg;
  if (!i2c2_wait_flag(1u << 1, 10u)) return false; /* TXIS */
  I2C2_TXDR = val;
  if (!i2c2_wait_flag(1u << 5, 10u)) return false; /* STOPF */
  I2C2_ICR = (1u << 5);
  return true;
}

bool i2c2_read_regs(uint8_t addr7, uint8_t reg, uint8_t *out, size_t len) {
  if (!out || len == 0u || len > 255u) return false;
  i2c2_reset_bus_state();

  /* Write register address (no AUTOEND -> repeated START). */
  I2C2_CR2 = ((uint32_t)addr7 << 1) | (1u << 16) | (1u << 13); /* NBYTES=1 | START */
  if (!i2c2_wait_flag(1u << 1, 10u)) return false; /* TXIS */
  I2C2_TXDR = reg;
  if (!i2c2_wait_flag(1u << 6, 10u)) return false; /* TC */

  /* Repeated START read with AUTOEND. */
  I2C2_CR2 = ((uint32_t)addr7 << 1) | (1u << 10) | ((uint32_t)len << 16) |
             (1u << 25) | (1u << 13);
  for (size_t i = 0u; i < len; i++) {
    if (!i2c2_wait_flag(1u << 2, 10u)) return false; /* RXNE */
    out[i] = (uint8_t)(I2C2_RXDR & 0xFFu);
  }
  if (!i2c2_wait_flag(1u << 5, 10u)) return false; /* STOPF */
  I2C2_ICR = (1u << 5);
  return true;
}

/* ---- System Reset & Heap ------------------------------------------------ */

void stm32_iwdg_kick(void) {
  /* Safe no-op if bootloader did not arm IWDG; reloads counter if armed. */
  IWDG_KR = 0xAAAAu;
}

void stm32_system_reset(void) {
  __asm__ volatile("dsb" ::: "memory");
  SCB_AIRCR = (0x5FAu << 16) | (1u << 2); /* SYSRESETREQ */
  while (1) {
  }
}

void *_sbrk(ptrdiff_t incr) {
  if (!g_heap_end) g_heap_end = &_end;
  uintptr_t prev = (uintptr_t)g_heap_end;
  uintptr_t next = (uintptr_t)((ptrdiff_t)prev + incr);
  uintptr_t limit = (uintptr_t)&_estack - 8192u; /* reserve 8 KB stack */
  if (next > limit || next < (uintptr_t)&_end) {
    errno = ENOMEM;
    return (void *)-1;
  }
  g_heap_end = (char *)next;
  return (void *)prev;
}

size_t stm32_heap_used(void) {
  if (!g_heap_end) return 0u;
  return (size_t)((uintptr_t)g_heap_end - (uintptr_t)&_end);
}

size_t stm32_heap_free(void) {
  uintptr_t limit = (uintptr_t)&_estack - 8192u;
  uintptr_t cur = g_heap_end ? (uintptr_t)g_heap_end : (uintptr_t)&_end;
  if (cur >= limit) return 0u;
  return (size_t)(limit - cur);
}

int _write(int file, char *ptr, int len) {
  (void)file;
  for (int i = 0; i < len; i++) {
    if (ptr[i] == '\n') uart_putc('\r');
    uart_putc(ptr[i]);
  }
  return len;
}

int _read(int file, char *ptr, int len) {
  (void)file;
  (void)ptr;
  (void)len;
  return 0;
}

int _close(int file) {
  (void)file;
  return -1;
}

int _fstat(int file, struct stat *st) {
  (void)file;
  if (st) st->st_mode = S_IFCHR;
  return 0;
}

int _isatty(int file) {
  (void)file;
  return 1;
}

int _lseek(int file, int ptr, int dir) {
  (void)file;
  (void)ptr;
  (void)dir;
  return 0;
}
