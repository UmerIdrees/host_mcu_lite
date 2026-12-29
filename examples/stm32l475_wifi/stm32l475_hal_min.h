#ifndef STM32L475_HAL_MIN_H
#define STM32L475_HAL_MIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STM32_SYSCLK_HZ 80000000u

/* Board init: 80 MHz PLL from HSI16, 4 WS Flash, SysTick 1 kHz, DWT, USART1, SPI3, GPIOs. */
void stm32_board_init(void);

/* Timing (DWT cycle counter @ 80 MHz + SysTick 1 kHz). */
uint32_t stm32_millis(void);
uint64_t stm32_micros(void);
uint32_t stm32_dwt_cycles(void);
void stm32_delay_us(uint32_t us);
void stm32_delay_ms(uint32_t ms);

/* USART1 (ST-LINK VCP @ 115200 8N1 on PB6/PB7). */
void uart_putc(char c);
void uart_puts(const char *s);
int uart_printf(const char *fmt, ...);
bool uart_readline_nb(char *buf, size_t cap, size_t *len_io);

/* SPI3 (ISM43362 eS-WiFi on PC10/PC11/PC12, 16-bit Mode 0). */
void spi3_set_br(uint32_t br_bits);
uint32_t spi3_get_br(void);
uint32_t spi3_get_hz(void);
uint16_t spi3_xfer16(uint16_t out);

/* ISM43362 control pins (PE0=NSS, PE1=CMD_DATA_RDY, PE8=RST, PB13=WAKEUP). */
void ism_pin_nss(bool low);
void ism_pin_rst(bool low);
void ism_pin_wakeup(bool high);
bool ism_pin_drdy(void);

/* Status LEDs (LD1=PA5, LD2=PB14). */
void led1_set(bool on);
void led2_set(bool on);
void led2_toggle(void);

/* I2C2 (onboard B-L475E-IOT01A sensor bus: PB10=SCL, PB11=SDA, AF4). */
void i2c2_set_fast_mode(bool fast_400k);
bool i2c2_write_reg(uint8_t addr7, uint8_t reg, uint8_t val);
bool i2c2_read_regs(uint8_t addr7, uint8_t reg, uint8_t *out, size_t len);

/* System reset, watchdog kick (no-op unless IWDG armed), & heap inspection. */
void stm32_system_reset(void);
void stm32_iwdg_kick(void);
size_t stm32_heap_used(void);
size_t stm32_heap_free(void);

#ifdef __cplusplus
}
#endif

#endif /* STM32L475_HAL_MIN_H */
