#include "hml/hml_crc.h"

/* CCITT-16, poly 0x1021, init 0xFFFF, no final xor.
 * Branchless byte-at-a-time reduction using the sparse polynomial
 * x^16 + x^12 + x^5 + 1 (zero lookup table, zero inner loop). */
uint16_t hml_crc16(const void *data, size_t n) {
  if (!data) return 0xFFFFu;
  const uint8_t *p = (const uint8_t *)data;
  uint16_t crc = 0xFFFFu;
  for (size_t i = 0; i < n; i++) {
    uint16_t x = (uint16_t)((crc >> 8) ^ p[i]);
    x ^= (uint16_t)(x >> 4);
    crc = (uint16_t)((uint16_t)(crc << 8) ^ (uint16_t)(x << 12) ^ (uint16_t)(x << 5) ^ x);
  }
  return crc;
}

/* IEEE 802.3 CRC-32 (reflected, poly 0xEDB88320), used for RoCEv2 ICRC payload. */
uint32_t hml_crc32_ieee(const void *data, size_t n) {
  if (!data) return 0u;
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    crc ^= p[i];
    for (int b = 0; b < 8; b++) {
      if (crc & 1u) crc = (crc >> 1) ^ 0xEDB88320u;
      else crc >>= 1;
    }
  }
  return ~crc;
}
