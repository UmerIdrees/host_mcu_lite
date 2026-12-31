/*
 * M3 / T1a -- IBTA Annex A17 wire-compliant RoCEv2 (UC/RC RDMA WRITE ONLY &
 * RDMA WRITE ONLY WITH IMMEDIATE) packetizer.
 *
 * Produces genuine IBTA Volume 1 + Annex A17 IPv4 RoCEv2 packets with:
 *   - Standard 12-byte IBTA BTH (OpCode, SE/M/PadCnt/TVer, P_Key, Resv8a,
 *     24-bit DestQP, AckReq/Resv7, 24-bit PSN)
 *   - Standard 16-byte IBTA RETH (64-bit VA, 32-bit R_Key, 32-bit DMALen)
 *   - Optional 4-byte IBTA ImmDt (for opcodes 0x2B UC / 0x0B RC)
 *   - Mandatory 4-byte payload alignment zero-padding (PadCnt in BTH[1][5:4])
 *   - Spec-exact IBTA Annex A17 Invariant CRC (ICRC):
 *       8x 0xFF LRH placeholder (precomputed seed 0xDEBB20E3)
 *       + IPv4 header with ToS=0xFF, TTL=0xFF, Checksum=0xFFFF
 *       + UDP  header with Checksum=0xFFFF
 *       + BTH  header with byte[4]=0xFF
 *       + RETH + [ImmDt] + payload + zero pad
 *     stored little-endian as the final 4 bytes (bit-identical to Linux
 *     drivers/infiniband/sw/rxe/rxe_icrc.c and Mellanox/NVIDIA ConnectX NICs).
 *
 * Three wire transmission modes (all share the exact same packet builder):
 *   1. HML_ROCE_WIRE_ENCAP_UDP (default): sends the complete IPv4+UDP+IBTA
 *      packet through portable hml_sock_send() to host/roce_demux (zero root,
 *      verifies the full Annex A17 ICRC over loopback).
 *   2. HML_ROCE_WIRE_UDP_PAYLOAD: sends only [BTH..ICRC] as the UDP payload on
 *      a standard UDP socket to dst_ip:4791 (on POSIX/Linux, sets
 *      IP_PMTUDISC_DO so the kernel emits ip_id=0, DF=1 matching the ICRC with
 *      no root privileges; directly accepted by Linux rdma_rxe and ConnectX).
 *   3. HML_ROCE_WIRE_RAW_IP: transmits the exact [IPv4|UDP|BTH|RETH|...|ICRC]
 *      buffer via POSIX SOCK_RAW + IP_HDRINCL (requires root / CAP_NET_RAW;
 *      single IP/UDP header on the wire with full IP header control).
 */

#include "hml_roce_priv.h"

#include <stdlib.h>
#include <string.h>

/* ---- module state ------------------------------------------------------- */

static hml_roce_fault_fn hml_roce_fault = NULL;
static void *hml_roce_fault_ctx = NULL;
static const hml_roce_wire_ops *hml_roce_wire_backend = NULL;

void hml_roce_set_fault_hook(hml_roce_fault_fn fn, void *ctx) {
  hml_roce_fault = fn;
  hml_roce_fault_ctx = ctx;
}

void hml_roce_set_wire_ops(const hml_roce_wire_ops *ops) { hml_roce_wire_backend = ops; }

/* ---- helpers ------------------------------------------------------------ */

static uint16_t roce_ip_csum16(const uint8_t *h, size_t n) {
  uint32_t sum = 0;
  for (size_t i = 0; i + 1 < n; i += 2) sum += ((uint32_t)h[i] << 8) | h[i + 1];
  if (n & 1u) sum += (uint32_t)h[n - 1] << 8;
  while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
  return (uint16_t)(~sum);
}

/*
 * CRC-32/IEEE table (reflected, poly 0xEDB88320).
 * Every use of this table is pinned against hml_crc32_ieee() by
 * tests/m3/test_roce_hdr.c.
 */
static const uint32_t hml_roce_crc32_tab[256] = {
    0x00000000U, 0x77073096U, 0xEE0E612CU, 0x990951BAU, 0x076DC419U, 0x706AF48FU,
    0xE963A535U, 0x9E6495A3U, 0x0EDB8832U, 0x79DCB8A4U, 0xE0D5E91EU, 0x97D2D988U,
    0x09B64C2BU, 0x7EB17CBDU, 0xE7B82D07U, 0x90BF1D91U, 0x1DB71064U, 0x6AB020F2U,
    0xF3B97148U, 0x84BE41DEU, 0x1ADAD47DU, 0x6DDDE4EBU, 0xF4D4B551U, 0x83D385C7U,
    0x136C9856U, 0x646BA8C0U, 0xFD62F97AU, 0x8A65C9ECU, 0x14015C4FU, 0x63066CD9U,
    0xFA0F3D63U, 0x8D080DF5U, 0x3B6E20C8U, 0x4C69105EU, 0xD56041E4U, 0xA2677172U,
    0x3C03E4D1U, 0x4B04D447U, 0xD20D85FDU, 0xA50AB56BU, 0x35B5A8FAU, 0x42B2986CU,
    0xDBBBC9D6U, 0xACBCF940U, 0x32D86CE3U, 0x45DF5C75U, 0xDCD60DCFU, 0xABD13D59U,
    0x26D930ACU, 0x51DE003AU, 0xC8D75180U, 0xBFD06116U, 0x21B4F4B5U, 0x56B3C423U,
    0xCFBA9599U, 0xB8BDA50FU, 0x2802B89EU, 0x5F058808U, 0xC60CD9B2U, 0xB10BE924U,
    0x2F6F7C87U, 0x58684C11U, 0xC1611DABU, 0xB6662D3DU, 0x76DC4190U, 0x01DB7106U,
    0x98D220BCU, 0xEFD5102AU, 0x71B18589U, 0x06B6B51FU, 0x9FBFE4A5U, 0xE8B8D433U,
    0x7807C9A2U, 0x0F00F934U, 0x9609A88EU, 0xE10E9818U, 0x7F6A0DBBU, 0x086D3D2DU,
    0x91646C97U, 0xE6635C01U, 0x6B6B51F4U, 0x1C6C6162U, 0x856530D8U, 0xF262004EU,
    0x6C0695EDU, 0x1B01A57BU, 0x8208F4C1U, 0xF50FC457U, 0x65B0D9C6U, 0x12B7E950U,
    0x8BBEB8EAU, 0xFCB9887CU, 0x62DD1DDFU, 0x15DA2D49U, 0x8CD37CF3U, 0xFBD44C65U,
    0x4DB26158U, 0x3AB551CEU, 0xA3BC0074U, 0xD4BB30E2U, 0x4ADFA541U, 0x3DD895D7U,
    0xA4D1C46DU, 0xD3D6F4FBU, 0x4369E96AU, 0x346ED9FCU, 0xAD678846U, 0xDA60B8D0U,
    0x44042D73U, 0x33031DE5U, 0xAA0A4C5FU, 0xDD0D7CC9U, 0x5005713CU, 0x270241AAU,
    0xBE0B1010U, 0xC90C2086U, 0x5768B525U, 0x206F85B3U, 0xB966D409U, 0xCE61E49FU,
    0x5EDEF90EU, 0x29D9C998U, 0xB0D09822U, 0xC7D7A8B4U, 0x59B33D17U, 0x2EB40D81U,
    0xB7BD5C3BU, 0xC0BA6CADU, 0xEDB88320U, 0x9ABFB3B6U, 0x03B6E20CU, 0x74B1D29AU,
    0xEAD54739U, 0x9DD277AFU, 0x04DB2615U, 0x73DC1683U, 0xE3630B12U, 0x94643B84U,
    0x0D6D6A3EU, 0x7A6A5AA8U, 0xE40ECF0BU, 0x9309FF9DU, 0x0A00AE27U, 0x7D079EB1U,
    0xF00F9344U, 0x8708A3D2U, 0x1E01F268U, 0x6906C2FEU, 0xF762575DU, 0x806567CBU,
    0x196C3671U, 0x6E6B06E7U, 0xFED41B76U, 0x89D32BE0U, 0x10DA7A5AU, 0x67DD4ACCU,
    0xF9B9DF6FU, 0x8EBEEFF9U, 0x17B7BE43U, 0x60B08ED5U, 0xD6D6A3E8U, 0xA1D1937EU,
    0x38D8C2C4U, 0x4FDFF252U, 0xD1BB67F1U, 0xA6BC5767U, 0x3FB506DDU, 0x48B2364BU,
    0xD80D2BDAU, 0xAF0A1B4CU, 0x36034AF6U, 0x41047A60U, 0xDF60EFC3U, 0xA867DF55U,
    0x316E8EEFU, 0x4669BE79U, 0xCB61B38CU, 0xBC66831AU, 0x256FD2A0U, 0x5268E236U,
    0xCC0C7795U, 0xBB0B4703U, 0x220216B9U, 0x5505262FU, 0xC5BA3BBEU, 0xB2BD0B28U,
    0x2BB45A92U, 0x5CB36A04U, 0xC2D7FFA7U, 0xB5D0CF31U, 0x2CD99E8BU, 0x5BDEAE1DU,
    0x9B64C2B0U, 0xEC63F226U, 0x756AA39CU, 0x026D930AU, 0x9C0906A9U, 0xEB0E363FU,
    0x72076785U, 0x05005713U, 0x95BF4A82U, 0xE2B87A14U, 0x7BB12BAEU, 0x0CB61B38U,
    0x92D28E9BU, 0xE5D5BE0DU, 0x7CDCEFB7U, 0x0BDBDF21U, 0x86D3D2D4U, 0xF1D4E242U,
    0x68DDB3F8U, 0x1FDA836EU, 0x81BE16CDU, 0xF6B9265BU, 0x6FB077E1U, 0x18B74777U,
    0x88085AE6U, 0xFF0F6A70U, 0x66063BCAU, 0x11010B5CU, 0x8F659EFFU, 0xF862AE69U,
    0x616BFFD3U, 0x166CCF45U, 0xA00AE278U, 0xD70DD2EEU, 0x4E048354U, 0x3903B3C2U,
    0xA7672661U, 0xD06016F7U, 0x4969474DU, 0x3E6E77DBU, 0xAED16A4AU, 0xD9D65ADCU,
    0x40DF0B66U, 0x37D83BF0U, 0xA9BCAE53U, 0xDEBB9EC5U, 0x47B2CF7FU, 0x30B5FFE9U,
    0xBDBDF21CU, 0xCABAC28AU, 0x53B39330U, 0x24B4A3A6U, 0xBAD03605U, 0xCDD70693U,
    0x54DE5729U, 0x23D967BFU, 0xB3667A2EU, 0xC4614AB8U, 0x5D681B02U, 0x2A6F2B94U,
    0xB40BBE37U, 0xC30C8EA1U, 0x5A05DF1BU, 0x2D02EF8DU
};

uint32_t hml_roce_crc32_update(uint32_t state, const void *data, size_t n) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = state;
  for (size_t i = 0; i < n; i++)
    crc = (crc >> 8) ^ hml_roce_crc32_tab[(crc ^ p[i]) & 0xFFu];
  return crc;
}

uint32_t hml_roce_icrc_ipv4(const uint8_t *ip_pkt, size_t len_no_icrc) {
  if (!ip_pkt || len_no_icrc < HML_ROCE_IP_HDR_LEN + HML_ROCE_UDP_HDR_LEN + HML_ROCE_BTH_LEN) {
    return 0u;
  }
  const size_t ihl = (size_t)(ip_pkt[0] & 0x0Fu) * 4u;
  if (ihl < 20u || ihl > 60u) return 0u;
  const size_t hdr_len = ihl + HML_ROCE_UDP_HDR_LEN + HML_ROCE_BTH_LEN;
  if (len_no_icrc < hdr_len) return 0u;

  /* Masked invariant pseudo-header (max 60 IP + 8 UDP + 12 BTH = 80 B). */
  uint8_t pshdr[80];
  memcpy(pshdr, ip_pkt, hdr_len);

  /* IBTA Annex A17 / Linux drivers/infiniband/sw/rxe/rxe_icrc.c masks:
   *   IPv4: ToS=0xFF, TTL=0xFF, Header Checksum=0xFFFF
   *   UDP : Checksum=0xFFFF
   *   BTH : byte 4 (FECN/BECN/Resv6)=0xFF */
  pshdr[1] = 0xFFu;
  pshdr[8] = 0xFFu;
  pshdr[10] = 0xFFu;
  pshdr[11] = 0xFFu;
  pshdr[ihl + 6u] = 0xFFu;
  pshdr[ihl + 7u] = 0xFFu;
  pshdr[ihl + HML_ROCE_UDP_HDR_LEN + HML_ROCE_BTH_RESV8A] = 0xFFu;

  uint32_t crc = HML_ROCE_ICRC_SEED;
  crc = hml_roce_crc32_update(crc, pshdr, hdr_len);
  if (len_no_icrc > hdr_len) {
    crc = hml_roce_crc32_update(crc, ip_pkt + hdr_len, len_no_icrc - hdr_len);
  }
  return hml_roce_crc32_done(crc);
}

static void roce_put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

static void roce_put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint32_t roce_src_ip(const hml_roce_ctx *c) {
  if (c->src_ip != 0u) return c->src_ip;
  return (c->dest.ipv4 == HML_ROCE_LOOPBACK_IP) ? HML_ROCE_LOOPBACK_IP : 0u;
}

static uint8_t roce_ttl(const hml_roce_ctx *c) {
  return c->dest.hop_limit ? c->dest.hop_limit : (uint8_t)HML_ROCE_DEFAULT_TTL;
}

size_t hml_roce_build_datagram(uint8_t *out, size_t cap, const hml_roce_wire_cfg *w,
                               const uint8_t *payload, size_t len) {
  if (!out || !w || (!payload && len)) return 0;

  const size_t imm_len = w->has_imm ? HML_ROCE_IMM_LEN : 0u;
  const size_t pad_len = (4u - (len & 3u)) & 3u;
  const size_t max_pay = w->has_imm ? HML_ROCE_MAX_PAYLOAD_IMM : HML_ROCE_MAX_PAYLOAD;
  if (len > max_pay) return 0;

  const size_t total = HML_ROCE_WIRE_OVERHEAD + imm_len + len + pad_len;
  if (total > HML_ROCE_DG_MAX || cap < total) return 0;

  uint8_t *ip = out + HML_ROCE_OFF_IP;
  uint8_t *udp = out + HML_ROCE_OFF_UDP;
  uint8_t *bth = out + HML_ROCE_OFF_BTH;
  uint8_t *reth = out + HML_ROCE_OFF_RETH;
  uint8_t *pay = out + (w->has_imm ? HML_ROCE_OFF_IMM_PAYLOAD : HML_ROCE_OFF_PAYLOAD);
  uint8_t *icrc = pay + len + pad_len;

  /* Zero only the headers [0 .. pay); payload bytes are copied below. */
  memset(out, 0, (size_t)(pay - out));

  /* IPv4: IHL=5 (20 B), DSCP/ECN=0, DF=1 (0x4000), proto=17 (UDP). */
  ip[0] = 0x45u;
  ip[1] = 0x00u;
  hml_put_be16(ip + 2, (uint16_t)total);
  hml_put_be16(ip + 4, w->ip_id);
  hml_put_be16(ip + 6, 0x4000u);
  ip[8] = w->ttl ? w->ttl : (uint8_t)HML_ROCE_DEFAULT_TTL;
  ip[9] = 17u;
  hml_put_be32(ip + 12, w->src_ip);
  hml_put_be32(ip + 16, w->dst_ip);
  hml_put_be16(ip + 10, roce_ip_csum16(ip, HML_ROCE_IP_HDR_LEN));

  /* UDP: sport (mirror dport if 0), dport, len, checksum=0 (IBTA IPv4 rule). */
  const uint16_t sport = w->src_port ? w->src_port : w->udp_port;
  hml_put_be16(udp + 0, sport);
  hml_put_be16(udp + 2, w->udp_port);
  hml_put_be16(udp + 4, (uint16_t)(HML_ROCE_UDP_HDR_LEN + HML_ROCE_BTH_RETH_LEN + imm_len + len +
                                   pad_len + HML_ROCE_ICRC_LEN));

  /* IBTA Base Transport Header (12 bytes):
   *   [0]     OpCode
   *   [1]     SE(1) | M(1) | PadCnt(2) | TVer(4)
   *   [2..3]  P_Key (BE, default 0xFFFF)
   *   [4]     FECN|BECN|Resv6 (0x00 on wire)
   *   [5..7]  DestQP (24-bit BE)
   *   [8]     AckReq(1) | Resv7(7)
   *   [9..11] PSN (24-bit BE) */
  uint8_t opcode;
  if (w->qp_type == 1u /* RC */) {
    opcode = w->has_imm ? HML_ROCE_OPCODE_RC_RDMA_WRITE_WITH_IMM : HML_ROCE_OPCODE_RC_RDMA_WRITE;
  } else {
    opcode = w->has_imm ? HML_ROCE_OPCODE_UC_RDMA_WRITE_WITH_IMM : HML_ROCE_OPCODE_UC_RDMA_WRITE;
  }
  const uint16_t pkey = w->pkey ? w->pkey : (uint16_t)HML_ROCE_DEFAULT_PKEY;
  const uint32_t dqp = w->dest_qp & 0x00FFFFFFu;
  const uint32_t psn = w->psn & 0x00FFFFFFu;

  bth[HML_ROCE_BTH_OPCODE] = opcode;
  bth[HML_ROCE_BTH_FLAGS] =
      (uint8_t)((w->solicited ? 0x80u : 0x00u) | ((pad_len & 3u) << 4));
  hml_put_be16(bth + HML_ROCE_BTH_PKEY, pkey);
  bth[HML_ROCE_BTH_RESV8A] = 0x00u;
  bth[HML_ROCE_BTH_DEST_QP + 0] = (uint8_t)((dqp >> 16) & 0xFFu);
  bth[HML_ROCE_BTH_DEST_QP + 1] = (uint8_t)((dqp >> 8) & 0xFFu);
  bth[HML_ROCE_BTH_DEST_QP + 2] = (uint8_t)(dqp & 0xFFu);
  bth[HML_ROCE_BTH_ACK_REQ] = w->ack_req ? 0x80u : 0x00u;
  bth[HML_ROCE_BTH_PSN + 0] = (uint8_t)((psn >> 16) & 0xFFu);
  bth[HML_ROCE_BTH_PSN + 1] = (uint8_t)((psn >> 8) & 0xFFu);
  bth[HML_ROCE_BTH_PSN + 2] = (uint8_t)(psn & 0xFFu);

  /* IBTA RETH (16 bytes): VA, R_Key, unpadded DMALen (all BE). */
  hml_put_be64(reth, w->va);
  hml_put_be32(reth + 8, w->rkey);
  hml_put_be32(reth + 12, (uint32_t)len);

  /* Optional IBTA Immediate Data (4 bytes BE). */
  if (w->has_imm) {
    hml_put_be32(out + HML_ROCE_OFF_IMM, w->imm_data);
  }

  if (len) memcpy(pay, payload, len);
  /* Zero only the 0..3 B alignment padding bytes [pay + len .. icrc). */
  if (pad_len) memset(pay + len, 0, pad_len);

  /* IBTA Annex A17 Invariant CRC, stored little-endian. */
  const uint32_t ic = hml_roce_icrc_ipv4(out, (size_t)(icrc - out));
  roce_put_le32(icrc, ic);
  return total;
}

/* ---- emission ----------------------------------------------------------- */

static hml_status roce_tx_wire(hml_roce_ctx *c, const uint8_t *dg, size_t n) {
  if (c->wire_mode == HML_ROCE_WIRE_ENCAP_UDP) {
    return hml_sock_send(c->sock, dg, n);
  }
  if (c->wire_ops && c->wire_ops->send) {
    return c->wire_ops->send(c->wire_ctx, c->wire_mode, c->dest.ipv4, c->port, dg, n);
  }
  /* Portable UDP payload send via hml_sock (e.g. MCU lwIP UDP socket). */
  if (c->wire_mode == HML_ROCE_WIRE_UDP_PAYLOAD) {
    if (n <= HML_ROCE_IC_HDR_LEN) return HML_ERR_ARG;
    return hml_sock_send(c->sock, dg + HML_ROCE_OFF_BTH, n - HML_ROCE_IC_HDR_LEN);
  }
  return HML_ERR_NOTSUP;
}

static hml_status roce_emit(hml_roce_ctx *c, uint64_t va, uint32_t rkey, const uint8_t *payload,
                            size_t len, bool has_imm, uint32_t imm_data) {
  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = roce_src_ip(c);
  w.dst_ip = c->dest.ipv4;
  w.src_port = c->src_port ? c->src_port : c->port;
  w.udp_port = c->port;
  w.ttl = roce_ttl(c);
  /* RFC 6864: Linux UDP sockets with IP_PMTUDISC_DO emit ip_id = 0 for DF=1
   * atomic datagrams; match that in UDP_PAYLOAD mode. Conversely, Linux
   * SOCK_RAW + IP_HDRINCL overwrites ip_id == 0 via ip_select_ident(), so
   * RAW_IP always emits a non-zero ip_id to keep the ICRC intact on the wire. */
  if (c->wire_mode == HML_ROCE_WIRE_UDP_PAYLOAD) {
    w.ip_id = 0u;
  } else if (c->wire_mode == HML_ROCE_WIRE_RAW_IP) {
    w.ip_id = (c->ip_id == 0u) ? 1u : c->ip_id;
  } else {
    w.ip_id = c->ip_id;
  }
  w.pkey = c->pkey ? c->pkey : (uint16_t)HML_ROCE_DEFAULT_PKEY;
  w.dest_qp = c->dest.qp & 0x00FFFFFFu;
  w.psn = c->psn & 0x00FFFFFFu;
  w.va = va;
  w.rkey = rkey;
  w.qp_type = c->qp_type;
  w.has_imm = has_imm;
  w.imm_data = imm_data;

  size_t n = hml_roce_build_datagram(c->buf, sizeof(c->buf), &w, payload, len);
  if (n == 0) return HML_ERR_TOOLARGE;

  const uint32_t psn = w.psn;
  const uint16_t next_ip_id = (uint16_t)(w.ip_id + 1u);
  const uint16_t ip_id_after =
      (c->wire_mode == HML_ROCE_WIRE_RAW_IP && next_ip_id == 0u) ? 1u : next_ip_id;
  const unsigned idx = c->dg_index++;

  if (hml_roce_fault) {
    size_t hook_len = n;
    if (hml_roce_fault(hml_roce_fault_ctx, idx, c->buf, &hook_len)) {
      /* Dropped in flight: the datagram left the sender, so keep PSN monotonic. */
      c->psn = (psn + 1u) & 0x00FFFFFFu;
      c->ip_id = ip_id_after;
      return HML_OK;
    }
    if (hook_len != n) return HML_ERR_STATE;
  }

  hml_status st = roce_tx_wire(c, c->buf, n);
  if (st != HML_OK) {
    /* Keep psn/ip_id untouched so the caller can retry a byte-identical packet. */
    c->dg_index = idx;
    return st;
  }
  c->psn = (psn + 1u) & 0x00FFFFFFu;
  c->ip_id = ip_id_after;
  return HML_OK;
}

static hml_status roce_emit_meta(hml_roce_ctx *c) {
  uint8_t meta[HML_ROCE_META_LEN];
  roce_put_le32(meta + HML_ROCE_OFF_META_MAGIC, HML_MAGIC_FRAME);
  roce_put_le16(meta + HML_ROCE_OFF_META_STREAM, c->stream_id);
  roce_put_le16(meta + HML_ROCE_OFF_META_FLAGS, c->frame_flags);
  roce_put_le32(meta + HML_ROCE_OFF_META_SEQ, c->frame_seq);
  roce_put_le32(meta + HML_ROCE_OFF_META_BYTES, (uint32_t)c->frame_bytes);
  roce_put_le32(meta + HML_ROCE_OFF_META_CRC, hml_roce_crc32_done(c->crc_state));

  /* Meta slot sits immediately past the data window -- no out-of-band state. */
  uint64_t meta_va = c->dest.remote_addr + (uint64_t)c->dest.frame_size;
  bool use_imm = c->use_imm;
  uint32_t imm_val = c->imm_val ? c->imm_val : (uint32_t)c->frame_seq;
  hml_status st = roce_emit(c, meta_va, c->dest.rkey, meta, sizeof(meta), use_imm, imm_val);
  if (st == HML_OK) c->meta_sent = true;
  return st;
}

static void roce_close_wire_ctx(hml_roce_ctx *c) {
  if (c && c->wire_ops && c->wire_ops->close && c->wire_ctx) {
    c->wire_ops->close(c->wire_ctx);
  }
  if (c) {
    c->wire_ctx = NULL;
    c->wire_ops = NULL;
  }
}

/* ---- hml_xport_ops ------------------------------------------------------ */

static hml_status roce_open_ex(hml_xport_t *x, const hml_dest_cfg *dest, uint16_t stream_id,
                               uint16_t src_port) {
  if (!x || !dest) return HML_ERR_ARG;
  if (x->impl) return HML_ERR_STATE;
  /* frame_size places the EOF meta slot at remote_addr + frame_size; a zero
   * frame_size would make the meta slot collide with the first data write, so
   * reject it here and let the caller fall back to T0. */
  if (dest->frame_size == 0) return HML_ERR_ARG;
  if (dest->remote_addr >
      UINT64_MAX - (uint64_t)dest->frame_size - (uint64_t)HML_ROCE_META_LEN) {
    return HML_ERR_ARG;
  }

  hml_roce_ctx *c = (hml_roce_ctx *)calloc(1, sizeof(*c));
  if (!c) return HML_ERR_NOMEM;

  c->dest = *dest;
  c->stream_id = stream_id;
  c->psn = dest->psn & 0x00FFFFFFu;
  c->ip_id = 0;
  c->pkey = (uint16_t)HML_ROCE_DEFAULT_PKEY;
  c->crc_state = HML_ROCE_CRC32_INIT;
  c->port = dest->udp_port ? dest->udp_port : (uint16_t)HML_ROCE_PORT;
  c->src_port = src_port;
  c->sock_bound_port = src_port;
  c->emit_meta = true;
  c->wire_mode = HML_ROCE_WIRE_ENCAP_UDP;
  c->wire_ops = NULL;
  c->wire_ctx = NULL;

  hml_status st = hml_sock_udp_create(&c->sock, 0, src_port, false);
  if (st == HML_OK) st = hml_sock_set_dest(c->sock, dest->ipv4, c->port);
  if (st != HML_OK) {
    /* Propagate: the core falls back to T0 (UDP) on any open failure. */
    hml_sock_close(c->sock);
    c->sock = NULL;
    free(c);
    return st;
  }

  x->impl = c;
  return HML_OK;
}

hml_status hml_roce_open_ex(hml_xport_t *x, const hml_dest_cfg *dest, uint16_t stream_id,
                            uint16_t src_port) {
  return roce_open_ex(x, dest, stream_id, src_port);
}

static hml_status roce_open(hml_xport_t *x, const hml_dest_cfg *dest, uint16_t stream_id) {
  return roce_open_ex(x, dest, stream_id, 0);
}

/* Scope retry state strictly to (retry_seq, retry_flags, retry_len) so an
 * HML_ERR_AGAIN retry resumes mid-PMTU without re-sending earlier packets,
 * while any new fragment cleanly resets frame cursor and CRC state. */
static bool roce_prepare_frame_state(hml_roce_ctx *ctx, const hml_frame_hdr *hdr,
                                     size_t payload_len) {
  const bool have_retry = (ctx->retry_sub_off > 0u || ctx->retry_data_done);
  const bool resuming = have_retry && hdr->seq == ctx->retry_seq &&
                        hdr->flags == ctx->retry_flags && payload_len == ctx->retry_len;
  if (have_retry && !resuming) {
    ctx->retry_sub_off = 0u;
    ctx->retry_data_done = false;
  }

  const bool prev_done = ctx->meta_sent || (ctx->end_seen && !ctx->emit_meta && !ctx->use_imm);
  if (!resuming && ((hdr->flags & HML_FLAG_START) || prev_done)) {
    ctx->remote_cursor = 0;
    ctx->frame_bytes = 0;
    ctx->crc_state = HML_ROCE_CRC32_INIT;
    ctx->meta_sent = false;
    ctx->end_seen = false;
    ctx->seq_in_frame = 0;
  }
  if (!resuming) ctx->seq_in_frame++;
  return resuming;
}

static hml_status roce_send_payload_chunks(hml_roce_ctx *ctx, const hml_frame_hdr *hdr,
                                           const uint8_t *payload, size_t payload_len,
                                           bool imm_on_data, bool resuming) {
  const size_t ceiling = imm_on_data ? HML_ROCE_MAX_PAYLOAD_IMM : HML_ROCE_MAX_PAYLOAD;
  const size_t max_chunk = (ctx->pmtu > 0u && ctx->pmtu < ceiling) ? ctx->pmtu : ceiling;
  size_t off = resuming ? ctx->retry_sub_off : 0u;
  if (off > payload_len) off = 0u;

  /* Guard remote window bounds so data writes never overwrite the EOF meta slot. */
  const size_t rem = payload_len - off;
  if (ctx->remote_cursor > (uint64_t)ctx->dest.frame_size ||
      (uint64_t)rem > (uint64_t)ctx->dest.frame_size - ctx->remote_cursor) {
    return HML_ERR_TOOLARGE;
  }

  while (off < payload_len) {
    size_t take = payload_len - off;
    if (take > max_chunk) take = max_chunk;
    const bool last_sub = (off + take == payload_len);
    const bool with_imm = imm_on_data && last_sub;
    const uint32_t imm_val = ctx->imm_val ? ctx->imm_val : (uint32_t)hdr->seq;

    const uint64_t va = ctx->dest.remote_addr + ctx->remote_cursor;
    hml_status st = roce_emit(ctx, va, ctx->dest.rkey, payload + off, take, with_imm, imm_val);
    if (st != HML_OK) {
      ctx->retry_sub_off = off;
      ctx->retry_seq = hdr->seq;
      ctx->retry_flags = hdr->flags;
      ctx->retry_len = payload_len;
      return st;
    }

    ctx->crc_state = hml_roce_crc32_update(ctx->crc_state, payload + off, take);
    ctx->remote_cursor += take;
    ctx->frame_bytes = ctx->remote_cursor;
    off += take;
    ctx->retry_sub_off = off;
    if (with_imm) ctx->meta_sent = true;
  }

  ctx->retry_data_done = true;
  ctx->retry_seq = hdr->seq;
  ctx->retry_flags = hdr->flags;
  ctx->retry_len = payload_len;
  return HML_OK;
}

static hml_status roce_emit_frame_eof(hml_roce_ctx *ctx, const hml_frame_hdr *hdr,
                                      size_t payload_len) {
  ctx->end_seen = true;
  ctx->frame_seq = hdr->seq;
  ctx->frame_flags = hdr->flags;

  hml_status st = HML_OK;
  if (ctx->emit_meta && !ctx->meta_sent) {
    st = roce_emit_meta(ctx);
  } else if (!ctx->emit_meta && ctx->use_imm && !ctx->meta_sent) {
    /* Zero-payload EOF-only flush with Immediate notification (DMALen=0). */
    const uint32_t imm_val = ctx->imm_val ? ctx->imm_val : (uint32_t)ctx->frame_seq;
    st = roce_emit(ctx, ctx->dest.remote_addr, ctx->dest.rkey, NULL, 0u, true, imm_val);
    if (st == HML_OK) ctx->meta_sent = true;
  }
  if (st != HML_OK) {
    ctx->retry_seq = hdr->seq;
    ctx->retry_flags = hdr->flags;
    ctx->retry_len = payload_len;
  }
  return st;
}

static hml_status roce_send_frag(hml_xport_t *x, const hml_frame_hdr *hdr,
                                 const uint8_t *payload, size_t payload_len) {
  if (!x || !x->impl || !hdr) return HML_ERR_ARG;
  if (payload_len > HML_ROCE_MAX_PAYLOAD) return HML_ERR_TOOLARGE;
  if (payload_len && !payload) return HML_ERR_ARG;

  hml_roce_ctx *ctx = (hml_roce_ctx *)x->impl;
  const bool resuming = roce_prepare_frame_state(ctx, hdr, payload_len);
  const bool is_end = (hdr->flags & HML_FLAG_END) != 0u;
  const bool imm_on_data = is_end && !ctx->emit_meta && ctx->use_imm;

  if (payload_len && !ctx->retry_data_done) {
    hml_status st =
        roce_send_payload_chunks(ctx, hdr, payload, payload_len, imm_on_data, resuming);
    if (st != HML_OK) return st;
  }
  if (is_end) {
    hml_status st = roce_emit_frame_eof(ctx, hdr, payload_len);
    if (st != HML_OK) return st;
  }
  ctx->retry_sub_off = 0u;
  ctx->retry_data_done = false;
  return HML_OK;
}

static hml_status roce_flush(hml_xport_t *x) {
  if (!x || !x->impl) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  if (c->end_seen && !c->meta_sent) {
    hml_status st = HML_OK;
    if (c->emit_meta) {
      st = roce_emit_meta(c);
    } else if (c->use_imm) {
      const uint32_t imm_val = c->imm_val ? c->imm_val : (uint32_t)c->frame_seq;
      st = roce_emit(c, c->dest.remote_addr, c->dest.rkey, NULL, 0u, true, imm_val);
      if (st == HML_OK) c->meta_sent = true;
    }
    if (st != HML_OK) return st;
    c->retry_sub_off = 0u;
    c->retry_data_done = false;
  }
  return HML_OK;
}

static void roce_close(hml_xport_t *x) {
  if (!x) return;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  if (!c) return;
  roce_close_wire_ctx(c);
  hml_sock_close(c->sock);
  c->sock = NULL;
  free(c);
  x->impl = NULL;
}

static const hml_xport_ops hml_roce_ops = {
    .name = "rocev2",
    .open = roce_open,
    .send_frag = roce_send_frag,
    .flush = roce_flush,
    .close = roce_close,
};

const hml_xport_ops *hml_rocev2_ops(void) { return &hml_roce_ops; }

hml_status hml_rocev2_register(void) { return hml_transport_register(&hml_roce_ops); }

hml_status hml_roce_set_qp_type(hml_xport_t *x, uint8_t qp_type) {
  if (!x || !x->impl) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  c->qp_type = qp_type;
  return HML_OK;
}

hml_status hml_roce_set_imm_mode(hml_xport_t *x, bool enable, uint32_t imm_val) {
  if (!x || !x->impl) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  c->use_imm = enable;
  c->imm_val = imm_val;
  return HML_OK;
}

hml_status hml_roce_set_meta_mode(hml_xport_t *x, bool emit_meta) {
  if (!x || !x->impl) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  c->emit_meta = emit_meta;
  return HML_OK;
}

hml_status hml_roce_set_pmtu(hml_xport_t *x, size_t pmtu) {
  if (!x || !x->impl) return HML_ERR_ARG;
  if (pmtu != 0u && (pmtu < 64u || pmtu > HML_ROCE_MAX_PAYLOAD)) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  c->pmtu = pmtu;
  return HML_OK;
}

hml_status hml_roce_set_pkey(hml_xport_t *x, uint16_t pkey) {
  if (!x || !x->impl) return HML_ERR_ARG;
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;
  c->pkey = pkey ? pkey : (uint16_t)HML_ROCE_DEFAULT_PKEY;
  return HML_OK;
}

hml_status hml_roce_set_wire_mode(hml_xport_t *x, hml_roce_wire_mode mode, uint32_t src_ip,
                                  uint16_t src_port) {
  if (!x || !x->impl) return HML_ERR_ARG;
  if (mode != HML_ROCE_WIRE_ENCAP_UDP && mode != HML_ROCE_WIRE_UDP_PAYLOAD &&
      mode != HML_ROCE_WIRE_RAW_IP) {
    return HML_ERR_ARG;
  }
  hml_roce_ctx *c = (hml_roce_ctx *)x->impl;

  if (mode == HML_ROCE_WIRE_ENCAP_UDP) {
    roce_close_wire_ctx(c);
    c->wire_mode = mode;
    c->src_ip = src_ip;
    if (src_port) c->src_port = src_port;
    return HML_OK;
  }

  if (hml_roce_wire_backend && hml_roce_wire_backend->open) {
    /* Close prior backend socket first when re-binding the same explicit port
     * so open() does not collide with our own socket (EADDRINUSE). */
    if (c->wire_ctx != NULL && src_port != 0u && src_port == c->src_port) {
      roce_close_wire_ctx(c);
      c->wire_mode = HML_ROCE_WIRE_ENCAP_UDP;
    }
    void *wctx = NULL;
    uint32_t sip = src_ip;
    uint16_t sport = src_port;
    hml_status st =
        hml_roce_wire_backend->open(mode, c->dest.ipv4, c->port, &sip, &sport, &wctx);
    if (st != HML_OK) return st;
    roce_close_wire_ctx(c);
    c->wire_ops = hml_roce_wire_backend;
    c->wire_ctx = wctx;
    c->wire_mode = mode;
    c->src_ip = sip;
    c->src_port = sport ? sport : c->port;
    return HML_OK;
  }

  if (mode == HML_ROCE_WIRE_UDP_PAYLOAD) {
    /* Note: IBTA Annex A17 ICRC covers IPv4 ip_id and flags/frag_off. Without a
     * registered hml_roce_wire_ops backend (e.g. hml_roce_wire_posix setting
     * IP_PMTUDISC_DO + SO_NO_CHECK), this fallback emits [BTH..ICRC] over
     * hml_sock_send() assuming ip_id=0 and DF=1. Stacks that emit DF=0 or
     * incrementing ip_id (such as unpatched lwIP) must register a raw IP/MAC
     * hml_roce_wire_ops backend for live rdma_rxe / ConnectX ICRC interop. */
    uint16_t want_port = src_port ? src_port : c->src_port;
    if (want_port == 0u) return HML_ERR_ARG;
    if (want_port != c->sock_bound_port) {
      hml_sock_t *nsock = NULL;
      hml_status st = hml_sock_udp_create(&nsock, 0, want_port, false);
      if (st == HML_OK) st = hml_sock_set_dest(nsock, c->dest.ipv4, c->port);
      if (st != HML_OK) {
        hml_sock_close(nsock);
        return st;
      }
      hml_sock_close(c->sock);
      c->sock = nsock;
      c->sock_bound_port = want_port;
    }
    roce_close_wire_ctx(c);
    c->wire_mode = mode;
    c->src_ip = src_ip;
    c->src_port = want_port;
    return HML_OK;
  }

  return HML_ERR_NOTSUP;
}
