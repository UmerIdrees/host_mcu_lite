/*
 * Real-hardware hml_sock backend for B-L475E-IOT01A (ISM43362 eS-WiFi over SPI3).
 *
 * Allows the UNMODIFIED src/transports/udp/hml_udp.c and
 * src/transports/rocev2/hml_rocev2.c transports to stream directly over
 * physical 2.4 GHz Wi-Fi from STM32L475VGT6 silicon.
 */

#include "hml/hml_sock.h"
#include "ism43362.h"
#include "stm32l475_hal_min.h"

#include <stdint.h>
#include <string.h>

#define HML_STM32_TRIGGER_PORT 55102u

struct hml_sock {
  bool in_use;
  bool connected;
  uint16_t local_port;
  uint32_t dst_ip;
  uint16_t dst_port;
  uint32_t tx_ok;
  uint32_t tx_retries;
  uint32_t tx_errs;
};

static struct hml_sock g_sock;
static bool g_srv_tx_mode = false;

void hml_sock_ism_set_srv_mode(bool on) { g_srv_tx_mode = on; }

void hml_sock_ism_reset_stats(void) {
  g_sock.tx_ok = 0u;
  g_sock.tx_retries = 0u;
  g_sock.tx_errs = 0u;
}

void hml_sock_ism_get_stats(uint32_t *ok, uint32_t *retries, uint32_t *errs) {
  if (ok) *ok = g_sock.tx_ok;
  if (retries) *retries = g_sock.tx_retries;
  if (errs) *errs = g_sock.tx_errs;
}

hml_status hml_sock_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                               bool broadcast) {
  (void)bind_ip;
  (void)broadcast;
  if (!out) return HML_ERR_ARG;
  if (g_sock.in_use) return HML_ERR_BUSY;
  memset(&g_sock, 0, sizeof(g_sock));
  g_sock.in_use = true;
  /* Reuse trigger port 55102 as local UDP source port when bind_port==0 so
   * VirtualBox NAT 5-tuple hole-punching routes return traffic cleanly. */
  g_sock.local_port = bind_port ? bind_port : HML_STM32_TRIGGER_PORT;
  *out = &g_sock;
  return HML_OK;
}

hml_status hml_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  if (!s || !s->in_use) return HML_ERR_ARG;
  s->dst_ip = ip;
  s->dst_port = port;
  if (!g_srv_tx_mode) {
    if (!ism_udp_client_open(s->local_port, ip, port)) {
      return HML_ERR_IO;
    }
  }
  s->connected = true;
  return HML_OK;
}

hml_status hml_sock_send(hml_sock_t *s, const void *buf, size_t n) {
  if (!s || !s->in_use || !buf) return HML_ERR_ARG;
  if (!s->connected) return HML_ERR_STATE;
  if (n > ISM_MAX_UDP_PAYLOAD) return HML_ERR_TOOLARGE;

  for (int attempt = 0; attempt < 3; attempt++) {
    if (ism_udp_send((const uint8_t *)buf, n)) {
      s->tx_ok++;
      return HML_OK;
    }
    s->tx_retries++;
    stm32_delay_us(500u);
  }
  s->tx_errs++;
  return HML_ERR_IO;
}

hml_status hml_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  (void)s;
  (void)buf;
  (void)cap;
  (void)n;
  (void)timeout_ms;
  return HML_ERR_NOTSUP;
}

void hml_sock_close(hml_sock_t *s) {
  if (!s || !s->in_use) return;
  if (s->connected) {
    if (!g_srv_tx_mode) (void)ism_udp_client_close();
    s->connected = false;
  }
  s->in_use = false;
}
