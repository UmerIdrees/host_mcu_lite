/*
 * hello_hml.c -- Minimal zero-heap framing + static-buffer reassembly example.
 *
 * Demonstrates how an embedded sensor (or host process) fragments a 4096-byte
 * frame with per-fragment header/payload CRC-16 and reassembles it using
 * caller-supplied static buffers (no 2 MiB heap allocation).
 */
#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_reasm.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define HELLO_FRAME_BYTES 4096u

static uint8_t g_tx_frame[HELLO_FRAME_BYTES];
static uint8_t g_staging_buf[HELLO_FRAME_BYTES];
static uint8_t g_gather_buf[HELLO_FRAME_BYTES];
static _Alignas(max_align_t) uint8_t g_reasm_ctx_mem[16384]; /* holds hml_reasm_ctx_t */

typedef struct {
  int delivered;
  int matched;
} hello_state;

static void on_eof(void *ctx, uint16_t stream_id, uint32_t seq, const uint8_t *frame,
                   size_t frame_bytes, const hml_frame_hdr *final_hdr) {
  hello_state *st = (hello_state *)ctx;
  (void)final_hdr;
  st->delivered++;
  if (frame_bytes == HELLO_FRAME_BYTES && memcmp(frame, g_tx_frame, HELLO_FRAME_BYTES) == 0) {
    st->matched = 1;
  }
  printf("hello_hml: received stream=%u seq=%u bytes=%zu match=%s\n", (unsigned)stream_id,
         (unsigned)seq, frame_bytes, st->matched ? "EXACT" : "MISMATCH");
}

int main(void) {
  for (size_t i = 0; i < HELLO_FRAME_BYTES; i++) {
    g_tx_frame[i] = (uint8_t)((i * 31u + 7u) & 0xFFu);
  }

  if (hml_reasm_ctx_size() > sizeof(g_reasm_ctx_mem)) {
    fprintf(stderr, "hello_hml: static ctx buffer too small (%zu needed)\n", hml_reasm_ctx_size());
    return 1;
  }

  hml_reasm_ctx_t *reasm = NULL;
  hml_status rc = hml_reasm_open_buffers(&reasm, g_reasm_ctx_mem, sizeof(g_reasm_ctx_mem),
                                         g_staging_buf, g_gather_buf, HELLO_FRAME_BYTES);
  if (rc != HML_OK) {
    fprintf(stderr, "hello_hml: hml_reasm_open_buffers failed (%d)\n", (int)rc);
    return 1;
  }

  hello_state state = {0, 0};
  hml_reasm_set_eof_cb(reasm, on_eof, &state);

  /* Fragment g_tx_frame into MTU-safe datagrams (max 1428 B payload each). */
  uint8_t dg[HML_MAX_FRAG_SIZE];
  uint32_t seq = 100u;
  uint16_t frag_idx = 0u;
  size_t off = 0u;
  while (off < HELLO_FRAME_BYTES) {
    size_t chunk = HELLO_FRAME_BYTES - off;
    if (chunk > HML_MAX_FRAG_PAYLOAD) chunk = HML_MAX_FRAG_PAYLOAD;

    hml_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.stream_id = 1u;
    h.seq = seq++;
    h.frag_idx = frag_idx++;
    h.frag_cnt = 0u; /* EOF-delimited */
    h.ts_us = hml_clock_us();
    h.flags = (uint8_t)((off == 0u ? HML_FLAG_START : 0u) |
                        (off + chunk == HELLO_FRAME_BYTES ? HML_FLAG_END : 0u));
    h.payload_len = (uint16_t)chunk;

    hml_proto_frame_fill(&h, dg);
    memcpy(dg + HML_OFF_PAYLOAD, g_tx_frame + off, chunk);
    hml_put_be16(dg + HML_OFF_PAYLOAD + chunk, hml_crc16(g_tx_frame + off, chunk));

    size_t dg_len = (size_t)HML_FRAME_HDR_SIZE + chunk + (size_t)HML_TRAIL_CRC_SIZE;
    rc = hml_reasm_feed_datagram(reasm, dg, dg_len);
    if (rc != HML_OK) {
      fprintf(stderr, "hello_hml: feed failed (%d)\n", (int)rc);
      hml_reasm_close(reasm);
      return 1;
    }
    off += chunk;
  }

  hml_reasm_stats stats;
  hml_reasm_get_stats(reasm, &stats);
  printf("hello_hml: frags=%llu frames_ok=%llu crc_fail=%llu proto_fail=%llu (zero heap)\n",
         (unsigned long long)stats.frags_recv, (unsigned long long)stats.frames_ok,
         (unsigned long long)stats.crc_fail, (unsigned long long)stats.proto_fail);

  hml_reasm_close(reasm);
  return (state.delivered == 1 && state.matched == 1) ? 0 : 1;
}
