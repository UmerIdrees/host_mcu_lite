/*
 * hml_gen_roce -- IBTA Annex A17 RoCEv2 sender CLI (M3 / T1a), the RoCE
 * counterpart of adapters/synthetic/hml_gen.
 *
 * Drives src/transports/rocev2 through hml_stream and supports:
 *   --wire encap (default)  IPv4+UDP+IBTA packet inside UDP for hml_host_roce
 *   --wire udp              Pure IBTA UDP payload [BTH..ICRC] over UDP socket
 *                           (sets IP_PMTUDISC_DO so ip_id=0 matches Annex A17
 *                           ICRC with zero root privileges; rxe / ConnectX)
 *   --wire raw              Raw IPv4 socket (IP_HDRINCL; root / CAP_NET_RAW)
 *   --pcap <file>           Export every emitted packet as a standard Ethernet
 *                           PCAP file for Wireshark / tcpdump RoCEv2 analysis
 *   --pmtu <bytes>          IBTA Path MTU split (e.g. 1024 for IBV_MTU_1024)
 *   --qp-type <uc|rc>       Queue Pair service type (default: uc)
 *   --imm / --no-meta       Emit RDMA_WRITE_ONLY_WITH_IMM (0x2B/0x0B) on EOF
 */

#include "hml_roce_gen.h"
#include "hml_roce_wire_posix.h"

#include "hml/hml_config.h"
#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_roce_priv.h"
#include "hml_synth_priv.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GEN_DEFAULT_PORT 14791u /* unprivileged mirror of HML_ROCE_PORT (4791) */
#define GEN_DEFAULT_WINDOW_BASE 0x100000ull
#define GEN_DEFAULT_RKEY 0xDEADBEEFu
#define GEN_DEFAULT_WINDOW_4K 16u /* window_len units: 16 x 4 KiB = 64 KiB */
#define GEN_SELFTEST_BYTES 16u

/* ---- first-datagram capture (--verbose) & optional PCAP export ----------- */

static uint8_t g_first[HML_ROCE_DG_MAX];
static size_t g_first_len;
static bool g_have_first;
static FILE *g_pcap_fp = NULL;
static uint32_t g_pcap_pkts = 0;
static bool g_pcap_have_last = false;
static unsigned g_pcap_last_idx = 0;
static int g_pcap_err = 0;

static void pcap_write_le16(FILE *fp, uint16_t v) {
  uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
  (void)fwrite(b, 1, 2, fp);
}

static void pcap_write_le32(FILE *fp, uint32_t v) {
  uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
  (void)fwrite(b, 1, 4, fp);
}

static FILE *pcap_open_file(const char *path) {
  FILE *fp = fopen(path, "wb");
  if (!fp) return NULL;
  /* Standard libpcap little-endian global header (24 bytes), LINKTYPE_ETHERNET (1). */
  pcap_write_le32(fp, 0xA1B2C3D4u);
  pcap_write_le16(fp, 2u);
  pcap_write_le16(fp, 4u);
  pcap_write_le32(fp, 0u);
  pcap_write_le32(fp, 0u);
  pcap_write_le32(fp, 65535u);
  pcap_write_le32(fp, 1u);
  return fp;
}

static void pcap_write_ipv4_pkt(FILE *fp, const uint8_t *ip_dg, size_t len) {
  if (!fp || !ip_dg || len == 0) return;
  /* Synthetic 14-byte Ethernet II header (EtherType 0x0800 IPv4). */
  static const uint8_t eth[14] = {
      0x02, 0x48, 0x4D, 0x4C, 0x00, 0x02, /* dst MAC */
      0x02, 0x48, 0x4D, 0x4C, 0x00, 0x01, /* src MAC */
      0x08, 0x00                          /* IPv4 */
  };
  uint64_t now_us = hml_clock_us();
  uint32_t frame_len = (uint32_t)(sizeof(eth) + len);
  pcap_write_le32(fp, (uint32_t)(now_us / 1000000ull));
  pcap_write_le32(fp, (uint32_t)(now_us % 1000000ull));
  pcap_write_le32(fp, frame_len);
  pcap_write_le32(fp, frame_len);
  if (fwrite(eth, 1, sizeof(eth), fp) != sizeof(eth) || fwrite(ip_dg, 1, len, fp) != len) {
    g_pcap_err = 1;
  }
  g_pcap_pkts++;
}

static bool capture_hook(void *ctx, unsigned dg_index, uint8_t *dg, size_t *len) {
  (void)ctx;
  if (dg_index == 0 && *len <= sizeof(g_first)) {
    memcpy(g_first, dg, *len);
    g_first_len = *len;
    g_have_first = true;
  }
  if (g_pcap_fp) {
    /* Deduplicate EAGAIN retries of the same dg_index so PCAP reflects unique packets. */
    if (!g_pcap_have_last || dg_index != g_pcap_last_idx) {
      pcap_write_ipv4_pkt(g_pcap_fp, dg, *len);
      g_pcap_have_last = true;
      g_pcap_last_idx = dg_index;
    }
  }
  return false; /* never drop: this is a tap, not a fault */
}

static void print_first_packet(void) {
  if (!g_have_first) {
    fprintf(stderr, "hml_gen_roce: no packet captured\n");
    return;
  }
  const uint8_t *bth = g_first + HML_ROCE_OFF_BTH;
  const uint8_t *reth = g_first + HML_ROCE_OFF_RETH;
  const uint32_t dqp = ((uint32_t)bth[HML_ROCE_BTH_DEST_QP] << 16) |
                       ((uint32_t)bth[HML_ROCE_BTH_DEST_QP + 1] << 8) |
                       (uint32_t)bth[HML_ROCE_BTH_DEST_QP + 2];
  const uint32_t psn = ((uint32_t)bth[HML_ROCE_BTH_PSN] << 16) |
                       ((uint32_t)bth[HML_ROCE_BTH_PSN + 1] << 8) |
                       (uint32_t)bth[HML_ROCE_BTH_PSN + 2];
  printf("pkt0 len=%zu bth0=0x%02x pkey=0x%04x dqp=0x%06" PRIx32 " psn=0x%06" PRIx32
         " va=0x%08" PRIx64 " rkey=0x%08" PRIx32 " rlen=%" PRIu32 "\n",
         g_first_len, (unsigned)bth[HML_ROCE_BTH_OPCODE],
         (unsigned)hml_get_be16(bth + HML_ROCE_BTH_PKEY), dqp, psn, hml_get_be64(reth),
         hml_get_be32(reth + 8), hml_get_be32(reth + 12));
  fflush(stdout);
}

/* ---- helpers ------------------------------------------------------------ */

static int parse_ipv4(const char *s, uint32_t *out_host) {
  unsigned a, b, c, d;
  char extra;
  if (!s || sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4) return -1;
  if (a > 255 || b > 255 || c > 255 || d > 255) return -1;
  *out_host = (a << 24) | (b << 16) | (c << 8) | d;
  return 0;
}

static int arg_u64(const char *flag, const char *s, uint64_t lo, uint64_t hi, uint64_t *out) {
  if (!s || *s == '\0' || strchr(s, '-') != NULL) {
    fprintf(stderr, "hml_gen_roce: bad value for %s: %s\n", flag, s ? s : "(missing)");
    return -1;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 0);
  if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi) {
    fprintf(stderr, "hml_gen_roce: bad value for %s: %s\n", flag, s);
    return -1;
  }
  *out = (uint64_t)v;
  return 0;
}

static void sleep_us(uint64_t us) {
  struct timespec ts;
  ts.tv_sec = (time_t)(us / 1000000ull);
  ts.tv_nsec = (long)((us % 1000000ull) * 1000ull);
  (void)nanosleep(&ts, NULL);
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--dest-ip A.B.C.D] [--src-ip A.B.C.D] [--port N] [--src-port N]\n"
          "          [--frames N] [--size N] [--rkey HEX] [--qp N] [--psn N]\n"
          "          [--window-base HEX] [--frame-size N] [--stream-id N] [--seed N]\n"
          "          [--rate N] [--wire encap|udp|raw] [--pmtu N] [--qp-type uc|rc]\n"
          "          [--imm] [--no-meta] [--pcap PATH] [--verbose] [--fallback-t0]\n"
          "          [--selftest]\n"
          "  --dest-ip      destination IPv4 (default 127.0.0.1)\n"
          "  --src-ip       source IPv4 for IBTA Annex A17 ICRC / bind (default auto)\n"
          "  --port         destination UDP port (default %u; production is %u)\n"
          "  --src-port     source UDP port, 0 = ephemeral (default 0)\n"
          "  --frames       frames to send (default 10)\n"
          "  --size         payload bytes per frame (default 9000)\n"
          "  --rkey         RETH remote key (default 0xDEADBEEF)\n"
          "  --qp           RoCEv2 destination Queue Pair number (default 1)\n"
          "  --psn          initial RoCEv2 PSN, 24 bits (default 1)\n"
          "  --window-base  remote window base VA (default 0x%x)\n"
          "  --frame-size   bytes per frame; 0 = use --size (default 0)\n"
          "  --wire         encap (for hml_host_roce), udp (real RoCEv2 UDP payload),\n"
          "                 or raw (SOCK_RAW IP_HDRINCL for rdma_rxe / ConnectX)\n"
          "  --pmtu         IBTA Path MTU split in bytes, e.g. 1024 (default 0 = off)\n"
          "  --qp-type      uc (default) or rc\n"
          "  --imm          use RDMA_WRITE_ONLY_WITH_IMM (0x2B/0x0B) on EOF\n"
          "  --no-meta      suppress 20-byte EOF meta write (use with --imm for rxe)\n"
          "  --pcap         write all emitted IBTA RoCEv2 packets to a .pcap file\n"
          "  --stream-id    stream id (default 1)\n"
          "  --seed         synthetic pattern seed (default 1)\n"
          "  --rate         frames per second, 0 = as fast as possible (default 0)\n"
          "  --verbose      print config and first packet's IBTA BTH/RETH fields\n"
          "  --fallback-t0  if RoCEv2 open fails, send as T0 UDP instead\n"
          "  --selftest     build one IBTA datagram in-process, print it, exit\n"
          "  --help         this text\n",
          argv0, (unsigned)GEN_DEFAULT_PORT, (unsigned)HML_ROCE_PORT,
          (unsigned)GEN_DEFAULT_WINDOW_BASE);
}

static int selftest(const hml_dest_cfg *dest, uint32_t src_ip, uint16_t src_port, uint8_t qp_type,
                    bool use_imm, uint32_t seed, const char *pcap_path) {
  const size_t pay_len = use_imm ? HML_ROCE_MAX_PAYLOAD_IMM : HML_ROCE_MAX_PAYLOAD;
  uint8_t pay[HML_ROCE_MAX_PAYLOAD];
  uint8_t dg[HML_ROCE_DG_MAX];
  hml_synth_pattern_fill(pay, pay_len, 0, seed);

  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = src_ip ? src_ip : ((dest->ipv4 == HML_ROCE_LOOPBACK_IP) ? HML_ROCE_LOOPBACK_IP : 0u);
  w.dst_ip = dest->ipv4;
  w.udp_port = dest->udp_port ? dest->udp_port : (uint16_t)HML_ROCE_PORT;
  w.src_port = src_port ? src_port : w.udp_port;
  w.ttl = dest->hop_limit ? dest->hop_limit : (uint8_t)HML_ROCE_DEFAULT_TTL;
  w.ip_id = 0;
  w.pkey = (uint16_t)HML_ROCE_DEFAULT_PKEY;
  w.dest_qp = dest->qp & 0x00FFFFFFu;
  w.psn = dest->psn & 0x00FFFFFFu;
  w.va = dest->remote_addr;
  w.rkey = dest->rkey;
  w.qp_type = qp_type;
  w.has_imm = use_imm;
  w.imm_data = 0u;

  size_t n = hml_roce_build_datagram(dg, sizeof(dg), &w, pay, pay_len);
  if (n == 0) {
    fprintf(stderr, "hml_gen_roce: selftest build failed\n");
    return 1;
  }
  if (pcap_path) {
    FILE *fp = pcap_open_file(pcap_path);
    if (!fp) {
      fprintf(stderr, "hml_gen_roce: cannot open pcap '%s'\n", pcap_path);
      return 1;
    }
    pcap_write_ipv4_pkt(fp, dg, n);
    int ferr = ferror(fp);
    int cl = fclose(fp);
    if (ferr != 0 || cl != 0 || g_pcap_err != 0) {
      fprintf(stderr, "hml_gen_roce: failed writing pcap '%s'\n", pcap_path);
      return 1;
    }
  }
  printf("selftest len=%zu payload=%u first16=", n, (unsigned)pay_len);
  for (unsigned i = 0; i < GEN_SELFTEST_BYTES; i++) printf("%02x", dg[i]);
  printf("\nselftest bth0=0x%02x pkey=0x%04x dqp=0x%06" PRIx32 " psn=0x%06" PRIx32
         " va=0x%08" PRIx64 " rkey=0x%08" PRIx32 " icrc_le=0x%02x%02x%02x%02x\n",
         (unsigned)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_OPCODE],
         (unsigned)hml_get_be16(dg + HML_ROCE_OFF_BTH + HML_ROCE_BTH_PKEY),
         ((uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_DEST_QP] << 16) |
             ((uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_DEST_QP + 1] << 8) |
             (uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_DEST_QP + 2],
         ((uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_PSN] << 16) |
             ((uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_PSN + 1] << 8) |
             (uint32_t)dg[HML_ROCE_OFF_BTH + HML_ROCE_BTH_PSN + 2],
         hml_get_be64(dg + HML_ROCE_OFF_RETH), hml_get_be32(dg + HML_ROCE_OFF_RETH + 8),
         dg[n - 4], dg[n - 3], dg[n - 2], dg[n - 1]);
  fflush(stdout);
  return 0;
}

int main(int argc, char **argv) {
  const char *dest_ip = "127.0.0.1";
  const char *src_ip_str = NULL;
  const char *pcap_path = NULL;
  uint16_t port = (uint16_t)GEN_DEFAULT_PORT;
  uint16_t src_port = 0;
  uint64_t nframes = 10;
  size_t size = 9000;
  uint64_t rkey = GEN_DEFAULT_RKEY;
  uint64_t qp = 1;
  uint64_t psn = 1;
  uint64_t window_base = GEN_DEFAULT_WINDOW_BASE;
  uint64_t frame_size_opt = 0;
  uint32_t stream_id = 1;
  uint32_t seed = 1;
  uint32_t rate = 0;
  size_t pmtu = 0;
  uint8_t qp_type = 0;
  bool use_imm = false;
  bool emit_meta = true;
  hml_roce_wire_mode wire_mode = HML_ROCE_WIRE_ENCAP_UDP;
  int verbose = 0;
  int fallback_t0 = 0;
  int selftest_only = 0;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
    if (strcmp(a, "--dest-ip") == 0 && v) {
      dest_ip = argv[++i];
    } else if (strcmp(a, "--src-ip") == 0 && v) {
      src_ip_str = argv[++i];
    } else if (strcmp(a, "--pcap") == 0 && v) {
      pcap_path = argv[++i];
    } else if (strcmp(a, "--wire") == 0 && v) {
      const char *m = argv[++i];
      if (strcmp(m, "encap") == 0) wire_mode = HML_ROCE_WIRE_ENCAP_UDP;
      else if (strcmp(m, "udp") == 0) wire_mode = HML_ROCE_WIRE_UDP_PAYLOAD;
      else if (strcmp(m, "raw") == 0) wire_mode = HML_ROCE_WIRE_RAW_IP;
      else {
        fprintf(stderr, "hml_gen_roce: unknown --wire mode '%s'\n", m);
        return 2;
      }
    } else if (strcmp(a, "--qp-type") == 0 && v) {
      const char *q = argv[++i];
      if (strcmp(q, "rc") == 0 || strcmp(q, "RC") == 0) qp_type = 1;
      else if (strcmp(q, "uc") == 0 || strcmp(q, "UC") == 0) qp_type = 0;
      else {
        fprintf(stderr, "hml_gen_roce: unknown --qp-type '%s'\n", q);
        return 2;
      }
    } else if (strcmp(a, "--imm") == 0) {
      use_imm = true;
    } else if (strcmp(a, "--no-meta") == 0) {
      emit_meta = false;
    } else if (strcmp(a, "--verbose") == 0) {
      verbose = 1;
    } else if (strcmp(a, "--fallback-t0") == 0) {
      fallback_t0 = 1;
    } else if (strcmp(a, "--selftest") == 0) {
      selftest_only = 1;
    } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      usage(argv[0]);
      return 0;
    } else if (strcmp(a, "--port") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 1, 65535, &t) != 0) return 2;
      port = (uint16_t)t;
    } else if (strcmp(a, "--src-port") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 0, 65535, &t) != 0) return 2;
      src_port = (uint16_t)t;
    } else if (strcmp(a, "--pmtu") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 0, HML_ROCE_MAX_PAYLOAD, &t) != 0) return 2;
      pmtu = (size_t)t;
    } else if (strcmp(a, "--frames") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, 1000000, &nframes) != 0) return 2;
    } else if (strcmp(a, "--size") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 1, (uint64_t)HML_MAX_FRAME_SIZE, &t) != 0) return 2;
      size = (size_t)t;
    } else if (strcmp(a, "--rkey") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, 0xFFFFFFFFull, &rkey) != 0) return 2;
    } else if (strcmp(a, "--qp") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, 0xFFFFFFull, &qp) != 0) return 2;
    } else if (strcmp(a, "--psn") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, 0xFFFFFFull, &psn) != 0) return 2;
    } else if (strcmp(a, "--window-base") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, UINT64_MAX, &window_base) != 0) return 2;
    } else if (strcmp(a, "--frame-size") == 0) {
      if (!v || arg_u64(a, argv[++i], 0, (uint64_t)HML_MAX_FRAME_SIZE, &frame_size_opt) != 0)
        return 2;
    } else if (strcmp(a, "--stream-id") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 0, 0xFFFF, &t) != 0) return 2;
      stream_id = (uint32_t)t;
    } else if (strcmp(a, "--seed") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 0, 0xFFFFFFFFull, &t) != 0) return 2;
      seed = (uint32_t)t;
    } else if (strcmp(a, "--rate") == 0) {
      uint64_t t = 0;
      if (!v || arg_u64(a, argv[++i], 0, 1000000, &t) != 0) return 2;
      rate = (uint32_t)t;
    } else {
      fprintf(stderr, "hml_gen_roce: unknown argument '%s'\n", a);
      usage(argv[0]);
      return 2;
    }
  }

  if (frame_size_opt == 0) frame_size_opt = size;
  if (frame_size_opt < size) {
    fprintf(stderr, "hml_gen_roce: --frame-size %" PRIu64 " is smaller than --size %zu\n",
            frame_size_opt, size);
    return 2;
  }

  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  if (parse_ipv4(dest_ip, &dest.ipv4) != 0) {
    fprintf(stderr, "hml_gen_roce: bad --dest-ip '%s'\n", dest_ip);
    return 2;
  }
  uint32_t src_ip = 0u;
  if (src_ip_str && parse_ipv4(src_ip_str, &src_ip) != 0) {
    fprintf(stderr, "hml_gen_roce: bad --src-ip '%s'\n", src_ip_str);
    return 2;
  }
  dest.udp_port = port;
  dest.qp = (uint32_t)qp;
  dest.psn = (uint32_t)psn;
  dest.rkey = (uint32_t)rkey;
  dest.remote_addr = window_base;
  dest.frame_size = (uint32_t)frame_size_opt;
  dest.window_len = GEN_DEFAULT_WINDOW_4K;
  dest.hop_limit = 64;

  if (selftest_only) return selftest(&dest, src_ip, src_port, qp_type, use_imm, seed, pcap_path);

  hml_roce_gen_xport gx;
  const uint16_t open_src_port = (wire_mode == HML_ROCE_WIRE_ENCAP_UDP) ? src_port : 0u;
  hml_status st =
      hml_roce_gen_xport_open(&gx, &dest, (uint16_t)stream_id, open_src_port, fallback_t0);
  if (st != HML_OK) {
    fprintf(stderr, "hml_gen_roce: transport open failed (%d)\n", (int)st);
    return 1;
  }
  if (gx.fallback) {
    printf("fallback: roce open failed, using T0 (udp) status=%d\n", (int)gx.roce_status);
    fflush(stdout);
  } else {
    hml_roce_posix_wire_register();
    (void)hml_roce_set_qp_type(&gx.xport, qp_type);
    (void)hml_roce_set_imm_mode(&gx.xport, use_imm, 0u);
    (void)hml_roce_set_meta_mode(&gx.xport, emit_meta);
    if (pmtu > 0u) (void)hml_roce_set_pmtu(&gx.xport, pmtu);
    if (wire_mode != HML_ROCE_WIRE_ENCAP_UDP || src_ip != 0u) {
      st = hml_roce_set_wire_mode(&gx.xport, wire_mode, src_ip, src_port);
      if (st != HML_OK) {
        fprintf(stderr, "hml_gen_roce: wire mode setup failed (%d)\n", (int)st);
        hml_roce_gen_xport_close(&gx);
        return 1;
      }
    }
  }

  hml_stream_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.stream_id = (uint16_t)stream_id;
  scfg.max_frame_bytes = size;
  scfg.seq_start = 0;
  scfg.mtu_effective = (size_t)HML_DEFAULT_MTU;
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &gx.xport);
  if (st != HML_OK) {
    fprintf(stderr, "hml_gen_roce: stream open failed (%d)\n", (int)st);
    hml_roce_gen_xport_close(&gx);
    return 1;
  }

  if (pcap_path && !gx.fallback) {
    g_pcap_fp = pcap_open_file(pcap_path);
    if (!g_pcap_fp) {
      fprintf(stderr, "hml_gen_roce: cannot open pcap '%s'\n", pcap_path);
      hml_stream_close(stream);
      gx.ops = NULL;
      memset(&gx.xport, 0, sizeof(gx.xport));
      return 1;
    }
  }

  if (verbose) {
    printf("gen xport=%s dest=%s:%u qp=%" PRIu32 " psn=%" PRIu32 " rkey=0x%08" PRIx32
           " va=0x%08" PRIx64 " frame_size=%" PRIu32 " window=%" PRIu32 "KiB stream=%" PRIu32
           " frames=%" PRIu64 " size=%zu seed=%" PRIu32 "\n",
           gx.ops->name, dest_ip, (unsigned)port, dest.qp, dest.psn, dest.rkey, dest.remote_addr,
           dest.frame_size, (uint32_t)dest.window_len * 4u, (uint32_t)stream_id, nframes, size,
           seed);
    fflush(stdout);
  }
  if ((verbose || g_pcap_fp) && !gx.fallback) hml_roce_set_fault_hook(capture_hook, NULL);

  uint8_t *frame = (uint8_t *)malloc(size);
  if (!frame) {
    fprintf(stderr, "hml_gen_roce: out of memory\n");
    if (!gx.fallback) hml_roce_set_fault_hook(NULL, NULL);
    if (g_pcap_fp) {
      (void)fclose(g_pcap_fp);
      g_pcap_fp = NULL;
    }
    hml_stream_close(stream);
    gx.ops = NULL;
    memset(&gx.xport, 0, sizeof(gx.xport));
    return 1;
  }

  uint64_t sent_frames = 0;
  uint64_t sent_bytes = 0;
  uint64_t sent_dgs = 0;
  int rc = 0;
  for (uint64_t f = 0; f < nframes; f++) {
    hml_roce_gen_frame_fill(frame, size, f, seed);
    size_t chunks = 0;
    st = hml_roce_gen_frame_send(stream, frame, size, &chunks);
    if (st != HML_OK) {
      fprintf(stderr, "hml_gen_roce: send failed on frame %" PRIu64 " (%d)\n", f, (int)st);
      rc = 1;
      break;
    }
    sent_dgs += emit_meta ? (chunks + 1u) : chunks;
    sent_bytes += size;
    sent_frames++;
    printf("sent frame=%" PRIu64 " bytes=%zu chunks=%zu hash=0x%08x crc=0x%08x\n", f, size, chunks,
           hml_fnv1a32(frame, size), hml_crc32_ieee(frame, size));
    fflush(stdout);
    if (rate > 0 && f + 1 < nframes) sleep_us(1000000ull / rate);
    if (verbose && !g_pcap_fp && !gx.fallback && f == 0) hml_roce_set_fault_hook(NULL, NULL);
  }

  st = gx.ops->flush(&gx.xport);
  if (st != HML_OK && rc == 0) {
    fprintf(stderr, "hml_gen_roce: flush failed (%d)\n", (int)st);
    rc = 1;
  }
  if (!gx.fallback) hml_roce_set_fault_hook(NULL, NULL);

  if (g_pcap_fp) {
    int ferr = ferror(g_pcap_fp);
    int cl = fclose(g_pcap_fp);
    g_pcap_fp = NULL;
    if (ferr != 0 || cl != 0 || g_pcap_err != 0) {
      fprintf(stderr, "hml_gen_roce: write error closing pcap '%s'\n", pcap_path);
      rc = 1;
    } else {
      printf("pcap path=%s pkts=%" PRIu32 "\n", pcap_path, g_pcap_pkts);
    }
  }

  const uint32_t psn_first = (uint32_t)psn & 0x00FFFFFFu;
  uint32_t psn_last =
      sent_dgs ? (uint32_t)((psn_first + sent_dgs - 1u) & 0x00FFFFFFu) : psn_first;
  if (!gx.fallback && gx.xport.impl) {
    const hml_roce_ctx *rctx = (const hml_roce_ctx *)gx.xport.impl;
    if (rctx->dg_index > 0u) {
      psn_last = (rctx->psn - 1u) & 0x00FFFFFFu;
    }
  }
  printf("sent frames=%" PRIu64 " bytes=%" PRIu64 " psn_first=%" PRIu32 " psn_last=%" PRIu32 "\n",
         sent_frames, sent_bytes, psn_first, psn_last);
  if (verbose && !gx.fallback) print_first_packet();
  fflush(stdout);

  free(frame);
  hml_stream_close(stream);
  gx.ops = NULL;
  memset(&gx.xport, 0, sizeof(gx.xport));
  return rc;
}
