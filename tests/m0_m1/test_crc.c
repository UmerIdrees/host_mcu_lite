/* M0: CRC check vectors and differential equivalence tests. */
#include "hml/hml_crc.h"
#include "hml_test_util.h"

/* Textbook bit-by-bit CCITT-16 (poly 0x1021, init 0xFFFF, no final xor). */
static uint16_t ref_crc16_bitwise(const uint8_t *p, size_t n) {
  uint16_t crc = 0xFFFFu;
  for (size_t i = 0; i < n; i++) {
    crc ^= (uint16_t)((uint16_t)p[i] << 8);
    for (int b = 0; b < 8; b++) {
      if (crc & 0x8000u) crc = (uint16_t)((crc << 1) ^ 0x1021u);
      else crc = (uint16_t)(crc << 1);
    }
  }
  return crc;
}

/* Textbook bit-by-bit IEEE 802.3 CRC-32 (reflected, poly 0xEDB88320). */
static uint32_t ref_crc32_bitwise(const uint8_t *p, size_t n) {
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

int main(void) {
  const char *v = "123456789";
  char a[9];

  CHECK_EQ_U32(hml_crc16(v, 9), 0x29B1u);
  CHECK_EQ_U32(hml_crc32_ieee(v, 9), 0xCBF43926u);

  /* empty-buffer and NULL-data determinism: documented init values, no data */
  CHECK_EQ_U32(hml_crc16(NULL, 0), 0xFFFFu);
  CHECK_EQ_U32(hml_crc32_ieee(NULL, 0), 0x00000000u);
  CHECK_EQ_U32(hml_crc16(NULL, 4), 0xFFFFu);
  CHECK_EQ_U32(hml_crc32_ieee(NULL, 4), 0x00000000u);
  CHECK_EQ_U32(hml_crc16(v, 0), 0xFFFFu);
  CHECK(hml_crc16(v, 0) == hml_crc16(v, 0));
  CHECK(hml_crc32_ieee(v, 0) == hml_crc32_ieee(v, 0));

  /* single bit sensitivity */
  memcpy(a, v, 9);
  uint16_t c16 = hml_crc16(a, 9);
  a[4] = 'X';
  CHECK(hml_crc16(a, 9) != c16);

  uint32_t c32 = hml_crc32_ieee(v, 9);
  memcpy(a, v, 9);
  a[0] = '0';
  CHECK(hml_crc32_ieee(a, 9) != c32);

  /* longer buffer is a different value (length participates) */
  CHECK(hml_crc16(v, 8) != hml_crc16(v, 9));
  CHECK(hml_crc32_ieee(v, 8) != hml_crc32_ieee(v, 9));

  /* differential check against textbook bitwise CCITT-16 & IEEE CRC-32: all 1-byte values */
  for (uint32_t i = 0; i < 256u; i++) {
    uint8_t b = (uint8_t)i;
    CHECK_EQ_U32(hml_crc16(&b, 1), ref_crc16_bitwise(&b, 1));
    CHECK_EQ_U32(hml_crc32_ieee(&b, 1), ref_crc32_bitwise(&b, 1));
  }

  /* differential check: 256 two-byte pairs (i, 255 - i) */
  for (uint32_t i = 0; i < 256u; i++) {
    uint8_t pair[2] = {(uint8_t)i, (uint8_t)(255u - i)};
    CHECK_EQ_U32(hml_crc16(pair, 2), ref_crc16_bitwise(pair, 2));
    CHECK_EQ_U32(hml_crc32_ieee(pair, 2), ref_crc32_bitwise(pair, 2));
  }

  /* differential check: deterministic PRNG buffers across realistic sizes */
  static const size_t k_lens[] = {1, 7, 15, 28, 64, 256, 1024, 1428};
  uint8_t buf[1428];
  uint32_t rng = 0x13579BDFu;
  for (size_t li = 0; li < sizeof(k_lens) / sizeof(k_lens[0]); li++) {
    size_t len = k_lens[li];
    for (size_t i = 0; i < len; i++) {
      rng ^= rng << 13;
      rng ^= rng >> 17;
      rng ^= rng << 5;
      buf[i] = (uint8_t)(rng & 0xFFu);
    }
    CHECK_EQ_U32(hml_crc16(buf, len), ref_crc16_bitwise(buf, len));
    CHECK_EQ_U32(hml_crc32_ieee(buf, len), ref_crc32_bitwise(buf, len));
  }

  /* ESP32 / STM32 benchmark pattern vectors (seed=1, 1024 B & 1428 B) */
  for (size_t i = 0; i < 1428u; i++) {
    buf[i] = (uint8_t)((1u * 31u + i * 7u + 0x5Au) & 0xFFu);
  }
  CHECK_EQ_U32(hml_crc16(buf, 1024u), 0xC4B6u);
  CHECK_EQ_U32(hml_crc16(buf, 1428u), 0x0EC5u);
  CHECK_EQ_U32(hml_crc32_ieee(buf, 1024u), 0x0ADA6E52u);
  CHECK_EQ_U32(hml_crc32_ieee(buf, 1428u), 0x9871460Au);

  TEST_DONE();
}
