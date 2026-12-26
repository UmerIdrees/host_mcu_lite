/*
 * M3 / T1a -- IBTA Annex A17 golden wire-format vectors for the RoCEv2
 * packetizer (src/transports/rocev2/hml_rocev2.c).
 *
 * Verifies:
 *   1. Canonical CRC-32/IEEE and CRC-16/CCITT check vectors + 8x0xFF LRH seed.
 *   2. Exact IBTA Volume 1 + Annex A17 IPv4 RoCEv2 byte layout:
 *        IPv4 (20 B) | UDP (8 B) | IBTA BTH (12 B: OpCode, SE/M/PadCnt/TVer,
 *        P_Key, Resv8a, 24-bit DestQP, AckReq/Resv7, 24-bit PSN) |
 *        IBTA RETH (16 B) | [ImmDt (4 B)] | Payload | Pad (0..3 B) | ICRC (4 B LE)
 *   3. Independent reference IBTA Annex A17 ICRC calculation AND invariance
 *      properties (ToS/TTL/IP-csum/UDP-csum/BTH[4] are invariant; IP src/dst,
 *      ports, IP-ID, DestQP, P_Key, PSN, VA, R_Key, payload are covered).
 *   4. 4-byte payload alignment & PadCnt for unaligned lengths (1..5, 13, 32).
 *   5. All 4 opcodes (0x2A UC Write, 0x2B UC Write+Imm, 0x0A RC Write,
 *      0x0B RC Write+Imm), live PSN progression, PMTU subdivision (IBV_MTU_1024),
 *      and Verbs-direct Imm-on-EOF mode (emit_meta=false, use_imm=true).
 */

#include "hml_t_m3.h"

#include <string.h>

#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_sock.h"
#include "hml/hml_transport.h"
#include "hml_roce_priv.h"

#define PORT HML_ROCE_TEST_PORT /* 14791, unprivileged */
#define WIN_BASE 0x100000ull
#define WIN_LEN 65536u
#define FRAME_SIZE 9000u
#define RKEY 0xDEADBEEFu
#define DEST_QP 0x001234u

static const uint32_t LOOPBACK = 0x7F000001u;

static uint16_t ref_ip_csum16(const uint8_t *h, size_t n) {
  uint32_t sum = 0;
  for (size_t i = 0; i < n; i += 2) {
    if (i == 10 || i == 11) continue;
    uint32_t w = (uint32_t)h[i] << 8;
    if (i + 1 < n) w |= h[i + 1];
    sum += w;
  }
  while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
  return (uint16_t)(~sum);
}

/* Completely independent IBTA Annex A17 ICRC reference built straight from
 * hml_crc32_ieee() over [8x 0xFF | masked IPv4 | masked UDP | masked BTH | rest]. */
static uint32_t ref_ibta_icrc(const uint8_t *dg, size_t len_no_icrc) {
  uint8_t buf[8 + HML_ROCE_DG_MAX];
  memset(buf, 0xFF, 8);
  memcpy(buf + 8, dg, len_no_icrc);
  const size_t ihl = (size_t)(dg[0] & 0x0Fu) * 4u;
  buf[8 + 1] = 0xFFu;                 /* IPv4 ToS */
  buf[8 + 8] = 0xFFu;                 /* IPv4 TTL */
  buf[8 + 10] = 0xFFu;                /* IPv4 Checksum hi */
  buf[8 + 11] = 0xFFu;                /* IPv4 Checksum lo */
  buf[8 + ihl + 6] = 0xFFu;           /* UDP Checksum hi */
  buf[8 + ihl + 7] = 0xFFu;           /* UDP Checksum lo */
  buf[8 + ihl + 8 + 4] = 0xFFu;       /* BTH byte 4 (FECN/BECN/Resv6) */
  return hml_crc32_ieee(buf, 8u + len_no_icrc);
}

static uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint32_t read_be24(const uint8_t *p) {
  return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

static void test_crc_anchor(void) {
  const char *v = "123456789";
  uint32_t got = hml_crc32_ieee(v, 9);
  T_CHECK(got == 0xCBF43926u, "hml_crc32_ieee(\"123456789\") = 0x%08X, want 0xCBF43926", got);
  T_CHECK(hml_crc16(v, 9) == 0x29B1u, "hml_crc16 anchor broken: 0x%04X", hml_crc16(v, 9));

  /* Verify precomputed IBTA Annex A17 8x 0xFF LRH seed == 0xDEBB20E3. */
  static const uint8_t ff8[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  uint32_t seed = hml_roce_crc32_update(HML_ROCE_CRC32_INIT, ff8, sizeof(ff8));
  T_CHECK(seed == HML_ROCE_ICRC_SEED && seed == 0xDEBB20E3u,
          "IBTA LRH seed = 0x%08X, want 0xDEBB20E3", seed);

  /* Streaming twin must agree with one-shot reference bit for bit. */
  uint8_t buf[997];
  for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 37u + 11u);
  uint32_t st = HML_ROCE_CRC32_INIT;
  st = hml_roce_crc32_update(st, buf, 1);
  st = hml_roce_crc32_update(st, buf + 1, 300);
  st = hml_roce_crc32_update(st, buf + 301, sizeof(buf) - 301);
  T_CHECK(hml_roce_crc32_done(st) == hml_crc32_ieee(buf, sizeof(buf)),
          "streaming CRC32 != one-shot: 0x%08X vs 0x%08X", hml_roce_crc32_done(st),
          hml_crc32_ieee(buf, sizeof(buf)));
}

static void test_golden_datagram(void) {
  static const uint64_t VA = 0x0000000000123456ull;
  static const uint32_t PSN = 0x00ABCDEFu;
  const size_t LEN = 32;
  uint8_t payload[1500];
  for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(0x40u + (i & 0xFFu));

  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = 0x0AC80001u; /* 10.200.0.1 */
  w.dst_ip = 0x0AC80002u; /* 10.200.0.2 */
  w.src_port = 51234u;
  w.udp_port = HML_ROCE_PORT; /* 4791 */
  w.ttl = 42;
  w.ip_id = 0x1234;
  w.pkey = 0xFFFFu;
  w.dest_qp = DEST_QP;
  w.psn = PSN;
  w.va = VA;
  w.rkey = RKEY;

  uint8_t dg[HML_ROCE_DG_MAX];
  size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, payload, LEN);

  T_CHECK(n == HML_ROCE_WIRE_OVERHEAD + LEN, "datagram length %zu, want %u", n,
          (unsigned)(HML_ROCE_WIRE_OVERHEAD + LEN));
  if (n == 0) return;

  /* ---- IPv4 header (20 bytes) ---- */
  T_CHECK(dg[0] == 0x45, "IP ver/IHL = 0x%02X, want 0x45", dg[0]);
  T_CHECK(dg[1] == 0x00, "IP DSCP/ECN = 0x%02X, want 0x00", dg[1]);
  T_CHECK(hml_get_be16(dg + 2) == (uint16_t)(60 + LEN), "IP total length = %u, want %u",
          hml_get_be16(dg + 2), (unsigned)(60 + LEN));
  T_CHECK(hml_get_be16(dg + 4) == 0x1234, "IP id = 0x%04X", hml_get_be16(dg + 4));
  T_CHECK(hml_get_be16(dg + 6) == 0x4000, "IP flags/frag = 0x%04X, want 0x4000 (DF)",
          hml_get_be16(dg + 6));
  T_CHECK(dg[8] == 42, "IP TTL = %u, want 42", dg[8]);
  T_CHECK(dg[9] == 17, "IP protocol = %u, want 17 (UDP)", dg[9]);
  T_CHECK(hml_get_be16(dg + 10) == ref_ip_csum16(dg, 20), "IP checksum = 0x%04X, want 0x%04X",
          hml_get_be16(dg + 10), ref_ip_csum16(dg, 20));
  T_CHECK(hml_get_be32(dg + 12) == 0x0AC80001u, "IP src = 0x%08X", hml_get_be32(dg + 12));
  T_CHECK(hml_get_be32(dg + 16) == 0x0AC80002u, "IP dst = 0x%08X", hml_get_be32(dg + 16));

  /* ---- UDP header (8 bytes) ---- */
  T_CHECK(hml_get_be16(dg + 20) == 51234u, "UDP sport = %u, want 51234", hml_get_be16(dg + 20));
  T_CHECK(hml_get_be16(dg + 22) == 4791u, "UDP dport = %u, want 4791", hml_get_be16(dg + 22));
  T_CHECK(hml_get_be16(dg + 24) == (uint16_t)(8 + 12 + 16 + LEN + 4), "UDP length = %u, want %u",
          hml_get_be16(dg + 24), (unsigned)(8 + 12 + 16 + LEN + 4));
  T_CHECK(hml_get_be16(dg + 26) == 0, "UDP checksum = 0x%04X, want 0", hml_get_be16(dg + 26));

  /* ---- IBTA BTH (12 bytes at offset 28..39) ---- */
  const uint8_t *bth = dg + 28;
  T_CHECK(bth[0] == 0x2A, "BTH OpCode = 0x%02X, want 0x2A (UC RDMA WRITE ONLY)", bth[0]);
  T_CHECK(bth[1] == 0x00, "BTH SE|M|PadCnt|TVer = 0x%02X, want 0x00", bth[1]);
  T_CHECK(hml_get_be16(bth + 2) == 0xFFFFu, "BTH P_Key = 0x%04X, want 0xFFFF",
          hml_get_be16(bth + 2));
  T_CHECK(bth[4] == 0x00, "BTH byte 4 (Resv8a) = 0x%02X, want 0x00", bth[4]);
  T_CHECK(read_be24(bth + 5) == DEST_QP, "BTH DestQP = 0x%06X, want 0x%06X", read_be24(bth + 5),
          DEST_QP);
  T_CHECK(bth[8] == 0x00, "BTH AckReq|Resv7 = 0x%02X, want 0x00", bth[8]);
  T_CHECK(read_be24(bth + 9) == PSN, "BTH PSN = 0x%06X, want 0x%06X", read_be24(bth + 9), PSN);

  /* ---- IBTA RETH (16 bytes at offset 40..55) ---- */
  T_CHECK(hml_get_be64(dg + 40) == VA, "RETH VA = 0x%016llX, want 0x%llX",
          (unsigned long long)hml_get_be64(dg + 40), (unsigned long long)VA);
  T_CHECK(hml_get_be32(dg + 48) == RKEY, "RETH rkey = 0x%08X, want 0x%08X", hml_get_be32(dg + 48),
          RKEY);
  T_CHECK(hml_get_be32(dg + 52) == (uint32_t)LEN, "RETH DMALen = %u, want %zu",
          hml_get_be32(dg + 52), LEN);

  /* ---- payload ---- */
  T_CHECK(memcmp(dg + 56, payload, LEN) == 0, "payload bytes not copied verbatim");

  /* ---- IBTA Annex A17 ICRC ---- */
  uint32_t want_icrc = ref_ibta_icrc(dg, n - 4u);
  uint32_t wire_icrc = read_le32(dg + n - 4u);
  T_CHECK(wire_icrc == want_icrc, "IBTA ICRC wire 0x%08X != reference 0x%08X", wire_icrc,
          want_icrc);
  T_CHECK(hml_roce_icrc_ipv4(dg, n - 4u) == want_icrc,
          "hml_roce_icrc_ipv4 != reference 0x%08X", want_icrc);

  /* Invariance property: mutating hop-variant fields MUST NOT change ICRC. */
  uint8_t routed[HML_ROCE_DG_MAX];
  memcpy(routed, dg, n);
  routed[1] = 0xAAu;  /* DSCP/ECN marked by switch */
  routed[8] = 17u;    /* TTL decremented by router */
  routed[10] = 0x11u; /* IP header checksum recomputed */
  routed[11] = 0x22u;
  routed[26] = 0x33u; /* UDP checksum filled */
  routed[27] = 0x44u;
  routed[32] = 0xC0u; /* BTH FECN/BECN set */
  T_CHECK(hml_roce_icrc_ipv4(routed, n - 4u) == wire_icrc,
          "IBTA ICRC was not invariant to ToS/TTL/IP-csum/UDP-csum/FECN-BECN mutations");

  /* Coverage property: mutating invariant IP/UDP/BTH fields MUST change ICRC. */
  uint8_t mut[HML_ROCE_DG_MAX];
  memcpy(mut, dg, n);
  mut[15] ^= 0x01u; /* src_ip bit flip */
  T_CHECK(hml_roce_icrc_ipv4(mut, n - 4u) != wire_icrc, "ICRC failed to cover IPv4 src_ip");
  memcpy(mut, dg, n);
  mut[21] ^= 0x01u; /* udp sport bit flip */
  T_CHECK(hml_roce_icrc_ipv4(mut, n - 4u) != wire_icrc, "ICRC failed to cover UDP sport");
  memcpy(mut, dg, n);
  mut[35] ^= 0x01u; /* DestQP bit flip */
  T_CHECK(hml_roce_icrc_ipv4(mut, n - 4u) != wire_icrc, "ICRC failed to cover BTH DestQP");
  memcpy(mut, dg, n);
  mut[4] ^= 0x01u; /* IPv4 ID bit flip (covered by Annex A17) */
  T_CHECK(hml_roce_icrc_ipv4(mut, n - 4u) != wire_icrc, "ICRC failed to cover IPv4 ID");

  /* ---- bounds & MTU ---- */
  T_CHECK(hml_roce_build_datagram(dg, sizeof(dg), &w, payload, 1440) == 1500,
          "1440-byte payload must produce exactly 1500 bytes (no IP fragmentation)");
  T_CHECK(hml_roce_build_datagram(dg, sizeof(dg), &w, payload, 1441) == 0,
          "1441-byte payload must be rejected");
  T_CHECK(hml_roce_build_datagram(dg, 10, &w, payload, LEN) == 0, "short cap must be rejected");
}

/* Verify 4-byte IBTA alignment & PadCnt for all modulo-4 payload lengths. */
static void test_padding_alignment(void) {
  static const size_t kLens[] = {0, 1, 2, 3, 4, 5, 13, 19, 1024, 1439, 1440};
  uint8_t payload[1440];
  for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(0xA0u + (i & 0x3Fu));

  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = LOOPBACK;
  w.dst_ip = LOOPBACK;
  w.udp_port = HML_ROCE_PORT;
  w.ttl = 64;
  w.dest_qp = 0x42u;
  w.psn = 7u;
  w.va = WIN_BASE;
  w.rkey = RKEY;

  for (size_t k = 0; k < sizeof(kLens) / sizeof(kLens[0]); k++) {
    const size_t len = kLens[k];
    const size_t pad = (4u - (len & 3u)) & 3u;
    uint8_t dg[HML_ROCE_DG_MAX];
    size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, payload, len);
    T_CHECK(n == HML_ROCE_WIRE_OVERHEAD + len + pad, "len=%zu: total=%zu, want %zu", len, n,
            HML_ROCE_WIRE_OVERHEAD + len + pad);
    T_CHECK(((n - HML_ROCE_IC_HDR_LEN) & 3u) == 0u, "len=%zu: IB payload not 4-byte aligned", len);
    uint8_t got_pad = (uint8_t)((dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_FLAGS] >> 4) & 3u);
    T_CHECK(got_pad == (uint8_t)pad, "len=%zu: BTH PadCnt=%u, want %zu", len, got_pad, pad);
    T_CHECK(hml_get_be32(dg + HML_ROCE_OFF_RETH + 12) == (uint32_t)len,
            "len=%zu: RETH DMALen must stay unpadded (%u)", len,
            hml_get_be32(dg + HML_ROCE_OFF_RETH + 12));
    for (size_t p = 0; p < pad; p++) {
      T_CHECK(dg[HML_ROCE_OFF_PAYLOAD + len + p] == 0u, "len=%zu: pad byte %zu not zero", len, p);
    }
    T_CHECK(read_le32(dg + n - 4u) == ref_ibta_icrc(dg, n - 4u),
            "len=%zu: Annex A17 ICRC mismatch with pad=%zu", len, pad);
  }
}

/* PSN & DestQP must match IBTA offsets on the wire, advancing +1 per datagram. */
static void test_psn_progression(void) {
  hml_sock_t *rx = NULL;
  if (hml_sock_udp_create(&rx, 0, PORT, false) != HML_OK) {
    T_CHECK(0, "cannot bind udp/%u", PORT);
    return;
  }

  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  dest.ipv4 = LOOPBACK;
  dest.udp_port = PORT;
  dest.qp = DEST_QP;
  dest.psn = 0x00123456u;
  dest.rkey = RKEY;
  dest.remote_addr = WIN_BASE;
  dest.frame_size = FRAME_SIZE;
  dest.window_len = 16;
  dest.hop_limit = 64;

  const hml_xport_ops *ops = hml_rocev2_ops();
  T_CHECK(ops != NULL, "hml_rocev2_ops() returned NULL");
  if (!ops) {
    hml_sock_close(rx);
    return;
  }
  T_CHECK(strcmp(ops->name, "rocev2") == 0, "ops name = '%s', want 'rocev2'", ops->name);

  hml_xport_t x;
  x.ops = ops;
  x.impl = NULL;
  T_CHECK(ops->open(&x, &dest, 7) == HML_OK, "open failed");
  T_CHECK(x.impl != NULL, "open did not allocate impl");

  static const uint32_t PSN0 = 0x00123456u;
  const size_t LEN = 64;
  uint8_t payload[64];
  memset(payload, 0x5A, sizeof(payload));

  for (int i = 0; i < 4; i++) {
    hml_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.stream_id = 7;
    h.seq = (uint32_t)i;
    h.frag_idx = (uint16_t)i;
    h.frag_cnt = 4;
    h.flags = (uint8_t)((i == 0 ? HML_FLAG_START : 0) | (i == 3 ? HML_FLAG_END : 0));
    h.payload_len = (uint16_t)LEN;
    T_CHECK(ops->send_frag(&x, &h, payload, LEN) == HML_OK, "send_frag %d failed", i);

    uint8_t got[2048];
    size_t gn = 0;
    hml_status st = hml_sock_recv(rx, got, sizeof(got), &gn, 2000);
    T_CHECK(st == HML_OK, "recv %d failed (%d)", i, (int)st);
    if (st != HML_OK) break;
    T_CHECK(gn == 28 + 12 + 16 + LEN + 4, "datagram length %zu", gn);
    if (gn < 28 + 12 + 16 + LEN + 4) break;
    const uint8_t *bth = got + HML_ROCE_OFF_BTH;
    uint32_t dqp = read_be24(bth + HML_ROCE_BTH_DEST_QP);
    uint32_t psn = read_be24(bth + HML_ROCE_BTH_PSN);
    uint32_t want = (PSN0 + (uint32_t)i) & 0xFFFFFFu;
    T_CHECK(dqp == DEST_QP, "packet %d DestQP = 0x%06X, want 0x%06X", i, dqp, DEST_QP);
    T_CHECK(psn == want, "packet %d PSN = 0x%06X, want 0x%06X", i, psn, want);
    T_CHECK(bth[0] == 0x2A, "packet %d opcode = 0x%02X, want 0x2A", i, bth[0]);
    T_CHECK(hml_get_be64(got + 40) == WIN_BASE + (uint64_t)i * LEN,
            "packet %d VA = 0x%llX", i, (unsigned long long)hml_get_be64(got + 40));
    T_CHECK(hml_get_be32(got + 52) == (uint32_t)LEN, "packet %d RETH len = %u", i,
            hml_get_be32(got + 52));
    T_CHECK(read_le32(got + gn - 4u) == ref_ibta_icrc(got, gn - 4u),
            "packet %d IBTA Annex A17 ICRC mismatch", i);
  }

  /* 5th datagram is the EOF metadata write at remote_addr + frame_size. */
  {
    uint8_t got[2048];
    size_t gn = 0;
    T_CHECK(hml_sock_recv(rx, got, sizeof(got), &gn, 2000) == HML_OK, "meta recv failed");
    if (gn >= 28 + 12 + 16 + HML_ROCE_META_LEN + 4) {
      T_CHECK(hml_get_be64(got + 40) == WIN_BASE + FRAME_SIZE,
              "meta VA = 0x%llX, want 0x%llX", (unsigned long long)hml_get_be64(got + 40),
              (unsigned long long)(WIN_BASE + FRAME_SIZE));
      uint32_t psn = read_be24(got + HML_ROCE_OFF_BTH + HML_ROCE_BTH_PSN);
      T_CHECK(psn == ((PSN0 + 4u) & 0xFFFFFFu), "meta PSN = 0x%06X, want 0x%06X", psn,
              (PSN0 + 4u) & 0xFFFFFFu);
      const uint8_t *m = got + 56;
      uint32_t magic = read_le32(m + 0);
      T_CHECK(magic == HML_MAGIC_FRAME, "meta magic 0x%08X", magic);
      T_CHECK(read_le32(m + 8) == 3u, "meta frame_seq = %u, want 3", read_le32(m + 8));
      T_CHECK(read_le32(m + 12) == 4u * LEN, "meta frame_bytes = %u, want %zu", read_le32(m + 12),
              4u * LEN);
      uint8_t whole[4 * LEN];
      memset(whole, 0x5A, sizeof(whole));
      T_CHECK(read_le32(m + 16) == hml_crc32_ieee(whole, sizeof(whole)),
              "meta crc mismatch");
      T_CHECK(read_le32(got + gn - 4u) == ref_ibta_icrc(got, gn - 4u),
              "meta packet IBTA ICRC mismatch");
    }
  }

  /* flush() after metadata must be a no-op. */
  T_CHECK(ops->flush(&x) == HML_OK, "flush failed");
  {
    uint8_t got[64];
    size_t gn = 0;
    T_CHECK(hml_sock_recv(rx, got, sizeof(got), &gn, 200) == HML_ERR_TIMEOUT,
            "flush emitted a duplicate metadata packet");
  }

  /* Oversized fragment rejected before socket traffic. */
  {
    hml_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.flags = HML_FLAG_START;
    uint8_t big[HML_ROCE_MAX_PAYLOAD + 1];
    memset(big, 0, sizeof(big));
    T_CHECK(ops->send_frag(&x, &h, big, sizeof(big)) == HML_ERR_TOOLARGE,
            "1441-byte fragment must return HML_ERR_TOOLARGE");
  }

  /* Test PMTU subdivision (IBV_MTU_1024) + Verbs-direct Imm EOF (emit_meta=false). */
  T_CHECK(hml_roce_set_pmtu(&x, 1024u) == HML_OK, "set_pmtu(1024) failed");
  T_CHECK(hml_roce_set_meta_mode(&x, false) == HML_OK, "set_meta_mode(false) failed");
  T_CHECK(hml_roce_set_imm_mode(&x, true, 0xCAFEBABEu) == HML_OK, "set_imm_mode failed");
  {
    uint8_t frag[1428];
    for (size_t i = 0; i < sizeof(frag); i++) frag[i] = (uint8_t)(i & 0xFFu);
    hml_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.stream_id = 7;
    h.seq = 99;
    h.flags = (uint8_t)(HML_FLAG_START | HML_FLAG_END);
    h.payload_len = (uint16_t)sizeof(frag);
    T_CHECK(ops->send_frag(&x, &h, frag, sizeof(frag)) == HML_OK,
            "send_frag(1428 @ pmtu=1024) failed");

    /* Expect 2 packets: 1024 B (0x2A) + 404 B (0x2B + ImmDt=0xCAFEBABE). */
    uint8_t p1[2048], p2[2048];
    size_t n1 = 0, n2 = 0;
    T_CHECK(hml_sock_recv(rx, p1, sizeof(p1), &n1, 2000) == HML_OK, "pmtu pkt 1 recv failed");
    T_CHECK(hml_sock_recv(rx, p2, sizeof(p2), &n2, 2000) == HML_OK, "pmtu pkt 2 recv failed");
    T_CHECK(p1[HML_ROCE_OFF_BTH] == HML_ROCE_OPCODE_UC_RDMA_WRITE, "pkt1 opcode = 0x%02X",
            p1[HML_ROCE_OFF_BTH]);
    T_CHECK(hml_get_be32(p1 + HML_ROCE_OFF_RETH + 12) == 1024u, "pkt1 len = %u, want 1024",
            hml_get_be32(p1 + HML_ROCE_OFF_RETH + 12));
    T_CHECK(hml_get_be64(p1 + HML_ROCE_OFF_RETH) == WIN_BASE, "pkt1 VA mismatch");
    T_CHECK(read_le32(p1 + n1 - 4u) == ref_ibta_icrc(p1, n1 - 4u), "pkt1 ICRC mismatch");

    T_CHECK(p2[HML_ROCE_OFF_BTH] == HML_ROCE_OPCODE_UC_RDMA_WRITE_WITH_IMM,
            "pkt2 opcode = 0x%02X, want 0x2B", p2[HML_ROCE_OFF_BTH]);
    T_CHECK(hml_get_be32(p2 + HML_ROCE_OFF_RETH + 12) == 404u, "pkt2 len = %u, want 404",
            hml_get_be32(p2 + HML_ROCE_OFF_RETH + 12));
    T_CHECK(hml_get_be64(p2 + HML_ROCE_OFF_RETH) == WIN_BASE + 1024u, "pkt2 VA mismatch");
    T_CHECK(hml_get_be32(p2 + HML_ROCE_OFF_IMM) == 0xCAFEBABEu, "pkt2 ImmDt mismatch");
    T_CHECK(read_le32(p2 + n2 - 4u) == ref_ibta_icrc(p2, n2 - 4u), "pkt2 ICRC mismatch");
  }

  ops->close(&x);
  T_CHECK(x.impl == NULL, "close did not clear impl");
  hml_sock_close(rx);
}

static void test_register(void) {
  hml_status st = hml_rocev2_register();
  T_CHECK(st == HML_OK, "hml_rocev2_register returned %d", (int)st);
  const hml_xport_ops *ops = hml_transport_lookup("rocev2");
  T_CHECK(ops == hml_rocev2_ops(), "lookup('rocev2') did not return the registered ops");
}

static void test_rc_and_imm_datagrams(void) {
  static const uint64_t VA = 0x0000000000200000ull;
  const size_t LEN = 13; /* deliberately unaligned to exercise PadCnt=3 with ImmDt */
  const size_t PAD = 3;
  uint8_t payload[13];
  for (size_t i = 0; i < LEN; i++) payload[i] = (uint8_t)(0x80u + i);

  /* 1. RC RDMA Write (opcode 0x0A, AckReq=1) */
  {
    hml_roce_wire_cfg w;
    memset(&w, 0, sizeof(w));
    w.src_ip = LOOPBACK;
    w.dst_ip = LOOPBACK;
    w.udp_port = PORT;
    w.ttl = 64;
    w.ip_id = 1;
    w.dest_qp = 0x000055u;
    w.psn = 0x1000;
    w.va = VA;
    w.rkey = RKEY;
    w.qp_type = 1;
    w.ack_req = true;

    uint8_t dg[HML_ROCE_DG_MAX];
    size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, payload, LEN);
    T_CHECK(n == HML_ROCE_WIRE_OVERHEAD + LEN + PAD, "RC datagram len = %zu, want %u", n,
            (unsigned)(HML_ROCE_WIRE_OVERHEAD + LEN + PAD));
    T_CHECK(dg[28] == HML_ROCE_OPCODE_RC_RDMA_WRITE, "BTH opcode = 0x%02X, want 0x0A", dg[28]);
    T_CHECK(dg[28 + HML_ROCE_BTH_ACK_REQ] == 0x80u, "BTH AckReq not set");
    T_CHECK(read_le32(dg + n - 4u) == ref_ibta_icrc(dg, n - 4u), "RC ICRC mismatch");
  }

  /* 2. UC RDMA Write with Immediate (opcode 0x2B, PadCnt=3) */
  {
    hml_roce_wire_cfg w;
    memset(&w, 0, sizeof(w));
    w.src_ip = LOOPBACK;
    w.dst_ip = LOOPBACK;
    w.udp_port = PORT;
    w.ttl = 64;
    w.ip_id = 2;
    w.dest_qp = 0x000077u;
    w.psn = 0x1001;
    w.va = VA;
    w.rkey = RKEY;
    w.qp_type = 0;
    w.has_imm = true;
    w.imm_data = 0x12345678u;

    uint8_t dg[HML_ROCE_DG_MAX];
    size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, payload, LEN);
    T_CHECK(n == HML_ROCE_WIRE_OVERHEAD_IMM + LEN + PAD, "UC Imm datagram len = %zu, want %u", n,
            (unsigned)(HML_ROCE_WIRE_OVERHEAD_IMM + LEN + PAD));
    T_CHECK(dg[28] == HML_ROCE_OPCODE_UC_RDMA_WRITE_WITH_IMM,
            "BTH opcode = 0x%02X, want 0x2B", dg[28]);
    T_CHECK(((dg[29] >> 4) & 3u) == PAD, "UC Imm PadCnt mismatch");
    T_CHECK(hml_get_be32(dg + HML_ROCE_OFF_IMM) == 0x12345678u, "Immediate data mismatch");
    T_CHECK(memcmp(dg + HML_ROCE_OFF_IMM_PAYLOAD, payload, LEN) == 0,
            "payload not placed at offset %u", (unsigned)HML_ROCE_OFF_IMM_PAYLOAD);
    T_CHECK(read_le32(dg + n - 4u) == ref_ibta_icrc(dg, n - 4u), "UC Imm ICRC mismatch");
  }

  /* 3. RC RDMA Write with Immediate (opcode 0x0B) */
  {
    hml_roce_wire_cfg w;
    memset(&w, 0, sizeof(w));
    w.src_ip = LOOPBACK;
    w.dst_ip = LOOPBACK;
    w.udp_port = PORT;
    w.ttl = 64;
    w.ip_id = 3;
    w.dest_qp = 0x000099u;
    w.psn = 0x1002;
    w.va = VA;
    w.rkey = RKEY;
    w.qp_type = 1;
    w.has_imm = true;
    w.imm_data = 0xAABBCCDDu;

    uint8_t dg[HML_ROCE_DG_MAX];
    size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, payload, LEN);
    T_CHECK(n == HML_ROCE_WIRE_OVERHEAD_IMM + LEN + PAD, "RC Imm datagram len = %zu, want %u", n,
            (unsigned)(HML_ROCE_WIRE_OVERHEAD_IMM + LEN + PAD));
    T_CHECK(dg[28] == HML_ROCE_OPCODE_RC_RDMA_WRITE_WITH_IMM,
            "BTH opcode = 0x%02X, want 0x0B", dg[28]);
    T_CHECK(hml_get_be32(dg + HML_ROCE_OFF_IMM) == 0xAABBCCDDu, "Immediate data mismatch");
    T_CHECK(read_le32(dg + n - 4u) == ref_ibta_icrc(dg, n - 4u), "RC Imm ICRC mismatch");
  }
}

/* Regression: HML_ERR_AGAIN mid-PMTU split and on trailing EOF meta write must
 * resume cleanly without shifting remote_cursor, double-folding CRC, or
 * overwriting the EOF meta slot. */
typedef struct mock_retry_wire {
  uint8_t win[4096];
  uint8_t meta[HML_ROCE_META_LEN];
  bool have_meta;
  unsigned calls;
  unsigned open_calls;
  unsigned close_calls;
  bool open_after_close_ok;
  unsigned data_pkts;
  unsigned meta_pkts;
  unsigned fail_call_a;
  unsigned fail_call_b;
  uint64_t win_base;
  uint32_t frame_size;
} mock_retry_wire;

static mock_retry_wire g_mock_retry;

static hml_status mock_wire_open(hml_roce_wire_mode mode, uint32_t dst_ip, uint16_t dst_port,
                                 uint32_t *src_ip_io, uint16_t *src_port_io, void **ctx_out) {
  (void)mode;
  (void)dst_ip;
  (void)dst_port;
  if (*src_ip_io == 0u) *src_ip_io = LOOPBACK;
  if (*src_port_io == 0u) *src_port_io = PORT;
  g_mock_retry.open_calls++;
  if (g_mock_retry.open_calls > 1u && g_mock_retry.close_calls >= g_mock_retry.open_calls - 1u) {
    g_mock_retry.open_after_close_ok = true;
  }
  *ctx_out = &g_mock_retry;
  return HML_OK;
}

static hml_status mock_wire_send(void *ctx, hml_roce_wire_mode mode, uint32_t dst_ip,
                                 uint16_t dst_port, const uint8_t *dg, size_t len) {
  (void)mode;
  (void)dst_ip;
  (void)dst_port;
  mock_retry_wire *m = (mock_retry_wire *)ctx;
  m->calls++;
  if (m->calls == m->fail_call_a || m->calls == m->fail_call_b) {
    return HML_ERR_AGAIN;
  }
  const uint64_t va = hml_get_be64(dg + HML_ROCE_OFF_RETH);
  const uint32_t wlen = hml_get_be32(dg + HML_ROCE_OFF_RETH + 12);
  const uint8_t *pay = dg + HML_ROCE_OFF_PAYLOAD;
  if (va == m->win_base + m->frame_size) {
    if (wlen == HML_ROCE_META_LEN && len >= HML_ROCE_OFF_PAYLOAD + wlen) {
      memcpy(m->meta, pay, HML_ROCE_META_LEN);
      m->have_meta = true;
    }
    m->meta_pkts++;
  } else if (va >= m->win_base && (va - m->win_base) + wlen <= sizeof(m->win)) {
    memcpy(m->win + (size_t)(va - m->win_base), pay, wlen);
    m->data_pkts++;
  }
  return HML_OK;
}

static void mock_wire_close(void *ctx) {
  mock_retry_wire *m = (mock_retry_wire *)ctx;
  if (m) m->close_calls++;
}

static const hml_roce_wire_ops g_mock_retry_ops = {
    .open = mock_wire_open,
    .send = mock_wire_send,
    .close = mock_wire_close,
};

static void test_retry_idempotency(void) {
  const uint32_t TOTAL = 2200u; /* frag0=1000B (2 PMTU pkts), frag1=1200B (3 PMTU pkts) + 1 meta */
  uint8_t frame[2200];
  for (uint32_t i = 0; i < TOTAL; i++) frame[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);

  memset(&g_mock_retry, 0, sizeof(g_mock_retry));
  g_mock_retry.win_base = WIN_BASE;
  g_mock_retry.frame_size = TOTAL;
  /* Call 1,2 = frag0 (512 + 488); Call 3 = frag1 sub0 (512); Call 4 = FAIL sub1 (512);
   * Call 5 = retry sub1 (512); Call 6 = sub2 (176); Call 7 = FAIL meta; Call 8 = retry meta. */
  g_mock_retry.fail_call_a = 4u;
  g_mock_retry.fail_call_b = 7u;

  hml_roce_set_wire_ops(&g_mock_retry_ops);

  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  dest.ipv4 = LOOPBACK;
  dest.udp_port = PORT;
  dest.qp = DEST_QP;
  dest.psn = 0x100u;
  dest.rkey = RKEY;
  dest.remote_addr = WIN_BASE;
  dest.frame_size = TOTAL;
  dest.window_len = 16u;
  dest.hop_limit = 64u;

  const hml_xport_ops *ops = hml_rocev2_ops();
  hml_xport_t x = {ops, NULL};
  T_CHECK(ops->open(&x, &dest, 1u) == HML_OK, "retry test open");
  T_CHECK(hml_roce_set_pmtu(&x, 512u) == HML_OK, "retry test set_pmtu");
  T_CHECK(hml_roce_set_wire_mode(&x, HML_ROCE_WIRE_UDP_PAYLOAD, LOOPBACK, PORT) == HML_OK,
          "retry test wire mode");

  hml_frame_hdr h0;
  memset(&h0, 0, sizeof(h0));
  h0.stream_id = 1u;
  h0.seq = 10u;
  h0.frag_idx = 0u;
  h0.frag_cnt = 2u;
  h0.flags = HML_FLAG_START;
  h0.payload_len = 1000u;
  T_CHECK(ops->send_frag(&x, &h0, frame, 1000u) == HML_OK, "frag0 send");

  hml_frame_hdr h1;
  memset(&h1, 0, sizeof(h1));
  h1.stream_id = 1u;
  h1.seq = 11u;
  h1.frag_idx = 1u;
  h1.frag_cnt = 2u;
  h1.flags = HML_FLAG_END;
  h1.payload_len = 1200u;

  /* First call fails mid-PMTU on sub-chunk 1 (call 4). */
  T_CHECK(ops->send_frag(&x, &h1, frame + 1000u, 1200u) == HML_ERR_AGAIN,
          "frag1 mid-PMTU returns AGAIN");
  /* Second call finishes sub-chunks 1 & 2, then fails on EOF meta (call 7). */
  T_CHECK(ops->send_frag(&x, &h1, frame + 1000u, 1200u) == HML_ERR_AGAIN,
          "frag1 EOF meta returns AGAIN");
  /* Third call retries ONLY the EOF meta without re-writing data! */
  T_CHECK(ops->send_frag(&x, &h1, frame + 1000u, 1200u) == HML_OK,
          "frag1 EOF meta retry succeeds");

  T_CHECK(g_mock_retry.data_pkts == 5u, "exact 5 data pkts (no duplicate sub-chunks), got %u",
          g_mock_retry.data_pkts);
  T_CHECK(g_mock_retry.meta_pkts == 1u && g_mock_retry.have_meta, "exact 1 meta pkt");
  T_CHECK(memcmp(g_mock_retry.win, frame, TOTAL) == 0,
          "RDMA window payload corrupted after HML_ERR_AGAIN retries");
  T_CHECK(read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_BYTES) == TOTAL,
          "meta frame_bytes = %u, want %u",
          read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_BYTES), TOTAL);
  T_CHECK(read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_CRC) == hml_crc32_ieee(frame, TOTAL),
          "meta CRC-32 mismatch after HML_ERR_AGAIN retries");

  /* Double-open on already-open xport must fail with HML_ERR_STATE without leaking. */
  T_CHECK(ops->open(&x, &dest, 1u) == HML_ERR_STATE, "double open must return HML_ERR_STATE");

  /* Invalid wire mode must preserve existing wire_ctx so subsequent sends still work. */
  T_CHECK(hml_roce_set_wire_mode(&x, (hml_roce_wire_mode)99, LOOPBACK, PORT) == HML_ERR_ARG,
          "invalid wire mode rejected");

  /* Oversized payload exceeding dest.frame_size must fail with HML_ERR_TOOLARGE
   * before overwriting remote_addr + frame_size (EOF meta slot). */
  hml_frame_hdr h_big;
  memset(&h_big, 0, sizeof(h_big));
  h_big.stream_id = 1u;
  h_big.seq = 20u;
  h_big.flags = HML_FLAG_START;
  h_big.payload_len = 1400u;
  T_CHECK(ops->send_frag(&x, &h_big, frame, 1400u) == HML_OK, "in-bounds frag0");
  h_big.seq = 21u;
  h_big.flags = HML_FLAG_END;
  h_big.payload_len = 1000u; /* 1400 + 1000 = 2400 > frame_size (2200) */
  T_CHECK(ops->send_frag(&x, &h_big, frame, 1000u) == HML_ERR_TOOLARGE,
          "oversized frame exceeds frame_size");

  /* Aborting a failed fragment (meta failed) and starting a NEW frame (different seq)
   * must clear sticky retry_data_done and transmit the new frame's payload cleanly. */
  uint8_t f_new[256];
  for (size_t i = 0; i < sizeof(f_new); i++) f_new[i] = (uint8_t)(0xD0u ^ i);
  g_mock_retry.calls = 0u;
  g_mock_retry.data_pkts = 0u;
  g_mock_retry.meta_pkts = 0u;
  g_mock_retry.have_meta = false;
  g_mock_retry.fail_call_a = 2u; /* fail meta write of frame A */
  g_mock_retry.fail_call_b = 0u;
  hml_frame_hdr ha;
  memset(&ha, 0, sizeof(ha));
  ha.stream_id = 1u;
  ha.seq = 30u;
  ha.flags = (uint8_t)(HML_FLAG_START | HML_FLAG_END);
  ha.payload_len = 128u;
  T_CHECK(ops->send_frag(&x, &ha, frame, 128u) == HML_ERR_AGAIN, "frame A meta fails");

  /* Now send a brand-new frame B (seq=31) instead of retrying frame A. */
  memset(g_mock_retry.win, 0, sizeof(f_new));
  g_mock_retry.fail_call_a = 0u;
  hml_frame_hdr hb;
  memset(&hb, 0, sizeof(hb));
  hb.stream_id = 1u;
  hb.seq = 31u;
  hb.flags = (uint8_t)(HML_FLAG_START | HML_FLAG_END);
  hb.payload_len = sizeof(f_new);
  T_CHECK(ops->send_frag(&x, &hb, f_new, sizeof(f_new)) == HML_OK, "frame B succeeds");
  T_CHECK(g_mock_retry.have_meta, "frame B emitted meta");
  T_CHECK(read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_BYTES) == sizeof(f_new),
          "frame B meta bytes = %u, want 256",
          read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_BYTES));
  T_CHECK(memcmp(g_mock_retry.win, f_new, sizeof(f_new)) == 0,
          "frame B payload written cleanly after unretried frame A failure");

  /* Subsequent frame WITHOUT HML_FLAG_START after completed frame B must reset cursor to 0. */
  uint8_t f_c[64];
  memset(f_c, 0x5Au, sizeof(f_c));
  g_mock_retry.have_meta = false;
  hml_frame_hdr hc;
  memset(&hc, 0, sizeof(hc));
  hc.stream_id = 1u;
  hc.seq = 32u;
  hc.flags = HML_FLAG_END;
  hc.payload_len = sizeof(f_c);
  T_CHECK(ops->send_frag(&x, &hc, f_c, sizeof(f_c)) == HML_OK, "frame C (END only) succeeds");
  T_CHECK(g_mock_retry.have_meta &&
              read_le32(g_mock_retry.meta + HML_ROCE_OFF_META_BYTES) == sizeof(f_c),
          "frame C reset frame_bytes to 64");
  T_CHECK(memcmp(g_mock_retry.win, f_c, sizeof(f_c)) == 0, "frame C wrote at offset 0");

  /* Re-calling set_wire_mode with the same explicit src_port must close the
   * prior wire_ctx BEFORE calling open() so it cannot collide with itself. */
  T_CHECK(hml_roce_set_wire_mode(&x, HML_ROCE_WIRE_UDP_PAYLOAD, LOOPBACK, PORT) == HML_OK,
          "re-bind same explicit src_port succeeds");
  T_CHECK(g_mock_retry.open_calls == 2u && g_mock_retry.close_calls == 1u &&
              g_mock_retry.open_after_close_ok,
          "prior wire_ctx closed before re-open (opens=%u closes=%u)",
          g_mock_retry.open_calls, g_mock_retry.close_calls);

  ops->close(&x);
  hml_roce_set_wire_ops(NULL);

  /* remote_addr + frame_size + HML_ROCE_META_LEN 64-bit wraparound rejected. */
  {
    hml_dest_cfg bad_dest = dest;
    bad_dest.remote_addr = UINT64_MAX - 8ull;
    hml_xport_t x_bad = {ops, NULL};
    T_CHECK(ops->open(&x_bad, &bad_dest, 3u) == HML_ERR_ARG,
            "64-bit VA wraparound rejected at open");
  }

  /* Switching ENCAP_UDP(src_port=P) -> UDP_PAYLOAD(src_port=P) without wire_ops
   * must still rebind c->sock from ephemeral port 0 to P (tracked via sock_bound_port). */
  {
    const uint16_t bind_port = (uint16_t)(PORT + 17u);
    hml_xport_t x2 = {ops, NULL};
    T_CHECK(ops->open(&x2, &dest, 2u) == HML_OK, "rebind open");
    hml_roce_ctx *c2 = (hml_roce_ctx *)x2.impl;
    T_CHECK(c2->sock_bound_port == 0u, "initial sock_bound_port is 0");
    T_CHECK(hml_roce_set_wire_mode(&x2, HML_ROCE_WIRE_ENCAP_UDP, LOOPBACK, bind_port) == HML_OK,
            "ENCAP_UDP sets src_port without rebinding");
    T_CHECK(c2->src_port == bind_port && c2->sock_bound_port == 0u,
            "ENCAP_UDP leaves sock_bound_port at 0");
    T_CHECK(hml_roce_set_wire_mode(&x2, HML_ROCE_WIRE_UDP_PAYLOAD, LOOPBACK, bind_port) == HML_OK,
            "UDP_PAYLOAD rebinds socket to bind_port");
    T_CHECK(c2->sock_bound_port == bind_port && c2->src_port == bind_port,
            "UDP_PAYLOAD updated sock_bound_port to %u", (unsigned)bind_port);
    ops->close(&x2);
  }
}

int main(void) {
  test_crc_anchor();
  test_golden_datagram();
  test_padding_alignment();
  test_psn_progression();
  test_rc_and_imm_datagrams();
  test_retry_idempotency();
  test_register();
  T_DONE("test_roce_hdr");
}
