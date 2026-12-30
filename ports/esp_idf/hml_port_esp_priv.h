#ifndef HML_PORT_ESP_PRIV_H
#define HML_PORT_ESP_PRIV_H

/*
 * hml_port_esp_priv.h -- Internal backend interface separating the real
 * ESP-IDF implementation (hml_port_esp_real.c) from the portable host stub
 * (hml_port_esp_stub.c). Public dispatch lives in hml_port_esp.c.
 */

#include "hml/hml_sock.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

hml_status hml_esp_impl_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                   bool broadcast);
hml_status hml_esp_impl_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port);
hml_status hml_esp_impl_send(hml_sock_t *s, const void *buf, size_t n);
hml_status hml_esp_impl_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms);
void       hml_esp_impl_close(hml_sock_t *s);
uint64_t   hml_esp_impl_clock_us(void);
void       hml_port_esp_set_default_bind_port(uint16_t port);

/* Prefixed port-view API (always exported for multi-port host API tests). */
hml_status hml_port_esp_sock_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                        bool broadcast);
hml_status hml_port_esp_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port);
hml_status hml_port_esp_sock_send(hml_sock_t *s, const void *buf, size_t n);
hml_status hml_port_esp_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n,
                                  int timeout_ms);
void       hml_port_esp_sock_close(hml_sock_t *s);
uint64_t   hml_port_esp_clock_us(void);

#endif  /* HML_PORT_ESP_PRIV_H */
