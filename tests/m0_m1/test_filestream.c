/*
 * M0/M1 -- Regression tests for adapters/filestream (HMLF record reader/writer).
 *
 * Specifically pins variable-length record handling where a shorter record
 * follows a longer record (preventing buffer capacity/length confusion from
 * leaking stale trailing bytes from the previous record), chunked acquire,
 * peek accuracy, and --repeat rewind.
 */

#include "hml_filestream.h"
#include "hml_test_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void verify_pass(hml_sensor_t *s, const size_t *lens, const uint8_t *fills,
                        size_t n_recs, size_t chunk_cap) {
  uint8_t buf[2048];
  for (size_t i = 0; i < n_recs; i++) {
    size_t peeked = 0;
    CHECK_STATUS(hml_filestream_peek(s, &peeked), HML_OK);
    CHECK_EQ_U32(peeked, (uint32_t)lens[i]);

    /* Second peek while loaded must report the exact same length. */
    size_t peeked2 = 0;
    CHECK_STATUS(hml_filestream_peek(s, &peeked2), HML_OK);
    CHECK_EQ_U32(peeked2, (uint32_t)lens[i]);

    memset(buf, 0x55, sizeof(buf));
    size_t total = 0;
    while (total < peeked) {
      size_t want = peeked - total;
      if (chunk_cap > 0 && want > chunk_cap) want = chunk_cap;
      size_t got = 0;
      CHECK_STATUS(s->ops->acquire(s, buf + total, want, &got), HML_OK);
      CHECK(got > 0);
      total += got;
    }
    CHECK_EQ_U32(total, (uint32_t)lens[i]);
    CHECK_STATUS(s->ops->release(s), HML_OK);

    int mismatch = 0;
    for (size_t k = 0; k < lens[i]; k++) {
      if (buf[k] != fills[i]) {
        mismatch = 1;
        break;
      }
    }
    CHECK(mismatch == 0);
    /* Verify acquire did not write past the record's true length. */
    CHECK(buf[lens[i]] == 0x55u);
  }
}

int main(void) {
  const char *path = "/tmp/hml_test_filestream_varlen.hmlf";
  const size_t lens[4] = {1000u, 200u, 500u, 17u};
  const uint8_t fills[4] = {0xAAu, 0xBBu, 0xCCu, 0xDDu};

  /* 1. Write 4 variable-length records (shorter records following longer ones). */
  hml_fs_writer_t *w = NULL;
  CHECK_STATUS(hml_fs_writer_open(&w, path), HML_OK);
  CHECK(w != NULL);
  uint8_t tmp[1000];
  for (size_t i = 0; i < 4; i++) {
    memset(tmp, fills[i], lens[i]);
    uint16_t crc = 0;
    CHECK_STATUS(hml_fs_writer_add(w, tmp, lens[i], &crc), HML_OK);
  }
  uint64_t w_recs = 0, w_bytes = 0;
  uint16_t w_crc = 0;
  hml_fs_writer_stats(w, &w_recs, &w_bytes, &w_crc);
  CHECK_EQ_U32(w_recs, 4u);
  CHECK_EQ_U32(w_bytes, 1000u + 200u + 500u + 17u);
  CHECK_STATUS(hml_fs_writer_close(w), HML_OK);

  /* 2. Single-pass read with whole-record acquire + clean EOF. */
  {
    hml_fs_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.max_frame = 4096u;
    cfg.repeat = false;

    hml_sensor_t s;
    memset(&s, 0, sizeof(s));
    s.ops = hml_filestream_ops();
    CHECK_STATUS(s.ops->open(&s, &cfg), HML_OK);

    verify_pass(&s, lens, fills, 4u, 0u);

    size_t eof_len = 999u;
    CHECK_STATUS(hml_filestream_peek(&s, &eof_len), HML_OK);
    CHECK_EQ_U32(eof_len, 0u);

    hml_fs_stats st;
    hml_filestream_get_stats(&s, &st);
    CHECK_EQ_U32(st.records, 4u);
    CHECK_EQ_U32(st.bytes, 1000u + 200u + 500u + 17u);
    CHECK_EQ_U32(st.file_crc, w_crc);
    s.ops->close(&s);
  }

  /* 3. Chunked acquire (73-byte slices) across a --repeat rewind. */
  {
    hml_fs_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = path;
    cfg.max_frame = 4096u;
    cfg.repeat = true;

    hml_sensor_t s;
    memset(&s, 0, sizeof(s));
    s.ops = hml_filestream_ops();
    CHECK_STATUS(s.ops->open(&s, &cfg), HML_OK);

    verify_pass(&s, lens, fills, 4u, 73u);
    verify_pass(&s, lens, fills, 4u, 73u);

    hml_fs_stats st;
    hml_filestream_get_stats(&s, &st);
    CHECK_EQ_U32(st.records, 8u);
    CHECK_EQ_U32(st.rewinds, 1u);
    CHECK_EQ_U32(st.file_crc, w_crc);
    s.ops->close(&s);
  }

  /* 4. Failed open leaves NULL FILE*: peek/acquire/release must return HML_ERR_STATE (no SIGSEGV). */
  {
    hml_fs_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.path = "/tmp/hml_filestream_nonexistent_path_999999.hmlf";
    cfg.max_frame = 4096u;

    hml_sensor_t s;
    memset(&s, 0, sizeof(s));
    s.ops = hml_filestream_ops();
    CHECK_STATUS(s.ops->open(&s, &cfg), HML_ERR_IO);
    CHECK(hml_filestream_last_error(&s)[0] != '\0');

    size_t peeked = 123u;
    CHECK_STATUS(hml_filestream_peek(&s, &peeked), HML_ERR_STATE);
    CHECK_EQ_U32(peeked, 0u);
    CHECK_STATUS(s.ops->release(&s), HML_ERR_STATE);
    uint8_t dummy[8];
    size_t got = 123u;
    CHECK_STATUS(s.ops->acquire(&s, dummy, sizeof(dummy), &got), HML_ERR_STATE);
    CHECK_EQ_U32(got, 0u);
    s.ops->close(&s);
  }

  /* 5. Writer close must still fclose() on fflush() failure (e.g. /dev/full, no FD/FILE* leak). */
  {
    hml_fs_writer_t *fw = NULL;
    if (hml_fs_writer_open(&fw, "/dev/full") == HML_OK) {
      uint8_t payload[16] = {1};
      (void)hml_fs_writer_add(fw, payload, sizeof(payload), NULL);
      CHECK_STATUS(hml_fs_writer_close(fw), HML_ERR_IO);
    }
  }

  (void)remove(path);
  TEST_DONE();
}
