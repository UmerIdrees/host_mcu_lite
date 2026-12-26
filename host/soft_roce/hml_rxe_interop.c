/*
 * M3b -- Real Linux Soft-RoCE (rdma_rxe) wire-interop verifier.
 *
 * Proves that IBTA Volume 1 + Annex A17 RoCEv2 packets crafted by
 * src/transports/rocev2/hml_rocev2.c (with zero libibverbs on the sender side)
 * are accepted on the wire by a REAL Linux kernel rdma_rxe libibverbs UC QP,
 * pass rxe's Annex A17 ICRC + BTH + RETH + PadCnt + ImmDt checks, DMA-write
 * into the registered ibv_mr memory region, and trigger real
 * IBV_WC_RECV_RDMA_WITH_IMM completions on the kernel CQ.
 *
 * Designed to run as two processes across the Soft-RoCE lab namespaces
 * (host/soft_roce/setup_rxe.sh: netns hml-a 10.200.0.1 <-> hml-b 10.200.0.2/rxe1):
 *
 *   Receiver (in netns hml-b):
 *     hml_rxe_interop --role rx --dev rxe1 --src-ip 10.200.0.1 \
 *       --psn 0x1000 --frames 3 --size 2501 --ready-file /tmp/rxe_ready.env
 *
 *   Sender (in netns hml-a):
 *     hml_rxe_interop --role tx --dst-ip 10.200.0.2 --src-ip 10.200.0.1 \
 *       --qp 0x11 --rkey 0x... --va 0x... --psn 0x1000 --frames 3 --size 2501 \
 *       --pmtu 1024 --wire udp|raw
 *
 * Exit codes:
 *   0  -- real rdma_rxe kernel interop verified byte-for-byte
 *   77 -- skipped (built without libibverbs-dev or no real RDMA device present)
 *   1  -- interop failure (wrong bytes, missing CQE, bad status, timeout)
 */

#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_roce_priv.h"
#include "hml_roce_wire_posix.h"
#include "hml_synth_priv.h"
#include "hml_verbs_rx.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RXE_SKIP_RC 77
#define RXE_DEFAULT_FRAMES 3u
#define RXE_DEFAULT_SIZE 2501u /* multi-packet at PMTU 1024 + PadCnt=3 */
#define RXE_DEFAULT_PMTU 1024u
#define RXE_DEFAULT_PSN 0x001000u
#define RXE_DEFAULT_SEED 0x52584531u /* "RXE1" */
#define RXE_IMM_BASE 0x484D0000u     /* "HM.." | frame_index */
#define RXE_SLOT_STRIDE 4096u        /* per-frame slot alignment in MR */

static void sleep_ms(unsigned ms) {
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000u);
  ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
  (void)nanosleep(&ts, NULL);
}

static bool parse_ipv4(const char *s, uint32_t *out) {
  struct in_addr a;
  if (!s || inet_pton(AF_INET, s, &a) != 1) return false;
  *out = ntohl(a.s_addr);
  return true;
}

#if defined(HML_HAVE_IBVERBS) && HML_HAVE_IBVERBS
static void ipv4_to_gid(uint32_t ip_host, uint8_t gid[16]) {
  memset(gid, 0, 16);
  gid[10] = 0xFFu;
  gid[11] = 0xFFu;
  gid[12] = (uint8_t)((ip_host >> 24) & 0xFFu);
  gid[13] = (uint8_t)((ip_host >> 16) & 0xFFu);
  gid[14] = (uint8_t)((ip_host >> 8) & 0xFFu);
  gid[15] = (uint8_t)(ip_host & 0xFFu);
}

static void format_gid(const uint8_t gid[16], char out[64]) {
  snprintf(out, 64, "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
           gid[0], gid[1], gid[2], gid[3], gid[4], gid[5], gid[6], gid[7], gid[8], gid[9], gid[10],
           gid[11], gid[12], gid[13], gid[14], gid[15]);
}
#endif

static bool parse_u64_arg(const char *s, uint64_t *out) {
  if (!s || *s == '\0' || strchr(s, '-') != NULL) return false;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 0);
  if (errno != 0 || end == s || *end != '\0') return false;
  *out = (uint64_t)v;
  return true;
}

static size_t frame_slot_stride(size_t frame_size) {
  if (frame_size == 0u || frame_size > SIZE_MAX - (RXE_SLOT_STRIDE - 1u)) return 0u;
  return ((frame_size + RXE_SLOT_STRIDE - 1u) / RXE_SLOT_STRIDE) * RXE_SLOT_STRIDE;
}

typedef struct interop_opts {
  const char *role;       /* "rx" or "tx" */
  const char *dev_name;   /* e.g. "rxe1" */
  const char *ready_file; /* receiver writes QP/RKEY/VA here */
  uint32_t src_ip;
  uint32_t dst_ip;
  uint16_t dst_port;
  uint16_t src_port;
  uint32_t qp;
  uint32_t rkey;
  uint64_t va;
  uint32_t psn;
  uint32_t frames;
  size_t size;
  size_t pmtu;
  uint32_t seed;
  unsigned timeout_ms;
  unsigned inter_frame_ms;
  hml_roce_wire_mode wire_mode;
  uint8_t gid_idx;
} interop_opts;

static int run_rx(const interop_opts *o) {
#if !defined(HML_HAVE_IBVERBS) || !HML_HAVE_IBVERBS
  (void)o;
  fprintf(stderr,
          "hml_rxe_interop: SKIP (built without libibverbs-dev; HML_HAVE_IBVERBS=0)\n");
  return RXE_SKIP_RC;
#else
  if (o->src_ip == 0u) {
    fprintf(stderr, "hml_rxe_interop: --role rx requires --src-ip <sender_ipv4>\n");
    return 1;
  }

  const size_t stride = frame_slot_stride(o->size);
  if (stride == 0u || o->frames == 0u || stride > SIZE_MAX / (size_t)o->frames) {
    fprintf(stderr, "hml_rxe_interop: invalid --size/--frames overflow\n");
    return 1;
  }
  size_t mr_bytes = stride * (size_t)o->frames;
  if (mr_bytes < 65536u) mr_bytes = 65536u;

  hml_verbs_cfg vcfg;
  hml_verbs_cfg_default(&vcfg);
  vcfg.dev_name = o->dev_name;
  vcfg.ib_port = 1;
  vcfg.gid_idx = o->gid_idx;
  vcfg.buffer_size = mr_bytes;
  vcfg.qp_type = HML_VERBS_QP_UC;
  vcfg.local_psn = o->psn;
  vcfg.remote_psn = o->psn;
  vcfg.max_rx_wr = 128;
  vcfg.cq_depth = 128;
  vcfg.auto_repost_recv = true;
  vcfg.allow_emulation = false;
  vcfg.force_emulation = false;

  hml_verbs_rx_t *rx = NULL;
  hml_status st = hml_verbs_rx_open(&rx, &vcfg);
  if (st != HML_OK || !rx) {
    fprintf(stderr,
            "hml_rxe_interop: SKIP (native ibverbs device '%s' unavailable: status=%d)\n",
            o->dev_name ? o->dev_name : "<first>", (int)st);
    return RXE_SKIP_RC;
  }

  hml_verbs_info info;
  if (hml_verbs_rx_get_info(rx, &info) != HML_OK || info.is_emulated) {
    fprintf(stderr, "hml_rxe_interop: SKIP (unexpected emulated fallback)\n");
    hml_verbs_rx_close(rx);
    return RXE_SKIP_RC;
  }

  /* Connect UC QP to sender's IPv4-mapped RoCEv2 GID (::ffff:src_ip). */
  uint8_t rem_gid[16];
  ipv4_to_gid(o->src_ip, rem_gid);
  st = hml_verbs_rx_connect(rx, 1u /* sender QPN (unused for UC RX) */, rem_gid, o->psn);
  if (st != HML_OK) {
    char lgid_s[64], rgid_s[64];
    format_gid(info.local_gid, lgid_s);
    format_gid(rem_gid, rgid_s);
    fprintf(stderr,
            "hml_rxe_interop: FAIL hml_verbs_rx_connect(INIT->RTR->RTS) status=%d "
            "dev=%s local_gid=%s remote_gid=%s\n",
            (int)st, info.dev_name, lgid_s, rgid_s);
    hml_verbs_rx_close(rx);
    return 1;
  }

  /* Poison MR buffer with 0xA5 so we prove rdma_rxe actually wrote every byte. */
  uint8_t *mr_buf = hml_verbs_rx_get_buffer(rx);
  memset(mr_buf, 0xA5, info.buffer_size);

  char gid_str[64];
  format_gid(info.local_gid, gid_str);
  printf("RXE_READY dev=%s qp=0x%06" PRIx32 " rkey=0x%08" PRIx32 " va=0x%016" PRIx64
         " mr_bytes=%zu stride=%zu psn=0x%06" PRIx32 " gid=%s\n",
         info.dev_name, info.qp_num, info.rkey, info.remote_addr, info.buffer_size, stride, o->psn,
         gid_str);
  fflush(stdout);

  if (o->ready_file && o->ready_file[0] != '\0') {
    char tmp_path[512];
    int nw = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", o->ready_file);
    if (nw < 0 || nw >= (int)sizeof(tmp_path)) {
      fprintf(stderr, "hml_rxe_interop: FAIL --ready-file path too long\n");
      hml_verbs_rx_close(rx);
      return 1;
    }
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) {
      fprintf(stderr, "hml_rxe_interop: FAIL cannot open ready file %s\n", tmp_path);
      hml_verbs_rx_close(rx);
      return 1;
    }
    fprintf(fp, "RXE_DEV=%s\nRXE_QP=0x%06" PRIx32 "\nRXE_RKEY=0x%08" PRIx32
                "\nRXE_VA=0x%016" PRIx64 "\nRXE_STRIDE=%zu\n",
            info.dev_name, info.qp_num, info.rkey, info.remote_addr, stride);
    (void)fclose(fp);
    if (rename(tmp_path, o->ready_file) != 0) {
      fprintf(stderr, "hml_rxe_interop: FAIL rename(%s -> %s)\n", tmp_path, o->ready_file);
      hml_verbs_rx_close(rx);
      return 1;
    }
  }

  /* Poll the real kernel CQ until all frames complete or timeout expires. */
  uint8_t *expected = (uint8_t *)malloc(o->size);
  if (!expected) {
    hml_verbs_rx_close(rx);
    return 1;
  }

  uint32_t completed = 0u;
  uint64_t byte_errors = 0u;
  uint64_t deadline = hml_clock_us() + (uint64_t)o->timeout_ms * 1000ull;

  while (completed < o->frames && hml_clock_us() < deadline) {
    hml_verbs_wc wcs[16];
    int n = hml_verbs_poll_cq(rx, 16, wcs);
    if (n < 0) {
      fprintf(stderr, "hml_rxe_interop: FAIL ibv_poll_cq error %d\n", n);
      free(expected);
      hml_verbs_rx_close(rx);
      return 1;
    }
    if (n == 0) {
      sleep_ms(2);
      continue;
    }
    for (int i = 0; i < n && completed < o->frames; i++) {
      const hml_verbs_wc *wc = &wcs[i];
      const uint32_t want_imm = RXE_IMM_BASE | completed;
      if (wc->status != HML_VERBS_WC_SUCCESS) {
        fprintf(stderr, "hml_rxe_interop: FAIL CQE[%u] status=%d (want SUCCESS)\n", completed,
                wc->status);
        free(expected);
        hml_verbs_rx_close(rx);
        return 1;
      }
      if (wc->opcode != HML_VERBS_WC_RECV_RDMA_WITH_IMM) {
        fprintf(stderr, "hml_rxe_interop: FAIL CQE[%u] opcode=%u (want RECV_RDMA_WITH_IMM)\n",
                completed, wc->opcode);
        free(expected);
        hml_verbs_rx_close(rx);
        return 1;
      }
      if (wc->imm_data != want_imm) {
        fprintf(stderr, "hml_rxe_interop: FAIL CQE[%u] imm_data=0x%08" PRIx32
                        " (want 0x%08" PRIx32 ")\n",
                completed, wc->imm_data, want_imm);
        free(expected);
        hml_verbs_rx_close(rx);
        return 1;
      }

      /* Verify every DMA-written byte in this frame's MR slot. */
      const uint8_t *slot = mr_buf + (size_t)completed * stride;
      hml_synth_pattern_fill(expected, o->size, (uint64_t)completed * (uint64_t)o->size, o->seed);
      uint64_t frame_errors = 0u;
      for (size_t b = 0; b < o->size; b++) {
        if (slot[b] != expected[b]) {
          if (byte_errors < 5u) {
            fprintf(stderr,
                    "hml_rxe_interop: MISMATCH frame=%u byte=%zu got=0x%02x want=0x%02x\n",
                    completed, b, (unsigned)slot[b], (unsigned)expected[b]);
          }
          frame_errors++;
          byte_errors++;
        }
      }
      printf("RXE_FRAME idx=%u imm=0x%08" PRIx32 " last_pkt_bytes=%" PRIu32 " frame_bytes=%zu "
             "verify=%s\n",
             completed, wc->imm_data, wc->byte_len, o->size, frame_errors == 0u ? "OK" : "FAIL");
      fflush(stdout);
      completed++;
    }
  }

  free(expected);
  hml_verbs_rx_close(rx);

  if (completed != o->frames) {
    fprintf(stderr, "hml_rxe_interop: FAIL timeout (%u/%u IBV_WC_RECV_RDMA_WITH_IMM CQEs received)\n",
            completed, o->frames);
    return 1;
  }
  if (byte_errors != 0u) {
    fprintf(stderr, "hml_rxe_interop: FAIL %" PRIu64 " payload byte mismatches\n", byte_errors);
    return 1;
  }

  printf("RXE_INTEROP_PASS dev=%s qp=0x%06" PRIx32 " frames=%u total_bytes=%zu imm_cqes=%u "
         "byte_errors=0\n",
         info.dev_name, info.qp_num, completed, (size_t)completed * o->size, completed);
  return 0;
#endif
}

static int run_tx(const interop_opts *o) {
  if (o->dst_ip == 0u || o->qp == 0u || o->rkey == 0u || o->va == 0u) {
    fprintf(stderr,
            "hml_rxe_interop: --role tx requires --dst-ip, --qp, --rkey, --va\n");
    return 1;
  }

  const size_t stride = frame_slot_stride(o->size);
  if (stride == 0u || o->frames == 0u || stride > SIZE_MAX / (size_t)o->frames) {
    fprintf(stderr, "hml_rxe_interop: invalid --size/--frames overflow\n");
    return 1;
  }
  const uint64_t total_mr_span = (uint64_t)stride * (uint64_t)o->frames;
  if (o->va > UINT64_MAX - total_mr_span) {
    fprintf(stderr, "hml_rxe_interop: invalid --va + frames*stride 64-bit overflow\n");
    return 1;
  }
  const size_t win_pages = ((stride * (size_t)o->frames) + 4095u) / 4096u;
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  dest.ipv4 = o->dst_ip;
  dest.udp_port = o->dst_port ? o->dst_port : (uint16_t)HML_ROCE_PORT;
  dest.qp = o->qp;
  dest.psn = o->psn & 0x00FFFFFFu;
  dest.rkey = o->rkey;
  dest.remote_addr = o->va;
  dest.frame_size = (uint32_t)o->size;
  dest.window_len = (win_pages > UINT16_MAX) ? UINT16_MAX : (uint16_t)win_pages;
  dest.hop_limit = 64u;

  hml_xport_t x;
  memset(&x, 0, sizeof(x));
  x.ops = hml_rocev2_ops();
  hml_status st = hml_roce_open_ex(&x, &dest, 1u, 0u);
  if (st != HML_OK) {
    fprintf(stderr, "hml_rxe_interop: FAIL hml_roce_open_ex status=%d\n", (int)st);
    return 1;
  }

  hml_roce_posix_wire_register();
  (void)hml_roce_set_qp_type(&x, 0u /* UC */);
  st = hml_roce_set_pmtu(&x, o->pmtu);
  if (st != HML_OK) {
    fprintf(stderr, "hml_rxe_interop: FAIL hml_roce_set_pmtu(%zu) status=%d\n", o->pmtu, (int)st);
    x.ops->close(&x);
    return 1;
  }
  (void)hml_roce_set_meta_mode(&x, false); /* Verbs-direct: 0x2B ImmDt on final data pkt */

  st = hml_roce_set_wire_mode(&x, o->wire_mode, o->src_ip, o->src_port);
  if (st != HML_OK) {
    fprintf(stderr, "hml_rxe_interop: FAIL hml_roce_set_wire_mode(%d) status=%d\n",
            (int)o->wire_mode, (int)st);
    x.ops->close(&x);
    return 1;
  }

  hml_stream_cfg sc;
  memset(&sc, 0, sizeof(sc));
  sc.stream_id = 1u;
  sc.max_frame_bytes = (uint32_t)o->size;
  sc.seq_start = 0u;
  sc.mtu_effective = 1500u;

  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &sc, &x);
  if (st != HML_OK) {
    fprintf(stderr, "hml_rxe_interop: FAIL hml_stream_open status=%d\n", (int)st);
    x.ops->close(&x);
    return 1;
  }

  uint8_t *buf = (uint8_t *)malloc(o->size);
  if (!buf) {
    (void)hml_stream_close(stream);
    return 1;
  }

  hml_roce_ctx *rctx = (hml_roce_ctx *)x.impl;
  const char *wire_name = (o->wire_mode == HML_ROCE_WIRE_RAW_IP) ? "raw" : "udp";
  printf("RXE_TX_START wire=%s src_port=%u dst_port=%u qp=0x%06" PRIx32 " rkey=0x%08" PRIx32
         " va=0x%016" PRIx64 " pmtu=%zu frames=%u size=%zu\n",
         wire_name, (unsigned)rctx->src_port, (unsigned)rctx->port, o->qp, o->rkey, o->va, o->pmtu,
         o->frames, o->size);
  fflush(stdout);

  for (uint32_t f = 0; f < o->frames; f++) {
    /* Place each frame in its own 4 KiB-aligned MR slot so all frames remain
     * inspectable in the kernel MR without race conditions. */
    rctx->dest.remote_addr = o->va + (uint64_t)f * (uint64_t)stride;
    (void)hml_roce_set_imm_mode(&x, true, RXE_IMM_BASE | f);

    hml_synth_pattern_fill(buf, o->size, (uint64_t)f * (uint64_t)o->size, o->seed);

    size_t off = 0u;
    while (off < o->size) {
      size_t take = o->size - off;
      if (take > (size_t)HML_MAX_FRAG_PAYLOAD) take = (size_t)HML_MAX_FRAG_PAYLOAD;
      for (int tries = 0; tries < 2000; tries++) {
        st = hml_stream_send_frag(stream, buf + off, take, off == 0u, off + take == o->size,
                                  hml_clock_us());
        if (st != HML_ERR_AGAIN) break;
        sleep_ms(1);
      }
      if (st != HML_OK) {
        fprintf(stderr, "hml_rxe_interop: FAIL tx frame=%u off=%zu status=%d\n", f, off, (int)st);
        free(buf);
        (void)hml_stream_close(stream);
        return 1;
      }
      off += take;
    }
    if (o->inter_frame_ms > 0u) sleep_ms(o->inter_frame_ms);
  }

  const uint32_t final_psn = rctx->psn;
  const unsigned pkts_sent = rctx->dg_index;
  free(buf);
  (void)hml_stream_close(stream);

  printf("RXE_TX_DONE wire=%s frames=%u pkts=%u psn_next=0x%06" PRIx32 "\n", wire_name, o->frames,
         pkts_sent, final_psn);
  return 0;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s --role rx|tx [options]\n"
          "  --dev <name>         RDMA device (e.g. rxe1)\n"
          "  --ready-file <path>  rx writes QP/RKEY/VA key=val file\n"
          "  --src-ip <ipv4>      sender IPv4 (required on rx for remote GID)\n"
          "  --dst-ip <ipv4>      receiver IPv4 (tx)\n"
          "  --port <u16>         destination UDP port (default 4791)\n"
          "  --src-port <u16>     sender UDP source port (0 = ephemeral)\n"
          "  --qp <u32>           destination QPN (tx)\n"
          "  --rkey <u32>         destination R_Key (tx)\n"
          "  --va <u64>           destination MR virtual address (tx)\n"
          "  --psn <u32>          initial 24-bit PSN (default 0x1000)\n"
          "  --frames <u32>       frame count (default 3)\n"
          "  --size <bytes>       frame size (default 2501, tests PMTU + PadCnt=3)\n"
          "  --pmtu <bytes>       max RoCEv2 payload per packet (default 1024)\n"
          "  --wire udp|raw       tx wire mode (default udp)\n"
          "  --gid-idx <u8>       override rx GID index (0 = auto IPv4 RoCEv2)\n"
          "  --timeout-ms <ms>    rx poll timeout (default 10000)\n",
          argv0);
}

int main(int argc, char **argv) {
  interop_opts o;
  memset(&o, 0, sizeof(o));
  o.dst_port = (uint16_t)HML_ROCE_PORT;
  o.psn = RXE_DEFAULT_PSN;
  o.frames = RXE_DEFAULT_FRAMES;
  o.size = RXE_DEFAULT_SIZE;
  o.pmtu = RXE_DEFAULT_PMTU;
  o.seed = RXE_DEFAULT_SEED;
  o.timeout_ms = 10000u;
  o.inter_frame_ms = 5u;
  o.wire_mode = HML_ROCE_WIRE_UDP_PAYLOAD;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
      usage(argv[0]);
      return 0;
    } else if (strcmp(a, "--role") == 0 && i + 1 < argc) {
      o.role = argv[++i];
    } else if (strcmp(a, "--dev") == 0 && i + 1 < argc) {
      o.dev_name = argv[++i];
    } else if (strcmp(a, "--ready-file") == 0 && i + 1 < argc) {
      o.ready_file = argv[++i];
    } else if (strcmp(a, "--src-ip") == 0 && i + 1 < argc) {
      if (!parse_ipv4(argv[++i], &o.src_ip)) return 2;
    } else if (strcmp(a, "--dst-ip") == 0 && i + 1 < argc) {
      if (!parse_ipv4(argv[++i], &o.dst_ip)) return 2;
    } else if (strcmp(a, "--port") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v < 1u || v > 65535u) return 2;
      o.dst_port = (uint16_t)v;
    } else if (strcmp(a, "--src-port") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > 65535u) return 2;
      o.src_port = (uint16_t)v;
    } else if (strcmp(a, "--qp") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > 0xFFFFFFu) return 2;
      o.qp = (uint32_t)v;
    } else if (strcmp(a, "--rkey") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > UINT32_MAX) return 2;
      o.rkey = (uint32_t)v;
    } else if (strcmp(a, "--va") == 0 && i + 1 < argc) {
      if (!parse_u64_arg(argv[++i], &o.va)) return 2;
    } else if (strcmp(a, "--psn") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > 0xFFFFFFu) return 2;
      o.psn = (uint32_t)v;
    } else if (strcmp(a, "--frames") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v < 1u || v > 65535u) {
        fprintf(stderr, "hml_rxe_interop: --frames must be in 1..65535\n");
        return 2;
      }
      o.frames = (uint32_t)v;
    } else if (strcmp(a, "--size") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v < 1u || v > (uint64_t)HML_MAX_FRAME_SIZE) {
        fprintf(stderr, "hml_rxe_interop: --size must be in 1..%u\n", (unsigned)HML_MAX_FRAME_SIZE);
        return 2;
      }
      o.size = (size_t)v;
    } else if (strcmp(a, "--pmtu") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v < 64u || v > 1024u) {
        fprintf(stderr, "hml_rxe_interop: --pmtu must be in 64..1024 (QP path_mtu=IBV_MTU_1024)\n");
        return 2;
      }
      o.pmtu = (size_t)v;
    } else if (strcmp(a, "--gid-idx") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > 255u) return 2;
      o.gid_idx = (uint8_t)v;
    } else if (strcmp(a, "--timeout-ms") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > UINT_MAX) return 2;
      o.timeout_ms = (unsigned)v;
    } else if (strcmp(a, "--inter-frame-ms") == 0 && i + 1 < argc) {
      uint64_t v = 0;
      if (!parse_u64_arg(argv[++i], &v) || v > UINT_MAX) return 2;
      o.inter_frame_ms = (unsigned)v;
    } else if (strcmp(a, "--wire") == 0 && i + 1 < argc) {
      const char *wm = argv[++i];
      if (strcmp(wm, "udp") == 0) o.wire_mode = HML_ROCE_WIRE_UDP_PAYLOAD;
      else if (strcmp(wm, "raw") == 0) o.wire_mode = HML_ROCE_WIRE_RAW_IP;
      else {
        fprintf(stderr, "hml_rxe_interop: unknown --wire '%s' (want udp|raw)\n", wm);
        return 2;
      }
    } else {
      fprintf(stderr, "hml_rxe_interop: unknown option '%s'\n", a);
      usage(argv[0]);
      return 2;
    }
  }

  if (!o.role) {
    usage(argv[0]);
    return 2;
  }
  if (strcmp(o.role, "rx") == 0) return run_rx(&o);
  if (strcmp(o.role, "tx") == 0) return run_tx(&o);
  usage(argv[0]);
  return 2;
}
