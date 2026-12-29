#ifndef HML_OTA_FORMAT_H
#define HML_OTA_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- STM32L475VGT6 1 MB Dual-Bank Flash Layout (2 KB pages) -------------
 * ZERO Option Bytes modified. Bootloader stays untouched in pages 0..15.
 * Software Flash driver hard-rejects writes outside inactive slot / state. */
#define HML_FLASH_BASE      0x08000000u
#define HML_FLASH_END       0x08100000u
#define HML_FLASH_PAGE_SIZE 2048u

#define HML_BOOT_BASE       0x08000000u
#define HML_BOOT_SIZE       (32u * 1024u) /* 0x08000000 .. 0x08007FFF */

#define HML_SLOT_A_BASE     0x08008000u
#define HML_SLOT_A_END      0x0807E000u /* 472 KB: pages 16..251 */
#define HML_SLOT_A_VTOR     (HML_SLOT_A_BASE + HML_SLOT_HDR_SIZE)

#define HML_STATE_A_ADDR    0x0807E000u /* Bank 1 page 252 */
#define HML_STATE_B_ADDR    0x0807F000u /* Bank 1 page 254 */
#define HML_STATE_MIN_ADDR  0x0807E000u
#define HML_STATE_MAX_ADDR  0x08080000u

#define HML_SLOT_B_BASE     0x08080000u
#define HML_SLOT_B_END      0x08100000u /* 512 KB: Bank 2 pages 0..255 */
#define HML_SLOT_B_VTOR     (HML_SLOT_B_BASE + HML_SLOT_HDR_SIZE)

#define HML_SLOT_NONE       0u
#define HML_SLOT_A          1u
#define HML_SLOT_B          2u

#define HML_SLOT_HDR_SIZE   512u    /* 0x200 -> 512-byte aligned VTOR */
#define HML_SLOT_MAX_IMG    262144u /* 256 KB max app payload */

/* ---- OTA Image Header (512 bytes, sits at slot_base) -------------------- */
#define HML_OTA_HDR_MAGIC   0x484D4C4Fu /* "HMLO" */
#define HML_OTA_HDR_VER     1u
#define HML_OTA_FLAG_HANG   0x00000001u /* Fault-inject hang for rollback proof */
#define HML_OTA_SIG_COVER   84u         /* Bytes [0..83]: magic .. sha256 */

typedef struct __attribute__((packed)) {
  uint32_t magic;           /*   0: HML_OTA_HDR_MAGIC */
  uint16_t hdr_ver;         /*   4: HML_OTA_HDR_VER */
  uint16_t target_slot;     /*   6: HML_SLOT_A or HML_SLOT_B */
  uint32_t image_size;      /*   8: firmware payload size after header */
  uint32_t fw_version;      /*  12: firmware version integer */
  uint32_t flags;           /*  16: HML_OTA_FLAG_* */
  char     policy_name[32]; /*  20: NUL-terminated policy identifier */
  uint8_t  sha256[32];      /*  52: SHA-256 over image payload */
  uint8_t  ed25519_sig[64]; /*  84: Ed25519 sig over bytes [0..83] */
  uint8_t  reserved[364];   /* 148: zero-filled to 512 bytes */
} hml_ota_hdr_t;

_Static_assert(sizeof(hml_ota_hdr_t) == HML_SLOT_HDR_SIZE, "hml_ota_hdr_t must be 512 bytes");

/* ---- Ping-Pong OTA Metadata State (64 bytes, 8-byte aligned) ------------ */
#define HML_OTA_STATE_MAGIC 0x484D4C53u /* "HMLS" */

typedef struct __attribute__((aligned(8))) {
  uint32_t magic;          /*  0: HML_OTA_STATE_MAGIC */
  uint32_t seq;            /*  4: monotonic save sequence */
  uint32_t active_slot;    /*  8: confirmed good slot (1=A, 2=B) */
  uint32_t pending_slot;   /* 12: trial slot (0=none, 1=A, 2=B) */
  uint32_t trial_boots;    /* 16: trial boot attempts executed */
  uint32_t confirmed;      /* 20: 1 if current active/pending confirmed */
  uint32_t rollback_count; /* 24: total automatic rollbacks performed */
  uint32_t crc32;          /* 28: IEEE CRC-32 over bytes [0..27] */
  uint32_t pad[8];         /* 32: pad to 64 bytes (8 double-words) */
} hml_ota_state_t;

_Static_assert(sizeof(hml_ota_state_t) == 64u, "hml_ota_state_t must be 64 bytes");

/* ---- Authenticated Binary HMLC Control Extensions ----------------------- */
#define HML_CTRL_FLAG_AUTH  0x0100u /* Payload = [seq u32 BE | inner | hmac16] */
#define HML_CTRL_AUTH_SEQ   4u
#define HML_CTRL_AUTH_TAG   16u
#define HML_CTRL_AUTH_OVH   (HML_CTRL_AUTH_SEQ + HML_CTRL_AUTH_TAG) /* 20 B */

#define HML_CTRL_ERR_NOAUTH 0xA1u
#define HML_CTRL_ERR_BADMAC 0xA2u
#define HML_CTRL_ERR_REPLAY 0xA3u
#define HML_CTRL_ERR_BADSIG 0xA4u
#define HML_CTRL_ERR_FLASH  0xA5u
#define HML_CTRL_ERR_STATE  0xA6u

/* HML1 wireless OTA chunk stream ID */
#define HML_OTA_STREAM_ID   0x07A0u

/* Hardware & OTA Register Map for HML_OP_POKE / HML_OP_READBACK */
#define HML_REG_LD1            0x0001u /* R/W: 0 or 1 */
#define HML_REG_LD2_MODE       0x0002u /* R/W: 0=OFF, 1=ON, 2=BLINK (disables guard) */
#define HML_REG_LD2_BLINK_MS   0x0003u /* R/W: clamped [50..5000] ms */
#define HML_REG_IMU_CFG        0x0010u /* R/W: (odr_hz << 16) | fs_g */
#define HML_REG_IMU_CTRL1_XL   0x0011u /* R:   raw I2C2 CTRL1_XL byte */
#define HML_REG_GUARD_CFG      0x0012u /* R/W: (en<<31)|((thresh_x10&0x7FFF)<<16)|(blink&0xFFFF) */
#define HML_REG_LIVE_TILT_X100 0x0020u /* R:   tilt_deg * 100 */
#define HML_REG_LIVE_AMAG_X1000 0x0021u /* R:  |a| * 1000 */
#define HML_REG_TEMP_RH        0x0022u /* R:   (int16 temp_x100 << 16) | (uint16 rh_x100) */
#define HML_REG_AUTH_STATS     0x0030u /* R:   (auth_ok<<20)|(auth_fail<<10)|replay_fail */
#define HML_REG_OTA_INFO       0x0040u /* R:   (slot<<28)|(confirmed<<24)|(rollbacks<<16)|fw_ver */
#define HML_REG_OTA_SIG_FAILS  0x0041u /* R:   rejected OTA signature count */
#define HML_REG_OTA_BEGIN      0x0050u /* W:   total_bytes (erases inactive slot, resets session) */
#define HML_REG_OTA_COMMIT     0x0051u /* W:   expected_slot (verifies SHA-256 + Ed25519 in Flash) */
#define HML_REG_OTA_REBOOT     0x0052u /* W:   magic 0xB00710AD -> reboot */
#define HML_REG_OTA_STAGED     0x0053u /* R:   bytes written in active OTA session */

#define HML_OTA_REBOOT_MAGIC   0xB00710ADu

/* ---- Boot Decision Helper (shared by bootloader and host unit tests) ---- */
typedef enum {
  OTA_BOOT_NORMAL = 0,
  OTA_BOOT_TRIAL = 1,
  OTA_BOOT_ROLLBACK = 2,
  OTA_BOOT_FALLBACK = 3,
  OTA_BOOT_NONE = 4
} ota_boot_action_t;

static inline uint32_t ota_slot_base(uint32_t slot) {
  if (slot == HML_SLOT_A) return HML_SLOT_A_BASE;
  if (slot == HML_SLOT_B) return HML_SLOT_B_BASE;
  return 0u;
}

static inline uint32_t ota_slot_end(uint32_t slot) {
  if (slot == HML_SLOT_A) return HML_SLOT_A_END;
  if (slot == HML_SLOT_B) return HML_SLOT_B_END;
  return 0u;
}

static inline uint32_t ota_other_slot(uint32_t slot) {
  return (slot == HML_SLOT_A) ? HML_SLOT_B : HML_SLOT_A;
}

/* Pure bootloader decision engine. Updates *st_next and returns which slot to boot.
 * Caller sets *save_state=true when metadata must be persisted before jumping. */
static inline ota_boot_action_t ota_decide_boot(
    const hml_ota_state_t *st_in, bool a_valid, bool b_valid,
    hml_ota_state_t *st_next, uint32_t *boot_slot_out, bool *save_state) {
  if (st_next) *st_next = *st_in;
  if (save_state) *save_state = false;
  if (boot_slot_out) *boot_slot_out = HML_SLOT_NONE;

  uint32_t active = st_in->active_slot;
  uint32_t pending = st_in->pending_slot;
  bool active_ok = (active == HML_SLOT_A) ? a_valid : (active == HML_SLOT_B ? b_valid : false);
  bool pending_ok = (pending == HML_SLOT_A) ? a_valid : (pending == HML_SLOT_B ? b_valid : false);

  /* Case 1: New signed trial image waiting for its first boot. */
  if (pending != HML_SLOT_NONE && st_in->confirmed == 0u && st_in->trial_boots == 0u) {
    if (pending_ok) {
      if (st_next) {
        st_next->seq = st_in->seq + 1u;
        st_next->trial_boots = 1u;
      }
      if (save_state) *save_state = true;
      if (boot_slot_out) *boot_slot_out = pending;
      return OTA_BOOT_TRIAL;
    }
    /* Pending image failed signature check on cold boot -> clear & roll back. */
    if (st_next) {
      st_next->seq = st_in->seq + 1u;
      st_next->pending_slot = HML_SLOT_NONE;
      st_next->trial_boots = 0u;
      st_next->confirmed = 1u;
      st_next->rollback_count = st_in->rollback_count + 1u;
    }
    if (save_state) *save_state = true;
    if (active_ok) {
      if (boot_slot_out) *boot_slot_out = active;
      return OTA_BOOT_ROLLBACK;
    }
  }

  /* Case 2: Trial image booted once but never confirmed (watchdog/crash) -> rollback! */
  if (pending != HML_SLOT_NONE && st_in->confirmed == 0u && st_in->trial_boots >= 1u) {
    if (st_next) {
      st_next->seq = st_in->seq + 1u;
      st_next->pending_slot = HML_SLOT_NONE;
      st_next->trial_boots = 0u;
      st_next->confirmed = 1u;
      st_next->rollback_count = st_in->rollback_count + 1u;
    }
    if (save_state) *save_state = true;
    if (active_ok) {
      if (boot_slot_out) *boot_slot_out = active;
      return OTA_BOOT_ROLLBACK;
    }
  }

  /* Case 3: Normal confirmed boot of active slot. */
  if (active_ok) {
    if (boot_slot_out) *boot_slot_out = active;
    return OTA_BOOT_NORMAL;
  }

  /* Case 4: Emergency fallback to whichever valid slot exists. */
  if (a_valid) {
    if (boot_slot_out) *boot_slot_out = HML_SLOT_A;
    return OTA_BOOT_FALLBACK;
  }
  if (b_valid) {
    if (boot_slot_out) *boot_slot_out = HML_SLOT_B;
    return OTA_BOOT_FALLBACK;
  }
  return OTA_BOOT_NONE;
}

#ifdef __cplusplus
}
#endif

#endif /* HML_OTA_FORMAT_H */
