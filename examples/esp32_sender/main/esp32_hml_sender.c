/*
 * esp32_hml_sender.c -- ESP32 Wi-Fi Sensor Streamer using Host MCU Lite (hml).
 *
 * Streams deterministic float32 sensor frames (simulated vibration / IMU
 * waveform with periodic anomaly pulses) over T0 Framed UDP (port 55101) to a
 * host receiver running `hml_host` or `holoscan_ai_pipeline --live`.
 *
 * Footprint on ESP32: ~2 KB Flash for HML sender + ~1.6 KB RAM.
 */
#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_stream.h"
#include "hml/hml_transport.h"
#include "hml_udp_priv.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "nvs_flash.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "hml_esp32";

#define WIFI_CONNECTED_BIT BIT0
static EventGroupHandle_t s_wifi_events;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
    ESP_LOGW(TAG, "Wi-Fi disconnected; retrying...");
    esp_wifi_connect();
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
    xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
  }
}

static void wifi_init_sta(void) {
  s_wifi_events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

  wifi_config_t wifi_cfg;
  memset(&wifi_cfg, 0, sizeof(wifi_cfg));
  snprintf((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), "%s", CONFIG_HML_WIFI_SSID);
  snprintf((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), "%s", CONFIG_HML_WIFI_PASSWORD);

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
  ESP_ERROR_CHECK(esp_wifi_start());

  ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s'...", CONFIG_HML_WIFI_SSID);
  xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

static uint32_t parse_ipv4_be(const char *ip_str) {
  if (!ip_str) return 0u;
  struct in_addr a;
  if (inet_pton(AF_INET, ip_str, &a) != 1) return 0u;
  /* hml_dest_cfg.ipv4 is stored in host-order uint32 with MSB = first octet. */
  uint32_t ip = ntohl(a.s_addr);
  if (ip == 0u || ip == 0xFFFFFFFFu) return 0u;
  return ip;
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  ESP_LOGI(TAG, "Host MCU Lite (hml %s) ESP32 Sensor Sender", HML_VERSION_STRING);
  ESP_LOGI(TAG, "Free heap before Wi-Fi: %lu bytes", (unsigned long)esp_get_free_heap_size());

  wifi_init_sta();

  ESP_LOGI(TAG, "Free heap after Wi-Fi : %lu bytes", (unsigned long)esp_get_free_heap_size());

  if (hml_udp_register() != HML_OK) {
    ESP_LOGE(TAG, "hml_udp_register failed");
    return;
  }

  const hml_xport_ops *ops = hml_transport_lookup("udp");
  if (!ops) {
    ESP_LOGE(TAG, "udp transport lookup failed");
    return;
  }

  const size_t frame_bytes = (size_t)CONFIG_HML_FRAME_SAMPLES * sizeof(float);
  if (frame_bytes == 0u || frame_bytes > HML_MAX_FRAME_SIZE) {
    ESP_LOGE(TAG, "Invalid frame_bytes %zu (expected 1..%u)", frame_bytes,
             (unsigned)HML_MAX_FRAME_SIZE);
    return;
  }
  hml_dest_cfg dest;
  memset(&dest, 0, sizeof(dest));
  dest.kind = HML_XPORT_UDP;
  dest.ipv4 = parse_ipv4_be(CONFIG_HML_DEST_IP);
  if (dest.ipv4 == 0u) {
    ESP_LOGE(TAG, "Invalid CONFIG_HML_DEST_IP '%s' (expected dotted IPv4)", CONFIG_HML_DEST_IP);
    return;
  }
  dest.udp_port = (uint16_t)CONFIG_HML_DEST_PORT;
  dest.frame_size = (uint32_t)frame_bytes;
  dest.hop_limit = 64u;

  hml_xport_t xport = {ops, NULL};
  hml_status st = ops->open(&xport, &dest, 1u);
  if (st != HML_OK) {
    ESP_LOGE(TAG, "hml UDP transport open failed (%d)", (int)st);
    return;
  }

  hml_stream_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.stream_id = 1u;
  scfg.max_frame_bytes = frame_bytes;
  scfg.seq_start = 0u;

  hml_stream_t *stream = NULL;
  st = hml_stream_open(&stream, &scfg, &xport);
  if (st != HML_OK) {
    ESP_LOGE(TAG, "hml_stream_open failed (%d)", (int)st);
    ops->close(&xport);
    return;
  }

  float *samples = (float *)malloc(frame_bytes);
  if (!samples) {
    ESP_LOGE(TAG, "failed to allocate %zu-byte frame buffer", frame_bytes);
    hml_stream_close(stream);
    return;
  }

  ESP_LOGI(TAG, "Streaming %zu-byte frames -> %s:%d every %d ms (free heap: %lu B)",
           frame_bytes, CONFIG_HML_DEST_IP, CONFIG_HML_DEST_PORT, CONFIG_HML_FRAME_INTERVAL_MS,
           (unsigned long)esp_get_free_heap_size());

  uint32_t frame_no = 0u;
  for (;;) {
    if ((xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) == 0) {
      ESP_LOGW(TAG, "Waiting for Wi-Fi reconnection before streaming...");
      xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }
    bool anomaly = (frame_no % 10u) == 9u;
    for (int i = 0; i < CONFIG_HML_FRAME_SAMPLES; i++) {
      float t = (float)i / (float)CONFIG_HML_FRAME_SAMPLES;
      float val = sinf(2.0f * 3.14159265f * 3.0f * t);
      if (anomaly && i > CONFIG_HML_FRAME_SAMPLES / 3 && i < CONFIG_HML_FRAME_SAMPLES / 2) {
        val += 2.5f * sinf(2.0f * 3.14159265f * 25.0f * t);
      }
      samples[i] = val;
    }

    const uint8_t *raw = (const uint8_t *)samples;
    size_t off = 0u;
    uint64_t ts = hml_clock_us();
    bool ok = true;
    while (off < frame_bytes) {
      size_t chunk = frame_bytes - off;
      if (chunk > HML_MAX_FRAG_PAYLOAD) chunk = HML_MAX_FRAG_PAYLOAD;
      bool first = (off == 0u);
      bool last = (off + chunk == frame_bytes);
      for (int attempt = 0; attempt < 4; attempt++) {
        st = hml_stream_send_frag(stream, raw + off, chunk, first, last, ts);
        if (st != HML_ERR_AGAIN) break;
        vTaskDelay(1);
      }
      if (st != HML_OK) {
        ESP_LOGW(TAG, "frame %lu frag off=%zu send error=%d", (unsigned long)frame_no, off, (int)st);
        ok = false;
        break;
      }
      off += chunk;
    }

    if (ok && (frame_no % 20u) == 0u) {
      ESP_LOGI(TAG, "Sent frame #%lu (%zu B, ts=%llu us, anomaly=%d)",
               (unsigned long)frame_no, frame_bytes, (unsigned long long)ts, anomaly ? 1 : 0);
    }
    frame_no++;
    vTaskDelay(pdMS_TO_TICKS(CONFIG_HML_FRAME_INTERVAL_MS));
  }
}
