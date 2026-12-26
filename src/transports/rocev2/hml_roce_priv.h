#ifndef HML_ROCE_PRIV_H
#define HML_ROCE_PRIV_H

/*
 * M3 / T1a: IBTA Annex A17 wire-compliant RoCEv2 (RDMA WRITE / WRITE WITH IMM)
 * packetizer -- private interface.
 *
 * WIRE LAYOUT OF ONE EMITTED IPv4 RoCEv2 DATAGRAM (all offsets from IP byte 0):
 *
 *   off      size  field
 *   -------  ----  ------------------------------------------------------------
 *    0        20   IPv4 header      ver/IHL=0x45, DSCP/ECN=0, tot_len (BE),
 *                                   id (BE), DF=0x4000, TTL=dest.hop_limit,
 *                                   proto=17 (UDP), hdr csum (BE), src, dst
 *   20         8   UDP header       sport (BE), dport=dest.udp_port (4791 in
 *                                   production), len (BE), checksum=0 (IPv4)
 *   28        12   IBTA BTH         [0]=OpCode (0x2A UC Write, 0x2B UC Write+Imm,
 *                                               0x0A RC Write, 0x0B RC Write+Imm)
 *                                   [1]=SE(1)|M(1)|PadCnt(2)|TVer(4)
 *                                   [2..3]=P_Key (BE u16, default 0xFFFF)
 *                                   [4]=FECN|BECN|Resv6 (0x00 on wire; 0xFF in ICRC)
 *                                   [5..7]=DestQP (24-bit BE)
 *                                   [8]=AckReq(1)|Resv7(7)
 *                                   [9..11]=PSN (24-bit BE)
 *   40        16   IBTA RETH        [0..7]=VA (BE u64), [8..11]=rkey (BE u32),
 *                                   [12..15]=DMALen (BE u32, unpadded len)
 *   56      0|4    IBTA ImmDt       present iff OpCode is 0x2B or 0x0B (BE u32)
 *   56|60    len   RDMA payload     payload bytes
 *   +len    0..3   Zero pad         pad_len = (4 - (len & 3)) & 3 bytes of 0x00
 *   end-4     4    IBTA ICRC        CRC-32/IEEE (little-endian) over:
 *                                     8x 0xFF (LRH placeholder, seed 0xDEBB20E3)
 *                                   + IPv4 (ToS=0xFF, TTL=0xFF, csum=0xFFFF)
 *                                   + UDP  (csum=0xFFFF)
 *                                   + BTH  (byte[4]=0xFF)
 *                                   + RETH + [ImmDt] + payload + pad
 *
 *   total = 60 + imm_len + len + pad_len <= 1500 (no IP fragmentation).
 *   See the extended block comment at the top of hml_rocev2.c.
 */

#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_sock.h"
#include "hml/hml_transport.h"

/* ---- sizes ---- */
#define HML_ROCE_IP_HDR_LEN 20u
#define HML_ROCE_UDP_HDR_LEN 8u
#define HML_ROCE_BTH_LEN 12u
#define HML_ROCE_RETH_LEN 16u
#define HML_ROCE_ICRC_LEN 4u
#define HML_ROCE_IC_HDR_LEN (HML_ROCE_IP_HDR_LEN + HML_ROCE_UDP_HDR_LEN) /* 28 */
#define HML_ROCE_BTH_RETH_LEN (HML_ROCE_BTH_LEN + HML_ROCE_RETH_LEN)     /* 28 */
#define HML_ROCE_WIRE_OVERHEAD \
  (HML_ROCE_IC_HDR_LEN + HML_ROCE_BTH_RETH_LEN + HML_ROCE_ICRC_LEN)      /* 60 */
#define HML_ROCE_MAX_PAYLOAD 1440u /* 1500 MTU - 60 bytes of headers (non-Imm) */
#define HML_ROCE_MAX_PAYLOAD_IMM 1436u /* 1500 MTU - 64 bytes of headers (with ImmDt) */
#define HML_ROCE_DG_MAX (HML_ROCE_WIRE_OVERHEAD + HML_ROCE_MAX_PAYLOAD)  /* 1500 */

/* ---- byte offsets (absolute from IP byte 0, and relative to BTH) ---- */
#define HML_ROCE_OFF_IP 0u
#define HML_ROCE_OFF_UDP 20u
#define HML_ROCE_OFF_BTH 28u
#define HML_ROCE_OFF_RETH 40u
#define HML_ROCE_OFF_PAYLOAD 56u

/* Standard IBTA Volume 1 Base Transport Header (12 bytes) field offsets. */
#define HML_ROCE_BTH_OPCODE 0u
#define HML_ROCE_BTH_FLAGS 1u   /* SE(1) | M(1) | PadCnt(2) | TVer(4) */
#define HML_ROCE_BTH_PKEY 2u    /* 2 bytes, big-endian (default 0xFFFF) */
#define HML_ROCE_BTH_RESV8A 4u  /* FECN(1) | BECN(1) | Resv6(6); 0xFF in ICRC */
#define HML_ROCE_BTH_DEST_QP 5u /* 3 bytes, 24-bit big-endian */
#define HML_ROCE_BTH_ACK_REQ 8u /* AckReq(1) | Resv7(7) */
#define HML_ROCE_BTH_PSN 9u     /* 3 bytes, 24-bit big-endian */

#define HML_ROCE_DEFAULT_PKEY 0xFFFFu

/* Precomputed IEEE CRC-32 raw state after feeding 8 bytes of 0xFF
 * (the IBTA Annex A17 masked LRH prefix): crc32_raw(0xFFFFFFFF, 8x0xFF). */
#define HML_ROCE_ICRC_SEED 0xDEBB20E3u

#define HML_ROCE_OPCODE_UC_RDMA_WRITE 0x2Au
#define HML_ROCE_OPCODE_UC_RDMA_WRITE_WITH_IMM 0x2Bu
#define HML_ROCE_OPCODE_RC_RDMA_WRITE 0x0Au
#define HML_ROCE_OPCODE_RC_RDMA_WRITE_WITH_IMM 0x0Bu
#define HML_ROCE_IMM_LEN 4u
#define HML_ROCE_OFF_IMM 56u
#define HML_ROCE_OFF_IMM_PAYLOAD 60u
#define HML_ROCE_WIRE_OVERHEAD_IMM (HML_ROCE_WIRE_OVERHEAD + HML_ROCE_IMM_LEN) /* 64 */

/* Unprivileged mirror of HML_ROCE_PORT (4791 is < 1024 => root / CAP_NET_BIND_SERVICE). */
#define HML_ROCE_TEST_PORT 14791u

#define HML_ROCE_DEFAULT_TTL 64u
#define HML_ROCE_LOOPBACK_IP 0x7F000001u

/*
 * Wire transmission mode:
 *   HML_ROCE_WIRE_ENCAP_UDP   - Default portable mode: sends the complete
 *                               IPv4+UDP+IBTA packet inside hml_sock_send() so
 *                               host/roce_demux can verify the full IBTA Annex
 *                               A17 ICRC over loopback with zero privileges.
 *   HML_ROCE_WIRE_UDP_PAYLOAD - Real RoCEv2 wire mode over a standard UDP
 *                               socket: sends only [BTH..ICRC] as the UDP
 *                               payload to dst_ip:4791 (sets IP_PMTUDISC_DO on
 *                               Linux so ip_id=0, DF=1 matches the ICRC with no
 *                               root privileges required).
 *   HML_ROCE_WIRE_RAW_IP      - Real RoCEv2 wire mode via SOCK_RAW + IP_HDRINCL
 *                               (POSIX, requires root / CAP_NET_RAW): transmits
 *                               the exact [IPv4|UDP|BTH|RETH|...|ICRC] packet
 *                               with full IP header control (zero double-wrap).
 */
typedef enum hml_roce_wire_mode {
  HML_ROCE_WIRE_ENCAP_UDP = 0,
  HML_ROCE_WIRE_UDP_PAYLOAD = 1,
  HML_ROCE_WIRE_RAW_IP = 2
} hml_roce_wire_mode;

typedef hml_status (*hml_roce_wire_open_fn)(hml_roce_wire_mode mode, uint32_t dst_ip,
                                            uint16_t dst_port, uint32_t *src_ip_io,
                                            uint16_t *src_port_io, void **ctx_out);
typedef hml_status (*hml_roce_wire_send_fn)(void *ctx, hml_roce_wire_mode mode, uint32_t dst_ip,
                                            uint16_t dst_port, const uint8_t *dg, size_t len);
typedef void (*hml_roce_wire_close_fn)(void *ctx);

typedef struct hml_roce_wire_ops {
  hml_roce_wire_open_fn open;
  hml_roce_wire_send_fn send;
  hml_roce_wire_close_fn close;
} hml_roce_wire_ops;

/* Register an optional platform wire backend (e.g. POSIX IP_PMTUDISC_DO UDP /
 * SOCK_RAW+IP_HDRINCL, or MCU MAC TX) without coupling src/ to OS headers. */
void hml_roce_set_wire_ops(const hml_roce_wire_ops *ops);

/*
 * EOF metadata structure, written to the dedicated meta slot that sits
 * immediately past the frame data window:
 *
 *   VA = dest.remote_addr + dest.frame_size
 *
 * Serialized LITTLE-endian (it is host-local RDMA memory, not a wire struct).
 * Field list is 4+2+2+4+4+4 = 20 bytes.
 */
#define HML_ROCE_META_LEN 20u
#define HML_ROCE_OFF_META_MAGIC 0u
#define HML_ROCE_OFF_META_STREAM 4u
#define HML_ROCE_OFF_META_FLAGS 6u
#define HML_ROCE_OFF_META_SEQ 8u
#define HML_ROCE_OFF_META_BYTES 12u
#define HML_ROCE_OFF_META_CRC 16u

typedef struct hml_roce_ctx {
  hml_sock_t *sock;
  hml_dest_cfg dest;
  uint16_t port;              /* resolved UDP dest port */
  uint16_t src_port;          /* UDP source port used in header + ICRC */
  uint16_t sock_bound_port;   /* actual local port currently bound on c->sock */
  uint32_t src_ip;            /* IPv4 source address (host byte order) for ICRC */
  uint32_t psn;               /* 24-bit, current packet sequence number */
  uint16_t ip_id;             /* IPv4 id field (0 in RFC 6864 DF=1 UDP mode) */
  uint16_t pkey;              /* IBTA P_Key (default 0xFFFF) */
  uint32_t seq_in_frame;      /* fragment index within the current frame */
  size_t frame_bytes;         /* payload bytes of the frame currently being streamed */
  uint64_t remote_cursor;     /* offset inside the current frame window */
  uint32_t crc_state;         /* running CRC-32/IEEE of the current frame payload */
  uint32_t frame_seq;         /* seq of the frame currently being streamed */
  uint16_t stream_id;
  uint8_t frame_flags;        /* flags of the last fragment of the current frame */
  unsigned dg_index;          /* datagrams emitted, for the fault hook */
  bool end_seen;              /* HML_FLAG_END observed on a data fragment */
  bool meta_sent;             /* EOF metadata / Imm already emitted for this frame */
  size_t retry_sub_off;       /* bytes of current fragment already sent before HML_ERR_AGAIN */
  bool retry_data_done;       /* current fragment's data sent; only EOF meta/Imm pending retry */
  uint32_t retry_seq;         /* seq of the fragment whose retry state is recorded */
  uint8_t retry_flags;        /* flags of the fragment whose retry state is recorded */
  size_t retry_len;           /* payload_len of the fragment whose retry state is recorded */
  uint8_t qp_type;            /* 0 = UC (default), 1 = RC */
  bool use_imm;               /* true = emit RDMA Write with Immediate on EOF */
  bool emit_meta;             /* true = write 20B EOF meta slot (T1a demux);
                                 false = signal EOF via ImmDt on final data pkt */
  uint32_t imm_val;           /* immediate value override (0 = use frame_seq) */
  size_t pmtu;                /* optional IBTA path MTU cap (0 = no extra split) */
  hml_roce_wire_mode wire_mode;
  const hml_roce_wire_ops *wire_ops;
  void *wire_ctx;
  uint8_t buf[HML_MAX_FRAG_SIZE + 64];
} hml_roce_ctx;

/* Everything the datagram builder needs; keeps the golden-vector tests honest. */
typedef struct hml_roce_wire_cfg {
  uint32_t src_ip;   /* IPv4 address (host byte order, e.g. 0x7F000001) */
  uint32_t dst_ip;   /* IPv4 address (host byte order) */
  uint16_t src_port; /* UDP source port (0 => mirror udp_port) */
  uint16_t udp_port; /* UDP destination port (4791 in production) */
  uint8_t ttl;
  uint16_t ip_id;
  uint16_t pkey;     /* IBTA P_Key (0 => 0xFFFF default partition) */
  uint32_t dest_qp;  /* 24-bit destination Queue Pair Number */
  uint32_t psn;      /* 24-bit Packet Sequence Number */
  uint64_t va;       /* RETH virtual address */
  uint32_t rkey;     /* RETH remote key */
  uint32_t imm_data; /* Immediate data (host byte order, transmitted BE) */
  bool has_imm;      /* true => RDMA_WRITE_ONLY_WITH_IMM (0x2B UC / 0x0B RC) */
  bool solicited;    /* BTH SE bit (bit 7 of byte 1) */
  bool ack_req;      /* BTH AckReq bit (bit 7 of byte 8, RC only) */
  uint8_t qp_type;   /* 0 = UC, 1 = RC */
} hml_roce_wire_cfg;

/*
 * Serialize one IBTA Annex A17 RoCEv2 IPv4 datagram:
 *   IPv4 | UDP | BTH | RETH | [ImmDt] | payload | pad(0..3) | ICRC(LE)
 * Returns total bytes written, or 0 if payload+overhead exceeds 1500 / cap.
 */
size_t hml_roce_build_datagram(uint8_t *out, size_t cap, const hml_roce_wire_cfg *w,
                               const uint8_t *payload, size_t len);

/*
 * Compute the IBTA Annex A17 Invariant CRC (ICRC) over an IPv4 RoCEv2 packet
 * [ip_pkt .. ip_pkt + len_no_icrc), masking IPv4 ToS/TTL/Checksum, UDP Checksum,
 * and BTH byte 4 (FECN/BECN/Resv6), seeded with the 8-byte 0xFF LRH prefix.
 * Returns the finalized 32-bit CRC (to be stored little-endian on the wire).
 */
uint32_t hml_roce_icrc_ipv4(const uint8_t *ip_pkt, size_t len_no_icrc);

/*
 * Streaming twin of hml_crc32_ieee(): identical algorithm (reflected 0xEDB88320,
 * init/final inversion) so that chunked updates equal the one-shot result.
 */
#define HML_ROCE_CRC32_INIT 0xFFFFFFFFu
uint32_t hml_roce_crc32_update(uint32_t state, const void *data, size_t n);
static inline uint32_t hml_roce_crc32_done(uint32_t state) { return ~state; }

/*
 * Fault-injection hook (M3 fault matrix: loss / corrupt / re-address).
 * Invoked after the datagram is built (complete IPv4|UDP|BTH|RETH|...|ICRC) and
 * before transmission, so the hook may drop it (return true) or rewrite dg/len.
 */
typedef bool (*hml_roce_fault_fn)(void *ctx, unsigned dg_index, uint8_t *dg, size_t *len);
void hml_roce_set_fault_hook(hml_roce_fault_fn fn, void *ctx);

/* Transport entry points. */
const hml_xport_ops *hml_rocev2_ops(void);
hml_status hml_rocev2_register(void); /* hml_transport_register(hml_rocev2_ops()) */

/* ops->open with an explicit UDP source port (0 = ephemeral). */
hml_status hml_roce_open_ex(hml_xport_t *x, const hml_dest_cfg *dest, uint16_t stream_id,
                            uint16_t src_port);

/* Configuration hooks for QP transport service, Immediate signaling, wire mode,
 * IBTA Path MTU subdivision, P_Key, and EOF meta-write control. */
hml_status hml_roce_set_qp_type(hml_xport_t *x, uint8_t qp_type);
hml_status hml_roce_set_imm_mode(hml_xport_t *x, bool enable, uint32_t imm_val);
hml_status hml_roce_set_meta_mode(hml_xport_t *x, bool emit_meta);
hml_status hml_roce_set_pmtu(hml_xport_t *x, size_t pmtu);
hml_status hml_roce_set_pkey(hml_xport_t *x, uint16_t pkey);
hml_status hml_roce_set_wire_mode(hml_xport_t *x, hml_roce_wire_mode mode, uint32_t src_ip,
                                  uint16_t src_port);

#endif /* HML_ROCE_PRIV_H */
