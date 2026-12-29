/*
 * Bare-metal RM0351 Flash driver for STM32L475VGT6 (1 MB dual-bank, 2 KB pages).
 *
 * SAFETY GUARANTEES (BORROWED BOARD):
 *   - NEVER accesses or writes Option Bytes (no OPTKEYR / OPTR / WRP / PCROP / BFB2).
 *   - NEVER erases or writes bootloader region (0x08000000 .. 0x08007FFF).
 *   - Hard software bounds check against caller-supplied [min_allowed, max_allowed).
 */

#include "stm32l4_flash.h"
#include "ota_crypto.h"

#include <string.h>

#define REG32(addr) (*(volatile uint32_t *)(addr))

#define FLASH_BASE_REG 0x40022000u
#define FLASH_ACR      REG32(FLASH_BASE_REG + 0x00u)
#define FLASH_KEYR     REG32(FLASH_BASE_REG + 0x08u)
#define FLASH_SR       REG32(FLASH_BASE_REG + 0x10u)
#define FLASH_CR       REG32(FLASH_BASE_REG + 0x14u)

#define FLASH_KEY1     0x45670123u
#define FLASH_KEY2     0xCDEF89ABu

#define FLASH_SR_BSY   (1u << 16)
#define FLASH_SR_ERRS  0x0000C3FAu

#define FLASH_CR_PG    (1u << 0)
#define FLASH_CR_PER   (1u << 1)
#define FLASH_CR_PNB_MASK (0xFFu << 3)
#define FLASH_CR_BKER  (1u << 11)
#define FLASH_CR_STRT  (1u << 16)
#define FLASH_CR_LOCK  (1u << 31)

#define FLASH_ACR_ICEN  (1u << 9)
#define FLASH_ACR_DCEN  (1u << 10)
#define FLASH_ACR_ICRST (1u << 11)
#define FLASH_ACR_DCRST (1u << 12)

#define IWDG_KR_REG    REG32(0x40003000u)

static uint32_t g_last_flash_sr = 0u;

uint32_t stm32_flash_last_err(void) { return g_last_flash_sr; }

static inline uint32_t flash_irq_save(void) {
  uint32_t primask;
  __asm__ volatile("mrs %0, primask; cpsid i" : "=r"(primask) :: "memory");
  return primask;
}

static inline void flash_irq_restore(uint32_t primask) {
  __asm__ volatile("msr primask, %0" :: "r"(primask) : "memory");
}

static inline void flash_iwdg_kick(void) {
  IWDG_KR_REG = 0xAAAAu;
}

static void flash_wait_busy(void) {
  while (FLASH_SR & FLASH_SR_BSY) {
    flash_iwdg_kick();
  }
}

static void flash_clear_errors(void) {
  uint32_t err = FLASH_SR & FLASH_SR_ERRS;
  if (err) FLASH_SR = err;
}

static uint32_t flash_caches_disable(void) {
  uint32_t saved_acr = FLASH_ACR;
  FLASH_ACR = saved_acr & ~(FLASH_ACR_ICEN | FLASH_ACR_DCEN);
  __asm__ volatile("dsb; isb" ::: "memory");
  return saved_acr;
}

static void flash_caches_reset_restore(uint32_t saved_acr) {
  uint32_t base = saved_acr & ~(FLASH_ACR_ICEN | FLASH_ACR_DCEN | FLASH_ACR_ICRST | FLASH_ACR_DCRST);
  FLASH_ACR = base | FLASH_ACR_ICRST | FLASH_ACR_DCRST;
  __asm__ volatile("dsb; isb" ::: "memory");
  FLASH_ACR = base;
  __asm__ volatile("dsb; isb" ::: "memory");
  FLASH_ACR = saved_acr & ~(FLASH_ACR_ICRST | FLASH_ACR_DCRST);
  __asm__ volatile("dsb; isb" ::: "memory");
}

static void flash_unlock(void) {
  flash_wait_busy();
  if (FLASH_CR & FLASH_CR_LOCK) {
    FLASH_KEYR = FLASH_KEY1;
    FLASH_KEYR = FLASH_KEY2;
  }
  flash_clear_errors();
}

static void flash_lock(void) {
  FLASH_CR |= FLASH_CR_LOCK;
}

static bool range_allowed(uint32_t addr, size_t len,
                          uint32_t min_allowed, uint32_t max_allowed) {
  if (len == 0u) return true;
  if (addr < HML_SLOT_A_BASE) return false; /* Never touch 32 KB bootloader! */
  if (addr < min_allowed || max_allowed > HML_FLASH_END) return false;
  if (len > (size_t)(max_allowed - addr)) return false;
  return true;
}

bool stm32_flash_erase_range(uint32_t addr, size_t len,
                             uint32_t min_allowed, uint32_t max_allowed) {
  if (len == 0u) return true;
  if (!range_allowed(addr, len, min_allowed, max_allowed)) {
    g_last_flash_sr = 0xBAD00001u;
    return false;
  }

  uint32_t start_page = (addr - HML_FLASH_BASE) / HML_FLASH_PAGE_SIZE;
  uint32_t end_addr = addr + (uint32_t)len - 1u;
  uint32_t end_page = (end_addr - HML_FLASH_BASE) / HML_FLASH_PAGE_SIZE;

  g_last_flash_sr = 0u;
  uint32_t saved_acr = flash_caches_disable();
  flash_unlock();
  bool ok = true;
  for (uint32_t page = start_page; page <= end_page; page++) {
    flash_iwdg_kick();
    flash_clear_errors();
    uint32_t bker = (page >= 256u) ? FLASH_CR_BKER : 0u;
    uint32_t pnb = (page & 0xFFu) << 3;
    /* Mask IRQs briefly only for single Bank 1 page erase (avoid stalling Bank 2). */
    bool bank1 = (page < 256u);
    uint32_t pm = bank1 ? flash_irq_save() : 0u;
    uint32_t cr = FLASH_CR;
    cr &= ~(FLASH_CR_PG | FLASH_CR_PER | FLASH_CR_PNB_MASK | FLASH_CR_BKER);
    cr |= FLASH_CR_PER | pnb | bker;
    FLASH_CR = cr;
    __asm__ volatile("dsb" ::: "memory");
    FLASH_CR = cr | FLASH_CR_STRT;
    flash_wait_busy();
    cr &= ~(FLASH_CR_PER | FLASH_CR_PNB_MASK | FLASH_CR_BKER | FLASH_CR_STRT);
    FLASH_CR = cr;
    if (bank1) flash_irq_restore(pm);
    uint32_t sr = FLASH_SR;
    if (sr & FLASH_SR_ERRS) {
      g_last_flash_sr = sr;
      flash_clear_errors();
      ok = false;
      break;
    }
  }
  flash_lock();
  flash_caches_reset_restore(saved_acr);
  return ok;
}

bool stm32_flash_write64(uint32_t addr, const uint8_t *data, size_t len,
                         uint32_t min_allowed, uint32_t max_allowed) {
  if (!data && len > 0u) return false;
  if (len == 0u) return true;
  if ((addr & 7u) != 0u) {
    g_last_flash_sr = 0xBAD00002u;
    return false;
  }
  size_t padded_len = (len + 7u) & ~(size_t)7u;
  if (!range_allowed(addr, padded_len, min_allowed, max_allowed)) {
    g_last_flash_sr = 0xBAD00003u;
    return false;
  }

  g_last_flash_sr = 0u;
  uint32_t saved_acr = flash_caches_disable();
  flash_unlock();
  bool ok = true;
  size_t off = 0u;
  while (off < len) {
    uint8_t chunk[8];
    memset(chunk, 0xFF, sizeof(chunk));
    size_t take = len - off;
    if (take > 8u) take = 8u;
    memcpy(chunk, data + off, take);

    uint32_t w0, w1;
    memcpy(&w0, chunk + 0, 4u);
    memcpy(&w1, chunk + 4, 4u);

    flash_iwdg_kick();
    flash_clear_errors();
    uint32_t pm = flash_irq_save();
    FLASH_CR |= FLASH_CR_PG;
    __asm__ volatile("dsb" ::: "memory");
    REG32(addr + (uint32_t)off) = w0;
    __asm__ volatile("isb" ::: "memory");
    REG32(addr + (uint32_t)off + 4u) = w1;
    flash_wait_busy();
    FLASH_CR &= ~FLASH_CR_PG;
    flash_irq_restore(pm);

    uint32_t sr = FLASH_SR;
    if (sr & FLASH_SR_ERRS) {
      g_last_flash_sr = sr;
      flash_clear_errors();
      ok = false;
      break;
    }
    if (REG32(addr + (uint32_t)off) != w0 || REG32(addr + (uint32_t)off + 4u) != w1) {
      g_last_flash_sr = 0xBAD00004u;
      ok = false;
      break;
    }
    off += 8u;
  }
  flash_lock();
  flash_caches_reset_restore(saved_acr);
  return ok;
}

static bool state_valid(const hml_ota_state_t *st) {
  if (st->magic != HML_OTA_STATE_MAGIC) return false;
  if (st->active_slot != HML_SLOT_A && st->active_slot != HML_SLOT_B) return false;
  if (st->pending_slot != HML_SLOT_NONE &&
      st->pending_slot != HML_SLOT_A &&
      st->pending_slot != HML_SLOT_B) return false;
  return ota_crc32_ieee((const uint8_t *)st, 28u) == st->crc32;
}

bool ota_state_load(hml_ota_state_t *out) {
  if (!out) return false;
  hml_ota_state_t a, b;
  memcpy(&a, (const void *)HML_STATE_A_ADDR, sizeof(a));
  memcpy(&b, (const void *)HML_STATE_B_ADDR, sizeof(b));
  bool va = state_valid(&a);
  bool vb = state_valid(&b);

  if (va && vb) {
    *out = (a.seq >= b.seq) ? a : b;
    return true;
  }
  if (va) { *out = a; return true; }
  if (vb) { *out = b; return true; }

  /* Default factory state: Slot A active & confirmed. */
  memset(out, 0, sizeof(*out));
  out->magic = HML_OTA_STATE_MAGIC;
  out->seq = 1u;
  out->active_slot = HML_SLOT_A;
  out->pending_slot = HML_SLOT_NONE;
  out->confirmed = 1u;
  out->crc32 = ota_crc32_ieee((const uint8_t *)out, 28u);
  return false;
}

bool ota_state_save(const hml_ota_state_t *st_in) {
  if (!st_in) return false;
  hml_ota_state_t cur;
  bool had = ota_state_load(&cur);

  hml_ota_state_t copy;
  memset(&copy, 0, sizeof(copy));
  copy = *st_in;
  copy.magic = HML_OTA_STATE_MAGIC;
  if (had && copy.seq <= cur.seq) copy.seq = cur.seq + 1u;
  copy.crc32 = ota_crc32_ieee((const uint8_t *)&copy, 28u);

  /* Ping-pong to whichever metadata page is NOT holding the latest record. */
  hml_ota_state_t a, b;
  memcpy(&a, (const void *)HML_STATE_A_ADDR, sizeof(a));
  memcpy(&b, (const void *)HML_STATE_B_ADDR, sizeof(b));
  bool va = state_valid(&a);
  bool vb = state_valid(&b);
  uint32_t target = HML_STATE_A_ADDR;
  if (va && (!vb || a.seq >= b.seq)) {
    target = HML_STATE_B_ADDR;
  }
  if (!stm32_flash_erase_range(target, HML_FLASH_PAGE_SIZE,
                               HML_STATE_MIN_ADDR, HML_STATE_MAX_ADDR)) {
    return false;
  }
  return stm32_flash_write64(target, (const uint8_t *)&copy, sizeof(copy),
                             HML_STATE_MIN_ADDR, HML_STATE_MAX_ADDR);
}

bool ota_verify_slot(uint32_t slot_id, const uint8_t ed25519_pk[32],
                     hml_ota_hdr_t *hdr_out) {
  uint32_t base = ota_slot_base(slot_id);
  uint32_t end = ota_slot_end(slot_id);
  if (base == 0u || end == 0u || !ed25519_pk) return false;

  hml_ota_hdr_t hdr;
  memcpy(&hdr, (const void *)base, sizeof(hdr));
  if (hdr.magic != HML_OTA_HDR_MAGIC) return false;
  if (hdr.hdr_ver != HML_OTA_HDR_VER) return false;
  if (hdr.target_slot != slot_id) return false;
  if (hdr.image_size < 256u || hdr.image_size > HML_SLOT_MAX_IMG) return false;
  if (base + HML_SLOT_HDR_SIZE + hdr.image_size > end) return false;

  /* 1. Verify Ed25519 signature over header bytes [0..83] (incl. SHA-256). */
  if (!ota_ed25519_verify(hdr.ed25519_sig, (const uint8_t *)&hdr,
                          HML_OTA_SIG_COVER, ed25519_pk)) {
    return false;
  }

  /* 2. Verify SHA-256 over the full firmware payload stored in Flash. */
  uint8_t digest[32];
  ota_sha256_ctx_t ctx;
  ota_sha256_init(&ctx);
  const uint8_t *img = (const uint8_t *)(base + HML_SLOT_HDR_SIZE);
  size_t off = 0u;
  while (off < hdr.image_size) {
    size_t step = hdr.image_size - off;
    if (step > 4096u) step = 4096u;
    ota_sha256_update(&ctx, img + off, step);
    off += step;
    flash_iwdg_kick();
  }
  ota_sha256_final(&ctx, digest);
  if (!ota_ct_memeq(digest, hdr.sha256, 32u)) return false;

  /* 3. Basic vector-table sanity: initial MSP in SRAM1, Reset_Handler in slot. */
  uint32_t msp, reset_vec;
  memcpy(&msp, img + 0, 4u);
  memcpy(&reset_vec, img + 4, 4u);
  if (msp < 0x20001000u || msp > 0x20018000u) return false;
  if (reset_vec < (base + HML_SLOT_HDR_SIZE) || reset_vec >= end || (reset_vec & 1u) == 0u) {
    return false;
  }

  if (hdr_out) *hdr_out = hdr;
  return true;
}
