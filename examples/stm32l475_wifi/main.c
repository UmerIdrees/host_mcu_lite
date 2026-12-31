#include "hml/hml_crc.h"
#include "hml/hml_ctrl.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_sock.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_roce_priv.h"
#include "hml_udp_priv.h"
#include "ism43362.h"
#include "lsm6dsl_hts221.h"
#include "ota_crypto.h"
#include "ota_format.h"
#include <ota_keys.h>
#include "physical_ai_policy.h"
#include "stm32l4_flash.h"
#include "stm32l475_hal_min.h"

#ifndef APP_SLOT_ID
#define APP_SLOT_ID 0u
#endif
#ifndef APP_FW_VERSION
#define APP_FW_VERSION 1u
#endif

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

/* ---- Physical AI Hardware Control & Safety Guardrails ------------------- */
#define PAI_BLINK_MIN_MS  50u
#define PAI_BLINK_MAX_MS  5000u
#define PAI_TILT_MIN_DEG  3.0f
#define PAI_TILT_MAX_DEG  85.0f

typedef enum {
  LED_MODE_OFF = 0,
  LED_MODE_ON = 1,
  LED_MODE_BLINK = 2
} led2_mode_t;

static bool g_ld1_on = false;
static led2_mode_t g_ld2_mode = LED_MODE_OFF;
static uint32_t g_ld2_blink_ms = PAI_ALERT_BLINK_MS;
static bool g_ld2_phase = false;
static uint32_t g_ld2_last_ms = 0u;

static bool g_guard_enabled = (PAI_AUTO_GUARD_ENABLE != 0u);
static float g_guard_tilt_deg = PAI_TILT_THRESH_DEG;
static uint32_t g_guard_blink_ms = PAI_ALERT_BLINK_MS;
static bool g_guard_alert = false;
static float g_last_tilt_deg = 0.0f;
static float g_last_amag_g = 0.0f;
static float g_last_sample[6] = { 0 };

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static float clamp_f(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static const char *led2_mode_str(void) {
  switch (g_ld2_mode) {
    case LED_MODE_ON:    return "ON";
    case LED_MODE_BLINK: return "BLINK";
    default:             return "OFF";
  }
}

static void apply_led2_state(void) {
  if (g_ld2_mode == LED_MODE_ON) {
    g_ld2_phase = true;
    led2_set(true);
  } else if (g_ld2_mode == LED_MODE_OFF) {
    g_ld2_phase = false;
    led2_set(false);
  } else {
    led2_set(g_ld2_phase);
  }
}

static void tick_led2_blink(uint32_t now_ms) {
  if (g_ld2_mode != LED_MODE_BLINK) return;
  if ((uint32_t)(now_ms - g_ld2_last_ms) >= g_ld2_blink_ms) {
    g_ld2_last_ms = now_ms;
    g_ld2_phase = !g_ld2_phase;
    led2_set(g_ld2_phase);
  }
}

static bool sample_tilt(float *tilt_deg_out, float *amag_out) {
  if (g_lsm_who != 0x6Au) return false;
  if (!lsm6dsl_read_sample(g_last_sample)) return false;
  float ax = g_last_sample[0];
  float ay = g_last_sample[1];
  float az = g_last_sample[2];
  float amag = sqrtf(ax * ax + ay * ay + az * az);
  if (amag < 0.05f) return false;
  float cos_t = clamp_f(az / amag, -1.0f, 1.0f);
  float tilt = acosf(cos_t) * (180.0f / (float)M_PI);
  g_last_amag_g = amag;
  g_last_tilt_deg = tilt;
  if (tilt_deg_out) *tilt_deg_out = tilt;
  if (amag_out) *amag_out = amag;
  return true;
}

static void eval_tilt_guard(bool log_changes) {
  float tilt = 0.0f;
  if (!sample_tilt(&tilt, NULL)) return;
  if (!g_guard_enabled) return;

  bool alert = (tilt > g_guard_tilt_deg);
  bool changed = (alert != g_guard_alert);
  g_guard_alert = alert;
  if (alert) {
    g_ld2_blink_ms = g_guard_blink_ms;
    if (g_ld2_mode != LED_MODE_BLINK) {
      g_ld2_mode = LED_MODE_BLINK;
      g_ld2_phase = true;
      g_ld2_last_ms = stm32_millis();
      apply_led2_state();
    }
  } else {
    if (g_ld2_mode != LED_MODE_OFF) {
      g_ld2_mode = LED_MODE_OFF;
      apply_led2_state();
    }
  }
  if (log_changes && changed) {
    uart_printf("PAI_GUARD_EVENT alert=%d tilt=%.2f thresh=%.2f ld2=%s blink_ms=%lu\n",
                alert ? 1 : 0, (double)tilt, (double)g_guard_tilt_deg,
                led2_mode_str(), (unsigned long)g_ld2_blink_ms);
  }
}

static void format_act_status(char *reply, size_t cap) {
  uint16_t odr = 0u;
  uint8_t fs = 0u;
  uint8_t ctrl1 = 0u;
  if (g_lsm_who == 0x6Au) {
    (void)lsm6dsl_get_cfg(&odr, &fs, &ctrl1);
    (void)sample_tilt(NULL, NULL);
  }
  float temp_c = 0.0f, rh_pct = 0.0f;
  (void)hts221_read(&temp_c, &rh_pct);
  snprintf(reply, cap,
           "ACT_STATUS policy=%s odr=%u fs=%u ctrl1_xl=0x%02x "
           "ld1=%d ld2=%s blink_ms=%lu guard=%d thresh=%.1f alert=%d "
           "tilt=%.2f amag=%.4f temp=%.2f rh=%.2f",
           PAI_POLICY_NAME, (unsigned)odr, (unsigned)fs, (unsigned)ctrl1,
           g_ld1_on ? 1 : 0, led2_mode_str(), (unsigned long)g_ld2_blink_ms,
           g_guard_enabled ? 1 : 0, (double)g_guard_tilt_deg,
           g_guard_alert ? 1 : 0, (double)g_last_tilt_deg,
           (double)g_last_amag_g, (double)temp_c, (double)rh_pct);
}

static void handle_act_cmd(const char *cmd, char *reply, size_t cap) {
  if (strcmp(cmd, "ACT:STATUS") == 0) {
    format_act_status(reply, cap);
    return;
  }
  if (strncmp(cmd, "ACT:LED1:", 9) == 0) {
    unsigned v = 0u;
    if (sscanf(cmd + 9, "%u", &v) != 1 || v > 1u) {
      snprintf(reply, cap, "ACT_ERR bad_led1 cmd=%s", cmd);
      return;
    }
    g_ld1_on = (v != 0u);
    led1_set(g_ld1_on);
    snprintf(reply, cap, "ACT_OK ld1=%d", g_ld1_on ? 1 : 0);
    return;
  }
  if (strcmp(cmd, "ACT:LED2:OFF") == 0) {
    g_guard_enabled = false;
    g_guard_alert = false;
    g_ld2_mode = LED_MODE_OFF;
    apply_led2_state();
    snprintf(reply, cap, "ACT_OK ld2=OFF guard=0");
    return;
  }
  if (strcmp(cmd, "ACT:LED2:ON") == 0) {
    g_guard_enabled = false;
    g_guard_alert = false;
    g_ld2_mode = LED_MODE_ON;
    apply_led2_state();
    snprintf(reply, cap, "ACT_OK ld2=ON guard=0");
    return;
  }
  if (strncmp(cmd, "ACT:LED2:BLINK:", 15) == 0) {
    unsigned ms = 0u;
    if (sscanf(cmd + 15, "%u", &ms) != 1) {
      snprintf(reply, cap, "ACT_ERR bad_blink cmd=%s", cmd);
      return;
    }
    g_guard_enabled = false;
    g_ld2_blink_ms = clamp_u32(ms, PAI_BLINK_MIN_MS, PAI_BLINK_MAX_MS);
    g_ld2_mode = LED_MODE_BLINK;
    g_ld2_phase = true;
    g_ld2_last_ms = stm32_millis();
    apply_led2_state();
    snprintf(reply, cap, "ACT_OK ld2=BLINK blink_ms=%lu guard=0",
             (unsigned long)g_ld2_blink_ms);
    return;
  }
  if (strncmp(cmd, "ACT:IMU:", 8) == 0) {
    unsigned odr = 0u, fs = 0u;
    if (sscanf(cmd + 8, "%u:%u", &odr, &fs) != 2) {
      snprintf(reply, cap, "ACT_ERR bad_imu cmd=%s", cmd);
      return;
    }
    if (g_lsm_who != 0x6Au) {
      snprintf(reply, cap, "ACT_ERR imu_missing");
      return;
    }
    if (!lsm6dsl_configure((uint16_t)odr, (uint8_t)fs)) {
      snprintf(reply, cap, "ACT_ERR imu_rejected odr=%u fs=%u", odr, fs);
      return;
    }
    uint16_t rb_odr = 0u;
    uint8_t rb_fs = 0u, rb_ctrl1 = 0u;
    (void)lsm6dsl_get_cfg(&rb_odr, &rb_fs, &rb_ctrl1);
    snprintf(reply, cap, "ACT_OK imu_odr=%u imu_fs=%u ctrl1_xl=0x%02x",
             (unsigned)rb_odr, (unsigned)rb_fs, (unsigned)rb_ctrl1);
    return;
  }
  if (strncmp(cmd, "ACT:GUARD:", 10) == 0) {
    unsigned en = 0u, bms = 0u;
    float thresh = 0.0f;
    if (sscanf(cmd + 10, "%u:%f:%u", &en, &thresh, &bms) != 3) {
      snprintf(reply, cap, "ACT_ERR bad_guard cmd=%s", cmd);
      return;
    }
    g_guard_enabled = (en != 0u);
    g_guard_tilt_deg = clamp_f(thresh, PAI_TILT_MIN_DEG, PAI_TILT_MAX_DEG);
    g_guard_blink_ms = clamp_u32(bms, PAI_BLINK_MIN_MS, PAI_BLINK_MAX_MS);
    g_ld2_blink_ms = g_guard_blink_ms;
    if (!g_guard_enabled) {
      g_guard_alert = false;
      g_ld2_mode = LED_MODE_OFF;
      apply_led2_state();
    } else {
      eval_tilt_guard(false);
    }
    snprintf(reply, cap,
             "ACT_OK guard=%d thresh=%.1f blink_ms=%lu alert=%d tilt=%.2f ld2=%s",
             g_guard_enabled ? 1 : 0, (double)g_guard_tilt_deg,
             (unsigned long)g_guard_blink_ms, g_guard_alert ? 1 : 0,
             (double)g_last_tilt_deg, led2_mode_str());
    return;
  }
  snprintf(reply, cap, "ACT_ERR unknown cmd=%s", cmd);
}

static uint8_t g_payload_buf[MAX_BENCH_BUF] __attribute__((aligned(4)));
static uint8_t g_raw_dgram[HML_MAX_FRAG_SIZE] __attribute__((aligned(4)));
static uint8_t g_trig_buf[1504] __attribute__((aligned(4)));
static uint8_t g_ctrl_tx[544] __attribute__((aligned(4)));
static char g_uart_line[192];
static size_t g_uart_len = 0u;

/* ---- Authenticated HMLC Control & Wireless HML1 OTA State --------------- */
static uint32_t g_ctrl_last_seq = 0u;
static uint32_t g_auth_ok = 0u;
static uint32_t g_auth_fail = 0u;
static uint32_t g_replay_fail = 0u;
static uint32_t g_ota_sig_fail = 0u;

static bool     g_ota_active = false;
static uint32_t g_ota_target_slot = HML_SLOT_NONE;
static uint32_t g_ota_session_id = 0u;
static uint32_t g_ota_total_bytes = 0u;
static uint32_t g_ota_staged_bytes = 0u;
static uint32_t g_ota_chunks_rx = 0u;
static bool     g_pending_reboot = false;
static uint32_t g_reboot_at_ms = 0u;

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
  w.qp_type = 1u; /* RC mode by default */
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
  apply_led2_state();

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
  apply_led2_state();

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
  (void)hml_roce_set_qp_type(&xp, 1u); /* RC mode (0x0A / 0x0B) by default */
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
  apply_led2_state();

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
  apply_led2_state();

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

/* ---- Authenticated Binary HMLC Control & Wireless HML1 OTA -------------- */

static void send_hmlc_resp(uint8_t op, bool ok, const uint8_t *payload, uint16_t plen) {
  hml_ctrl_msg r;
  r.op = op;
  r.flags = (uint16_t)(HML_CTRL_FLAG_RESP | (ok ? HML_CTRL_FLAG_ACK : HML_CTRL_FLAG_ERR));
  r.payload = payload;
  r.payload_len = plen;
  uint16_t out_n = 0u;
  hml_ctrl_fill(&r, g_ctrl_tx, (uint16_t)sizeof(g_ctrl_tx), &out_n);
  if (out_n > 0u) {
    (void)ism_udp_send(g_ctrl_tx, out_n);
  }
}

static void send_hmlc_err(uint8_t op, uint8_t code) {
  send_hmlc_resp(op, false, &code, 1u);
}

static uint32_t reg_read(uint32_t addr, bool *ok) {
  *ok = true;
  switch (addr) {
    case HML_REG_LD1:
      return g_ld1_on ? 1u : 0u;
    case HML_REG_LD2_MODE:
      return (uint32_t)g_ld2_mode;
    case HML_REG_LD2_BLINK_MS:
      return g_ld2_blink_ms;
    case HML_REG_IMU_CFG: {
      uint16_t odr = 0u;
      uint8_t fs = 0u, ctrl1 = 0u;
      if (g_lsm_who == 0x6Au) (void)lsm6dsl_get_cfg(&odr, &fs, &ctrl1);
      return ((uint32_t)odr << 16) | (uint32_t)fs;
    }
    case HML_REG_IMU_CTRL1_XL: {
      uint16_t odr = 0u;
      uint8_t fs = 0u, ctrl1 = 0u;
      if (g_lsm_who != 0x6Au || !lsm6dsl_get_cfg(&odr, &fs, &ctrl1)) {
        *ok = false;
        return 0u;
      }
      return (uint32_t)ctrl1;
    }
    case HML_REG_GUARD_CFG: {
      uint32_t en = g_guard_enabled ? 1u : 0u;
      uint32_t tx10 = (uint32_t)(g_guard_tilt_deg * 10.0f) & 0x7FFFu;
      uint32_t bms = g_guard_blink_ms & 0xFFFFu;
      return (en << 31) | (tx10 << 16) | bms;
    }
    case HML_REG_LIVE_TILT_X100:
      (void)sample_tilt(NULL, NULL);
      return (uint32_t)(g_last_tilt_deg * 100.0f);
    case HML_REG_LIVE_AMAG_X1000:
      (void)sample_tilt(NULL, NULL);
      return (uint32_t)(g_last_amag_g * 1000.0f);
    case HML_REG_TEMP_RH: {
      float tc = 0.0f, rh = 0.0f;
      (void)hts221_read(&tc, &rh);
      int16_t tx = (int16_t)(tc * 100.0f);
      uint16_t rx = (uint16_t)(rh * 100.0f);
      return ((uint32_t)(uint16_t)tx << 16) | (uint32_t)rx;
    }
    case HML_REG_AUTH_STATS:
      return ((g_auth_ok & 0xFFFu) << 20) |
             ((g_auth_fail & 0x3FFu) << 10) |
             (g_replay_fail & 0x3FFu);
    case HML_REG_OTA_INFO: {
      hml_ota_state_t st;
      (void)ota_state_load(&st);
      uint32_t slot = APP_SLOT_ID ? (uint32_t)APP_SLOT_ID : st.active_slot;
      return ((slot & 0xFu) << 28) |
             ((st.confirmed & 0xFu) << 24) |
             ((st.rollback_count & 0xFFu) << 16) |
             (APP_FW_VERSION & 0xFFFFu);
    }
    case HML_REG_OTA_SIG_FAILS:
      return g_ota_sig_fail;
    case HML_REG_OTA_STAGED:
      return g_ota_staged_bytes;
    default:
      *ok = false;
      return 0u;
  }
}

static uint32_t reg_poke(uint32_t addr, uint32_t val, uint8_t *err_out) {
  *err_out = 0u;
  switch (addr) {
    case HML_REG_LD1:
      g_ld1_on = (val != 0u);
      led1_set(g_ld1_on);
      return g_ld1_on ? 1u : 0u;
    case HML_REG_LD2_MODE:
      if (val > 2u) { *err_out = HML_CTRL_ERR_STATE; return 0u; }
      g_guard_enabled = false;
      g_ld2_mode = (led2_mode_t)val;
      if (g_ld2_mode == LED_MODE_BLINK) {
        g_ld2_phase = true;
        g_ld2_last_ms = stm32_millis();
      }
      apply_led2_state();
      return (uint32_t)g_ld2_mode;
    case HML_REG_LD2_BLINK_MS:
      g_ld2_blink_ms = clamp_u32(val, PAI_BLINK_MIN_MS, PAI_BLINK_MAX_MS);
      return g_ld2_blink_ms;
    case HML_REG_IMU_CFG: {
      uint16_t odr = (uint16_t)(val >> 16);
      uint8_t fs = (uint8_t)(val & 0xFFu);
      if (g_lsm_who != 0x6Au || !lsm6dsl_configure(odr, fs)) {
        *err_out = HML_CTRL_ERR_STATE;
        return 0u;
      }
      uint16_t rb_odr = 0u;
      uint8_t rb_fs = 0u, rb_ctrl1 = 0u;
      (void)lsm6dsl_get_cfg(&rb_odr, &rb_fs, &rb_ctrl1);
      uart_printf("HMLC_IMU odr=%u fs=%u ctrl1_xl=0x%02x\n",
                  (unsigned)rb_odr, (unsigned)rb_fs, (unsigned)rb_ctrl1);
      return (uint32_t)rb_ctrl1;
    }
    case HML_REG_GUARD_CFG:
      g_guard_enabled = ((val >> 31) != 0u);
      g_guard_tilt_deg = clamp_f((float)((val >> 16) & 0x7FFFu) / 10.0f,
                                 PAI_TILT_MIN_DEG, PAI_TILT_MAX_DEG);
      g_guard_blink_ms = clamp_u32(val & 0xFFFFu, PAI_BLINK_MIN_MS, PAI_BLINK_MAX_MS);
      g_ld2_blink_ms = g_guard_blink_ms;
      if (!g_guard_enabled) {
        g_guard_alert = false;
      } else {
        eval_tilt_guard(false);
      }
      return val;
    case HML_REG_OTA_BEGIN: {
      if (APP_SLOT_ID != HML_SLOT_A && APP_SLOT_ID != HML_SLOT_B) {
        *err_out = HML_CTRL_ERR_STATE;
        return 0u;
      }
      uint32_t total = val;
      if (total < (HML_SLOT_HDR_SIZE + 256u) ||
          total > (HML_SLOT_HDR_SIZE + HML_SLOT_MAX_IMG)) {
        *err_out = HML_CTRL_ERR_STATE;
        return 0u;
      }
      uint32_t target = ota_other_slot((uint32_t)APP_SLOT_ID);
      uint32_t base = ota_slot_base(target);
      uint32_t end = ota_slot_end(target);
      uart_printf("OTA_BEGIN target=%c bytes=%lu\n",
                  target == HML_SLOT_A ? 'A' : 'B', (unsigned long)total);
      if (!stm32_flash_erase_range(base, total, base, end)) {
        uart_printf("OTA_BEGIN_FAIL target=%c sr=0x%08lx\n",
                    target == HML_SLOT_A ? 'A' : 'B',
                    (unsigned long)stm32_flash_last_err());
        *err_out = HML_CTRL_ERR_FLASH;
        return 0u;
      }
      uart_printf("OTA_BEGIN_OK target=%c sr=0x%08lx\n",
                  target == HML_SLOT_A ? 'A' : 'B',
                  (unsigned long)stm32_flash_last_err());
      g_ota_active = true;
      g_ota_target_slot = target;
      g_ota_session_id++;
      if (g_ota_session_id == 0u) g_ota_session_id = 1u;
      g_ota_total_bytes = total;
      g_ota_staged_bytes = 0u;
      g_ota_chunks_rx = 0u;
      return (g_ota_session_id << 16) | target;
    }
    case HML_REG_OTA_COMMIT: {
      if (!g_ota_active || g_ota_staged_bytes < g_ota_total_bytes) {
        *err_out = HML_CTRL_ERR_STATE;
        return 0u;
      }
      hml_ota_hdr_t hdr;
      if (!ota_verify_slot(g_ota_target_slot, HML_OTA_ED25519_PUBKEY, &hdr)) {
        g_ota_sig_fail++;
        g_ota_active = false;
        uart_printf("OTA_REJECT_SIG slot=%c fails=%lu\n",
                    g_ota_target_slot == HML_SLOT_A ? 'A' : 'B',
                    (unsigned long)g_ota_sig_fail);
        *err_out = HML_CTRL_ERR_BADSIG;
        return 0u;
      }
      hml_ota_state_t st;
      (void)ota_state_load(&st);
      st.seq += 1u;
      st.active_slot = (uint32_t)APP_SLOT_ID;
      st.pending_slot = g_ota_target_slot;
      st.trial_boots = 0u;
      st.confirmed = 0u;
      if (!ota_state_save(&st)) {
        *err_out = HML_CTRL_ERR_FLASH;
        return 0u;
      }
      g_ota_active = false;
      uart_printf("OTA_COMMIT_OK slot=%c ver=%lu policy=%s chunks=%lu\n",
                  g_ota_target_slot == HML_SLOT_A ? 'A' : 'B',
                  (unsigned long)hdr.fw_version, hdr.policy_name,
                  (unsigned long)g_ota_chunks_rx);
      return (g_ota_target_slot << 16) | (hdr.fw_version & 0xFFFFu);
    }
    case HML_REG_OTA_REBOOT:
      if (val != HML_OTA_REBOOT_MAGIC) {
        *err_out = HML_CTRL_ERR_STATE;
        return 0u;
      }
      g_pending_reboot = true;
      g_reboot_at_ms = stm32_millis() + 120u;
      uart_puts("OTA_REBOOT_SCHEDULED\n");
      return 1u;
    default:
      *err_out = HML_CTRL_ERR_STATE;
      return 0u;
  }
}

static void handle_hml_ctrl_dgram(const uint8_t *buf, size_t len, uint32_t pip, uint16_t pport) {
  hml_ctrl_msg m;
  const uint8_t *pl = NULL;
  if (hml_ctrl_parse(buf, len, &m, &pl) != HML_OK) {
    g_auth_fail++;
    return;
  }
  if ((m.flags & HML_CTRL_FLAG_RESP) != 0u || (m.flags & HML_CTRL_FLAG_REQ) == 0u) {
    return;
  }
  (void)pip;
  (void)pport;

  /* Require HMAC-SHA256 authentication + monotonic replay protection. */
  if ((m.flags & HML_CTRL_FLAG_AUTH) == 0u || m.payload_len < HML_CTRL_AUTH_OVH) {
    g_auth_fail++;
    uart_printf("HMLC_REJECT no_auth op=0x%02x fails=%lu\n",
                (unsigned)m.op, (unsigned long)g_auth_fail);
    send_hmlc_err(m.op, HML_CTRL_ERR_NOAUTH);
    return;
  }

  size_t inner_len = (size_t)m.payload_len - HML_CTRL_AUTH_OVH;
  const uint8_t *seq_ptr = pl;
  const uint8_t *inner = pl + HML_CTRL_AUTH_SEQ;
  const uint8_t *tag = inner + inner_len;

  /* Compute HMAC-SHA256 over [hdr 12B || seq 4B || inner]. */
  uint8_t mac_in[12u + HML_CTRL_AUTH_SEQ + HML_CTRL_MAX_PAYLOAD];
  memcpy(mac_in, buf, 12u);
  memcpy(mac_in + 12u, seq_ptr, HML_CTRL_AUTH_SEQ + inner_len);
  uint8_t mac[32];
  ota_hmac_sha256(HML_CTRL_PSK, sizeof(HML_CTRL_PSK),
                  mac_in, 12u + HML_CTRL_AUTH_SEQ + inner_len, mac);
  if (!ota_ct_memeq(mac, tag, HML_CTRL_AUTH_TAG)) {
    g_auth_fail++;
    uart_printf("HMLC_REJECT bad_mac op=0x%02x fails=%lu\n",
                (unsigned)m.op, (unsigned long)g_auth_fail);
    send_hmlc_err(m.op, HML_CTRL_ERR_BADMAC);
    return;
  }

  uint32_t seq = hml_get_be32(seq_ptr);
  if (seq <= g_ctrl_last_seq) {
    g_replay_fail++;
    uart_printf("HMLC_REJECT replay seq=%lu last=%lu replays=%lu\n",
                (unsigned long)seq, (unsigned long)g_ctrl_last_seq,
                (unsigned long)g_replay_fail);
    send_hmlc_err(m.op, HML_CTRL_ERR_REPLAY);
    return;
  }
  g_ctrl_last_seq = seq;
  g_auth_ok++;

  uint8_t resp[16];
  switch (m.op) {
    case HML_OP_PING:
      send_hmlc_resp(HML_OP_PING, true, inner, (uint16_t)inner_len);
      break;
    case HML_OP_GET_CAPS:
      hml_put_be32(resp + 0, 0x4C343735u); /* "L475" */
      hml_put_be32(resp + 4, 0x00000007u); /* UDP + CTRL_AUTH + SIGNED_OTA */
      hml_put_be32(resp + 8, (uint32_t)APP_FW_VERSION);
      send_hmlc_resp(HML_OP_GET_CAPS, true, resp, 12u);
      break;
    case HML_OP_STATUS: {
      uint8_t st = g_guard_alert ? 1u : 0u;
      send_hmlc_resp(HML_OP_STATUS, true, &st, 1u);
      break;
    }
    case HML_OP_READBACK: {
      if (inner_len != 4u) {
        send_hmlc_err(HML_OP_READBACK, (uint8_t)HML_ERR_PROTO);
        break;
      }
      uint32_t addr = hml_get_be32(inner);
      bool ok = false;
      uint32_t val = reg_read(addr, &ok);
      if (!ok) {
        send_hmlc_err(HML_OP_READBACK, HML_CTRL_ERR_STATE);
        break;
      }
      hml_put_be32(resp + 0, addr);
      hml_put_be32(resp + 4, val);
      send_hmlc_resp(HML_OP_READBACK, true, resp, 8u);
      break;
    }
    case HML_OP_POKE: {
      if (inner_len != 8u) {
        send_hmlc_err(HML_OP_POKE, (uint8_t)HML_ERR_PROTO);
        break;
      }
      uint32_t addr = hml_get_be32(inner);
      uint32_t val = hml_get_be32(inner + 4);
      uint8_t ecode = 0u;
      uint32_t rval = reg_poke(addr, val, &ecode);
      if (ecode != 0u) {
        send_hmlc_err(HML_OP_POKE, ecode);
        break;
      }
      hml_put_be32(resp + 0, addr);
      hml_put_be32(resp + 4, rval);
      send_hmlc_resp(HML_OP_POKE, true, resp, 8u);
      break;
    }
    default:
      send_hmlc_err(HML_OP_ERROR, (uint8_t)HML_ERR_NOTSUP);
      break;
  }
}

static void handle_hml_ota_dgram(const uint8_t *buf, size_t len) {
  hml_frame_hdr fh;
  const uint8_t *pl = NULL;
  if (hml_proto_frame_parse(buf, len, &fh, &pl) != HML_OK) return;
  if (fh.stream_id != HML_OTA_STREAM_ID) return;
  if (!g_ota_active || fh.payload_len < 8u) {
    send_hmlc_err(HML_OP_POKE, HML_CTRL_ERR_STATE);
    return;
  }
  /* Verify HML1 trailing payload CRC-16. */
  uint16_t want_crc = hml_get_be16(pl + fh.payload_len);
  if (hml_crc16(pl, fh.payload_len) != want_crc) {
    send_hmlc_err(HML_OP_POKE, (uint8_t)HML_ERR_CRC);
    return;
  }

  uint32_t sid = hml_get_be32(pl + 0);
  uint32_t off = hml_get_be32(pl + 4);
  const uint8_t *chunk = pl + 8;
  size_t clen = (size_t)fh.payload_len - 8u;

  if (sid != g_ota_session_id || (off & 7u) != 0u ||
      off >= g_ota_total_bytes || clen > (size_t)(g_ota_total_bytes - off)) {
    send_hmlc_err(HML_OP_POKE, HML_CTRL_ERR_STATE);
    return;
  }
  uint32_t base = ota_slot_base(g_ota_target_slot);
  uint32_t end = ota_slot_end(g_ota_target_slot);
  /* Idempotent retry: if this exact chunk is already staged in Flash, re-ACK without re-writing. */
  if (off + (uint32_t)clen <= g_ota_staged_bytes &&
      memcmp((const void *)(base + off), chunk, clen) == 0) {
    uint8_t resp[8];
    hml_put_be32(resp + 0, off);
    hml_put_be32(resp + 4, g_ota_staged_bytes);
    send_hmlc_resp(HML_OP_POKE, true, resp, 8u);
    return;
  }
  if (!stm32_flash_write64(base + off, chunk, clen, base, end)) {
    send_hmlc_err(HML_OP_POKE, HML_CTRL_ERR_FLASH);
    return;
  }
  if (off + (uint32_t)clen > g_ota_staged_bytes) {
    g_ota_staged_bytes = off + (uint32_t)clen;
  }
  g_ota_chunks_rx++;

  uint8_t resp[8];
  hml_put_be32(resp + 0, off);
  hml_put_be32(resp + 4, g_ota_staged_bytes);
  send_hmlc_resp(HML_OP_POKE, true, resp, 8u);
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

  if (strncmp(cmd, "ACT:", 4) == 0) {
    char reply[256];
    handle_act_cmd(cmd, reply, sizeof(reply));
    bool sent = ism_udp_send((const uint8_t *)reply, strlen(reply));
    uart_printf("%s sent=%d\n", reply, sent ? 1 : 0);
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
  if (strncmp(line, "ACT:", 4) == 0) {
    char reply[256];
    handle_act_cmd(line, reply, sizeof(reply));
    uart_printf("%s\n", reply);
    return;
  }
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
      g_ld1_on = true;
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

  /* Apply compiled-in Physical AI policy with immutable safety guardrails. */
  g_guard_enabled = (PAI_AUTO_GUARD_ENABLE != 0u);
  g_guard_tilt_deg = clamp_f(PAI_TILT_THRESH_DEG, PAI_TILT_MIN_DEG, PAI_TILT_MAX_DEG);
  g_guard_blink_ms = clamp_u32(PAI_ALERT_BLINK_MS, PAI_BLINK_MIN_MS, PAI_BLINK_MAX_MS);
  g_ld2_blink_ms = g_guard_blink_ms;
  g_ld1_on = (PAI_LD1_DEFAULT != 0u);
  led1_set(g_ld1_on);
  uint16_t boot_odr = 0u;
  uint8_t boot_fs = 0u, boot_ctrl1 = 0u;
  if (g_lsm_who == 0x6Au) {
    (void)lsm6dsl_configure(PAI_IMU_ODR_HZ, PAI_IMU_FS_G);
    (void)lsm6dsl_get_cfg(&boot_odr, &boot_fs, &boot_ctrl1);
    eval_tilt_guard(false);
  }
  /* Auto-confirm trial OTA boot once hardware init passes (or hang if fault-inject). */
#if (APP_SLOT_ID == HML_SLOT_A) || (APP_SLOT_ID == HML_SLOT_B)
  {
    hml_ota_state_t ost;
    (void)ota_state_load(&ost);
    if (ost.pending_slot == (uint32_t)APP_SLOT_ID && ost.confirmed == 0u) {
#ifdef PAI_FAULT_INJECT_HANG
      uart_printf("PAI_FAULT_INJECT hanging slot=%c before confirm (IWDG rollback expected)\n",
                  APP_SLOT_ID == HML_SLOT_A ? 'A' : 'B');
      while (1) {
        /* Intentionally do NOT kick IWDG -> hardware resets in ~8 s -> rollback! */
      }
#else
      if (g_lsm_who == 0x6Au) {
        ost.seq += 1u;
        ost.active_slot = (uint32_t)APP_SLOT_ID;
        ost.pending_slot = HML_SLOT_NONE;
        ost.trial_boots = 0u;
        ost.confirmed = 1u;
        (void)ota_state_save(&ost);
        uart_printf("OTA_CONFIRMED slot=%c ver=%lu rollbacks=%lu\n",
                    APP_SLOT_ID == HML_SLOT_A ? 'A' : 'B',
                    (unsigned long)APP_FW_VERSION,
                    (unsigned long)ost.rollback_count);
      }
#endif
    }
  }
#endif

  uart_printf(
      "PAI_POLICY name=%s slot=%u ver=%lu odr=%u fs=%u ctrl1_xl=0x%02x thresh=%.1f blink_ms=%lu "
      "guard=%d ld1=%d ld2=%s alert=%d tilt=%.2f\n",
      PAI_POLICY_NAME, (unsigned)APP_SLOT_ID, (unsigned long)APP_FW_VERSION,
      (unsigned)boot_odr, (unsigned)boot_fs, (unsigned)boot_ctrl1,
      (double)g_guard_tilt_deg, (unsigned long)g_guard_blink_ms,
      g_guard_enabled ? 1 : 0, g_ld1_on ? 1 : 0, led2_mode_str(),
      g_guard_alert ? 1 : 0, (double)g_last_tilt_deg);

  uart_printf("STM32L475_HML_READY heap_used=%u heap_free=%u\n",
              (unsigned)stm32_heap_used(), (unsigned)stm32_heap_free());

  uint32_t last_poll_ms = 0u;
  uint32_t last_guard_ms = 0u;
  while (1) {
    stm32_iwdg_kick();
    uint32_t now_ms = stm32_millis();
    if (g_pending_reboot && (int32_t)(now_ms - g_reboot_at_ms) >= 0) {
      stm32_system_reset();
    }
    tick_led2_blink(now_ms);
    if (uart_readline_nb(g_uart_line, sizeof(g_uart_line), &g_uart_len)) {
      handle_uart_cmd(g_uart_line);
    }
    if (g_lsm_who == 0x6Au && (uint32_t)(now_ms - last_guard_ms) >= 250u) {
      last_guard_ms = now_ms;
      if (g_guard_enabled) {
        eval_tilt_guard(true);
      }
    }
    if (g_srv_up && (uint32_t)(now_ms - last_poll_ms) >= 15u) {
      last_poll_ms = now_ms;
      uint32_t pip = 0u;
      uint16_t pport = 0u;
      int n = ism_udp_server_poll(g_trig_buf, sizeof(g_trig_buf), &pip, &pport);
      if (n >= 4) {
        uint32_t magic = hml_get_be32(g_trig_buf);
        if (magic == HML_MAGIC_CTRL) {
          handle_hml_ctrl_dgram(g_trig_buf, (size_t)n, pip, pport);
          continue;
        }
        if (magic == HML_MAGIC_FRAME) {
          handle_hml_ota_dgram(g_trig_buf, (size_t)n);
          continue;
        }
      }
      if (n > 0) {
        /* Trim trailing whitespace/newlines for ASCII CLI trigger commands. */
        while (n > 0 && (g_trig_buf[n - 1] == '\r' || g_trig_buf[n - 1] == '\n' ||
                         g_trig_buf[n - 1] == ' ')) {
          g_trig_buf[--n] = '\0';
        }
        handle_udp_cmd((const char *)g_trig_buf, pip, pport);
      }
    }
  }
}
