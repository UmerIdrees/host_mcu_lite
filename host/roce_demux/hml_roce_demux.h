#ifndef HML_ROCE_DEMUX_H
#define HML_ROCE_DEMUX_H

/*
 * Host-side IBTA Annex A17 RoCEv2 receiver / demultiplexer -- the "software NIC"
 * for the M3 / T1a RoCEv2 data plane.
 *
 * Parses standard IPv4 RoCEv2 packets:
 *
 *   IPv4 (IHL >= 5) | UDP | IBTA BTH (12 B) | IBTA RETH (16 B) |
 *   [IBTA ImmDt (4 B)] | write payload | zero pad (0..3 B) | IBTA ICRC (4 B LE)
 *
 * Supports UC/RC RDMA WRITE ONLY (0x2A, 0x0A) and UC/RC RDMA WRITE ONLY WITH
 * IMMEDIATE (0x2B, 0x0B), verifies the spec-exact IBTA Annex A17 Invariant CRC
 * (8x 0xFF LRH seed 0xDEBB20E3 + masked IPv4 ToS/TTL/Checksum + masked UDP
 * Checksum + masked BTH byte 4 + RETH + [ImmDt] + payload + pad), validates
 * 4-byte IBTA alignment & PadCnt, checks R_Key and optional DestQP, and copies
 * payload bytes into the simulated remote memory window at window_base.
 *
 * Frame completion: one write whose VA is window_base + frame_size is the
 * 20-byte little-endian EOF meta record {magic, stream_id, flags, frame_seq,
 * frame_bytes, frame_crc32}. On magic + CRC match the assembled window is
 * delivered once to the callback and zeroed for the next frame.
 *
 * This header deliberately shares no struct with src/transports/rocev2: a
 * receiver should only know the wire format, not the sender's internals.
 */

#include "hml/hml_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hml_roce_rx hml_roce_rx_t;

typedef struct hml_roce_cfg {
  uint16_t udp_port;         /* bind port; must match the emitter's dest port */
  uint64_t window_base;      /* remote VA that maps to window offset 0 */
  uint32_t window_len_bytes; /* simulated remote memory window size */
  uint32_t frame_size;       /* bytes per EOF-delimited frame; meta slot is here */
  uint32_t rkey;             /* expected RETH remote key; 0 disables the check */
  uint32_t dest_qp;          /* expected BTH DestQP (24-bit); 0 disables the check */
  bool verify_icrc;          /* verify + enforce the IBTA Annex A17 trailing ICRC */
} hml_roce_cfg;

typedef struct hml_roce_stats {
  uint64_t pkts;       /* datagrams received */
  uint64_t icrc_err;   /* IBTA Annex A17 ICRC mismatch, packet dropped */
  uint64_t proto_err;  /* bad IP/UDP/BTH/RETH, rkey, QP, pad or VA, dropped */
  uint64_t writes;     /* RDMA WRITEs copied into the window */
  uint64_t bytes;      /* payload bytes copied into the window */
  uint64_t eof_frames; /* frames delivered to the callback */
  uint64_t psn_gaps;   /* detected PSN discontinuities */
  uint64_t meta_drops; /* meta rejected: bad magic/length or CRC mismatch */
  uint64_t imm_pkts;   /* accepted packets carrying IBTA ImmDt (0x2B / 0x0B) */
  uint32_t last_imm;   /* last accepted 32-bit Immediate data value */
} hml_roce_stats;

typedef void (*hml_roce_eof_cb)(void *ctx, uint32_t frame_seq, const uint8_t *frame, size_t n,
                                uint32_t crc32);

hml_status hml_roce_rx_open(hml_roce_rx_t **out, const hml_roce_cfg *cfg, hml_roce_eof_cb cb,
                            void *ctx);

/* Process every datagram that is available. timeout_ms < 0 blocks until the
 * first datagram arrives (a negative return then means "interrupted"), 0 polls
 * and > 0 waits at most that long. Returns HML_OK once at least one datagram
 * has been handled. */
hml_status hml_roce_rx_poll(hml_roce_rx_t *r, int timeout_ms);

void hml_roce_rx_stats(const hml_roce_rx_t *r, hml_roce_stats *st);
void hml_roce_rx_close(hml_roce_rx_t *r);

#ifdef __cplusplus
}
#endif

#endif /* HML_ROCE_DEMUX_H */
