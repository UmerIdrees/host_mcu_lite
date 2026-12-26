/*
 * hml_port_freertos_stub.c -- Portable host CI stub for FreeRTOS + lwIP port.
 *
 * Validates arguments identically to the real port, returns HML_ERR_NOTSUP on
 * socket calls, and maintains a strictly monotonic clock via C11 time.h.
 */

#include "hml_port_freertos_priv.h"

#include <time.h>

uint64_t hml_frt_impl_clock_us(void) {
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  static uint64_t last; /* single-threaded stub */
  struct timespec ts;
  if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return ++last;
  uint64_t v = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
  if (v <= last) v = last + 1;
  last = v;
  return v;
#else
  static uint64_t counter;
  return ++counter;
#endif
}

hml_status hml_frt_impl_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                   bool broadcast) {
  (void)bind_ip;
  (void)bind_port;
  (void)broadcast;
  if (out == NULL) return HML_ERR_ARG;
  *out = NULL;
  return HML_ERR_NOTSUP;
}

hml_status hml_frt_impl_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  (void)ip;
  (void)port;
  if (s == NULL) return HML_ERR_ARG;
  return HML_ERR_NOTSUP;
}

hml_status hml_frt_impl_send(hml_sock_t *s, const void *buf, size_t n) {
  if (s == NULL || (buf == NULL && n != 0)) return HML_ERR_ARG;
  return HML_ERR_NOTSUP;
}

hml_status hml_frt_impl_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  (void)cap;
  (void)timeout_ms;
  if (s == NULL || buf == NULL || n == NULL) return HML_ERR_ARG;
  *n = 0;
  return HML_ERR_NOTSUP;
}

void hml_frt_impl_close(hml_sock_t *s) { (void)s; }

uint32_t hml_frt_impl_sock_rx_drops(const hml_sock_t *s) {
  (void)s;
  return 0u;
}

uint32_t hml_frt_impl_total_rx_drops(void) { return 0u; }
