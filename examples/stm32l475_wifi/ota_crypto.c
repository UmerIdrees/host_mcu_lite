/*
 * Self-contained pure-C11 cryptography for STM32L475VGT6 OTA & HMLC control auth.
 *   - SHA-256 (FIPS 180-4)
 *   - HMAC-SHA256 (RFC 2104)
 *   - SHA-512 (FIPS 180-4)
 *   - Ed25519 verify (RFC 8032, TweetNaCl-style GF(2^255-19) field arithmetic)
 *   - IEEE CRC-32
 *
 * Zero heap allocation, zero external dependencies, strict C11.
 */

#include "ota_crypto.h"

#include <string.h>

/* ---- Helpers ------------------------------------------------------------ */

static inline uint32_t rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static inline uint64_t rotr64(uint64_t x, unsigned n) {
  return (x >> n) | (x << (64u - n));
}

static inline uint32_t load_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void store_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)(v);
}

static inline uint64_t load_be64(const uint8_t *p) {
  return ((uint64_t)load_be32(p) << 32) | (uint64_t)load_be32(p + 4);
}

static inline void store_be64(uint8_t *p, uint64_t v) {
  store_be32(p, (uint32_t)(v >> 32));
  store_be32(p + 4, (uint32_t)(v));
}

bool ota_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n) {
  uint8_t diff = 0u;
  for (size_t i = 0u; i < n; i++) {
    diff |= (uint8_t)(a[i] ^ b[i]);
  }
  return diff == 0u;
}

uint32_t ota_crc32_ieee(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0u; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

/* ---- SHA-256 ------------------------------------------------------------ */

static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void sha256_compress(ota_sha256_ctx_t *ctx, const uint8_t block[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) w[i] = load_be32(block + i * 4);
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
  uint32_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + S1 + ch + K256[i] + w[i];
    uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
  ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

void ota_sha256_init(ota_sha256_ctx_t *ctx) {
  ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
  ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
  ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
  ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
  ctx->total_bits = 0u;
  ctx->buf_len = 0u;
}

void ota_sha256_update(ota_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
  ctx->total_bits += (uint64_t)len * 8u;
  while (len > 0u) {
    size_t take = 64u - ctx->buf_len;
    if (take > len) take = len;
    memcpy(ctx->buf + ctx->buf_len, data, take);
    ctx->buf_len += take;
    data += take;
    len -= take;
    if (ctx->buf_len == 64u) {
      sha256_compress(ctx, ctx->buf);
      ctx->buf_len = 0u;
    }
  }
}

void ota_sha256_final(ota_sha256_ctx_t *ctx, uint8_t out[32]) {
  ctx->buf[ctx->buf_len++] = 0x80u;
  if (ctx->buf_len > 56u) {
    memset(ctx->buf + ctx->buf_len, 0, 64u - ctx->buf_len);
    sha256_compress(ctx, ctx->buf);
    ctx->buf_len = 0u;
  }
  memset(ctx->buf + ctx->buf_len, 0, 56u - ctx->buf_len);
  store_be64(ctx->buf + 56, ctx->total_bits);
  sha256_compress(ctx, ctx->buf);
  for (int i = 0; i < 8; i++) store_be32(out + i * 4, ctx->h[i]);
}

void ota_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  ota_sha256_ctx_t ctx;
  ota_sha256_init(&ctx);
  if (data && len > 0u) ota_sha256_update(&ctx, data, len);
  ota_sha256_final(&ctx, out);
}

/* ---- HMAC-SHA256 -------------------------------------------------------- */

void ota_hmac_sha256(const uint8_t *key, size_t key_len,
                     const uint8_t *msg, size_t msg_len,
                     uint8_t out[32]) {
  uint8_t kblk[64];
  memset(kblk, 0, sizeof(kblk));
  if (key_len > 64u) {
    ota_sha256(key, key_len, kblk);
  } else if (key && key_len > 0u) {
    memcpy(kblk, key, key_len);
  }

  uint8_t ipad[64], opad[64];
  for (int i = 0; i < 64; i++) {
    ipad[i] = (uint8_t)(kblk[i] ^ 0x36u);
    opad[i] = (uint8_t)(kblk[i] ^ 0x5Cu);
  }

  uint8_t inner[32];
  ota_sha256_ctx_t ctx;
  ota_sha256_init(&ctx);
  ota_sha256_update(&ctx, ipad, 64u);
  if (msg && msg_len > 0u) ota_sha256_update(&ctx, msg, msg_len);
  ota_sha256_final(&ctx, inner);

  ota_sha256_init(&ctx);
  ota_sha256_update(&ctx, opad, 64u);
  ota_sha256_update(&ctx, inner, 32u);
  ota_sha256_final(&ctx, out);
}

/* ---- SHA-512 (for RFC 8032 Ed25519) ------------------------------------- */

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull
};

typedef struct {
  uint64_t h[8];
  uint64_t total_bytes;
  uint8_t  buf[128];
  size_t   buf_len;
} sha512_ctx_t;

static void sha512_compress(sha512_ctx_t *ctx, const uint8_t block[128]) {
  uint64_t w[80];
  for (int i = 0; i < 16; i++) w[i] = load_be64(block + i * 8);
  for (int i = 16; i < 80; i++) {
    uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
    uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint64_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
  uint64_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
  for (int i = 0; i < 80; i++) {
    uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
    uint64_t ch = (e & f) ^ ((~e) & g);
    uint64_t t1 = h + S1 + ch + K512[i] + w[i];
    uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
    uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint64_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
  ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

static void sha512_init(sha512_ctx_t *ctx) {
  ctx->h[0] = 0x6a09e667f3bcc908ull; ctx->h[1] = 0xbb67ae8584caa73bull;
  ctx->h[2] = 0x3c6ef372fe94f82bull; ctx->h[3] = 0xa54ff53a5f1d36f1ull;
  ctx->h[4] = 0x510e527fade682d1ull; ctx->h[5] = 0x9b05688c2b3e6c1full;
  ctx->h[6] = 0x1f83d9abfb41bd6bull; ctx->h[7] = 0x5be0cd19137e2179ull;
  ctx->total_bytes = 0u;
  ctx->buf_len = 0u;
}

static void sha512_update(sha512_ctx_t *ctx, const uint8_t *data, size_t len) {
  ctx->total_bytes += len;
  while (len > 0u) {
    size_t take = 128u - ctx->buf_len;
    if (take > len) take = len;
    memcpy(ctx->buf + ctx->buf_len, data, take);
    ctx->buf_len += take;
    data += take;
    len -= take;
    if (ctx->buf_len == 128u) {
      sha512_compress(ctx, ctx->buf);
      ctx->buf_len = 0u;
    }
  }
}

static void sha512_final(sha512_ctx_t *ctx, uint8_t out[64]) {
  uint64_t bits_lo = ctx->total_bytes << 3;
  uint64_t bits_hi = ctx->total_bytes >> 61;
  ctx->buf[ctx->buf_len++] = 0x80u;
  if (ctx->buf_len > 112u) {
    memset(ctx->buf + ctx->buf_len, 0, 128u - ctx->buf_len);
    sha512_compress(ctx, ctx->buf);
    ctx->buf_len = 0u;
  }
  memset(ctx->buf + ctx->buf_len, 0, 112u - ctx->buf_len);
  store_be64(ctx->buf + 112, bits_hi);
  store_be64(ctx->buf + 120, bits_lo);
  sha512_compress(ctx, ctx->buf);
  for (int i = 0; i < 8; i++) store_be64(out + i * 8, ctx->h[i]);
}

/* ---- RFC 8032 Ed25519 Verify (TweetNaCl GF(2^255-19) field arithmetic) -- */

typedef int64_t gf[16];

static const gf GF0 = { 0 };
static const gf GF1 = { 1 };
static const gf D2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
static const gf D = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
static const gf X_BASE = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
static const gf Y_BASE = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};
static const gf I_SQRT = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};
static const uint8_t L_ORD[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
};

static void gf_set(gf r, const gf a) { memcpy(r, a, sizeof(gf)); }

static void gf_car(gf o) {
  for (int i = 0; i < 16; i++) {
    o[i] += (1LL << 16);
    int64_t c = o[i] >> 16;
    o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
    o[i] -= c * 65536LL;
  }
}

static void gf_sel(gf p, gf q, int b) {
  int64_t c = ~(b - 1);
  for (int i = 0; i < 16; i++) {
    int64_t t = c & (p[i] ^ q[i]);
    p[i] ^= t;
    q[i] ^= t;
  }
}

static void gf_pack(uint8_t o[32], const gf n) {
  gf m, t;
  for (int i = 0; i < 16; i++) t[i] = n[i];
  gf_car(t); gf_car(t); gf_car(t);
  for (int j = 0; j < 2; j++) {
    m[0] = t[0] - 0xffed;
    for (int i = 1; i < 15; i++) {
      m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
      m[i - 1] &= 0xffff;
    }
    m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
    int b = (int)((m[15] >> 16) & 1);
    m[14] &= 0xffff;
    gf_sel(t, m, 1 - b);
  }
  for (int i = 0; i < 16; i++) {
    o[2 * i] = (uint8_t)(t[i] & 0xff);
    o[2 * i + 1] = (uint8_t)(t[i] >> 8);
  }
}

static int gf_neq(const gf a, const gf b) {
  uint8_t c[32], d[32];
  gf_pack(c, a);
  gf_pack(d, b);
  return !ota_ct_memeq(c, d, 32u);
}

static uint8_t gf_par(const gf a) {
  uint8_t d[32];
  gf_pack(d, a);
  return (uint8_t)(d[0] & 1u);
}

static void gf_unpack(gf o, const uint8_t n[32]) {
  for (int i = 0; i < 16; i++) {
    o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
  }
  o[15] &= 0x7fff;
}

static void gf_add(gf o, const gf a, const gf b) {
  for (int i = 0; i < 16; i++) o[i] = a[i] + b[i];
}

static void gf_sub(gf o, const gf a, const gf b) {
  for (int i = 0; i < 16; i++) o[i] = a[i] - b[i];
}

static void gf_mul(gf o, const gf a, const gf b) {
  int64_t t[31];
  memset(t, 0, sizeof(t));
  for (int i = 0; i < 16; i++) {
    for (int j = 0; j < 16; j++) {
      t[i + j] += a[i] * b[j];
    }
  }
  for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
  for (int i = 0; i < 16; i++) o[i] = t[i];
  gf_car(o); gf_car(o);
}

static void gf_sq(gf o, const gf a) { gf_mul(o, a, a); }

static void gf_inv(gf o, const gf i) {
  gf c;
  gf_set(c, i);
  for (int a = 253; a >= 0; a--) {
    gf_sq(c, c);
    if (a != 2 && a != 4) gf_mul(c, c, i);
  }
  gf_set(o, c);
}

static void gf_pow2523(gf o, const gf i) {
  gf c;
  gf_set(c, i);
  for (int a = 250; a >= 0; a--) {
    gf_sq(c, c);
    if (a != 1) gf_mul(c, c, i);
  }
  gf_set(o, c);
}

static void ed_cswap(gf p[4], gf q[4], int b) {
  for (int i = 0; i < 4; i++) gf_sel(p[i], q[i], b);
}

static void ed_add(gf p[4], gf q[4]) {
  gf a, b, c, d, t, e, f, g, h;
  gf_sub(a, p[1], p[0]);
  gf_sub(t, q[1], q[0]);
  gf_mul(a, a, t);
  gf_add(b, p[0], p[1]);
  gf_add(t, q[0], q[1]);
  gf_mul(b, b, t);
  gf_mul(c, p[3], q[3]);
  gf_mul(c, c, D2);
  gf_mul(d, p[2], q[2]);
  gf_add(d, d, d);
  gf_sub(e, b, a);
  gf_sub(f, d, c);
  gf_add(g, d, c);
  gf_add(h, b, a);
  gf_mul(p[0], e, f);
  gf_mul(p[1], h, g);
  gf_mul(p[2], g, f);
  gf_mul(p[3], e, h);
}

static void ed_scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
  gf_set(p[0], GF0);
  gf_set(p[1], GF1);
  gf_set(p[2], GF1);
  gf_set(p[3], GF0);
  for (int i = 255; i >= 0; i--) {
    uint8_t b = (uint8_t)((s[i / 8] >> (i & 7)) & 1u);
    ed_cswap(p, q, b);
    ed_add(q, p);
    ed_add(p, p);
    ed_cswap(p, q, b);
  }
}

static void ed_scalarbase(gf p[4], const uint8_t s[32]) {
  gf q[4];
  gf_set(q[0], X_BASE);
  gf_set(q[1], Y_BASE);
  gf_set(q[2], GF1);
  gf_mul(q[3], X_BASE, Y_BASE);
  ed_scalarmult(p, q, s);
}

static void ed_pack(uint8_t r[32], gf p[4]) {
  gf tx, ty, zi;
  gf_inv(zi, p[2]);
  gf_mul(tx, p[0], zi);
  gf_mul(ty, p[1], zi);
  gf_pack(r, ty);
  r[31] ^= (uint8_t)(gf_par(tx) << 7);
}

static int ed_unpackneg(gf r[4], const uint8_t p[32]) {
  gf t, chk, num, den, den2, den4, den6;
  gf_set(r[2], GF1);
  gf_unpack(r[1], p);
  gf_sq(num, r[1]);
  gf_mul(den, num, D);
  gf_sub(num, num, r[2]);
  gf_add(den, r[2], den);
  gf_sq(den2, den);
  gf_sq(den4, den2);
  gf_mul(den6, den4, den2);
  gf_mul(t, den6, num);
  gf_mul(t, t, den);
  gf_pow2523(t, t);
  gf_mul(t, t, num);
  gf_mul(t, t, den);
  gf_mul(t, t, den);
  gf_mul(r[0], t, den);
  gf_sq(chk, r[0]);
  gf_mul(chk, chk, den);
  if (gf_neq(chk, num)) gf_mul(r[0], r[0], I_SQRT);
  gf_sq(chk, r[0]);
  gf_mul(chk, chk, den);
  if (gf_neq(chk, num)) return -1;
  if (gf_par(r[0]) == (uint8_t)(p[31] >> 7)) gf_sub(r[0], GF0, r[0]);
  gf_mul(r[3], r[0], r[1]);
  return 0;
}

static void modL(uint8_t r[32], int64_t x[64]) {
  for (int i = 63; i >= 32; i--) {
    int64_t carry = 0;
    int j;
    for (j = i - 32; j < i - 12; j++) {
      x[j] += carry - 16 * x[i] * (int64_t)L_ORD[j - (i - 32)];
      carry = (x[j] + 128) >> 8;
      x[j] -= carry * 256;
    }
    x[j] += carry;
    x[i] = 0;
  }
  int64_t carry = 0;
  for (int j = 0; j < 32; j++) {
    x[j] += carry - (x[31] >> 4) * (int64_t)L_ORD[j];
    carry = x[j] >> 8;
    x[j] &= 255;
  }
  for (int j = 0; j < 32; j++) x[j] -= carry * (int64_t)L_ORD[j];
  for (int i = 0; i < 32; i++) {
    x[i + 1] += x[i] >> 8;
    r[i] = (uint8_t)(x[i] & 255);
  }
}

static void reduce_scalar(uint8_t r[64]) {
  int64_t x[64];
  for (int i = 0; i < 64; i++) x[i] = (int64_t)r[i];
  modL(r, x);
}

static bool s_less_than_L(const uint8_t s[32]) {
  for (int i = 31; i >= 0; i--) {
    if (s[i] < L_ORD[i]) return true;
    if (s[i] > L_ORD[i]) return false;
  }
  return false; /* s == L is non-canonical */
}

static bool pk_is_canonical(const uint8_t pk[32]) {
  /* Reject y >= 2^255 - 19 */
  if ((pk[31] & 0x7fu) != 0x7fu) return true;
  for (int i = 30; i >= 1; i--) {
    if (pk[i] != 0xffu) return true;
  }
  return pk[0] < 0xedu;
}

bool ota_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                        const uint8_t pk[32]) {
  if (!sig || !pk || (msg_len > 0u && !msg)) return false;
  if (!s_less_than_L(sig + 32)) return false;
  if (!pk_is_canonical(pk)) return false;

  gf p[4], q[4];
  if (ed_unpackneg(q, pk) != 0) return false;

  uint8_t h[64];
  sha512_ctx_t ctx;
  sha512_init(&ctx);
  sha512_update(&ctx, sig, 32u);
  sha512_update(&ctx, pk, 32u);
  if (msg_len > 0u) sha512_update(&ctx, msg, msg_len);
  sha512_final(&ctx, h);
  reduce_scalar(h);

  ed_scalarmult(p, q, h);
  ed_scalarbase(q, sig + 32);
  ed_add(p, q);

  uint8_t t[32];
  ed_pack(t, p);
  return ota_ct_memeq(sig, t, 32u);
}
