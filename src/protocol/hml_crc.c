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

/* IEEE 802.3 CRC-32 (reflected, poly 0xEDB88320), used for RoCEv2 ICRC payload.
 * 16-entry (64-byte) branchless nibble lookup table: ~3-4x faster than bitwise
 * with minimal Flash footprint and zero inner loop branches. */
static const uint32_t k_crc32_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t hml_crc32_ieee(const void *data, size_t n) {
  if (!data) return 0u;
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    crc ^= p[i];
    crc = (crc >> 4) ^ k_crc32_nibble[crc & 0x0Fu];
    crc = (crc >> 4) ^ k_crc32_nibble[crc & 0x0Fu];
  }
  return ~crc;
}
