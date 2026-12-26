#include "hml/hml_reasm.h"

#include "hml/hml_crc.h"
#include "hml/hml_latency.h"

#include <stdlib.h>
#include <string.h>

/*
 * v1 reassembly: one in-flight frame window per stream_id, up to max_slots
 * concurrent stream slots (default HML_REASM_DEFAULT_SLOTS = 8; configurable
 * via hml_reasm_open_ex()). Zero-heap hml_reasm_open_buffers() uses a single
 * inline slot with caller-owned staging_buf and gather_buf.
 *
 * Isolation & memory efficiency:
 *   Each active stream slot owns its own private staging buffer (`s->buf`), so
 *   concurrently interleaved streams can NEVER overwrite each other's bytes.
 *   In heap mode (`hml_reasm_open` / `hml_reasm_open_ex`), slot 0 lives inline
 *   inside `hml_reasm_ctx` and additional slots + staging buffers are allocated
 *   lazily on demand when multiple streams are concurrently active. A single-
 *   stream MCU therefore allocates only 2 * capacity + sizeof(hml_reasm_ctx).
 *
 * In-order fast path:
 *   Fragments are staged in arrival order in `s->buf`. When fragments arrive
 *   in index order (0, 1, ..., last), `s->buf` is already contiguous in index
 *   order and is delivered directly with zero copy to `gather_buf`. Out-of-
 *   order frames are gathered into `r->gather_buf` in index order before
 *   delivery.
 *
 * Deduplication & stale-packet protection:
 *   Each stream slot retains `has_done` / `last_done_base` across completed
 *   frames (cleared only on `hml_reasm_reset()` or slot eviction). Signed
 *   32-bit modular comparison `(int32_t)(frag_base - ref_base)` ensures:
 *     - A repeated single-fragment or multi-fragment completed frame is
 *       ignored (never delivered twice, never increments `frames_ok`).
 *     - A late/stale duplicate arriving mid-frame is ignored and never
 *       destroys the newer in-flight frame.
 *
 * Mid-frame EOF-only flush (`hml_stream_flush_eof()`):
 *   A zero-payload `HML_FLAG_END` datagram (`!HML_FLAG_START`) received while
 *   a frame is in flight closes that open frame if its sequence advances past
 *   `seq_base`, finalizing the staged fragments (or marking `pending` if a
 *   data fragment before the flush is missing). When no frame is in flight,
 *   it delivers a zero-byte EOF-only flush without incrementing `frames_ok`.
 *
 * Clock-domain latency discipline:
 *   Latency samples (`hml_clock_us() - final_hdr.ts_us`) are ONLY recorded
 *   when the caller explicitly declares shared/disciplined clocks via
 *   `hml_reasm_set_clock_synced(r, true)`. Otherwise timestamps are counted in
 *   `skew_samples` so unsynchronized MCU and host clocks never report bogus
 *   multi-minute latencies.
 */
#define HML_REASM_BITMAP_BYTES ((HML_MAX_FRAGS + 7u) / 8u)
/* Maximum backward sequence distance treated as a late/reordered packet before
 * assuming the sender rebooted and reset its sequence counter to 0. */
#define HML_REASM_STALE_WINDOW 4096u

typedef struct hml_reasm_slot {
  bool used;     /* slot bound to a stream_id */
  uint16_t stream_id;
  uint64_t last_touch; /* monotonic LRU counter */
  bool has_done;       /* completed at least one frame on this stream_id */
  uint32_t last_done_base;    /* seq_base of the most recently completed frame */
  uint32_t last_done_end_seq; /* highest seq consumed by the completed frame (incl. flush_eof) */
  uint64_t last_done_ts_us;   /* ts_us of the most recently completed frame */
  bool has_zero_ts;           /* observed frag_idx==0 START packet at seq==0 in current epoch */
  uint64_t zero_ts_us;        /* ts_us of that seq==0 packet (disambiguates reboot vs replay) */
  bool has_restart_cand;      /* saw a low-seq START packet that may indicate a sender reboot */
  uint32_t restart_base;      /* seq_base of the restart candidate */
  uint64_t restart_ts_us;     /* ts_us of the restart candidate (0 if unsignalled) */
  bool in_flight;
  bool poisoned; /* overflowed max_frame_bytes: swallow the rest of the frame */
  bool pending;  /* END seen, still waiting for missing indices */
  bool in_order; /* true iff staged fragments arrived 0, 1, ..., n-1 contiguously */
  uint16_t next_expected_idx;
  uint32_t seq_base; /* sequence of fragment 0 of this frame */
  hml_frame_hdr final_hdr;
  uint8_t *buf; /* private staging buffer (cap bytes) */
  size_t bytes; /* staged payload bytes (arrival order) */
  uint16_t n_have;
  uint16_t max_idx;
  uint16_t frag_cnt; /* 0 = not signalled */
  uint8_t have[HML_REASM_BITMAP_BYTES];
  uint32_t arrive_off[HML_MAX_FRAGS];
  uint16_t frag_len[HML_MAX_FRAGS];
} hml_reasm_slot;

struct hml_reasm_ctx {
  hml_reasm_stats st;
  hml_reasm_eof_cb cb;
  void *cb_ctx;
  size_t cap;
  uint8_t *gather_buf; /* index-order gather buffer for out-of-order frames */
  hml_reasm_slot inline_slot; /* slot 0 (keeps sizeof compact for zero-heap MCUs) */
  hml_reasm_slot *slots;      /* points to &inline_slot or heap-allocated array */
  unsigned n_slots;           /* number of active slots in r->slots (>= 1) */
  unsigned max_slots;         /* upper bound on concurrent stream slots */
  uint64_t lru_tick;          /* monotonic touch counter for LRU eviction */
  hml_latency lat;            /* EOF latency (recorded only when clock_synced) */
  bool clock_synced;          /* false by default: never trust cross-machine monotonic clocks */
  bool owns_bufs;
  bool owns_slots;
  bool owns_ctx;
};

static void slot_clear_frame(hml_reasm_slot *s) {
  s->in_flight = false;
  s->poisoned = false;
  s->pending = false;
  s->in_order = true;
  s->next_expected_idx = 0;
  s->seq_base = 0;
  s->bytes = 0;
  s->n_have = 0;
  s->max_idx = 0;
  s->frag_cnt = 0;
  memset(s->have, 0, sizeof(s->have));
}

static void slot_reset_stream(hml_reasm_slot *s) {
  slot_clear_frame(s);
  s->used = false;
  s->stream_id = 0;
  s->last_touch = 0;
  s->has_done = false;
  s->last_done_base = 0;
  s->last_done_end_seq = 0;
  s->last_done_ts_us = 0;
  s->has_zero_ts = false;
  s->zero_ts_us = 0;
  s->has_restart_cand = false;
  s->restart_base = 0;
  s->restart_ts_us = 0;
}

static void slot_handle_reboot(hml_reasm_ctx_t *r, hml_reasm_slot *s) {
  if (s->in_flight) {
    if (s->pending) r->st.gaps++;
    r->st.frames_dropped++;
    slot_clear_frame(s);
  }
  s->has_done = false;
  s->last_done_base = 0;
  s->last_done_end_seq = 0;
  s->last_done_ts_us = 0;
  s->has_zero_ts = false;
  s->zero_ts_us = 0;
  s->has_restart_cand = false;
  s->restart_base = 0;
  s->restart_ts_us = 0;
}

/* Distinguish a genuine sender reboot (sequence restarted at 0) from an
 * isolated duplicate or late-reordered packet within the current epoch. */
static bool slot_detect_reboot(hml_reasm_slot *s, const hml_frame_hdr *h, uint32_t frag_base,
                               bool start) {
  const int32_t delta_base = (int32_t)(frag_base - s->last_done_base);

  /* 1. Far behind the reorder window AND explicitly restarting at seq 0:
   *    cannot be a live network reorder, and ignores stray non-zero old packets. */
  if (delta_base < -(int32_t)HML_REASM_STALE_WINDOW && frag_base == 0u && start) {
    return true;
  }

  /* 2. Fresh seq==0 START packet with timestamp proof:
   *    - different ts_us from prior boot's frame 0 => proven new boot epoch;
   *    - identical ts_us to prior boot's frame 0 => proven duplicate (do NOT arm
   *      restart candidate, preventing 2-packet replay bypass);
   *    - strictly newer ts_us than last_done_ts_us (mid-stream join) => reboot. */
  if (h->seq == 0u && h->frag_idx == 0u && start && h->ts_us != 0u) {
    if (s->has_zero_ts) {
      return h->ts_us != s->zero_ts_us;
    }
    if (s->last_done_ts_us != 0u && h->ts_us > s->last_done_ts_us) {
      return true;
    }
  }

  /* 3. Fallback when timestamps are zero/absent or receiver joined mid-stream
   *    and the rebooted board's clock reset below last_done_ts_us:
   *    arm a restart candidate on a fresh low-seq START frame (seq 0, or <8 if
   *    mid-stream join and frame 0 was lost on reconnect), and confirm on the
   *    next monotonically advancing START frame. */
  if (frag_base == 0u && start) {
    s->has_restart_cand = true;
    s->restart_base = 0u;
    s->restart_ts_us = h->ts_us;
    return false;
  }
  if (!s->has_restart_cand && !s->has_zero_ts && start && frag_base < 8u &&
      h->ts_us != 0u && s->last_done_ts_us != 0u && h->ts_us < s->last_done_ts_us) {
    s->has_restart_cand = true;
    s->restart_base = frag_base;
    s->restart_ts_us = h->ts_us;
    return false;
  }
  if (s->has_restart_cand && start) {
    const int32_t step = (int32_t)(frag_base - s->restart_base);
    if (step > 0 && (uint32_t)step <= (uint32_t)HML_MAX_FRAGS &&
        (s->restart_ts_us == 0u || h->ts_us == 0u || h->ts_us >= s->restart_ts_us)) {
      return true;
    }
  }
  return false;
}

static void slot_begin(hml_reasm_slot *s, const hml_frame_hdr *h) {
  slot_clear_frame(s);
  s->in_flight = true;
  s->used = true;
  s->stream_id = h->stream_id;
  s->seq_base = h->seq - (uint32_t)h->frag_idx; /* wraps like the sequence itself */
}

static bool bit_get(const hml_reasm_slot *s, uint16_t i) {
  return (s->have[i >> 3] & (uint8_t)(1u << (i & 7u))) != 0u;
}

static void bit_set(hml_reasm_slot *s, uint16_t i) {
  s->have[i >> 3] |= (uint8_t)(1u << (i & 7u));
}

static void deliver(hml_reasm_ctx_t *r, hml_reasm_slot *s, const uint8_t *frame, size_t n,
                    const hml_frame_hdr *final_hdr) {
  if (r->cb) r->cb(r->cb_ctx, s->stream_id, s->seq_base, frame, n, final_hdr);
}

/* Record EOF latency only when clocks are explicitly synchronized. */
static void record_eof_latency(hml_reasm_ctx_t *r, uint64_t hdr_ts_us) {
  if (!r->clock_synced || hdr_ts_us == 0u) {
    r->lat.skew_samples++;
    return;
  }
  uint64_t now = hml_clock_us();
  if (now < hdr_ts_us) {
    r->lat.skew_samples++;
  } else {
    (void)hml_latency_record(&r->lat, now - hdr_ts_us);
  }
}

/* Called on HML_FLAG_END and whenever a straggler lands on a pending frame. */
static void slot_finish(hml_reasm_ctx_t *r, hml_reasm_slot *s) {
  if (s->poisoned) {
    r->st.frames_dropped++;
    slot_clear_frame(s);
    return;
  }
  if (s->n_have == 0) { /* nothing staged: EOF-only flush */
    const uint8_t *empty = s->buf ? s->buf : r->gather_buf;
    s->has_done = true;
    s->last_done_base = s->seq_base;
    s->last_done_end_seq = s->final_hdr.seq;
    s->last_done_ts_us = s->final_hdr.ts_us;
    deliver(r, s, empty, 0, &s->final_hdr);
    slot_clear_frame(s);
    return;
  }

  uint16_t last = (s->frag_cnt != 0) ? (uint16_t)(s->frag_cnt - 1u) : s->max_idx;
  if (last >= HML_MAX_FRAGS) {
    r->st.gaps++;
    r->st.frames_dropped++;
    slot_clear_frame(s);
    return;
  }
  for (uint16_t i = 0; i <= last; i++) {
    if (!bit_get(s, i)) { /* fragment i has not arrived (yet): wait for the straggler */
      s->pending = true;
      return;
    }
  }

  /* Verify v1 uniform-chunk layout rule: all non-final fragments share `chunk`. */
  size_t chunk = 0;
  for (uint16_t i = 0; i <= last; i++) {
    if (s->frag_len[i] > chunk) chunk = s->frag_len[i];
  }
  for (uint16_t i = 0; i < last; i++) {
    if (s->frag_len[i] != chunk) {
      r->st.gaps++;
      r->st.frames_dropped++;
      slot_clear_frame(s);
      return;
    }
  }

  size_t total = (size_t)last * chunk + (size_t)s->frag_len[last];
  if (total > r->cap) {
    r->st.frames_dropped++;
    slot_clear_frame(s);
    return;
  }

  /* Fast path: contiguous in-order arrival starting at offset 0 is already laid
     out in index order inside s->buf, avoiding the gather memcpy. */
  const uint8_t *out = s->buf;
  if (!s->in_order) {
    for (uint16_t i = 0; i <= last; i++) {
      uint16_t l = s->frag_len[i];
      if (l == 0) continue;
      memcpy(r->gather_buf + (size_t)i * chunk, s->buf + s->arrive_off[i], l);
    }
    out = r->gather_buf;
  }

  r->st.frames_ok++;
  s->has_done = true;
  s->last_done_base = s->seq_base;
  s->last_done_ts_us = s->final_hdr.ts_us;
  {
    uint32_t end_seq = s->seq_base + (uint32_t)last;
    if ((int32_t)(s->final_hdr.seq - end_seq) > 0) end_seq = s->final_hdr.seq;
    s->last_done_end_seq = end_seq;
  }
  record_eof_latency(r, s->final_hdr.ts_us);
  deliver(r, s, out, total, &s->final_hdr);
  slot_clear_frame(s);
}

/* Locate existing slot for stream_id, lazily grow up to max_slots, or evict LRU. */
static hml_reasm_slot *find_or_alloc_slot(hml_reasm_ctx_t *r, uint16_t stream_id) {
  r->lru_tick++;

  for (unsigned i = 0; i < r->n_slots; i++) {
    if (r->slots[i].used && r->slots[i].stream_id == stream_id) {
      r->slots[i].last_touch = r->lru_tick;
      return &r->slots[i];
    }
  }

  /* 1. Any already-allocated unused slot. */
  for (unsigned i = 0; i < r->n_slots; i++) {
    if (!r->slots[i].used) {
      hml_reasm_slot *s = &r->slots[i];
      if (!s->buf && r->owns_bufs) {
        s->buf = (uint8_t *)malloc(r->cap);
        if (!s->buf) return NULL;
      }
      slot_reset_stream(s);
      s->used = true;
      s->stream_id = stream_id;
      s->last_touch = r->lru_tick;
      return s;
    }
  }

  /* 2. Grow slot table lazily up to max_slots (heap-backed contexts only). */
  if (r->n_slots < r->max_slots && r->owns_bufs) {
    if (!r->owns_slots) {
      hml_reasm_slot *arr = (hml_reasm_slot *)calloc(r->max_slots, sizeof(*arr));
      if (!arr) return NULL;
      arr[0] = r->inline_slot;
      memset(&r->inline_slot, 0, sizeof(r->inline_slot));
      r->slots = arr;
      r->owns_slots = true;
    }
    hml_reasm_slot *s = &r->slots[r->n_slots];
    s->buf = (uint8_t *)malloc(r->cap);
    if (!s->buf) return NULL;
    r->n_slots++;
    slot_reset_stream(s);
    s->used = true;
    s->stream_id = stream_id;
    s->last_touch = r->lru_tick;
    return s;
  }

  /* 3. Evict LRU slot: prefer idle (!in_flight) slots before active ones. */
  unsigned victim = r->n_slots;
  for (unsigned i = 0; i < r->n_slots; i++) {
    if (!r->slots[i].in_flight) {
      if (victim == r->n_slots || r->slots[i].last_touch < r->slots[victim].last_touch) {
        victim = i;
      }
    }
  }
  if (victim == r->n_slots) {
    victim = 0;
    for (unsigned i = 1; i < r->n_slots; i++) {
      if (r->slots[i].last_touch < r->slots[victim].last_touch) victim = i;
    }
  }

  hml_reasm_slot *s = &r->slots[victim];
  if (s->in_flight) {
    if (s->pending) r->st.gaps++;
    r->st.frames_dropped++;
  }
  slot_reset_stream(s);
  s->used = true;
  s->stream_id = stream_id;
  s->last_touch = r->lru_tick;
  return s;
}

size_t hml_reasm_ctx_size(void) { return sizeof(hml_reasm_ctx_t); }

hml_status hml_reasm_open_buffers(hml_reasm_ctx_t **out, void *ctx_mem, size_t ctx_mem_size,
                                  uint8_t *staging_buf, uint8_t *gather_buf, size_t capacity) {
  if (!out || !staging_buf || !gather_buf || capacity == 0) return HML_ERR_ARG;
  *out = NULL;

  size_t cap = capacity;
  if (cap > (size_t)HML_MAX_FRAME_SIZE) cap = (size_t)HML_MAX_FRAME_SIZE;

  hml_reasm_ctx_t *r = NULL;
  bool owns_ctx = false;

  if (ctx_mem != NULL) {
    if (ctx_mem_size < sizeof(hml_reasm_ctx_t)) return HML_ERR_ARG;
    if (((uintptr_t)ctx_mem % _Alignof(hml_reasm_ctx_t)) != 0u) return HML_ERR_ARG;
    r = (hml_reasm_ctx_t *)ctx_mem;
    memset(r, 0, sizeof(*r));
  } else {
    r = (hml_reasm_ctx_t *)calloc(1, sizeof(*r));
    if (!r) return HML_ERR_NOMEM;
    owns_ctx = true;
  }

  r->cap = cap;
  r->gather_buf = gather_buf;
  r->inline_slot.buf = staging_buf;
  r->slots = &r->inline_slot;
  r->n_slots = 1u;
  r->max_slots = 1u; /* caller supplied one staging buffer: strictly 1 concurrent slot */
  r->owns_bufs = false;
  r->owns_slots = false;
  r->owns_ctx = owns_ctx;
  r->clock_synced = false;
  (void)hml_latency_init(&r->lat, 0u);
  *out = r;
  return HML_OK;
}

hml_status hml_reasm_open_ex(hml_reasm_ctx_t **out, size_t max_frame_bytes, unsigned max_slots) {
  if (!out) return HML_ERR_ARG;
  *out = NULL;
  if (max_slots == 0u) max_slots = HML_REASM_DEFAULT_SLOTS;
  if (max_slots > HML_REASM_MAX_SLOTS) max_slots = HML_REASM_MAX_SLOTS;

  size_t cap = max_frame_bytes;
  if (cap == 0) cap = (size_t)HML_MAX_FRAME_SIZE;
  if (cap > (size_t)HML_MAX_FRAME_SIZE) cap = (size_t)HML_MAX_FRAME_SIZE;

  hml_reasm_ctx_t *r = (hml_reasm_ctx_t *)calloc(1, sizeof(*r));
  if (!r) return HML_ERR_NOMEM;

  /* Allocate only slot 0 staging + gather upfront (= 2 * cap). Additional
     per-stream buffers are allocated lazily up to max_slots if needed. */
  r->inline_slot.buf = (uint8_t *)malloc(cap);
  r->gather_buf = (uint8_t *)malloc(cap);
  if (!r->inline_slot.buf || !r->gather_buf) {
    free(r->inline_slot.buf);
    free(r->gather_buf);
    free(r);
    return HML_ERR_NOMEM;
  }

  r->cap = cap;
  r->slots = &r->inline_slot;
  r->n_slots = 1u;
  r->max_slots = max_slots;
  r->owns_bufs = true;
  r->owns_slots = false;
  r->owns_ctx = true;
  r->clock_synced = false;
  (void)hml_latency_init(&r->lat, 0u);
  *out = r;
  return HML_OK;
}

hml_status hml_reasm_open(hml_reasm_ctx_t **out, size_t max_frame_bytes) {
  return hml_reasm_open_ex(out, max_frame_bytes, HML_REASM_DEFAULT_SLOTS);
}

void hml_reasm_close(hml_reasm_ctx_t *r) {
  if (!r) return;
  if (r->owns_bufs) {
    for (unsigned i = 0; i < r->n_slots; i++) {
      free(r->slots[i].buf);
      r->slots[i].buf = NULL;
    }
    free(r->gather_buf);
    r->gather_buf = NULL;
  }
  if (r->owns_slots) {
    free(r->slots);
    r->slots = NULL;
  }
  if (r->owns_ctx) {
    free(r);
  }
}

void hml_reasm_set_eof_cb(hml_reasm_ctx_t *r, hml_reasm_eof_cb cb, void *ctx) {
  if (!r) return;
  r->cb = cb;
  r->cb_ctx = ctx;
}

void hml_reasm_set_clock_synced(hml_reasm_ctx_t *r, bool synced) {
  if (!r) return;
  r->clock_synced = synced;
}

void hml_reasm_reset(hml_reasm_ctx_t *r) {
  if (!r) return;
  for (unsigned i = 0; i < r->n_slots; i++) {
    slot_reset_stream(&r->slots[i]);
  }
}

void hml_reasm_get_stats(const hml_reasm_ctx_t *r, hml_reasm_stats *st) {
  if (!st) return;
  if (!r) {
    memset(st, 0, sizeof(*st));
    return;
  }
  *st = r->st;
}

void hml_reasm_get_latency(const hml_reasm_ctx_t *r, hml_latency *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  if (!r) return;
  *out = r->lat;
}

/* Handle a zero-payload HML_FLAG_END datagram without HML_FLAG_START.
 * When a frame is in flight and `adv` matches the open frame, it closes that
 * frame cleanly (sent by hml_stream_flush_eof() or a 0-byte trailing frag);
 * otherwise it abandons any mismatched open frame and emits a standalone EOF. */
static void handle_eof_flush(hml_reasm_ctx_t *ctx, hml_reasm_slot *slot,
                             const hml_frame_hdr *hdr, uint32_t frag_base) {
  if (slot->in_flight) {
    const int32_t adv = (int32_t)(hdr->seq - slot->seq_base);
    if (adv <= 0) {
      return; /* stale or duplicate flush: keep the active frame intact */
    }
    const bool matches_flush =
        (hdr->frag_idx == 0u &&
         (slot->frag_cnt == 0u || slot->frag_cnt == (uint16_t)adv) &&
         (hdr->frag_cnt == 0u || hdr->frag_cnt == (uint16_t)adv));
    const bool matches_zero_tail =
        (hdr->frag_idx > 0u && hdr->seq == slot->seq_base + (uint32_t)hdr->frag_idx &&
         (uint32_t)adv + 1u <= (uint32_t)HML_MAX_FRAGS &&
         (slot->frag_cnt == 0u || slot->frag_cnt == (uint16_t)(adv + 1u)) &&
         (hdr->frag_cnt == 0u || hdr->frag_cnt == (uint16_t)(adv + 1u)));

    if ((uint32_t)adv <= (uint32_t)HML_MAX_FRAGS &&
        (uint32_t)adv > (uint32_t)slot->max_idx &&
        (matches_flush || matches_zero_tail)) {
      slot->frag_cnt = (uint16_t)adv;
      slot->final_hdr = *hdr;
      slot_finish(ctx, slot);
      return;
    }
    if (slot->pending) ctx->st.gaps++;
    ctx->st.frames_dropped++;
    slot_clear_frame(slot);
  }

  if (slot->has_done && (int32_t)(hdr->seq - slot->last_done_end_seq) <= 0) {
    return; /* duplicate standalone or post-frame EOF flush */
  }
  slot->seq_base = frag_base;
  slot->final_hdr = *hdr;
  slot->has_done = true;
  slot->last_done_base = frag_base;
  slot->last_done_end_seq = hdr->seq;
  slot->last_done_ts_us = hdr->ts_us;
  deliver(ctx, slot, slot->buf ? slot->buf : ctx->gather_buf, 0, hdr);
}

/* Filter duplicates/stale fragments from already-completed frames while
 * detecting and resyncing when a rebooted sender restarts at seq == 0.
 * Returns true if the datagram should be ignored as stale/duplicate. */
static bool handle_completed_or_reboot(hml_reasm_ctx_t *ctx, hml_reasm_slot *slot,
                                       const hml_frame_hdr *hdr, uint32_t frag_base,
                                       bool is_start) {
  if (slot->has_done &&
      ((int32_t)(frag_base - slot->last_done_base) <= 0 ||
       (int32_t)(hdr->seq - slot->last_done_end_seq) <= 0)) {
    if (slot_detect_reboot(slot, hdr, frag_base, is_start)) {
      slot_handle_reboot(ctx, slot);
      return false;
    }
    return true;
  }
  slot->has_restart_cand = false;
  return false;
}

/* Copy a validated data fragment into `slot->buf` in arrival order.
 * Tracks `slot->in_order` so contiguous frames skip the gather memcpy.
 * Returns true iff new payload bytes were staged. */
static bool stage_fragment_payload(hml_reasm_ctx_t *ctx, hml_reasm_slot *slot,
                                   const hml_frame_hdr *hdr, const uint8_t *payload,
                                   bool is_end) {
  if (hdr->payload_len == 0u && !is_end) {
    slot->poisoned = true;
    return false;
  }
  if (hdr->payload_len == 0u || bit_get(slot, hdr->frag_idx)) {
    return false; /* in-flight duplicates are idempotent */
  }
  if ((size_t)hdr->payload_len > ctx->cap - slot->bytes) {
    slot->poisoned = true;
    return false;
  }

  if (hdr->frag_idx != slot->next_expected_idx) {
    slot->in_order = false;
  } else {
    slot->next_expected_idx++;
  }
  memcpy(slot->buf + slot->bytes, payload, hdr->payload_len);
  slot->arrive_off[hdr->frag_idx] = (uint32_t)slot->bytes;
  slot->frag_len[hdr->frag_idx] = hdr->payload_len;
  slot->bytes += hdr->payload_len;
  slot->n_have++;
  if (hdr->frag_idx > slot->max_idx) slot->max_idx = hdr->frag_idx;
  bit_set(slot, hdr->frag_idx);
  return true;
}

hml_status hml_reasm_feed_datagram(hml_reasm_ctx_t *ctx, const uint8_t *dg, size_t len) {
  if (!ctx || !dg) return HML_ERR_ARG;

  hml_frame_hdr hdr;
  const uint8_t *payload = NULL;
  hml_status st = hml_proto_frame_parse(dg, len, &hdr, &payload);
  if (st == HML_ERR_CRC) {
    ctx->st.crc_fail++;
    return st;
  }
  if (st != HML_OK) {
    ctx->st.proto_fail++;
    return st;
  }
  ctx->st.frags_recv++;

  if (hdr.frag_idx >= HML_MAX_FRAGS || hdr.frag_cnt > HML_MAX_FRAGS ||
      (hdr.frag_cnt != 0 && hdr.frag_idx >= hdr.frag_cnt)) {
    ctx->st.proto_fail++;
    return HML_ERR_PROTO;
  }

  const bool is_start = (hdr.flags & HML_FLAG_START) != 0u;
  const bool is_end = (hdr.flags & HML_FLAG_END) != 0u;
  /* Anchor each frame by seq - frag_idx so losing fragment 0 never merges
   * adjacent frames into a single corrupted window. */
  const uint32_t frag_base = hdr.seq - (uint32_t)hdr.frag_idx;

  hml_reasm_slot *slot = find_or_alloc_slot(ctx, hdr.stream_id);
  if (!slot) return HML_ERR_NOMEM;

  if (hdr.payload_len == 0u && is_end && !is_start) {
    handle_eof_flush(ctx, slot, &hdr, frag_base);
    return HML_OK;
  }
  if (handle_completed_or_reboot(ctx, slot, &hdr, frag_base, is_start)) {
    return HML_OK;
  }
  if (hdr.seq == 0u && hdr.frag_idx == 0u && is_start && hdr.ts_us != 0u) {
    slot->has_zero_ts = true;
    slot->zero_ts_us = hdr.ts_us;
  }

  if (slot->in_flight && hdr.seq != slot->seq_base + (uint32_t)hdr.frag_idx) {
    const int32_t delta = (int32_t)(frag_base - slot->seq_base);
    if (delta < 0) {
      return HML_OK; /* late duplicate from an older frame */
    }
    if (slot->pending) ctx->st.gaps++;
    ctx->st.frames_dropped++;
    slot_clear_frame(slot);
  }
  if (!slot->in_flight) slot_begin(slot, &hdr);

  if (hdr.frag_cnt != 0) {
    if ((slot->frag_cnt != 0 && hdr.frag_cnt != slot->frag_cnt) ||
        (slot->n_have > 0 && hdr.frag_cnt <= slot->max_idx)) {
      slot->poisoned = true;
    } else {
      slot->frag_cnt = hdr.frag_cnt;
    }
  }

  const bool added = stage_fragment_payload(ctx, slot, &hdr, payload, is_end);
  if (is_end) {
    if (slot->frag_cnt == 0) {
      if (slot->n_have > 0 && hdr.frag_idx < slot->max_idx) {
        slot->poisoned = true;
      } else {
        slot->frag_cnt = (uint16_t)(hdr.frag_idx + 1u);
      }
    } else if ((uint16_t)(hdr.frag_idx + 1u) != slot->frag_cnt) {
      slot->poisoned = true;
    }
    slot->final_hdr = hdr;
    slot_finish(ctx, slot);
  } else if ((added || slot->poisoned) && slot->pending) {
    slot_finish(ctx, slot); /* straggler completed or poisoned the pending frame */
  }
  return HML_OK;
}
