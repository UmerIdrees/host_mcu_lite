#ifndef STM32L4_FLASH_H
#define STM32L4_FLASH_H

#include "ota_format.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Erase 2 KB Flash pages covering [addr, addr + len).
 * Hard-rejects any range touching bootloader (< 0x08008000) or outside
 * [min_allowed, max_allowed). ZERO Option Bytes registers are ever accessed. */
bool stm32_flash_erase_range(uint32_t addr, size_t len,
                             uint32_t min_allowed, uint32_t max_allowed);

/* Program 64-bit double-words into [addr, addr + len) (tail padded with 0xFF).
 * addr must be 8-byte aligned and strictly within [min_allowed, max_allowed). */
bool stm32_flash_write64(uint32_t addr, const uint8_t *data, size_t len,
                         uint32_t min_allowed, uint32_t max_allowed);

/* Last FLASH_SR value observed on error (0 if clean). */
uint32_t stm32_flash_last_err(void);

/* Ping-pong OTA metadata persistence (0x0807E000 / 0x0807F000). */
bool ota_state_load(hml_ota_state_t *out);
bool ota_state_save(const hml_ota_state_t *st);

/* Verify a staged/active slot's 512 B header + SHA-256 + Ed25519 signature. */
bool ota_verify_slot(uint32_t slot_id, const uint8_t ed25519_pk[32],
                     hml_ota_hdr_t *hdr_out);

#ifdef __cplusplus
}
#endif

#endif /* STM32L4_FLASH_H */
