/*
 * hml_port_freertos.c -- FreeRTOS + lwIP platform port dispatch layer.
 *
 * Backend implementations live in separate files:
 *   - hml_port_freertos_real.c : real FreeRTOS + lwIP raw UDP PCBs
 *   - hml_port_freertos_stub.c : portable host CI stub
 *
 * ONE PORT API PER BINARY:
 *   On host builds HML_PORT_POSIX is defined, so only the prefixed
 *   `hml_port_freertos_*` views are exported. On real FreeRTOS targets this
 *   file owns the public hml_clock_us / hml_sock_* contract.
 */

#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml_port_freertos_priv.h"

/* A full data datagram must fit the 1500-byte MTU budget with IPv4+UDP headers. */
_Static_assert(HML_FRAME_HDR_SIZE + HML_MAX_FRAG_PAYLOAD + HML_TRAIL_CRC_SIZE <= 1500u,
               "HML datagram exceeds the 1500-byte MTU budget");
_Static_assert(HML_MAX_FRAG_SIZE + 20u + 8u <= 1500u,
               "HML datagram + IPv4/UDP headers exceeds the 1500-byte MTU budget");

hml_status hml_port_freertos_sock_udp_create(hml_sock_t **out, uint32_t bind_ip,
                                             uint16_t bind_port, bool broadcast) {
  return hml_frt_impl_udp_create(out, bind_ip, bind_port, broadcast);
}

hml_status hml_port_freertos_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  return hml_frt_impl_set_dest(s, ip, port);
}

hml_status hml_port_freertos_sock_send(hml_sock_t *s, const void *buf, size_t n) {
  return hml_frt_impl_send(s, buf, n);
}

hml_status hml_port_freertos_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n,
                                       int timeout_ms) {
  return hml_frt_impl_recv(s, buf, cap, n, timeout_ms);
}

void hml_port_freertos_sock_close(hml_sock_t *s) { hml_frt_impl_close(s); }

uint64_t hml_port_freertos_clock_us(void) { return hml_frt_impl_clock_us(); }

uint32_t hml_port_freertos_sock_rx_drops(const hml_sock_t *s) {
  return hml_frt_impl_sock_rx_drops(s);
}

uint32_t hml_port_freertos_total_rx_drops(void) { return hml_frt_impl_total_rx_drops(); }

#if !defined(HML_PORT_POSIX)

uint64_t hml_clock_us(void) { return hml_port_freertos_clock_us(); }

hml_status hml_sock_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                               bool broadcast) {
  return hml_port_freertos_sock_udp_create(out, bind_ip, bind_port, broadcast);
}

hml_status hml_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  return hml_port_freertos_sock_set_dest(s, ip, port);
}

hml_status hml_sock_send(hml_sock_t *s, const void *buf, size_t n) {
  return hml_port_freertos_sock_send(s, buf, n);
}

hml_status hml_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  return hml_port_freertos_sock_recv(s, buf, cap, n, timeout_ms);
}

void hml_sock_close(hml_sock_t *s) { hml_port_freertos_sock_close(s); }

#endif  /* !HML_PORT_POSIX */
