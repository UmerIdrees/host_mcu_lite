/* M1: frame reassembly - ordering, gaps, duplicates, EOF-only flush, soak. */
#include "hml/hml_crc.h"
#include "hml/hml_protocol.h"
#include "hml/hml_reasm.h"
#include "hml_test_util.h"

#include <stdlib.h>

#define MAX_FRAGS 8
#define CHUNK 64

typedef struct {
  uint32_t calls;
  uint32_t last_seq;
  size_t last_bytes;
  uint8_t last[1024];
  uint8_t expected[1024];
  size_t expected_bytes;
  uint32_t seqs[4096];
  size_t sizes[4096];
  uint32_t n;
} sink;

static void on_frame(void *ctx, uint16_t stream_id, uint32_t frame_seq, const uint8_t *frame,
                     size_t frame_bytes, const hml_frame_hdr *final_hdr) {
  (void)stream_id;
  (void)final_hdr;
  sink *k = (sink *)ctx;
  if (k->n < 4096) {
    k->seqs[k->n] = frame_seq;
    k->sizes[k->n] = frame_bytes;
    k->n++;
  }
  k->calls++;
  k->last_seq = frame_seq;
  k->last_bytes = frame_bytes;
  if (frame_bytes && frame_bytes <= sizeof(k->last)) memcpy(k->last, frame, frame_bytes);
}

static void build_dg(uint8_t *dg, uint16_t stream, uint32_t seq, uint16_t idx, uint16_t cnt,
                     uint8_t flags, uint64_t ts, const uint8_t *payload, size_t len) {
  hml_frame_hdr h;
  h.stream_id = stream;
  h.seq = seq;
  h.frag_idx = idx;
  h.frag_cnt = cnt;
  h.ts_us = ts;
  h.flags = flags;
  h.payload_len = (uint16_t)len;
  hml_proto_frame_fill(&h, dg);
  if (len) memcpy(dg + HML_OFF_PAYLOAD, payload, len);
  hml_put_be16(dg + HML_OFF_PAYLOAD + len, hml_crc16(payload, len));
}

/* feed one fragment; payload is chunk index i (0,1,2...) so order is verifiable */
static void feed_frag(hml_reasm_ctx_t *r, uint16_t stream, uint32_t seq, uint16_t idx, uint8_t flags,
                      uint8_t val, size_t len) {
  uint8_t pay[CHUNK];
  uint8_t dg[HML_MAX_FRAG_SIZE];
  memset(pay, val, len);
  build_dg(dg, stream, seq, idx, 0, flags, 0, pay, len);
  hml_status st = hml_reasm_feed_datagram(r, dg, HML_FRAME_HDR_SIZE + len + HML_TRAIL_CRC_SIZE);
  if (st != HML_OK) printf("FAIL feed status %d\n", (int)st), g_fails++;
}

int main(void) {
  hml_reasm_stats st;
  sink k;
  hml_reasm_ctx_t *r = NULL;
  uint8_t dg[HML_MAX_FRAG_SIZE];

  memset(&k, 0, sizeof(k));
  CHECK_STATUS(hml_reasm_open(&r, 1024), HML_OK);
  hml_reasm_set_eof_cb(r, on_frame, &k);

  /* ---- single-packet frame ---- */
  {
    uint8_t pay[100];
    for (size_t i = 0; i < sizeof(pay); i++) pay[i] = (uint8_t)i;
    build_dg(dg, 7, 1000, 0, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 5, pay, sizeof(pay));
    CHECK_STATUS(hml_reasm_feed_datagram(r, dg, HML_FRAME_HDR_SIZE + sizeof(pay) + 2), HML_OK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, 1u);
    CHECK_EQ_U32(k.last_seq, 1000u);
    CHECK_EQ_SIZE(k.last_bytes, sizeof(pay));
    CHECK(memcmp(k.last, pay, sizeof(pay)) == 0);
    CHECK_EQ_U32(st.frames_ok, 1u);
    CHECK_EQ_U32(st.frags_recv, 1u);
    CHECK_EQ_U32(st.frames_dropped, 0u);
    CHECK_EQ_U32(st.gaps, 0u);
  }

  /* ---- multi-fragment in order (3 frags: 64,64,32 -> 160 bytes) ---- */
  {
    k.n = 0;
    uint8_t want[3 * CHUNK];
    memset(want, 0, CHUNK);
    memset(want + CHUNK, 1, CHUNK);
    memset(want + 2 * CHUNK, 2, CHUNK - 32);
    feed_frag(r, 7, 2000, 0, HML_FLAG_START, 0, CHUNK);
    feed_frag(r, 7, 2001, 1, 0, 1, CHUNK);
    feed_frag(r, 7, 2002, 2, HML_FLAG_END, 2, 32);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, 2u);
    CHECK_EQ_U32(k.last_seq, 2000u); /* frame seq == seq of the first fragment */
    CHECK_EQ_SIZE(k.last_bytes, 2 * CHUNK + (CHUNK - 32));
    CHECK(memcmp(k.last, want, 2 * CHUNK + (CHUNK - 32)) == 0);
    CHECK_EQ_U32(st.frames_ok, 2u);
    CHECK_EQ_U32(st.frags_recv, 4u);
    CHECK_EQ_U32(st.gaps, 0u);
  }

  /* ---- REVERSED delivery order: END arrives first, stragglers follow ---- */
  {
    k.n = 0;
    uint8_t want[3 * CHUNK];
    memset(want, 0, CHUNK);
    memset(want + CHUNK, 1, CHUNK);
    memset(want + 2 * CHUNK, 2, CHUNK - 32);
    feed_frag(r, 7, 3002, 2, HML_FLAG_END, 2, 32);
    feed_frag(r, 7, 3001, 1, 0, 1, CHUNK);
    feed_frag(r, 7, 3000, 0, HML_FLAG_START, 0, CHUNK); /* late first fragment */
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, 3u);
    CHECK_EQ_U32(k.last_seq, 3000u); /* frame id == seq of the START fragment */
    CHECK_EQ_SIZE(k.last_bytes, 2 * CHUNK + (CHUNK - 32));
    CHECK(memcmp(k.last, want, 2 * CHUNK + (CHUNK - 32)) == 0);
    CHECK_EQ_U32(st.frames_ok, 3u);
    CHECK_EQ_U32(st.gaps, 0u);
    CHECK_EQ_U32(st.frames_dropped, 0u);
  }

  /* ---- duplicate fragment is idempotent (no double delivery / no bytes) ---- */
  {
    k.n = 0;
    uint32_t calls0 = k.calls, ok0 = st.frames_ok, recv0 = st.frags_recv, drop0 = st.frames_dropped;
    feed_frag(r, 7, 4000, 0, HML_FLAG_START, 0, CHUNK);
    feed_frag(r, 7, 4001, 1, 0, 1, CHUNK);
    feed_frag(r, 7, 4001, 1, 0, 1, CHUNK); /* duplicate of frag 1 */
    feed_frag(r, 7, 4002, 2, HML_FLAG_END, 2, 32);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK_EQ_SIZE(k.last_bytes, 160u);
    CHECK_EQ_U32(st.frames_ok, ok0 + 1u);
    CHECK_EQ_U32(st.frags_recv, recv0 + 4u);
    CHECK_EQ_U32(st.frames_dropped, drop0);
  }

  /* ---- missing middle fragment -> gaps+1, frames_dropped+1, no callback ---- */
  {
    k.n = 0;
    uint32_t calls0 = k.calls, drop0 = st.frames_dropped, gap0 = st.gaps, ok0 = st.frames_ok;
    feed_frag(r, 7, 5000, 0, HML_FLAG_START, 0, CHUNK);
    feed_frag(r, 7, 5002, 2, HML_FLAG_END, 2, 32); /* frag 1 lost */
    hml_reasm_get_stats(r, &st);
    /* a straggler may still be in flight, so nothing is counted and nothing is delivered */
    CHECK_EQ_U32(k.calls, calls0);
    CHECK_EQ_U32(st.frames_dropped, drop0);
    CHECK_EQ_U32(st.gaps, gap0);
    /* the next frame proves the straggler is gone: the frame is dropped, not delivered */
    feed_frag(r, 7, 6000, 0, HML_FLAG_START, 0, CHUNK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0);
    CHECK_EQ_U32(st.frames_dropped, drop0 + 1u);
    CHECK_EQ_U32(st.gaps, gap0 + 1u);
    CHECK_EQ_U32(st.frames_ok, ok0);
    /* and the stream recovers on the very next good frame */
    uint8_t want[3 * CHUNK];
    memset(want, 0, CHUNK);
    memset(want + CHUNK, 1, CHUNK);
    memset(want + 2 * CHUNK, 2, CHUNK - 32);
    feed_frag(r, 7, 6001, 1, 0, 1, CHUNK);
    feed_frag(r, 7, 6002, 2, HML_FLAG_END, 2, 32);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK(memcmp(k.last, want, 2 * CHUNK + (CHUNK - 32)) == 0);
  }

  /* ---- EOF-only flush: zero-payload END, no data frame ---- */
  {
    k.n = 0;
    uint32_t calls0 = k.calls, ok0 = st.frames_ok, drop0 = st.frames_dropped, gap0 = st.gaps;
    feed_frag(r, 7, 7000, 0, HML_FLAG_END, 0, 0);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK_EQ_SIZE(k.last_bytes, 0u);
    CHECK_EQ_U32(k.last_seq, 7000u);
    CHECK_EQ_U32(st.frames_ok, ok0); /* EOF-only is not a data frame */
    CHECK_EQ_U32(st.frames_dropped, drop0);
    CHECK_EQ_U32(st.gaps, gap0);
  }

  /* ---- garbage datagram -> proto_fail ---- */
  {
    uint32_t pf0 = st.proto_fail, recv0 = st.frags_recv;
    uint8_t junk[64];
    memset(junk, 0xA5, sizeof(junk));
    CHECK(hml_reasm_feed_datagram(r, junk, sizeof(junk)) == HML_ERR_PROTO);
    CHECK(hml_reasm_feed_datagram(r, junk, 4) == HML_ERR_PROTO);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.proto_fail, pf0 + 2u);
    CHECK_EQ_U32(st.frags_recv, recv0);
    /* bad header crc -> crc_fail */
    build_dg(dg, 7, 8000, 0, 0, HML_FLAG_START, 0, junk, 8);
    dg[HML_OFF_HDR_CRC] ^= 0xFFu;
    CHECK(hml_reasm_feed_datagram(r, dg, HML_FRAME_HDR_SIZE + 10) == HML_ERR_CRC);
    /* bad payload crc -> crc_fail */
    uint32_t cf0 = st.crc_fail;
    build_dg(dg, 7, 8001, 0, 0, HML_FLAG_START, 0, junk, 8);
    dg[HML_FRAME_HDR_SIZE + 3] ^= 0x10u;
    CHECK(hml_reasm_feed_datagram(r, dg, HML_FRAME_HDR_SIZE + 10) == HML_ERR_CRC);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.crc_fail, cf0 + 2u);
    /* NULL args */
    CHECK(hml_reasm_feed_datagram(NULL, junk, 4) == HML_ERR_ARG);
    CHECK(hml_reasm_feed_datagram(r, NULL, 4) == HML_ERR_ARG);
  }

  /* ---- new START while a frame is in flight drops the old one ---- */
  {
    uint32_t calls0 = k.calls, drop0 = st.frames_dropped;
    feed_frag(r, 7, 9000, 0, HML_FLAG_START, 0, CHUNK);
    feed_frag(r, 7, 9001, 1, 0, 1, CHUNK); /* frame left open */
    feed_frag(r, 7, 9500, 0, HML_FLAG_START, 0, CHUNK); /* new frame starts */
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0);
    CHECK_EQ_U32(st.frames_dropped, drop0 + 1u);
    /* the new frame completes normally */
    feed_frag(r, 7, 9501, 1, 0, 1, CHUNK);
    feed_frag(r, 7, 9502, 2, HML_FLAG_END, 2, 32);
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK_EQ_U32(k.last_seq, 9500u);
  }

  /* ---- a fragment of the next frame is never merged into the open one ---- */
  {
    k.n = 0;
    hml_reasm_reset(r);
    hml_reasm_get_stats(r, &st);
    uint32_t calls0 = k.calls, drop0 = st.frames_dropped, gap0 = st.gaps;
    feed_frag(r, 4, 20000, 0, HML_FLAG_START, 0, CHUNK);
    /* the first fragment of the *next* frame: seq = base + idx does not hold */
    feed_frag(r, 4, 20002, 1, HML_FLAG_END, 1, CHUNK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0); /* a mixed frame is never delivered */
    CHECK_EQ_U32(st.frames_dropped, drop0 + 1u);
    CHECK_EQ_U32(st.gaps, gap0); /* the open frame was never closed, so no gap yet */
    /* the new frame finishes normally once its first fragment shows up */
    feed_frag(r, 4, 20001, 0, HML_FLAG_START, 2, CHUNK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK_EQ_U32(k.last_seq, 20001u);
    CHECK_EQ_U32(k.last_bytes, 2u * CHUNK);
    CHECK_EQ_U32(st.gaps, gap0); /* nothing was lost: the frame only arrived out of order */
  }

  /* ---- explicit reset abandons the in-flight frame without a counter ---- */
  {
    uint32_t calls0 = k.calls, drop0 = st.frames_dropped, gap0 = st.gaps;
    feed_frag(r, 7, 10000, 0, HML_FLAG_START, 0, CHUNK);
    hml_reasm_reset(r);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0);
    CHECK_EQ_U32(st.frames_dropped, drop0);
    CHECK_EQ_U32(st.gaps, gap0);
  }

  /* ---- two interleaved stream slots (verify EXACT BYTES, not just counts!) ---- */
  {
    k.n = 0;
    uint32_t calls0 = k.calls, drop0 = st.frames_dropped, gap0 = st.gaps;
    feed_frag(r, 1, 11000, 0, HML_FLAG_START, 0xAA, CHUNK);
    feed_frag(r, 2, 12000, 0, HML_FLAG_START, 0xBB, CHUNK);
    feed_frag(r, 1, 11001, 1, 0, 0xAA, CHUNK);
    feed_frag(r, 2, 12001, 1, HML_FLAG_END, 0xBB, CHUNK);
    /* Verify Stream 2 bytes are purely 0xBB, zero contamination from Stream 1 */
    CHECK_EQ_U32(k.calls, calls0 + 1u);
    CHECK_EQ_SIZE(k.last_bytes, 2u * CHUNK);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(k.last[i], 0xBBu);

    feed_frag(r, 1, 11001, 1, HML_FLAG_END, 0xAA, CHUNK);
    /* Verify Stream 1 bytes are purely 0xAA, never overwritten by Stream 2 */
    CHECK_EQ_U32(k.calls, calls0 + 2u);
    CHECK_EQ_SIZE(k.last_bytes, 2u * CHUNK);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(k.last[i], 0xAAu);

    /* Duplicates of already-delivered frames must be ignored */
    feed_frag(r, 2, 12001, 1, HML_FLAG_END, 0xBB, CHUNK);
    feed_frag(r, 1, 11001, 1, HML_FLAG_END, 0xCC, CHUNK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, calls0 + 2u);
    CHECK_EQ_U32(st.frames_dropped, drop0);
    CHECK_EQ_U32(st.gaps, gap0);
  }

  /* ---- regression 1: duplicated single-fragment datagram delivers ONCE ---- */
  {
    hml_reasm_ctx_t *dr = NULL;
    sink dk;
    memset(&dk, 0, sizeof(dk));
    CHECK_STATUS(hml_reasm_open(&dr, 1024), HML_OK);
    hml_reasm_set_eof_cb(dr, on_frame, &dk);

    feed_frag(dr, 1, 100, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x5A, CHUNK);
    feed_frag(dr, 1, 100, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x5A, CHUNK);
    feed_frag(dr, 1, 100, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x5A, CHUNK);
    hml_reasm_stats dst;
    hml_reasm_get_stats(dr, &dst);
    CHECK_EQ_U32(dk.calls, 1u);
    CHECK_EQ_U32(dst.frames_ok, 1u);
    CHECK_EQ_U32(dst.frames_dropped, 0u);
    CHECK_EQ_U32(dst.gaps, 0u);
    CHECK_EQ_SIZE(dk.last_bytes, CHUNK);
    for (size_t i = 0; i < CHUNK; i++) CHECK_EQ_U32(dk.last[i], 0x5Au);
    hml_reasm_close(dr);
  }

  /* ---- regression 2: late duplicate of frame 1 mid-frame-2 never drops frame 2 ---- */
  {
    hml_reasm_ctx_t *lr = NULL;
    sink lk;
    memset(&lk, 0, sizeof(lk));
    CHECK_STATUS(hml_reasm_open(&lr, 1024), HML_OK);
    hml_reasm_set_eof_cb(lr, on_frame, &lk);

    /* Frame 1 completes (seq 10) */
    feed_frag(lr, 1, 10, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x11, CHUNK);
    CHECK_EQ_U32(lk.calls, 1u);
    /* Frame 2 frag 0 arrives (seq 11) */
    feed_frag(lr, 1, 11, 0, HML_FLAG_START, 0x22, CHUNK);
    /* Late duplicate of Frame 1 arrives in the middle of Frame 2! */
    feed_frag(lr, 1, 10, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x11, CHUNK);
    /* Frame 2 frag 1 arrives (seq 12, END) -> Frame 2 must complete intact */
    feed_frag(lr, 1, 12, 1, HML_FLAG_END, 0x33, CHUNK);
    hml_reasm_stats lst;
    hml_reasm_get_stats(lr, &lst);
    CHECK_EQ_U32(lk.calls, 2u);
    CHECK_EQ_U32(lst.frames_ok, 2u);
    CHECK_EQ_U32(lst.frames_dropped, 0u);
    CHECK_EQ_U32(lst.gaps, 0u);
    CHECK_EQ_U32(lk.last_seq, 11u);
    CHECK_EQ_SIZE(lk.last_bytes, 2u * CHUNK);
    for (size_t i = 0; i < CHUNK; i++) CHECK_EQ_U32(lk.last[i], 0x22u);
    for (size_t i = CHUNK; i < 2u * CHUNK; i++) CHECK_EQ_U32(lk.last[i], 0x33u);
    hml_reasm_close(lr);
  }

  /* ---- regression 3: 4 interleaved streams deliver byte-exact with zero drops + LRU ---- */
  {
    hml_reasm_ctx_t *ir = NULL;
    sink ik;
    memset(&ik, 0, sizeof(ik));
    CHECK_STATUS(hml_reasm_open(&ir, 1024), HML_OK); /* default 8 slots */
    hml_reasm_set_eof_cb(ir, on_frame, &ik);

    /* Interleave frag 0 across streams 10, 20, 30, 40 with distinct byte patterns */
    feed_frag(ir, 10, 100, 0, HML_FLAG_START, 0xA1, CHUNK);
    feed_frag(ir, 20, 5000, 0, HML_FLAG_START, 0xB2, CHUNK);
    feed_frag(ir, 30, 2, 0, HML_FLAG_START, 0xC3, CHUNK);
    feed_frag(ir, 40, 90000, 0, HML_FLAG_START, 0xD4, CHUNK);

    /* Finish in shuffled order and verify EVERY byte of EVERY stream */
    feed_frag(ir, 30, 3, 1, HML_FLAG_END, 0xC3, CHUNK);
    CHECK_EQ_U32(ik.calls, 1u);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(ik.last[i], 0xC3u);

    feed_frag(ir, 10, 101, 1, HML_FLAG_END, 0xA1, CHUNK);
    CHECK_EQ_U32(ik.calls, 2u);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(ik.last[i], 0xA1u);

    feed_frag(ir, 40, 90001, 1, HML_FLAG_END, 0xD4, CHUNK);
    CHECK_EQ_U32(ik.calls, 3u);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(ik.last[i], 0xD4u);

    feed_frag(ir, 20, 5001, 1, HML_FLAG_END, 0xB2, CHUNK);
    CHECK_EQ_U32(ik.calls, 4u);
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(ik.last[i], 0xB2u);

    hml_reasm_stats ist;
    hml_reasm_get_stats(ir, &ist);
    CHECK_EQ_U32(ist.frames_ok, 4u);
    CHECK_EQ_U32(ist.frames_dropped, 0u);
    CHECK_EQ_U32(ist.gaps, 0u);
    hml_reasm_close(ir);

    /* Configurable slot cap (2 slots): LRU evicts idle slot first, never active slot */
    CHECK_STATUS(hml_reasm_open_ex(&ir, 1024, 2u), HML_OK);
    memset(&ik, 0, sizeof(ik));
    hml_reasm_set_eof_cb(ir, on_frame, &ik);
    /* Stream 1 completes (idle), Stream 2 stays in flight, Stream 3 arrives -> evicts idle Stream 1 */
    feed_frag(ir, 1, 99999, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x11, CHUNK);
    feed_frag(ir, 2, 1, 0, HML_FLAG_START, 0x22, CHUNK); /* smaller seq, but ACTIVE! */
    feed_frag(ir, 3, 50, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x33, CHUNK);
    feed_frag(ir, 2, 2, 1, HML_FLAG_END, 0x22, CHUNK);
    hml_reasm_get_stats(ir, &ist);
    CHECK_EQ_U32(ist.frames_ok, 3u);
    CHECK_EQ_U32(ist.frames_dropped, 0u); /* active stream 2 was NOT evicted despite lower seq */
    for (size_t i = 0; i < 2u * CHUNK; i++) CHECK_EQ_U32(ik.last[i], 0x22u);
    hml_reasm_close(ir);
  }

  /* ---- regression 4: mid-frame hml_stream_flush_eof() delivers staged fragments ---- */
  {
    hml_reasm_ctx_t *fr = NULL;
    sink fk;
    memset(&fk, 0, sizeof(fk));
    CHECK_STATUS(hml_reasm_open(&fr, 1024), HML_OK);
    hml_reasm_set_eof_cb(fr, on_frame, &fk);

    /* Two data fragments sent without END, then zero-payload EOF flush (frag_idx=0, seq=base+2) */
    feed_frag(fr, 5, 500, 0, HML_FLAG_START, 0xE1, CHUNK);
    feed_frag(fr, 5, 501, 1, 0, 0xE2, CHUNK);
    feed_frag(fr, 5, 502, 0, HML_FLAG_END, 0, 0); /* matches hml_stream_flush_eof() wire bytes */

    hml_reasm_stats fst;
    hml_reasm_get_stats(fr, &fst);
    CHECK_EQ_U32(fk.calls, 1u);
    CHECK_EQ_U32(fst.frames_ok, 1u);
    CHECK_EQ_U32(fst.frames_dropped, 0u);
    CHECK_EQ_U32(fk.last_seq, 500u);
    CHECK_EQ_SIZE(fk.last_bytes, 2u * CHUNK);
    for (size_t i = 0; i < CHUNK; i++) CHECK_EQ_U32(fk.last[i], 0xE1u);
    for (size_t i = CHUNK; i < 2u * CHUNK; i++) CHECK_EQ_U32(fk.last[i], 0xE2u);

    /* Missing tail fragment before flush_eof -> pending (not truncated), recovers on straggler */
    feed_frag(fr, 5, 600, 0, HML_FLAG_START, 0xF1, CHUNK);
    /* frag 1 (seq 601) delayed */
    feed_frag(fr, 5, 602, 0, HML_FLAG_END, 0, 0);
    hml_reasm_get_stats(fr, &fst);
    CHECK_EQ_U32(fk.calls, 1u); /* must NOT deliver truncated 1-frag frame */
    feed_frag(fr, 5, 601, 1, 0, 0xF2, CHUNK); /* straggler completes frame */
    hml_reasm_get_stats(fr, &fst);
    CHECK_EQ_U32(fk.calls, 2u);
    CHECK_EQ_U32(fst.frames_ok, 2u);
    CHECK_EQ_SIZE(fk.last_bytes, 2u * CHUNK);
    for (size_t i = 0; i < CHUNK; i++) CHECK_EQ_U32(fk.last[i], 0xF1u);
    for (size_t i = CHUNK; i < 2u * CHUNK; i++) CHECK_EQ_U32(fk.last[i], 0xF2u);
    hml_reasm_close(fr);
  }

  /* ---- regression 5: unsynchronized cross-machine clock never records bogus latency ---- */
  {
    hml_reasm_ctx_t *tr = NULL;
    sink tk;
    memset(&tk, 0, sizeof(tk));
    CHECK_STATUS(hml_reasm_open(&tr, 1024), HML_OK);
    hml_reasm_set_eof_cb(tr, on_frame, &tk);

    /* Default clock_synced == false: sender stamps 1s since boot, host clock is much larger */
    uint8_t pay[32];
    memset(pay, 0x77, sizeof(pay));
    build_dg(dg, 1, 1, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 1000000ull, pay, sizeof(pay));
    CHECK_STATUS(hml_reasm_feed_datagram(tr, dg, HML_FRAME_HDR_SIZE + sizeof(pay) + 2), HML_OK);
    hml_latency lat;
    hml_reasm_get_latency(tr, &lat);
    CHECK_EQ_U32(lat.n, 0u); /* must NOT record ~host_uptime bogus latency */
    CHECK_EQ_U32(lat.skew_samples, 1u);

    /* Explicit opt-in clock_synced == true records valid same-clock latency */
    hml_reasm_set_clock_synced(tr, true);
    build_dg(dg, 1, 2, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), hml_clock_us(), pay, sizeof(pay));
    CHECK_STATUS(hml_reasm_feed_datagram(tr, dg, HML_FRAME_HDR_SIZE + sizeof(pay) + 2), HML_OK);
    hml_reasm_get_latency(tr, &lat);
    CHECK_EQ_U32(lat.n, 1u);
    CHECK_EQ_U32(lat.skew_samples, 1u);
    hml_reasm_close(tr);
  }

  /* ---- frame larger than max_frame_bytes is dropped, not delivered ---- */
  {
    hml_reasm_ctx_t *small = NULL;
    sink k2;
    memset(&k2, 0, sizeof(k2));
    CHECK_STATUS(hml_reasm_open(&small, 100), HML_OK);
    hml_reasm_set_eof_cb(small, on_frame, &k2);
    uint32_t drop0 = 0;
    hml_reasm_get_stats(small, &st);
    drop0 = st.frames_dropped;
    feed_frag(small, 3, 13000, 0, HML_FLAG_START, 0, CHUNK);
    feed_frag(small, 3, 13001, 1, HML_FLAG_END, 1, CHUNK); /* 128 > 100 */
    hml_reasm_get_stats(small, &st);
    CHECK_EQ_U32(k2.calls, 0u);
    CHECK_EQ_U32(st.frames_dropped, drop0 + 1u);
    hml_reasm_close(small);
  }

  /* ---- 1000 sequential single-packet frames ---- */
  {
    k.n = 0;
    hml_reasm_reset(r);
    hml_reasm_get_stats(r, &st);
    uint32_t ok0 = st.frames_ok, drop0 = st.frames_dropped, gap0 = st.gaps;
    uint8_t pay[200];
    for (uint32_t f = 0; f < 1000; f++) {
      for (size_t i = 0; i < sizeof(pay); i++) pay[i] = (uint8_t)(f + i);
      build_dg(dg, 7, 20000u + f, 0, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), f, pay,
               sizeof(pay));
      hml_status s2 = hml_reasm_feed_datagram(r, dg, HML_FRAME_HDR_SIZE + sizeof(pay) + 2);
      if (s2 != HML_OK) {
        printf("FAIL soak feed %u\n", f);
        g_fails++;
        break;
      }
    }
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.frames_ok - ok0, 1000u);
    CHECK_EQ_U32(k.n, 1000u);
    CHECK_EQ_U32(k.last_seq, 20000u + 999u);
    CHECK_EQ_U32(st.frames_dropped, drop0);
    CHECK_EQ_U32(st.gaps, gap0);
    printf("  soak: frames_ok=%u frags_recv=%u\n", (unsigned)st.frames_ok, (unsigned)st.frags_recv);
  }

  /* ---- caller-supplied static buffers (zero-heap MCU mode) ---- */
  {
    k.n = 0;
    size_t ctx_sz = hml_reasm_ctx_size();
    CHECK(ctx_sz > 0);
    uint8_t *static_ctx = (uint8_t *)calloc(1, ctx_sz);
    CHECK(static_ctx != NULL);
    uint8_t static_staging[512];
    uint8_t static_gather[512];
    hml_reasm_ctx_t *sr = NULL;

    /* arg validation */
    CHECK_STATUS(hml_reasm_open_buffers(NULL, NULL, 0, static_staging, static_gather, 512), HML_ERR_ARG);
    CHECK_STATUS(hml_reasm_open_buffers(&sr, NULL, 0, NULL, static_gather, 512), HML_ERR_ARG);
    CHECK_STATUS(hml_reasm_open_buffers(&sr, NULL, 0, static_staging, NULL, 512), HML_ERR_ARG);
    CHECK_STATUS(hml_reasm_open_buffers(&sr, NULL, 0, static_staging, static_gather, 0), HML_ERR_ARG);
    CHECK_STATUS(hml_reasm_open_buffers(&sr, static_ctx, ctx_sz - 1, static_staging, static_gather, 512), HML_ERR_ARG);
    /* misaligned ctx_mem must be rejected with HML_ERR_ARG */
    {
      uint8_t *unaligned_backing = (uint8_t *)calloc(1, ctx_sz + 16u);
      CHECK(unaligned_backing != NULL);
      CHECK_STATUS(hml_reasm_open_buffers(&sr, unaligned_backing + 1u, ctx_sz, static_staging,
                                          static_gather, 512),
                   HML_ERR_ARG);
      free(unaligned_backing);
    }

    /* open with caller memory (zero-heap) */
    CHECK_STATUS(hml_reasm_open_buffers(&sr, static_ctx, ctx_sz, static_staging, static_gather, 512), HML_OK);
    CHECK(sr != NULL);
    hml_reasm_set_eof_cb(sr, on_frame, &k);

    /* send 2-fragment frame into the static buffer */
    uint8_t p0[64], p1[32];
    memset(p0, 0xAA, sizeof(p0));
    memset(p1, 0xBB, sizeof(p1));
    uint8_t d0[HML_MAX_FRAG_SIZE], d1[HML_MAX_FRAG_SIZE];
    build_dg(d0, 9, 500, 0, 2, (uint8_t)HML_FLAG_START, 100, p0, sizeof(p0));
    build_dg(d1, 9, 501, 1, 2, (uint8_t)HML_FLAG_END, 105, p1, sizeof(p1));

    CHECK_STATUS(hml_reasm_feed_datagram(sr, d0, HML_FRAME_HDR_SIZE + sizeof(p0) + 2), HML_OK);
    CHECK_STATUS(hml_reasm_feed_datagram(sr, d1, HML_FRAME_HDR_SIZE + sizeof(p1) + 2), HML_OK);

    hml_reasm_get_stats(sr, &st);
    CHECK_EQ_U32(st.frames_ok, 1u);
    CHECK_EQ_U32(k.last_bytes, sizeof(p0) + sizeof(p1));
    CHECK_EQ_U32(k.last[0], 0xAA);
    CHECK_EQ_U32(k.last[63], 0xAA);
    CHECK_EQ_U32(k.last[64], 0xBB);
    CHECK_EQ_U32(k.last[95], 0xBB);

    /* close does not free caller's static buffers or ctx */
    hml_reasm_close(sr);
    free(static_ctx);
    printf("  static_reasm: PASS (frames_ok=1, bytes=96)\n");
  }

  /* ---- duplicate flush_eof after closing an in-flight frame ---- */
  {
    hml_reasm_reset(r);
    memset(&k, 0, sizeof(k));
    hml_reasm_get_stats(r, &st);
    uint32_t ok0 = st.frames_ok;

    uint8_t p1[64], p2[64];
    memset(p1, 0x51, sizeof(p1));
    memset(p2, 0x62, sizeof(p2));
    uint8_t d0[HML_MAX_FRAG_SIZE], df[HML_MAX_FRAG_SIZE], d2[HML_MAX_FRAG_SIZE];

    /* Frame 1: data frag seq=500 + flush_eof seq=501 (frag_idx=0, END, len=0) */
    build_dg(d0, 12, 500, 0, 0, (uint8_t)HML_FLAG_START, 100, p1, sizeof(p1));
    build_dg(df, 12, 501, 0, 0, (uint8_t)HML_FLAG_END, 101, NULL, 0);
    CHECK_STATUS(hml_reasm_feed_datagram(r, d0, HML_FRAME_HDR_SIZE + sizeof(p1) + 2), HML_OK);
    CHECK_STATUS(hml_reasm_feed_datagram(r, df, HML_FRAME_HDR_SIZE + 2), HML_OK);
    CHECK_EQ_U32(k.calls, 1u);
    CHECK_EQ_U32(k.n, 1u);
    CHECK_EQ_U32(k.last_bytes, sizeof(p1));
    CHECK_EQ_U32(k.last[0], 0x51);

    /* Duplicate of that exact flush_eof (seq=501): MUST be ignored (no phantom 0-byte cb!) */
    CHECK_STATUS(hml_reasm_feed_datagram(r, df, HML_FRAME_HDR_SIZE + 2), HML_OK);
    CHECK_EQ_U32(k.calls, 1u);
    CHECK_EQ_U32(k.n, 1u);

    /* Next frame (seq=502) must still deliver cleanly */
    build_dg(d2, 12, 502, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 102, p2, sizeof(p2));
    CHECK_STATUS(hml_reasm_feed_datagram(r, d2, HML_FRAME_HDR_SIZE + sizeof(p2) + 2), HML_OK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.frames_ok - ok0, 2u);
    CHECK_EQ_U32(k.calls, 2u);
    CHECK_EQ_U32(k.last_bytes, sizeof(p2));
    CHECK_EQ_U32(k.last[0], 0x62);
    printf("  dup_flush_eof: PASS (no phantom 0-byte callback)\n");
  }

  /* ---- conflicting frag_cnt=1 after out-of-order frag_idx=1 must NOT deliver wrong bytes ---- */
  {
    hml_reasm_reset(r);
    memset(&k, 0, sizeof(k));
    hml_reasm_get_stats(r, &st);
    uint32_t ok0 = st.frames_ok, drop0 = st.frames_dropped;

    uint8_t pb[16], pa[16];
    memset(pb, 0xBB, sizeof(pb));
    memset(pa, 0xAA, sizeof(pa));
    uint8_t d1[HML_MAX_FRAG_SIZE], d0[HML_MAX_FRAG_SIZE];
    build_dg(d1, 21, 1001, 1, 2, 0u, 100, pb, sizeof(pb));
    build_dg(d0, 21, 1000, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 101, pa, sizeof(pa));

    CHECK_STATUS(hml_reasm_feed_datagram(r, d1, HML_FRAME_HDR_SIZE + sizeof(pb) + 2), HML_OK);
    CHECK_STATUS(hml_reasm_feed_datagram(r, d0, HML_FRAME_HDR_SIZE + sizeof(pa) + 2), HML_OK);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(k.calls, 0u);
    CHECK_EQ_U32(st.frames_ok, ok0);
    CHECK_EQ_U32(st.frames_dropped, drop0 + 1u);
  }

  /* ---- out-of-order overflowing straggler on pending frame drops immediately without gap ---- */
  {
    hml_reasm_ctx_t *small = NULL;
    sink k2;
    memset(&k2, 0, sizeof(k2));
    CHECK_STATUS(hml_reasm_open(&small, 128), HML_OK);
    hml_reasm_set_eof_cb(small, on_frame, &k2);
    uint8_t p64[64];
    memset(p64, 0x77, sizeof(p64));
    uint8_t d0[HML_MAX_FRAG_SIZE], d1[HML_MAX_FRAG_SIZE], d2[HML_MAX_FRAG_SIZE], d3[HML_MAX_FRAG_SIZE];
    build_dg(d0, 22, 2000, 0, 0, (uint8_t)HML_FLAG_START, 100, p64, sizeof(p64));
    build_dg(d2, 22, 2002, 2, 0, (uint8_t)HML_FLAG_END, 102, p64, sizeof(p64));
    build_dg(d1, 22, 2001, 1, 0, 0u, 101, p64, sizeof(p64));
    build_dg(d3, 22, 2003, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 103, p64, sizeof(p64));

    CHECK_STATUS(hml_reasm_feed_datagram(small, d0, HML_FRAME_HDR_SIZE + sizeof(p64) + 2), HML_OK);
    CHECK_STATUS(hml_reasm_feed_datagram(small, d2, HML_FRAME_HDR_SIZE + sizeof(p64) + 2), HML_OK);
    CHECK_STATUS(hml_reasm_feed_datagram(small, d1, HML_FRAME_HDR_SIZE + sizeof(p64) + 2), HML_OK);
    hml_reasm_get_stats(small, &st);
    CHECK_EQ_U32(st.frames_dropped, 1u);
    CHECK_EQ_U32(st.gaps, 0u);
    /* Subsequent clean frame must NOT inherit a spurious gap. */
    CHECK_STATUS(hml_reasm_feed_datagram(small, d3, HML_FRAME_HDR_SIZE + sizeof(p64) + 2), HML_OK);
    hml_reasm_get_stats(small, &st);
    CHECK_EQ_U32(st.frames_ok, 1u);
    CHECK_EQ_U32(st.gaps, 0u);
    CHECK_EQ_U32(k2.calls, 1u);
    hml_reasm_close(small);
  }

  /* ---- frag_cnt > HML_MAX_FRAGS and (r, NULL, 0) rejection ---- */
  {
    hml_reasm_reset(r);
    hml_reasm_get_stats(r, &st);
    uint32_t pf0 = st.proto_fail;
    CHECK_STATUS(hml_reasm_feed_datagram(r, NULL, 0), HML_ERR_ARG);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.proto_fail, pf0); /* arg error must not bump proto_fail */

    uint8_t bad_cnt[HML_MAX_FRAG_SIZE];
    uint8_t p8[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    build_dg(bad_cnt, 23, 3000, 0, (uint16_t)(HML_MAX_FRAGS + 1u), (uint8_t)HML_FLAG_START, 100,
             p8, sizeof(p8));
    CHECK_STATUS(hml_reasm_feed_datagram(r, bad_cnt, HML_FRAME_HDR_SIZE + sizeof(p8) + 2),
                 HML_ERR_PROTO);
    hml_reasm_get_stats(r, &st);
    CHECK_EQ_U32(st.proto_fail, pf0 + 1u);
  }

  /* ---- sender reboot recovery: seq restarts at 0 (real clocks, >window, ts==0, crash) ---- */
  {
    hml_reasm_ctx_t *rb = NULL;
    sink rk;
    memset(&rk, 0, sizeof(rk));
    CHECK_STATUS(hml_reasm_open(&rb, 1024), HML_OK);
    hml_reasm_set_eof_cb(rb, on_frame, &rk);

    uint8_t p16[16], dg_rb[HML_MAX_FRAG_SIZE];
    /* Boot 1: 10 frames seq 0..9 with real boot-relative timestamps 1000..10000 */
    for (uint32_t i = 0; i < 10u; i++) {
      memset(p16, (int)(0x10u + i), sizeof(p16));
      build_dg(dg_rb, 30, i, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END),
               1000ull + (uint64_t)i * 1000ull, p16, sizeof(p16));
      CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    }
    CHECK_EQ_U32(rk.calls, 10u);

    /* Duplicate of old frame 0 (same ts=1000) MUST still be ignored! */
    memset(p16, 0x10, sizeof(p16));
    build_dg(dg_rb, 30, 0, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 1000ull, p16,
             sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    CHECK_EQ_U32(rk.calls, 10u);

    /* Boot 2: board reboots, seq restarts at 0..4 with new boot timestamps 500..4500 -> 0 lost! */
    for (uint32_t i = 0; i < 5u; i++) {
      memset(p16, (int)(0xA0u + i), sizeof(p16));
      build_dg(dg_rb, 30, i, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END),
               500ull + (uint64_t)i * 1000ull, p16, sizeof(p16));
      CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    }
    CHECK_EQ_U32(rk.calls, 15u);
    CHECK_EQ_U32(rk.last_seq, 4u);
    CHECK_EQ_U32(rk.last[0], 0xA4u);

    /* Boot 3: zero-timestamp sender sends seq 0..9, then reboots to seq 0..4 */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    for (uint32_t i = 0; i < 10u; i++) {
      feed_frag(rb, 31, i, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), (uint8_t)(0x20u + i), 16);
    }
    CHECK_EQ_U32(rk.calls, 10u);
    /* Reboot with ts==0: seq 0 arms restart candidate, seq 1..4 all deliver cleanly */
    for (uint32_t i = 0; i < 5u; i++) {
      feed_frag(rb, 31, i, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), (uint8_t)(0xB0u + i), 16);
    }
    CHECK_EQ_U32(rk.calls, 14u);
    CHECK_EQ_U32(rk.last_seq, 4u);
    CHECK_EQ_U32(rk.last[0], 0xB4u);

    /* Boot 4: board ran > 4096 packets then rebooted to seq 0 (even with ts==0) -> 0 lost! */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    feed_frag(rb, 32, 6000u, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x33, 16);
    CHECK_EQ_U32(rk.calls, 1u);
    feed_frag(rb, 32, 0u, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0xC0, 16);
    feed_frag(rb, 32, 1u, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0xC1, 16);
    CHECK_EQ_U32(rk.calls, 3u);
    CHECK_EQ_U32(rk.last_seq, 1u);
    CHECK_EQ_U32(rk.last[0], 0xC1u);

    /* Boot 5: mid-frame crash + reboot recovers cleanly */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    memset(p16, 0x44, sizeof(p16));
    build_dg(dg_rb, 33, 0, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 1000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    /* Start multi-frag frame 1 (seq=1), then crash before END! */
    build_dg(dg_rb, 33, 1, 0, 2, (uint8_t)HML_FLAG_START, 2000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    /* Reboot with new ts=300 at seq=0 */
    memset(p16, 0xD0, sizeof(p16));
    build_dg(dg_rb, 33, 0, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 300ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    CHECK_EQ_U32(rk.calls, 2u);
    CHECK_EQ_U32(rk.last_seq, 0u);
    CHECK_EQ_U32(rk.last[0], 0xD0u);

    /* Boot 6: stray packet >4096 behind (non-zero frag_base) MUST NOT kill active frame */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    feed_frag(rb, 34, 50000u, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0x50, 16);
    CHECK_EQ_U32(rk.calls, 1u);
    /* Frame 50001 starts in-flight */
    feed_frag(rb, 34, 50001u, 0, (uint8_t)HML_FLAG_START, 0x51, 16);
    /* Stray old packet at seq=40000 (>4096 behind, non-zero) must be ignored */
    feed_frag(rb, 34, 40000u, 0, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 0xEE, 16);
    /* Frame 50001 finishes intact */
    feed_frag(rb, 34, 50002u, 1, (uint8_t)HML_FLAG_END, 0x51, 16);
    CHECK_EQ_U32(rk.calls, 2u);
    CHECK_EQ_U32(rk.last_seq, 50001u);
    CHECK_EQ_U32(rk.last_bytes, 32u);
    CHECK_EQ_U32(rk.last[0], 0x51u);

    /* Boot 7: exact-ts duplicate of frame 0 + duplicate of frame 1 MUST NOT bypass dedup */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    for (uint32_t i = 0; i < 5u; i++) {
      memset(p16, (int)(0x60u + i), sizeof(p16));
      build_dg(dg_rb, 35, i, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END),
               1000ull + (uint64_t)i * 1000ull, p16, sizeof(p16));
      CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    }
    CHECK_EQ_U32(rk.calls, 5u);
    /* Replay frame 0 (same ts=1000) then frame 1 (same ts=2000): both MUST be dropped! */
    memset(p16, 0x60, sizeof(p16));
    build_dg(dg_rb, 35, 0, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 1000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    memset(p16, 0x61, sizeof(p16));
    build_dg(dg_rb, 35, 1, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 2000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    CHECK_EQ_U32(rk.calls, 5u);

    /* Boot 8: mid-stream receiver join + reboot with frame 0 lost still recovers */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    memset(p16, 0x70, sizeof(p16));
    build_dg(dg_rb, 36, 500u, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 10000000ull, p16,
             sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    CHECK_EQ_U32(rk.calls, 1u);
    /* Board reboots, frame 0 is dropped on Wi-Fi; frame 1 (ts=50000) & frame 2 (ts=60000) arrive */
    memset(p16, 0xE1, sizeof(p16));
    build_dg(dg_rb, 36, 1u, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 50000ull, p16,
             sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    memset(p16, 0xE2, sizeof(p16));
    build_dg(dg_rb, 36, 2u, 0, 1, (uint8_t)(HML_FLAG_START | HML_FLAG_END), 60000ull, p16,
             sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    CHECK_EQ_U32(rk.calls, 2u);
    CHECK_EQ_U32(rk.last_seq, 2u);
    CHECK_EQ_U32(rk.last[0], 0xE2u);

    /* Boot 9: premature flush_eof with declared frag_cnt=4 must NOT deliver truncated frame */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    hml_reasm_get_stats(rb, &st);
    uint32_t ok_b9 = st.frames_ok, drop_b9 = st.frames_dropped;
    memset(p16, 0x88, sizeof(p16));
    build_dg(dg_rb, 37, 100u, 0, 4, (uint8_t)HML_FLAG_START, 1000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    build_dg(dg_rb, 37, 101u, 0, 0, (uint8_t)HML_FLAG_END, 1001ull, NULL, 0);
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + 2), HML_OK);
    hml_reasm_get_stats(rb, &st);
    CHECK_EQ_U32(st.frames_ok, ok_b9);
    CHECK_EQ_U32(st.frames_dropped, drop_b9 + 1u);

    /* Boot 10: zero-length non-END fragment poisons & drops frame cleanly instead of hanging pending */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    hml_reasm_get_stats(rb, &st);
    uint32_t ok_z1 = st.frames_ok, drop_z1 = st.frames_dropped;
    memset(p16, 0x91, sizeof(p16));
    build_dg(dg_rb, 38, 200u, 0, 2, (uint8_t)HML_FLAG_START, 1000ull, NULL, 0);
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + 2), HML_OK);
    build_dg(dg_rb, 38, 201u, 1, 2, (uint8_t)HML_FLAG_END, 1001ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    hml_reasm_get_stats(rb, &st);
    CHECK_EQ_U32(st.frames_ok, ok_z1);
    CHECK_EQ_U32(st.frames_dropped, drop_z1 + 1u);

    /* Boot 11: valid 0-byte final fragment (frag_idx=1, frag_cnt=2, END, len=0) completes cleanly */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    hml_reasm_get_stats(rb, &st);
    uint32_t ok_z2 = st.frames_ok;
    memset(p16, 0x92, sizeof(p16));
    build_dg(dg_rb, 39, 300u, 0, 2, (uint8_t)HML_FLAG_START, 2000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    build_dg(dg_rb, 39, 301u, 1, 2, (uint8_t)HML_FLAG_END, 2001ull, NULL, 0);
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + 2), HML_OK);
    hml_reasm_get_stats(rb, &st);
    CHECK_EQ_U32(st.frames_ok, ok_z2 + 1u);
    CHECK_EQ_U32(rk.last_bytes, sizeof(p16));

    /* Boot 12: flush_eof carrying conflicting h.frag_cnt=4 is rejected (drops open frame) */
    hml_reasm_reset(rb);
    memset(&rk, 0, sizeof(rk));
    hml_reasm_get_stats(rb, &st);
    uint32_t ok_z3 = st.frames_ok, drop_z3 = st.frames_dropped;
    memset(p16, 0x93, sizeof(p16));
    build_dg(dg_rb, 40, 400u, 0, 0, (uint8_t)HML_FLAG_START, 3000ull, p16, sizeof(p16));
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + sizeof(p16) + 2), HML_OK);
    build_dg(dg_rb, 40, 401u, 0, 4, (uint8_t)HML_FLAG_END, 3001ull, NULL, 0);
    CHECK_STATUS(hml_reasm_feed_datagram(rb, dg_rb, HML_FRAME_HDR_SIZE + 2), HML_OK);
    hml_reasm_get_stats(rb, &st);
    CHECK_EQ_U32(st.frames_ok, ok_z3);
    CHECK_EQ_U32(st.frames_dropped, drop_z3 + 1u);

    hml_reasm_close(rb);
    printf("  sender_reboot_recovery: PASS (real-ts, >window, ts==0, crash, stray, replay, mid-join, flush_cnt, zero-len)\n");
  }

  hml_reasm_close(r);
  TEST_DONE();
}
