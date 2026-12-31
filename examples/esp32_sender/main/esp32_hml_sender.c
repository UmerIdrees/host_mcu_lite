/*
 * esp32_hml_sender.c -- Real-Silicon ESP-WROOM-32 Wi-Fi Benchmark & Sender
 *
 * Links the UNMODIFIED host_mcu_lite C11 core, protocol, T0 UDP, T1a RoCEv2,
 * and real ports/esp_idf/ (esp_timer + lwIP BSD sockets on FreeRTOS).
 *
 * Wi-Fi credentials are NOT hardcoded and NOT saved to NVS (WIFI_STORAGE_RAM).
 * Pass via UART command: WIFI <ssid>\t<password>
 */

#include "hml/hml_crc.h"
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_port_esp_priv.h"
#include "hml_roce_priv.h"
#include "hml_udp_priv.h"

#include "driver/uart.h"
#include "esp_chip_info.h"
#include "esp_cpu.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRIGGER_PORT  55102u
#define MAX_BENCH_BUF 9216u

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "hml_esp32";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t s_wifi_events;
static bool s_wifi_init = false;
static bool s_wifi_up = false;
static uint32_t s_wifi_ip = 0u; /* host-order MSB=first octet */
static char s_wifi_ip_str[20] = "0.0.0.0";
static int s_srv_fd = -1;

static uint8_t s_payload_buf[MAX_BENCH_BUF] __attribute__((aligned(4)));
static uint8_t s_raw_dgram[HML_MAX_FRAG_SIZE] __attribute__((aligned(4)));
static char s_uart_line[192];
static size_t s_uart_len = 0u;

static void ip_to_str(uint32_t ip, char *out, size_t cap) {
  snprintf(out, cap, "%u.%u.%u.%u",
           (unsigned)((ip >> 24) & 0xFFu),
           (unsigned)((ip >> 16) & 0xFFu),
           (unsigned)((ip >> 8) & 0xFFu),
           (unsigned)(ip & 0xFFu));
}

static bool parse_ip_host(const char *s, uint32_t *out) {
  if (!s || !out) return false;
  struct in_addr a;
  if (inet_pton(AF_INET, s, &a) != 1) return false;
  uint32_t ip = ntohl(a.s_addr);
  if (ip == 0u || ip == 0xFFFFFFFFu) return false;
  *out = ip;
  return true;
}

static size_t stack_hwm_bytes(void) {
  return (size_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
}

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

/* ---- Wi-Fi & UDP Trigger Listener --------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    s_wifi_up = false;
    s_wifi_ip = 0u;
    strcpy(s_wifi_ip_str, "0.0.0.0");
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
    xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
    s_wifi_ip = ntohl(ev->ip_info.ip.addr);
    ip_to_str(s_wifi_ip, s_wifi_ip_str, sizeof(s_wifi_ip_str));
    s_wifi_up = true;
    xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
    xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
  }
}

static void wifi_ensure_init(void) {
  if (s_wifi_init) return;
  s_wifi_events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  /* Never persist Wi-Fi credentials to NVS Flash. */
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); /* disable modem sleep for low jitter */
  s_wifi_init = true;
}

static void srv_close(void) {
  if (s_srv_fd >= 0) {
    lwip_close(s_srv_fd);
    s_srv_fd = -1;
  }
}

static bool srv_open(void) {
  srv_close();
  int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return false;
  int one = 1;
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(TRIGGER_PORT);
  if (lwip_bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
    lwip_close(fd);
    return false;
  }
  int fl = lwip_fcntl(fd, F_GETFL, 0);
  if (fl >= 0) (void)lwip_fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  s_srv_fd = fd;
  return true;
}

static bool wifi_join(const char *ssid, const char *pass) {
  wifi_ensure_init();
  xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
  (void)esp_wifi_disconnect();
  (void)esp_wifi_stop();

  wifi_config_t wcfg;
  memset(&wcfg, 0, sizeof(wcfg));
  size_t slen = strlen(ssid);
  if (slen >= sizeof(wcfg.sta.ssid)) slen = sizeof(wcfg.sta.ssid) - 1u;
  memcpy(wcfg.sta.ssid, ssid, slen);
  size_t plen = strlen(pass);
  if (plen >= sizeof(wcfg.sta.password)) plen = sizeof(wcfg.sta.password) - 1u;
  memcpy(wcfg.sta.password, pass, plen);
  wcfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
  ESP_ERROR_CHECK(esp_wifi_start());
  (void)esp_wifi_set_ps(WIFI_PS_NONE);
  (void)esp_wifi_connect();

  for (int i = 0; i < 40; i++) {
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(500));
    if (bits & WIFI_CONNECTED_BIT) {
      return true;
    }
    if (bits & WIFI_FAIL_BIT) {
      xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
      (void)esp_wifi_connect();
    }
  }
  return false;
}

/* ---- On-Silicon 240 MHz Xtensa LX6 Microbenchmarks ---------------------- */

static void run_crc_bench(void) {
  static const uint8_t vec[9] = "123456789";
  uint16_t c16 = hml_crc16(vec, 9u);
  uint32_t c32 = hml_crc32_ieee(vec, 9u);
  printf("CRC_VEC crc16=0x%04x(exp=0x29b1) crc32=0x%08lx(exp=0xcbf43926) icrc_seed=0x%08lx\n",
         (unsigned)c16, (unsigned long)c32, (unsigned long)HML_ROCE_ICRC_SEED);

  fill_pattern(s_payload_buf, 1428u, 1u);
  const size_t sizes[2] = { 1024u, 1428u };
  for (int si = 0; si < 2; si++) {
    size_t sz = sizes[si];
    const int iters = 500;

    volatile uint16_t sink16 = 0u;
    uint32_t c0 = esp_cpu_get_cycle_count();
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) sink16 ^= hml_crc16(s_payload_buf, sz);
    float us16 = (float)(esp_timer_get_time() - t0) / (float)iters;
    uint32_t cyc16 = (esp_cpu_get_cycle_count() - c0) / (uint32_t)iters;

    volatile uint32_t sink32 = 0u;
    c0 = esp_cpu_get_cycle_count();
    t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) sink32 ^= hml_crc32_ieee(s_payload_buf, sz);
    float us32 = (float)(esp_timer_get_time() - t0) / (float)iters;
    uint32_t cyc32 = (esp_cpu_get_cycle_count() - c0) / (uint32_t)iters;

    uint8_t hdr[HML_FRAME_HDR_SIZE];
    hml_frame_hdr fh = { 1u, 42u, 0u, 0u, 123456ull, HML_FLAG_START | HML_FLAG_END, (uint16_t)sz };
    c0 = esp_cpu_get_cycle_count();
    t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) hml_proto_frame_fill(&fh, hdr);
    float us_hdr = (float)(esp_timer_get_time() - t0) / (float)iters;
    uint32_t cyc_hdr = (esp_cpu_get_cycle_count() - c0) / (uint32_t)iters;

    printf("CRC_BENCH sz=%u crc16=0x%04x crc16_cyc=%lu crc16_us=%.1f crc16_mbs=%.2f "
           "crc32=0x%08lx crc32_cyc=%lu crc32_us=%.1f crc32_mbs=%.2f hdr_cyc=%lu hdr_us=%.2f\n",
           (unsigned)sz, (unsigned)hml_crc16(s_payload_buf, sz), (unsigned long)cyc16,
           (double)us16, (double)((float)sz / us16), (unsigned long)hml_crc32_ieee(s_payload_buf, sz),
           (unsigned long)cyc32, (double)us32, (double)((float)sz / us32),
           (unsigned long)cyc_hdr, (double)us_hdr);
    (void)sink16;
    (void)sink32;
  }

  hml_roce_wire_cfg w;
  memset(&w, 0, sizeof(w));
  w.src_ip = s_wifi_ip ? s_wifi_ip : 0xC0A86464u;
  w.dst_ip = 0xC0A8640Au;
  w.src_port = 4791u;
  w.udp_port = 4791u;
  w.ttl = 64u;
  w.pkey = 0xFFFFu;
  w.dest_qp = 0x1234u;
  w.psn = 0x100u;
  w.va = 0x100000ull;
  w.rkey = 0xDEADBEEFu;
  const int riters = 200;
  size_t pkt_len = 0u;
  uint32_t c0 = esp_cpu_get_cycle_count();
  int64_t t0 = esp_timer_get_time();
  for (int i = 0; i < riters; i++) {
    pkt_len = hml_roce_build_datagram(s_raw_dgram, sizeof(s_raw_dgram), &w, s_payload_buf, 1024u);
  }
  float us_roce = (float)(esp_timer_get_time() - t0) / (float)riters;
  uint32_t cyc_roce = (esp_cpu_get_cycle_count() - c0) / (uint32_t)riters;
  printf("CRC_ROCE payload=1024 pkt_len=%u cyc=%lu us=%.1f mbs=%.2f\n",
         (unsigned)pkt_len, (unsigned long)cyc_roce, (double)us_roce,
         (double)(1024.0f / us_roce));
  fflush(stdout);
}

/* ---- Streaming Modes (unmodified HML C11 + real ports/esp_idf/) --------- */

static void run_hml_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                           size_t frame_size, uint32_t sleep_ms, uint32_t delay_ms,
                           bool sensor_mode) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 1024u;
  if (sensor_mode) frame_size = 1024u;

  srv_close();
  hml_port_esp_set_default_bind_port(TRIGGER_PORT);
  if (delay_ms > 0u) vTaskDelay(pdMS_TO_TICKS(delay_ms));
  if (!sensor_mode) fill_pattern(s_payload_buf, frame_size, 7u);

  hml_xport_t xp = { .ops = hml_udp_ops(), .impl = NULL };
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_UDP;
  dest.ipv4 = peer_ip;
  dest.udp_port = peer_port;
  dest.frame_size = (uint32_t)frame_size;

  hml_status st = xp.ops->open(&xp, &dest, 1u);
  if (st != HML_OK) {
    printf("%s_DONE err_open=%d\n", sensor_mode ? "SENSOR" : "HML", (int)st);
    fflush(stdout);
    (void)srv_open();
    return;
  }

  hml_stream_cfg scfg = { .stream_id = 1u, .max_frame_bytes = frame_size, .seq_start = 0u };
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xp);
  if (st != HML_OK) {
    xp.ops->close(&xp);
    printf("%s_DONE err_stream=%d\n", sensor_mode ? "SENSOR" : "HML", (int)st);
    fflush(stdout);
    (void)srv_open();
    return;
  }

  int64_t t0 = esp_timer_get_time();
  uint32_t dgrams = 0u, retries = 0u, errs = 0u;
  uint64_t total_bytes = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    if (sensor_mode) fill_sensor_waveform((float *)s_payload_buf, 256u, f);
    size_t off = 0u;
    uint64_t ts = hml_clock_us();
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > HML_MAX_FRAG_PAYLOAD) chunk = HML_MAX_FRAG_PAYLOAD;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_size);
      for (int attempt = 0; attempt < 8; attempt++) {
        st = hml_stream_send_frag(stream, s_payload_buf + off, chunk, first, last, ts);
        if (st != HML_ERR_AGAIN) break;
        retries++;
        vTaskDelay(1);
      }
      if (st == HML_OK) {
        dgrams++;
        total_bytes += chunk;
      } else {
        errs++;
      }
      off += chunk;
    }
    if (sleep_ms > 0u && f + 1u < frames) {
      vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    } else if ((f & 63u) == 63u) {
      taskYIELD();
    }
  }

  int64_t elapsed_us = esp_timer_get_time() - t0;
  if (elapsed_us <= 0) elapsed_us = 1;
  (void)hml_stream_close(stream);
  (void)srv_open();

  float ms = (float)elapsed_us / 1000.0f;
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_us / 1e6f);
  printf("%s_DONE frames=%lu bytes=%lu dgrams=%lu ms=%.1f goodput_kbs=%.2f "
         "retries=%lu err=%lu heap_free=%lu min_heap=%lu stack_hwm=%u\n",
         sensor_mode ? "SENSOR" : "HML", (unsigned long)frames, (unsigned long)total_bytes,
         (unsigned long)dgrams, (double)ms, (double)goodput_kbs,
         (unsigned long)retries, (unsigned long)errs,
         (unsigned long)esp_get_free_heap_size(),
         (unsigned long)esp_get_minimum_free_heap_size(),
         (unsigned)stack_hwm_bytes());
  fflush(stdout);
}

static void run_raw_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                           size_t frame_size, uint32_t sleep_ms, uint32_t delay_ms) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 1024u;
  srv_close();
  hml_port_esp_set_default_bind_port(TRIGGER_PORT);
  if (delay_ms > 0u) vTaskDelay(pdMS_TO_TICKS(delay_ms));
  fill_pattern(s_payload_buf, frame_size, 7u);

  hml_sock_t *sock = NULL;
  if (hml_sock_udp_create(&sock, 0u, TRIGGER_PORT, false) != HML_OK ||
      hml_sock_set_dest(sock, peer_ip, peer_port) != HML_OK) {
    if (sock) hml_sock_close(sock);
    printf("RAW_DONE err_open=1\n");
    fflush(stdout);
    (void)srv_open();
    return;
  }

  int64_t t0 = esp_timer_get_time();
  uint32_t dgrams = 0u, retries = 0u, errs = 0u;
  uint64_t total_bytes = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    size_t off = 0u;
    uint32_t fidx = 0u;
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > HML_MAX_FRAG_PAYLOAD) chunk = HML_MAX_FRAG_PAYLOAD;
      hml_put_be32(s_raw_dgram + 0, f);
      hml_put_be32(s_raw_dgram + 4, fidx);
      memcpy(s_raw_dgram + 8, s_payload_buf + off, chunk);
      size_t dg_len = 8u + chunk;
      hml_status st = HML_ERR_IO;
      for (int attempt = 0; attempt < 8; attempt++) {
        st = hml_sock_send(sock, s_raw_dgram, dg_len);
        if (st != HML_ERR_AGAIN) break;
        retries++;
        vTaskDelay(1);
      }
      if (st == HML_OK) {
        dgrams++;
        total_bytes += dg_len;
      } else {
        errs++;
      }
      off += chunk;
      fidx++;
    }
    if (sleep_ms > 0u && f + 1u < frames) {
      vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    } else if ((f & 63u) == 63u) {
      taskYIELD();
    }
  }

  int64_t elapsed_us = esp_timer_get_time() - t0;
  if (elapsed_us <= 0) elapsed_us = 1;
  hml_sock_close(sock);
  (void)srv_open();

  float ms = (float)elapsed_us / 1000.0f;
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_us / 1e6f);
  printf("RAW_DONE frames=%lu bytes=%lu dgrams=%lu ms=%.1f goodput_kbs=%.2f "
         "retries=%lu err=%lu heap_free=%lu min_heap=%lu stack_hwm=%u\n",
         (unsigned long)frames, (unsigned long)total_bytes, (unsigned long)dgrams,
         (double)ms, (double)goodput_kbs, (unsigned long)retries, (unsigned long)errs,
         (unsigned long)esp_get_free_heap_size(),
         (unsigned long)esp_get_minimum_free_heap_size(),
         (unsigned)stack_hwm_bytes());
  fflush(stdout);
}

typedef struct {
  int fd;
  struct sockaddr_in outer_dst;
} esp_roce_wire_ctx_t;

static esp_roce_wire_ctx_t g_roce_wctx;

static hml_status esp_roce_wire_open(hml_roce_wire_mode mode, uint32_t dst_ip,
                                     uint16_t dst_port, uint32_t *src_ip_io,
                                     uint16_t *src_port_io, void **ctx_out) {
  (void)mode;
  (void)dst_ip;
  (void)dst_port;
  (void)src_ip_io;
  (void)src_port_io;
  if (ctx_out) *ctx_out = &g_roce_wctx;
  return HML_OK;
}

static hml_status esp_roce_wire_send(void *ctx, hml_roce_wire_mode mode,
                                     uint32_t dst_ip, uint16_t dst_port,
                                     const uint8_t *dg, size_t len) {
  (void)mode;
  (void)dst_ip;
  (void)dst_port;
  esp_roce_wire_ctx_t *wc = (esp_roce_wire_ctx_t *)ctx;
  ssize_t r = lwip_sendto(wc->fd, dg, len, 0,
                          (const struct sockaddr *)&wc->outer_dst, sizeof(wc->outer_dst));
  if (r < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM) return HML_ERR_AGAIN;
    return HML_ERR_IO;
  }
  return ((size_t)r == len) ? HML_OK : HML_ERR_IO;
}

static const hml_roce_wire_ops g_esp_roce_wire_ops = {
    .open = esp_roce_wire_open,
    .send = esp_roce_wire_send,
    .close = NULL,
};

static void run_roce_stream(uint32_t peer_ip, uint16_t peer_port, uint32_t frames,
                            size_t frame_size, size_t pmtu, uint32_t sleep_ms,
                            uint32_t delay_ms) {
  if (frame_size == 0u || frame_size > MAX_BENCH_BUF) frame_size = 2501u;
  if (pmtu < 64u || pmtu > HML_ROCE_MAX_PAYLOAD) pmtu = 1024u;

  srv_close();
  if (delay_ms > 0u) vTaskDelay(pdMS_TO_TICKS(delay_ms));
  fill_pattern(s_payload_buf, frame_size, 0x33u);

  int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    printf("ROCE_DONE err_sock=1\n");
    fflush(stdout);
    (void)srv_open();
    return;
  }
  int one = 1;
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in bind_a;
  memset(&bind_a, 0, sizeof(bind_a));
  bind_a.sin_family = AF_INET;
  bind_a.sin_addr.s_addr = htonl(INADDR_ANY);
  bind_a.sin_port = htons(TRIGGER_PORT);
  if (lwip_bind(fd, (struct sockaddr *)&bind_a, sizeof(bind_a)) < 0) {
    lwip_close(fd);
    printf("ROCE_DONE err_bind=1\n");
    fflush(stdout);
    (void)srv_open();
    return;
  }
  memset(&g_roce_wctx, 0, sizeof(g_roce_wctx));
  g_roce_wctx.fd = fd;
  g_roce_wctx.outer_dst.sin_family = AF_INET;
  g_roce_wctx.outer_dst.sin_addr.s_addr = htonl(peer_ip);
  g_roce_wctx.outer_dst.sin_port = htons(peer_port);

  hml_xport_t xp = { .ops = hml_rocev2_ops(), .impl = NULL };
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_ROCEV2;
  dest.ipv4 = peer_ip;
  /* Keep standard inner RoCEv2 demux port (14791) while outer NAT socket targets peer_port. */
  dest.udp_port = 14791u;
  dest.qp = 0x1234u;
  dest.psn = 0x100u;
  dest.rkey = 0xDEADBEEFu;
  dest.remote_addr = 0x100000ull;
  dest.frame_size = (uint32_t)frame_size;
  dest.hop_limit = 64u;

  hml_status st = xp.ops->open(&xp, &dest, 1u);
  if (st != HML_OK) {
    lwip_close(fd);
    printf("ROCE_DONE err_open=%d\n", (int)st);
    fflush(stdout);
    (void)srv_open();
    return;
  }
  (void)hml_roce_set_pmtu(&xp, pmtu);
  (void)hml_roce_set_imm_mode(&xp, true, 0u);
  (void)hml_roce_set_meta_mode(&xp, true);
  hml_roce_set_wire_ops(&g_esp_roce_wire_ops);
  (void)hml_roce_set_wire_mode(&xp, HML_ROCE_WIRE_RAW_IP, s_wifi_ip, 4791u);

  hml_stream_cfg scfg = { .stream_id = 1u, .max_frame_bytes = frame_size, .seq_start = 0u };
  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xp);
  if (st != HML_OK) {
    xp.ops->close(&xp);
    lwip_close(fd);
    printf("ROCE_DONE err_stream=%d\n", (int)st);
    fflush(stdout);
    (void)srv_open();
    return;
  }

  int64_t t0 = esp_timer_get_time();
  uint32_t pkts = 0u, retries = 0u, errs = 0u;
  uint64_t total_bytes = 0u;

  for (uint32_t f = 0u; f < frames; f++) {
    size_t off = 0u;
    uint64_t ts = hml_clock_us();
    while (off < frame_size) {
      size_t chunk = frame_size - off;
      if (chunk > pmtu) chunk = pmtu;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_size);
      for (int attempt = 0; attempt < 8; attempt++) {
        st = hml_stream_send_frag(stream, s_payload_buf + off, chunk, first, last, ts);
        if (st != HML_ERR_AGAIN) break;
        retries++;
        vTaskDelay(1);
      }
      if (st == HML_OK) {
        pkts++;
        total_bytes += chunk;
      } else {
        errs++;
      }
      off += chunk;
    }
    if (sleep_ms > 0u && f + 1u < frames) {
      vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    } else if ((f & 63u) == 63u) {
      taskYIELD();
    }
  }

  int64_t elapsed_us = esp_timer_get_time() - t0;
  if (elapsed_us <= 0) elapsed_us = 1;
  (void)hml_stream_close(stream);
  lwip_close(fd);
  (void)srv_open();

  float ms = (float)elapsed_us / 1000.0f;
  float goodput_kbs = ((float)total_bytes / 1024.0f) / ((float)elapsed_us / 1e6f);
  printf("ROCE_DONE frames=%lu bytes=%lu pkts=%lu ms=%.1f goodput_kbs=%.2f "
         "retries=%lu err=%lu heap_free=%lu min_heap=%lu stack_hwm=%u\n",
         (unsigned long)frames, (unsigned long)total_bytes, (unsigned long)pkts,
         (double)ms, (double)goodput_kbs, (unsigned long)retries, (unsigned long)errs,
         (unsigned long)esp_get_free_heap_size(),
         (unsigned long)esp_get_minimum_free_heap_size(),
         (unsigned)stack_hwm_bytes());
  fflush(stdout);
}

/* ---- Command Handlers --------------------------------------------------- */

static void handle_udp_cmd(const char *cmd, const struct sockaddr_in *peer) {
  uint32_t peer_ip = ntohl(peer->sin_addr.s_addr);
  uint16_t peer_port = ntohs(peer->sin_port);
  char ip_s[20];
  ip_to_str(peer_ip, ip_s, sizeof(ip_s));
  printf("DEST %s %u\n", ip_s, (unsigned)peer_port);
  fflush(stdout);

  if (strcmp(cmd, "PING") == 0) {
    const char *pong = "PONG esp32";
    (void)lwip_sendto(s_srv_fd, pong, strlen(pong), 0, (const struct sockaddr *)peer, sizeof(*peer));
    printf("PING_OK\n");
    fflush(stdout);
    return;
  }

  unsigned a = 0, b = 0, c = 0, d = 0, e = 0;
  if (strncmp(cmd, "SENSOR:", 7) == 0) {
    int np = sscanf(cmd + 7, "%u:%u:%u", &a, &b, &c);
    if (np >= 2) run_hml_stream(peer_ip, peer_port, a, 1024u, b, (np >= 3) ? c : 600u, true);
    return;
  }
  if (strncmp(cmd, "HML:", 4) == 0) {
    int np = sscanf(cmd + 4, "%u:%u:%u:%u", &a, &b, &c, &d);
    if (np >= 3) run_hml_stream(peer_ip, peer_port, a, b, c, (np >= 4) ? d : 600u, false);
    return;
  }
  if (strncmp(cmd, "RAW:", 4) == 0) {
    int np = sscanf(cmd + 4, "%u:%u:%u:%u", &a, &b, &c, &d);
    if (np >= 3) run_raw_stream(peer_ip, peer_port, a, b, c, (np >= 4) ? d : 600u);
    return;
  }
  if (strncmp(cmd, "ROCE:", 5) == 0) {
    int np = sscanf(cmd + 5, "%u:%u:%u:%u:%u", &a, &b, &c, &d, &e);
    if (np >= 4) run_roce_stream(peer_ip, peer_port, a, b, c, d, (np >= 5) ? e : 600u);
    return;
  }
  printf("TRIG_UNKNOWN %s\n", cmd);
  fflush(stdout);
}

static void handle_uart_cmd(char *line) {
  if (strcmp(line, "INFO") == 0) {
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    printf("INFO chip=ESP32 rev=%u cores=%d cpu_mhz=240 wifi=%d ip=%s srv=%d "
           "heap_free=%lu min_heap=%lu stack_hwm=%u\n",
           (unsigned)ci.revision, ci.cores, s_wifi_up ? 1 : 0, s_wifi_ip_str,
           (s_srv_fd >= 0) ? 1 : 0, (unsigned long)esp_get_free_heap_size(),
           (unsigned long)esp_get_minimum_free_heap_size(),
           (unsigned)stack_hwm_bytes());
    fflush(stdout);
    return;
  }
  if (strcmp(line, "CRC") == 0) {
    run_crc_bench();
    return;
  }
  if (strcmp(line, "REBOOT") == 0) {
    printf("REBOOTING\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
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
    printf("WIFI_JOINING\n");
    fflush(stdout);
    if (wifi_join(ssid, pass)) {
      bool srv_ok = srv_open();
      printf("WIFI_OK ip=%s srv=%d\n", s_wifi_ip_str, srv_ok ? 1 : 0);
    } else {
      printf("WIFI_FAIL\n");
    }
    fflush(stdout);
    return;
  }
  if (strncmp(line, "DIRECT_HML ", 11) == 0) {
    char ip_s[24];
    unsigned port = 0, frames = 0, fsz = 0, sl = 0;
    int np = sscanf(line + 11, "%23s %u %u %u %u", ip_s, &port, &frames, &fsz, &sl);
    uint32_t ip = 0u;
    if (np >= 4 && parse_ip_host(ip_s, &ip)) {
      run_hml_stream(ip, (uint16_t)port, frames, fsz, (np >= 5) ? sl : 0u, 0u, false);
    } else {
      printf("DIRECT_HML_ERR\n");
      fflush(stdout);
    }
    return;
  }
  printf("ERR_CMD %s\n", line);
  fflush(stdout);
}

static void hml_bench_task(void *arg) {
  (void)arg;
  esp_chip_info_t ci;
  esp_chip_info(&ci);
  printf("\nESP32_HML_BOOT ver=%s rev=%u cores=%d cpu_mhz=240\n",
         HML_VERSION_STRING, (unsigned)ci.revision, ci.cores);
  printf("ESP32_HML_READY heap_free=%lu min_heap=%lu stack_hwm=%u\n",
         (unsigned long)esp_get_free_heap_size(),
         (unsigned long)esp_get_minimum_free_heap_size(),
         (unsigned)stack_hwm_bytes());
  fflush(stdout);

  (void)TAG;
  uint8_t rx_byte = 0u;
  char udp_buf[256];

  for (;;) {
    /* Drain UART0 RX bytes */
    while (uart_read_bytes(UART_NUM_0, &rx_byte, 1, 0) == 1) {
      char c = (char)rx_byte;
      if (c == '\r' || c == '\n') {
        if (s_uart_len > 0u) {
          s_uart_line[s_uart_len] = '\0';
          s_uart_len = 0u;
          handle_uart_cmd(s_uart_line);
        }
      } else if (c == '\b' || c == 0x7F) {
        if (s_uart_len > 0u) s_uart_len--;
      } else if (s_uart_len + 1u < sizeof(s_uart_line)) {
        s_uart_line[s_uart_len++] = c;
      }
    }

    /* Poll UDP trigger socket */
    if (s_srv_fd >= 0) {
      struct sockaddr_in peer;
      socklen_t plen = sizeof(peer);
      int n = lwip_recvfrom(s_srv_fd, udp_buf, sizeof(udp_buf) - 1u, 0,
                            (struct sockaddr *)&peer, &plen);
      if (n > 0) {
        while (n > 0 && (udp_buf[n - 1] == '\r' || udp_buf[n - 1] == '\n' ||
                         udp_buf[n - 1] == ' ')) {
          n--;
        }
        udp_buf[n] = '\0';
        handle_udp_cmd(udp_buf, &peer);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  /* Install UART0 driver for clean non-blocking binary-safe CLI reads. */
  ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0));

  ESP_ERROR_CHECK(hml_udp_register() == HML_OK ? ESP_OK : ESP_FAIL);
  ESP_ERROR_CHECK(hml_rocev2_register() == HML_OK ? ESP_OK : ESP_FAIL);

  /* Pin HML framing/CRC/TX task to Core 1 so it does not contend with
   * esp_wifi's MAC task on Core 0 (dual-core ESP32 / ESP32-S3). */
  BaseType_t ok = xTaskCreatePinnedToCore(
      hml_bench_task, "hml_bench", 8192, NULL, 5, NULL,
      (portNUM_PROCESSORS > 1) ? 1 : tskNO_AFFINITY);
  ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_FAIL);
}
