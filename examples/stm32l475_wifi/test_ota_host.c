#include "ota_crypto.h"
#include "ota_format.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void hex_to_bytes(const char *hex, uint8_t *out, size_t n) {
  for (size_t i = 0u; i < n; i++) {
    unsigned v = 0u;
    int rc = sscanf(hex + i * 2u, "%2x", &v);
    assert(rc == 1);
    out[i] = (uint8_t)v;
  }
}

static void test_sha256(void) {
  uint8_t d[32], exp[32];
  ota_sha256((const uint8_t *)"abc", 3u, d);
  hex_to_bytes("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", exp, 32u);
  assert(ota_ct_memeq(d, exp, 32u));

  ota_sha256((const uint8_t *)"", 0u, d);
  hex_to_bytes("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", exp, 32u);
  assert(ota_ct_memeq(d, exp, 32u));
  printf("[PASS] SHA-256 golden vectors\n");
}

static void test_hmac_sha256(void) {
  /* RFC 4231 Test Case 2 */
  const uint8_t *key = (const uint8_t *)"Jefe";
  const uint8_t *msg = (const uint8_t *)"what do ya want for nothing?";
  uint8_t mac[32], exp[32];
  ota_hmac_sha256(key, 4u, msg, 28u, mac);
  hex_to_bytes("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", exp, 32u);
  assert(ota_ct_memeq(mac, exp, 32u));
  printf("[PASS] HMAC-SHA256 RFC 4231 vector\n");
}

static void test_ed25519_rfc8032(void) {
  uint8_t pk[32], sig[64], bad_sig[64], bad_pk[32];

  /* RFC 8032 Section 7.1 TEST 1 (empty message) */
  hex_to_bytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk, 32u);
  hex_to_bytes(
      "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
      "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
      sig, 64u);
  assert(ota_ed25519_verify(sig, (const uint8_t *)"", 0u, pk));

  /* 1-bit flip in signature must fail */
  memcpy(bad_sig, sig, 64u);
  bad_sig[17] ^= 0x01u;
  assert(!ota_ed25519_verify(bad_sig, (const uint8_t *)"", 0u, pk));

  /* 1-bit flip in public key must fail */
  memcpy(bad_pk, pk, 32u);
  bad_pk[5] ^= 0x80u;
  assert(!ota_ed25519_verify(sig, (const uint8_t *)"", 0u, bad_pk));

  /* RFC 8032 Section 7.1 TEST 2 (1-byte 0x72) */
  hex_to_bytes("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", pk, 32u);
  hex_to_bytes(
      "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
      "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
      sig, 64u);
  uint8_t m2[1] = { 0x72u };
  assert(ota_ed25519_verify(sig, m2, 1u, pk));
  uint8_t m2_bad[1] = { 0x73u };
  assert(!ota_ed25519_verify(sig, m2_bad, 1u, pk));

  /* RFC 8032 Section 7.1 TEST 3 (2-byte 0xaf82) */
  hex_to_bytes("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", pk, 32u);
  hex_to_bytes(
      "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
      "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
      sig, 64u);
  uint8_t m3[2] = { 0xafu, 0x82u };
  assert(ota_ed25519_verify(sig, m3, 2u, pk));

  /* Non-canonical S >= L must fail */
  memset(bad_sig, 0xFF, 64u);
  assert(!ota_ed25519_verify(bad_sig, m3, 2u, pk));

  printf("[PASS] Ed25519 RFC 8032 vectors #1/#2/#3 + tamper/non-canonical rejections\n");
}

static void test_boot_state_machine(void) {
  hml_ota_state_t st, next;
  uint32_t slot = 0u;
  bool save = false;

  /* 1. Normal confirmed Slot A boot */
  memset(&st, 0, sizeof(st));
  st.magic = HML_OTA_STATE_MAGIC;
  st.seq = 1u;
  st.active_slot = HML_SLOT_A;
  st.confirmed = 1u;
  assert(ota_decide_boot(&st, true, false, &next, &slot, &save) == OTA_BOOT_NORMAL);
  assert(slot == HML_SLOT_A && !save);

  /* 2. Pending trial boot into Slot B */
  st.pending_slot = HML_SLOT_B;
  st.confirmed = 0u;
  st.trial_boots = 0u;
  assert(ota_decide_boot(&st, true, true, &next, &slot, &save) == OTA_BOOT_TRIAL);
  assert(slot == HML_SLOT_B && save && next.trial_boots == 1u && next.seq == 2u);

  /* 3. Trial crashed / IWDG reset (trial_boots==1, confirmed==0) -> auto rollback to A! */
  assert(ota_decide_boot(&next, true, true, &next, &slot, &save) == OTA_BOOT_ROLLBACK);
  assert(slot == HML_SLOT_A && save && next.pending_slot == HML_SLOT_NONE);
  assert(next.confirmed == 1u && next.rollback_count == 1u && next.seq == 3u);

  /* 4. Pending invalid signature -> reject & stay on active A */
  st = next;
  st.pending_slot = HML_SLOT_B;
  st.confirmed = 0u;
  st.trial_boots = 0u;
  assert(ota_decide_boot(&st, true, false, &next, &slot, &save) == OTA_BOOT_ROLLBACK);
  assert(slot == HML_SLOT_A && save && next.rollback_count == 2u);

  /* 5. Fallback if active slot invalid */
  st = next;
  assert(ota_decide_boot(&st, false, true, &next, &slot, &save) == OTA_BOOT_FALLBACK);
  assert(slot == HML_SLOT_B);

  printf("[PASS] Bootloader A/B trial + IWDG rollback state machine\n");
}

static void test_crc32(void) {
  assert(ota_crc32_ieee((const uint8_t *)"123456789", 9u) == 0xCBF43926u);
  printf("[PASS] IEEE CRC-32 golden vector\n");
}

int main(void) {
  test_crc32();
  test_sha256();
  test_hmac_sha256();
  test_ed25519_rfc8032();
  test_boot_state_machine();
  printf("ALL HOST OTA CRYPTO & STATE TESTS PASSED!\n");
  return 0;
}
