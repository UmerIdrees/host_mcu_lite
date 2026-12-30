/*
 * hml_port_esp_real.c -- Real ESP-IDF backend (esp_timer + lwIP BSD sockets).
 *
 * Uses BSD sockets instead of raw lwIP PCBs so callers remain thread-safe from
 * any FreeRTOS task without manual tcpip_thread locking.
 */

#include "hml_port_esp_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

#include "esp_timer.h"
#include "lwip/sockets.h"

struct hml_sock {
  int fd;
  struct sockaddr_in dest;
};

static uint16_t g_default_bind_port = 0u;

void hml_port_esp_set_default_bind_port(uint16_t port) { g_default_bind_port = port; }

hml_status hml_esp_impl_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                   bool broadcast) {
  if (out == NULL) return HML_ERR_ARG;
  *out = NULL;

  int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return HML_ERR_IO;

  int one = 1;
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (broadcast) {
    (void)lwip_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
  }

  uint16_t use_port = (bind_port != 0u) ? bind_port : g_default_bind_port;
  if (use_port != 0u) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(bind_ip);
    a.sin_port = htons(use_port);
    if (lwip_bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
      (void)lwip_close(fd);
      return HML_ERR_IO;
    }
  }

  int fl = lwip_fcntl(fd, F_GETFL, 0);
  if (fl >= 0) {
    (void)lwip_fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }

  hml_sock_t *s = (hml_sock_t *)calloc(1, sizeof(*s));
  if (s == NULL) {
    (void)lwip_close(fd);
    return HML_ERR_NOMEM;
  }
  s->fd = fd;
  *out = s;
  return HML_OK;
}

hml_status hml_esp_impl_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  if (s == NULL) return HML_ERR_ARG;
  if (s->fd < 0) return HML_ERR_STATE;
  memset(&s->dest, 0, sizeof(s->dest));
  s->dest.sin_family = AF_INET;
  s->dest.sin_addr.s_addr = htonl(ip);
  s->dest.sin_port = htons(port);
  return HML_OK;
}

hml_status hml_esp_impl_send(hml_sock_t *s, const void *buf, size_t n) {
  if (s == NULL || (buf == NULL && n != 0u)) return HML_ERR_ARG;
  if (s->fd < 0) return HML_ERR_STATE;
  if (n > 0xffffu) return HML_ERR_TOOLARGE;
  if (n == 0u) return HML_OK;

  ssize_t r = lwip_sendto(s->fd, buf, n, 0, (struct sockaddr *)&s->dest, sizeof(s->dest));
  if (r < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM) return HML_ERR_AGAIN;
    return HML_ERR_IO;
  }
  return ((size_t)r == n) ? HML_OK : HML_ERR_IO;
}

uint64_t hml_esp_impl_clock_us(void) {
  int64_t t = esp_timer_get_time();
  return (t > 0) ? (uint64_t)t : 0ull;
}

hml_status hml_esp_impl_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  if (s == NULL || buf == NULL || n == NULL) return HML_ERR_ARG;
  *n = 0;
  if (s->fd < 0) return HML_ERR_STATE;

  if (timeout_ms == 0) {
    ssize_t r = lwip_recvfrom(s->fd, buf, cap, 0, NULL, NULL);
    if (r < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return HML_ERR_AGAIN;
      return HML_ERR_IO;
    }
    *n = (size_t)r;
    return HML_OK;
  }

  if (s->fd >= FD_SETSIZE) return HML_ERR_IO;
  uint64_t deadline = (timeout_ms > 0)
                          ? (hml_esp_impl_clock_us() + (uint64_t)timeout_ms * 1000ull)
                          : 0ull;
  for (;;) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s->fd, &rfds);
    struct timeval tv;
    struct timeval *tvp = NULL;
    if (timeout_ms > 0) {
      uint64_t now = hml_esp_impl_clock_us();
      if (now >= deadline) return HML_ERR_TIMEOUT;
      uint64_t rem_us = deadline - now;
      tv.tv_sec = (long)(rem_us / 1000000ull);
      tv.tv_usec = (long)(rem_us % 1000000ull);
      tvp = &tv;
    }
    int pr = lwip_select(s->fd + 1, &rfds, NULL, NULL, tvp);
    if (pr == 0) return HML_ERR_TIMEOUT;
    if (pr < 0) return (errno == EINTR) ? HML_ERR_AGAIN : HML_ERR_IO;

    ssize_t r = lwip_recvfrom(s->fd, buf, cap, 0, NULL, NULL);
    if (r >= 0) {
      *n = (size_t)r;
      return HML_OK;
    }
    if (errno == EINTR) return HML_ERR_AGAIN;
    if (errno == EAGAIN || errno == EWOULDBLOCK) continue; /* spurious select wakeup */
    return HML_ERR_IO;
  }
}

void hml_esp_impl_close(hml_sock_t *s) {
  if (s == NULL) return;
  if (s->fd >= 0) {
    (void)lwip_close(s->fd);
    s->fd = -1;
  }
  free(s);
}
