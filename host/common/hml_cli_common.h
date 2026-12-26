#ifndef HML_CLI_COMMON_H
#define HML_CLI_COMMON_H

/*
 * hml_cli_common.h -- Shared strict argument-parsing and sleep helpers for
 * host/demo CLIs (kept outside src/core/ so the embedded core stays zero-dep).
 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* Parse an unsigned 64-bit integer (base 0: decimal, 0x hex, 0 octal).
 * Rejects NULL, empty strings, leading signs/whitespace, ERANGE, and trailing
 * characters so malformed inputs fail closed instead of wrapping or truncating. */
static inline bool hml_cli_parse_u64(const char *s, uint64_t *out) {
  if (!s || !out || s[0] == '\0' || s[0] == '-' || s[0] == '+' || s[0] == ' ' || s[0] == '\t') {
    return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 0);
  if (errno != 0 || !end || end == s || *end != '\0') return false;
  *out = (uint64_t)v;
  return true;
}

static inline bool hml_cli_parse_u32(const char *s, uint32_t *out) {
  uint64_t v = 0;
  if (!out || !hml_cli_parse_u64(s, &v) || v > UINT32_MAX) return false;
  *out = (uint32_t)v;
  return true;
}

static inline bool hml_cli_parse_u16(const char *s, uint16_t *out, bool allow_zero) {
  uint32_t v = 0;
  if (!out || !hml_cli_parse_u32(s, &v) || v > 65535u) return false;
  if (!allow_zero && v == 0u) return false;
  *out = (uint16_t)v;
  return true;
}

/* Parse a strict dotted-quad IPv4 string into host-order uint32_t with the
 * first octet in the MSB (matching HML_IP_LOOPBACK == 0x7F000001u). */
static inline bool hml_cli_parse_ipv4(const char *s, uint32_t *out) {
  if (!s || !out) return false;
  uint32_t v = 0;
  const char *p = s;
  for (int i = 0; i < 4; i++) {
    if (*p < '0' || *p > '9') return false;
    uint32_t oct = 0;
    while (*p >= '0' && *p <= '9') {
      oct = oct * 10u + (uint32_t)(*p - '0');
      if (oct > 255u) return false;
      p++;
    }
    v = (v << 8) | oct;
    if (i < 3) {
      if (*p != '.') return false;
      p++;
    }
  }
  if (*p != '\0') return false;
  *out = v;
  return true;
}

static inline void hml_cli_sleep_us(uint64_t us) {
  struct timespec ts;
  ts.tv_sec = (time_t)(us / 1000000ull);
  ts.tv_nsec = (long)((us % 1000000ull) * 1000ull);
  (void)nanosleep(&ts, NULL);
}

#endif  /* HML_CLI_COMMON_H */
