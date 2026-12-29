#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_sock.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_roce_priv.h"
#include "hml_udp_priv.h"
#include "ism43362.h"
#include "lsm6dsl_hts221.h"
#include "stm32l475_hal_min.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRIGGER_PORT   55102u
#define MAX_FRAG_BYTES HML_MAX_FRAG_PAYLOAD /* 1428 B */
#define MAX_BENCH_BUF  9216u

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Extern stats & mode hooks from hml_sock_ism43362.c */
extern void hml_sock_ism_set_srv_mode(bool on);
extern void hml_sock_ism_reset_stats(void);
extern void hml_sock_ism_get_stats(uint32_t *ok, uint32_t *retries, uint32_t *errs);

static uint32_t g_wifi_ip = 0u;
static char g_wifi_ip_str[20] = "0.0.0.0";
static char g_ism_ver[96] = "unknown";
static bool g_wifi_up = false;
static bool g_srv_up = false;
static uint8_t g_lsm_who = 0u;
static uint8_t g_hts_who = 0u;
static uint32_t g_last_peer_ip = 0u;
static uint16_t g_last_peer_port = 0u;

static uint8_t g_payload_buf[MAX_BENCH_BUF] __attribute__((aligned(4)));
static uint8_t g_raw_dgram[HML_MAX_FRAG_SIZE] __attribute__((aligned(4)));
static uint8_t g_trig_buf[256];
static char g_uart_line[192];
static size_t g_uart_len = 0u;

/* ---- Deterministic pattern & waveform generators ------------------------ */

static void fill_pattern(uint8_t *buf, size_t n, uint32_t seed) {
  for (size_t i = 0u; i < n; i++) {
    buf[i] = (uint8_t)((seed * 31u + i * 7u + 0x5Au) & 0xFFu);
  }
}

static void fill_sensor_waveform(float *samples, size_t count, uint32_t frame_no) {
  const bool is_anom = (frame_no % 10u) == 9u;
  const float k1 = (float)(2.0 * M_PI * 3.0) / (float)count;
  const float k2 = (float)(2.0 * M_PI * 25.0) / (float)count;
  for (size_t i = 0u; i < count; i++) {
    float v = sinf(k1 * (float)i);
    if (is_anom && i >= 85u && i < 128u) {
      v += 2.5f * sinf(k2 * (float)i);
    }
    samples[i] = v;
  }
}

/* ---- On-Silicon Cortex-M4F 80 MHz Microbenchmarks ----------------------- */

static void run_crc_bench(void) {
  static const uint8_t vec[9] = "123456789";
  uint16_t c16_vec = hml_crc16(vec, 9u);
  uint32_t c32_vec = hml_crc32_ieee(vec, 9u);
  uart_printf("CRC_VEC crc16=0x%04x(exp=0x29b1) crc32=0x%08lx(exp=0xcbf43926) icrc_seed=0x%08lx\n",
              (unsigned)c16_vec, (unsigned long)c32_vec, (unsigned long)HML_ROCE_ICRC_SEED);

  fill_pattern(g_payload_buf, 1428u, 1u);
  const size_t sizes[2] = { 1024u, 1428u };
  for (int si = 0; si < 2; si++) {
    size_t sz = sizes[si];
    const int iters = 200;

    volatile uint16_t sink16 = 0u;
    uint32_t t0 = stm32_dwt_cycles();
    for (int i = 0; i < iters; i++) sink16 ^= hml_crc16(g_payload_buf, sz);
    uint32_t cyc16 = (stm32_dwt_cycles() - t0) / (uint32_t)iters;
    float us16 = (float)cyc16 / 80.0f;

    volatile uint32_t sink32 = 0u;
    t0 = stm32_dwt_cycles();
    for (int i = 0; i < iters; i++) sink32 ^= hml_crc32_ieee(g_payload_buf, sz);
    uint32_t cyc32 = (stm32_dwt_cycles() - t0) / (uint32_t)iters;
    float us32 = (float)cyc32 / 80.0f;

    uint8_t hdr[HML_FRAME_HDR_SIZE];
    hml_frame_hdr fh = { 1u, 42u, 0u, 0u, 123456ull, HML_FLAG_START | HML_FLAG_END, (uint16_t)sz };
    t0 = stm32_dwt_cycles();
    for (int i = 0; i < iters; i++) hml_proto_frame_fill(&fh, hdr);
    uint32_t cyc_hdr = (stm32_dwt_cycles() - t0) / (uint32_t)iters;
    float us_hdr = (float)cyc_hdr / 80.0f;

    uart_printf(
        "CRC_BENCH sz=%u crc16=0x%04x crc16_cyc=%lu crc16_us=%.1f crc16_mbs=%.2f "
        "crc32=0x%08lx crc32_cyc=%lu crc32_us=%.1f crc32_mbs=%.2f hdr_cyc=%lu hdr_us=%.2f\n",
        (unsigned)sz, (unsigned)hml_crc16(g_payload_buf, sz), (unsigned long)cyc16,
        (double)us16, (double)((float)sz / us16), (unsigned long)hml_crc32_ieee(g_payload_buf, sz),
        (unsigned long)cyc32, (double)us32, (double)((float)sz / us32),
        (unsigned long)cyc_hdr, (double)us_hdr);
    (void)sink16;
    (void)sink32;
  }

  /* RoCEv2 full IBTA Annex A17 packet builder benchmark (1024 B payload, table-driven ICRC). */
  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = g_wifi_ip ? g_wifi_ip : 0xC0A86464u;
  w.dst_ip = 0xC0A8640Au;
  w.src_port = 4791u;
  w.udp_port = 4791u;
  w.ttl = 64u;
  w.pkey = 0xFFFFu;
  w.dest_qp = 0x1234u;
  w.psn = 0x100u;
  w.va = 0x100000ull;
  w.rkey = 0xDEADBEEFu;
  const int riters = 100;
  size_t pkt_len = 0u;
  uint32_t t0 = stm32_dwt_cycles();
  for (int i = 0; i < riters; i++) {
    pkt_len = hml_roce_build_datagram(g_raw_dgram, sizeof(g_raw_dgram), &w, g_payload_buf, 1024u);
  }
  uint32_t cyc_roce = (stm32_dwt_cycles() - t0) / (uint32_t)riters;
  float us_roce = (float)cyc_roce / 80.0f;
  uart_printf("CRC_ROCE payload=1024 pkt_len=%u cyc=%lu us=%.1f mbs=%.2f\n",
              (unsigned)pkt_len, (unsigned long)cyc_roce, (double)us_roce,
              (double)(1024.0f / us_roce));
}

/* ---- Streaming Modes (unmodified HML C11 core + transports) ------------- */

static void reopen_server(void) {
  if (g_wifi_up) {
    g_srv_up = ism_udp_server_start(TRIGGER_PORT);
  }
}

static void run_hml_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                           size_t frame_size, uint32_t sleep_ms, uint32_t delay_ms,
                           uint32_t frag_sleep_ms, bool sensor_mode, bool use_srv_tx) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 1024u;
  if (sensor_mode) frame_size = 1024u;
  hml_sock_ism_set_srv_mode(use_srv_tx && g_srv_up);
  if (!use_srv_tx && g_srv_up) {
    (void)ism_udp_server_stop();
    g_srv_up = false;
  }
  if (delay_ms > 0u) stm32_delay_ms(delay_ms);

  if (!sensor_mode) {
    fill_pattern(g_payload_buf, frame_size, 7u);
  }

  hml_xport_t xp = { .ops = hml_udp_ops(), .impl = NULL };
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_UDP;
  dest.ipv4 = peer_ip;
  dest.udp_port = peer_port;
  dest.frame_size = (uint32_t)frame_size;

  hml_sock_ism_reset_stats();
  hml_status st = xp.ops->open(&xp, &dest, 1u);
  if (st != HML_OK) {
    uart_printf("%s_DONE err_open=%d\n", sensor_mode ? "SENSOR" : "HML", (int)st);
    if (!use_srv_tx) reopen_server();
    return;
  }

  hml_stream_cfg scfg = { .stream_id = 1u, .max_frame_bytes = frame_size, .seq_start = 0u };
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xp);
  if (st != HML_OK) {
    xp.ops->close(&xp);
    uart_printf("%s_DONE err_stream=%d\n", sensor_mode ? "SENSOR" : "HML", (int)st);
    if (!use_srv_tx) reopen_server();
    return;
  }

  led2_set(true);
  uint32_t t0 = stm32_millis();
  uint32_t dgrams = 0u;
  uint64_t total_bytes = 0u;
  uint32_t send_errs = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    if (sensor_mode) {
      fill_sensor_waveform((float *)g_payload_buf, 256u, f);
    }
    size_t off = 0u;
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > MAX_FRAG_BYTES) chunk = MAX_FRAG_BYTES;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_size);
      st = hml_stream_send_frag(stream, g_payload_buf + off, chunk, first, last, stm32_micros());
      if (st == HML_OK) {
        dgrams++;
        total_bytes += chunk;
      } else {
        send_errs++;
      }
      off += chunk;
      if (!last && frag_sleep_ms > 0u) stm32_delay_ms(frag_sleep_ms);
    }
    if (sleep_ms > 0u && f + 1u < frames) stm32_delay_ms(sleep_ms);
  }

  uint32_t elapsed_ms = stm32_millis() - t0;
  if (elapsed_ms == 0u) elapsed_ms = 1u;
  size_t heap_used = stm32_heap_used();
  size_t heap_free = stm32_heap_free();

  (void)hml_stream_close(stream);
  led2_set(false);

  uint32_t ok = 0u, retries = 0u, io_errs = 0u;
  hml_sock_ism_get_stats(&ok, &retries, &io_errs);
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_ms / 1000.0f);

  uart_printf(
      "%s_DONE frames=%lu bytes=%lu dgrams=%lu ms=%lu goodput_kbs=%.2f "
      "retries=%lu err=%lu heap_used=%u heap_free=%u spi_hz=%lu\n",
      sensor_mode ? "SENSOR" : "HML", (unsigned long)frames, (unsigned long)total_bytes,
      (unsigned long)dgrams, (unsigned long)elapsed_ms, (double)goodput_kbs,
      (unsigned long)retries, (unsigned long)(send_errs + io_errs),
      (unsigned)heap_used, (unsigned)heap_free, (unsigned long)spi3_get_hz());

  if (!use_srv_tx) reopen_server();
}

static void run_raw_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                           size_t frame_size, uint32_t sleep_ms, uint32_t delay_ms,
                           uint32_t frag_sleep_ms) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 1024u;
  hml_sock_ism_set_srv_mode(g_srv_up);
  if (delay_ms > 0u) stm32_delay_ms(delay_ms);

  fill_pattern(g_payload_buf, frame_size, 7u);
  hml_sock_t *sock = NULL;
  hml_sock_ism_reset_stats();
  if (hml_sock_udp_create(&sock, 0u, 0u, false) != HML_OK ||
      hml_sock_set_dest(sock, peer_ip, peer_port) != HML_OK) {
    if (sock) hml_sock_close(sock);
    uart_printf("RAW_DONE err_open=1\n");
    return;
  }

  led2_set(true);
  uint32_t t0 = stm32_millis();
  uint32_t dgrams = 0u;
  uint64_t total_bytes = 0u;
  uint32_t send_errs = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    size_t off = 0u;
    uint32_t fidx = 0u;
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > MAX_FRAG_BYTES) chunk = MAX_FRAG_BYTES;
      hml_put_be32(g_raw_dgram + 0, f);
      hml_put_be32(g_raw_dgram + 4, fidx);
      memcpy(g_raw_dgram + 8, g_payload_buf + off, chunk);
      size_t dg_len = 8u + chunk;
      if (hml_sock_send(sock, g_raw_dgram, dg_len) == HML_OK) {
        dgrams++;
        total_bytes += dg_len;
      } else {
        send_errs++;
      }
      off += chunk;
      fidx++;
      if (off < frame_size && frag_sleep_ms > 0u) stm32_delay_ms(frag_sleep_ms);
    }
    if (sleep_ms > 0u && f + 1u < frames) stm32_delay_ms(sleep_ms);
  }

  uint32_t elapsed_ms = stm32_millis() - t0;
  if (elapsed_ms == 0u) elapsed_ms = 1u;
  hml_sock_close(sock);
  led2_set(false);

  uint32_t ok = 0u, retries = 0u, io_errs = 0u;
  hml_sock_ism_get_stats(&ok, &retries, &io_errs);
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_ms / 1000.0f);

  uart_printf(
      "RAW_DONE frames=%lu bytes=%lu dgrams=%lu ms=%lu goodput_kbs=%.2f "
      "retries=%lu err=%lu heap_used=%u heap_free=%u spi_hz=%lu\n",
      (unsigned long)frames, (unsigned long)total_bytes, (unsigned long)dgrams,
      (unsigned long)elapsed_ms, (double)goodput_kbs, (unsigned long)retries,
      (unsigned long)(send_errs + io_errs), (unsigned)stm32_heap_used(),
      (unsigned)stm32_heap_free(), (unsigned long)spi3_get_hz());
}

static void run_roce_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                            size_t frame_size, size_t pmtu, uint32_t sleep_ms,
                            uint32_t delay_ms, uint32_t frag_sleep_ms) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 2501u;
  if (pmtu < 64u || pmtu > HML_ROCE_MAX_PAYLOAD) pmtu = 1024u;
  hml_sock_ism_set_srv_mode(g_srv_up);
  if (delay_ms > 0u) stm32_delay_ms(delay_ms);

  fill_pattern(g_payload_buf, frame_size, 0x33u);

  hml_xport_t xp = { .ops = hml_rocev2_ops(), .impl = NULL };
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  dest.ipv4 = peer_ip;
  /* In P5=1 mode ISM43362 already latched the outer NAT port, so write the
   * standard inner RoCEv2 demux port (14791) expected by hml_host_roce. */
  dest.udp_port = 14791u;
  dest.qp = 0x1234u;
  dest.psn = 0x100u;
  dest.rkey = 0xDEADBEEFu;
  dest.remote_addr = 0x100000ull;
  dest.frame_size = (uint32_t)frame_size;
  dest.hop_limit = 64u;

  hml_sock_ism_reset_stats();
  hml_status st = xp.ops->open(&xp, &dest, 1u);
  if (st != HML_OK) {
    uart_printf("ROCE_DONE err_open=%d\n", (int)st);
    return;
  }
  (void)hml_roce_set_pmtu(&xp, pmtu);
  (void)hml_roce_set_imm_mode(&xp, true, 0u);
  (void)hml_roce_set_meta_mode(&xp, true);
  (void)hml_roce_set_wire_mode(&xp, HML_ROCE_WIRE_ENCAP_UDP, g_wifi_ip, 4791u);

  hml_stream_cfg scfg = { .stream_id = 1u, .max_frame_bytes = frame_size, .seq_start = 0u };
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xp);
  if (st != HML_OK) {
    xp.ops->close(&xp);
    uart_printf("ROCE_DONE err_stream=%d\n", (int)st);
    return;
  }

  led2_set(true);
  uint32_t t0 = stm32_millis();
  uint64_t total_bytes = 0u;
  uint32_t send_errs = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    size_t off = 0u;
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > pmtu) chunk = pmtu;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_size);
      st = hml_stream_send_frag(stream, g_payload_buf + off, chunk, first, last, stm32_micros());
      if (st == HML_OK) {
        total_bytes += chunk;
      } else {
        send_errs++;
      }
      off += chunk;
      if (!last && frag_sleep_ms > 0u) stm32_delay_ms(frag_sleep_ms);
    }
    if (sleep_ms > 0u && f + 1u < frames) stm32_delay_ms(sleep_ms);
  }

  uint32_t elapsed_ms = stm32_millis() - t0;
  if (elapsed_ms == 0u) elapsed_ms = 1u;
  size_t heap_used = stm32_heap_used();
  size_t heap_free = stm32_heap_free();

  (void)hml_stream_close(stream);
  led2_set(false);

  uint32_t ok = 0u, retries = 0u, io_errs = 0u;
  hml_sock_ism_get_stats(&ok, &retries, &io_errs);
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_ms / 1000.0f);

  uart_printf(
      "ROCE_DONE frames=%lu bytes=%lu pkts=%lu ms=%lu goodput_kbs=%.2f "
      "retries=%lu err=%lu heap_used=%u heap_free=%u spi_hz=%lu\n",
      (unsigned long)frames, (unsigned long)total_bytes, (unsigned long)ok,
      (unsigned long)elapsed_ms, (double)goodput_kbs, (unsigned long)retries,
      (unsigned long)(send_errs + io_errs), (unsigned)heap_used, (unsigned)heap_free,
      (unsigned long)spi3_get_hz());
}

/* ---- Command Handlers (UART & UDP Trigger) ------------------------------ */

static void run_imu_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                           uint32_t samples_per_frame, uint32_t delay_ms) {
  if (samples_per_frame == 0u || samples_per_frame > 256u) samples_per_frame = 64u;
  size_t frame_size = (size_t)samples_per_frame * 6u * sizeof(float);
  if (frame_size > MAX_BENCH_BUF) {
    samples_per_frame = (uint32_t)(MAX_BENCH_BUF / (6u * sizeof(float)));
    frame_size = (size_t)samples_per_frame * 6u * sizeof(float);
  }
  hml_sock_ism_set_srv_mode(g_srv_up);
  if (delay_ms > 0u) stm32_delay_ms(delay_ms);

  hml_xport_t xp = { .ops = hml_udp_ops(), .impl = NULL };
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_UDP;
  dest.ipv4 = peer_ip;
  dest.udp_port = peer_port;
  dest.frame_size = (uint32_t)frame_size;

  hml_sock_ism_reset_stats();
  hml_status st = xp.ops->open(&xp, &dest, 1u);
  if (st != HML_OK) {
    uart_printf("IMU_DONE err_open=%d\n", (int)st);
    return;
  }

  hml_stream_cfg scfg = { .stream_id = 1u, .max_frame_bytes = frame_size, .seq_start = 0u };
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xp);
  if (st != HML_OK) {
    xp.ops->close(&xp);
    uart_printf("IMU_DONE err_stream=%d\n", (int)st);
    return;
  }

  led2_set(true);
  uint32_t t0 = stm32_millis();
  uint32_t dgrams = 0u;
  uint64_t total_bytes = 0u;
  uint32_t send_errs = 0u;
  uint32_t i2c_errs = 0u;
  float *dst = (float *)g_payload_buf;

  for (uint32_t f = 0u; f < frames; f++) {
    for (uint32_t s = 0u; s < samples_per_frame; s++) {
      if (!lsm6dsl_read_sample(dst + s * 6u)) {
        i2c_errs++;
      }
    }
    size_t off = 0u;
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > MAX_FRAG_BYTES) chunk = MAX_FRAG_BYTES;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_size);
      st = hml_stream_send_frag(stream, g_payload_buf + off, chunk, first, last, stm32_micros());
      if (st == HML_OK) {
        dgrams++;
        total_bytes += chunk;
      } else {
        send_errs++;
      }
      off += chunk;
    }
  }

  uint32_t elapsed_ms = stm32_millis() - t0;
  if (elapsed_ms == 0u) elapsed_ms = 1u;
  (void)hml_stream_close(stream);
  led2_set(false);

  float temp_c = 0.0f, rh_pct = 0.0f;
  (void)hts221_read(&temp_c, &rh_pct);
  uint32_t ok = 0u, retries = 0u, io_errs = 0u;
  hml_sock_ism_get_stats(&ok, &retries, &io_errs);
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_ms / 1000.0f);

  uart_printf(
      "IMU_DONE frames=%lu samples=%lu frame_bytes=%u bytes=%lu dgrams=%lu ms=%lu "
      "goodput_kbs=%.2f temp_c=%.2f rh_pct=%.2f retries=%lu err=%lu i2c_err=%lu\n",
      (unsigned long)frames, (unsigned long)samples_per_frame, (unsigned)frame_size,
      (unsigned long)total_bytes, (unsigned long)dgrams, (unsigned long)elapsed_ms,
      (double)goodput_kbs, (double)temp_c, (double)rh_pct, (unsigned long)retries,
      (unsigned long)(send_errs + io_errs), (unsigned long)i2c_errs);
}

static void handle_udp_cmd(const char *cmd, uint32_t peer_ip, uint16_t peer_port) {
  char ip_s[20];
  ism_ip_to_str(peer_ip, ip_s, sizeof(ip_s));
  if (peer_ip == 0u || peer_port == 0u) {
    uart_printf("TRIG_NO_PEER cmd=%s\n", cmd);
    return;
  }
  g_last_peer_ip = peer_ip;
  g_last_peer_port = peer_port;
  uart_printf("DEST %s %u\n", ip_s, (unsigned)peer_port);

  if (strcmp(cmd, "PING") == 0) {
    /* Reply directly via active P5=1 UDP server so source port stays 55102. */
    const char *pong = "PONG stm32l475";
    bool sent = ism_udp_send((const uint8_t *)pong, strlen(pong));
    uart_printf("PING_OK sent=%d\n", sent ? 1 : 0);
    return;
  }

  unsigned a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
  if (strncmp(cmd, "SENSOR:", 7) == 0) {
    int np = sscanf(cmd + 7, "%u:%u:%u", &a, &b, &c);
    if (np >= 2) {
      run_hml_stream(peer_ip, peer_port, a, 1024u, b, (np >= 3) ? c : 1200u, 0u, true, true);
    }
    return;
  }
  if (strncmp(cmd, "HML:", 4) == 0) {
    int np = sscanf(cmd + 4, "%u:%u:%u:%u:%u", &a, &b, &c, &d, &e);
    if (np >= 3) {
      run_hml_stream(peer_ip, peer_port, a, b, c, (np >= 4) ? d : 1200u, (np >= 5) ? e : 0u,
                     false, true);
    }
    return;
  }
  if (strncmp(cmd, "RAW:", 4) == 0) {
    int np = sscanf(cmd + 4, "%u:%u:%u:%u:%u", &a, &b, &c, &d, &e);
    if (np >= 3) {
      run_raw_stream(peer_ip, peer_port, a, b, c, (np >= 4) ? d : 1500u, (np >= 5) ? e : 0u);
    }
    return;
  }
  if (strncmp(cmd, "ROCE:", 5) == 0) {
    int np = sscanf(cmd + 5, "%u:%u:%u:%u:%u:%u", &a, &b, &c, &d, &e, &f);
    if (np >= 4) {
      run_roce_stream(peer_ip, peer_port, a, b, c, d, (np >= 5) ? e : 1500u, (np >= 6) ? f : 0u);
    }
    return;
  }
  if (strncmp(cmd, "IMU:", 4) == 0) {
    int np = sscanf(cmd + 4, "%u:%u:%u", &a, &b, &c);
    if (np >= 1) {
      run_imu_stream(peer_ip, peer_port, a, (np >= 2) ? b : 64u, (np >= 3) ? c : 1200u);
    }
    return;
  }
  uart_printf("TRIG_UNKNOWN %s\n", cmd);
}

static void handle_uart_cmd(char *line) {
  if (strcmp(line, "INFO") == 0) {
    uart_printf(
        "INFO board=B-L475E-IOT01A mcu=STM32L475VGT6 clk=%lu spi_hz=%lu "
        "wifi=%d ip=%s srv=%d ism_fw=%s heap_used=%u heap_free=%u\n",
        (unsigned long)STM32_SYSCLK_HZ, (unsigned long)spi3_get_hz(),
        g_wifi_up ? 1 : 0, g_wifi_ip_str, g_srv_up ? 1 : 0, g_ism_ver,
        (unsigned)stm32_heap_used(), (unsigned)stm32_heap_free());
    return;
  }
  if (strcmp(line, "CRC") == 0) {
    run_crc_bench();
    return;
  }
  if (strcmp(line, "IMU_TEST") == 0) {
    float temp_c = 0.0f, rh_pct = 0.0f;
    bool env_ok = hts221_read(&temp_c, &rh_pct);
    uart_printf("SENSORS lsm6dsl=0x%02x hts221=0x%02x env_ok=%d temp_c=%.2f rh_pct=%.2f\n",
                (unsigned)g_lsm_who, (unsigned)g_hts_who, env_ok ? 1 : 0,
                (double)temp_c, (double)rh_pct);
    for (int i = 0; i < 5; i++) {
      float s[6] = { 0 };
      if (lsm6dsl_read_sample(s)) {
        float amag = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
        uart_printf(
            "IMU_SAMPLE[%d] ax=%.4f ay=%.4f az=%.4f amag=%.4f gx=%.2f gy=%.2f gz=%.2f\n",
            i, (double)s[0], (double)s[1], (double)s[2], (double)amag,
            (double)s[3], (double)s[4], (double)s[5]);
      } else {
        uart_printf("IMU_SAMPLE[%d] ERR\n", i);
      }
      stm32_delay_ms(20u);
    }
    return;
  }
  if (strcmp(line, "REBOOT") == 0) {
    uart_puts("REBOOTING\n");
    stm32_delay_ms(50u);
    stm32_system_reset();
    return;
  }
  if (strncmp(line, "SPI ", 4) == 0) {
    unsigned br = (unsigned)strtoul(line + 4, NULL, 10);
    spi3_set_br(br);
    uart_printf("SPI_OK br=%lu hz=%lu\n", (unsigned long)spi3_get_br(),
                (unsigned long)spi3_get_hz());
    return;
  }
  if (strncmp(line, "AT ", 3) == 0) {
    char cmd[200];
    static char resp[512];
    snprintf(cmd, sizeof(cmd), "%s\r", line + 3);
    int n = ism_at(cmd, resp, sizeof(resp), 2000u);
    uart_printf("AT_LEN=%d ", n);
    for (int i = 0; i < n; i++) {
      uint8_t c = (uint8_t)resp[i];
      if (c == '\r') uart_puts("\\r");
      else if (c == '\n') uart_puts("\\n");
      else if (c >= 32u && c < 127u) uart_putc((char)c);
      else uart_printf("\\x%02x", (unsigned)c);
    }
    uart_putc('\n');
    return;
  }
  if (strncmp(line, "WIFI ", 5) == 0) {
    char *ssid = line + 5;
    char *tab = strchr(ssid, '\t');
    char *pass = "";
    if (tab) {
      *tab = '\0';
      pass = tab + 1;
    }
    uart_puts("WIFI_JOINING\n");
    if (ism_wifi_join(ssid, pass, &g_wifi_ip, g_wifi_ip_str, sizeof(g_wifi_ip_str))) {
      g_wifi_up = true;
      g_srv_up = ism_udp_server_start(TRIGGER_PORT);
      led1_set(true);
      uart_printf("WIFI_OK ip=%s srv=%d\n", g_wifi_ip_str, g_srv_up ? 1 : 0);
    } else {
      g_wifi_up = false;
      g_srv_up = false;
      uart_puts("WIFI_FAIL\n");
    }
    return;
  }
  if (strncmp(line, "DIRECT_HML ", 11) == 0) {
    char ip_s[24];
    unsigned port = 0, frames = 0, fsz = 0, sl = 0, fsl = 0;
    int np = sscanf(line + 11, "%23s %u %u %u %u %u", ip_s, &port, &frames, &fsz, &sl, &fsl);
    uint32_t ip = 0u;
    if (np >= 4 && ism_parse_ip(ip_s, &ip)) {
      run_hml_stream(ip, (uint16_t)port, frames, fsz, (np >= 5) ? sl : 0u, 0u,
                     (np >= 6) ? fsl : 0u, false, false);
    } else {
      uart_puts("DIRECT_HML_ERR\n");
    }
    return;
  }
  uart_printf("ERR_CMD %s\n", line);
}

int main(void) {
  (void)hml_udp_register();
  (void)hml_rocev2_register();

  stm32_delay_ms(50u);
  uart_printf("\nSTM32L475_HML_BOOT freq=%lu spi_hz=%lu\n",
              (unsigned long)STM32_SYSCLK_HZ, (unsigned long)spi3_get_hz());

  bool ism_ok = ism_reset(NULL, 0u);
  if (ism_ok) {
    (void)ism_get_version(g_ism_ver, sizeof(g_ism_ver));
    uart_printf("ISM_OK fw=%s\n", g_ism_ver);
  } else {
    uart_puts("ISM_FAIL\n");
  }
  g_lsm_who = lsm6dsl_init();
  g_hts_who = hts221_init();
  uart_printf("SENSORS lsm6dsl=0x%02x hts221=0x%02x\n",
              (unsigned)g_lsm_who, (unsigned)g_hts_who);
  uart_printf("STM32L475_HML_READY heap_used=%u heap_free=%u\n",
              (unsigned)stm32_heap_used(), (unsigned)stm32_heap_free());

  uint32_t last_poll_ms = 0u;
  while (1) {
    if (uart_readline_nb(g_uart_line, sizeof(g_uart_line), &g_uart_len)) {
      handle_uart_cmd(g_uart_line);
    }
    if (g_srv_up && (uint32_t)(stm32_millis() - last_poll_ms) >= 15u) {
      last_poll_ms = stm32_millis();
      uint32_t pip = 0u;
      uint16_t pport = 0u;
      int n = ism_udp_server_poll(g_trig_buf, sizeof(g_trig_buf), &pip, &pport);
      if (n > 0) {
        /* Trim trailing whitespace/newlines. */
        while (n > 0 && (g_trig_buf[n - 1] == '\r' || g_trig_buf[n - 1] == '\n' ||
                         g_trig_buf[n - 1] == ' ')) {
          g_trig_buf[--n] = '\0';
        }
        handle_udp_cmd((const char *)g_trig_buf, pip, pport);
      }
    }
  }
}
