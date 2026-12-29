#ifndef HML_OTA_CRYPTO_H
#define HML_OTA_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SHA-256 (FIPS 180-4) ----------------------------------------------- */
typedef struct {
  uint32_t h[8];
  uint64_t total_bits;
  uint8_t  buf[64];
  size_t   buf_len;
} ota_sha256_ctx_t;

void ota_sha256_init(ota_sha256_ctx_t *ctx);
void ota_sha256_update(ota_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void ota_sha256_final(ota_sha256_ctx_t *ctx, uint8_t out[32]);
void ota_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

/* ---- HMAC-SHA256 (RFC 2104) --------------------------------------------- */
void ota_hmac_sha256(const uint8_t *key, size_t key_len,
                     const uint8_t *msg, size_t msg_len,
                     uint8_t out[32]);

/* ---- Constant-time byte compare ----------------------------------------- */
bool ota_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n);

/* ---- IEEE CRC-32 (metadata integrity) ----------------------------------- */
uint32_t ota_crc32_ieee(const uint8_t *data, size_t len);

/* ---- Ed25519 signature verification (RFC 8032, pure C11 SHA-512) --------
 * Returns true iff sig[0..63] is a valid canonical Ed25519 signature over
 * msg[0..msg_len-1] under public key pk[0..31]. Zero heap allocation. */
bool ota_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                        const uint8_t pk[32]);

#ifdef __cplusplus
}
#endif

#endif /* HML_OTA_CRYPTO_H */
