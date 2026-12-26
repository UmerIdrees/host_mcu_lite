/*
 * hml_port_esp.c -- ESP-IDF platform port for Host MCU Lite (hml).
 *
 * Same frozen contract as every other port: hml_clock_us() plus the whole
 * hml_sock API (hml_sock_udp_create / set_dest / send / recv / close).
 *
 * REAL PATH (HML_PORT_HAVE_ESP_IDF or ESP_PLATFORM)
 * -------------------------------------------------
 * Uses ESP-IDF's standard thread-safe BSD socket layer (<lwip/sockets.h>) and
 * high-resolution microsecond timer (<esp_timer.h>). Using BSD sockets instead
 * of raw lwIP PCBs guarantees thread safety from any FreeRTOS task without
 * manual tcpip_thread locking, works identically over Wi-Fi and RMII Ethernet,
 * and adds negligible overhead on ESP32.
 *
 * IDF COMPONENTS REQUIRED
 * -----------------------
 *   esp_timer : esp_timer_get_time() (monotonic int64 microseconds since boot)
 *   lwip      : lwip/sockets.h (BSD UDP sockets, select(), O_NONBLOCK)
 *
 * See ports/esp_idf/CMakeLists.txt (ESP_PLATFORM branch) and
 * examples/esp32_sender/ for a complete idf.py + Wokwi buildable setup.
 *
 * STUB PATH (host CI without ESP-IDF)
 * -----------------------------------
 * Compiled by the host CMake build when neither HML_PORT_HAVE_ESP_IDF nor
 * ESP_PLATFORM is defined. Sockets return HML_ERR_NOTSUP after argument
 * validation, and the clock stays strictly monotonic using C11 timespec_get().
 *
 * ONE PORT API PER BINARY (duplicate-symbol rule)
 * ------------------------------------------------
 * hml_clock_us() / hml_sock_*() also live in ports/posix, so every public
 * definition here is guarded with `#if !defined(HML_PORT_POSIX)`. On a host
 * build this file contributes no public symbol (the API-surface test links all
 * three port libraries together); on a real ESP-IDF build HML_PORT_POSIX is
 * undefined and this file owns the public API. The prefixed
 * `hml_port_esp_*` entry points are always compiled and always report this
 * port's behaviour. The public API is never renamed.
 */

#include "hml/hml_port.h"
#include "hml/hml_protocol.h"
#include "hml/hml_sock.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* A full data datagram must fit the 1500-byte MTU budget with room for the
 * 20-byte IPv4 and 8-byte UDP headers (1458 + 28 = 1486). */
_Static_assert(HML_FRAME_HDR_SIZE + HML_MAX_FRAG_PAYLOAD + HML_TRAIL_CRC_SIZE <= 1500u,
               "HML datagram exceeds the 1500-byte MTU budget");
_Static_assert(HML_MAX_FRAG_SIZE + 20u + 8u <= 1500u,
               "HML datagram + IPv4/UDP headers exceeds the 1500-byte MTU budget");

/* ------------------------------------------------------------------------- */
/* real path: ESP-IDF (esp_timer + lwIP BSD sockets)                         */
/* ------------------------------------------------------------------------- */
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/select.h>

#include "esp_timer.h" /* esp_timer_get_time() -> microseconds since boot */
#include "lwip/sockets.h"

struct hml_sock {
  int fd;
  struct sockaddr_in dest;
};

static hml_status esp_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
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

  if (bind_port != 0u) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(bind_ip);
    a.sin_port = htons(bind_port);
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

static hml_status esp_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  if (s == NULL) return HML_ERR_ARG;
  if (s->fd < 0) return HML_ERR_STATE;
  memset(&s->dest, 0, sizeof(s->dest));
  s->dest.sin_family = AF_INET;
  s->dest.sin_addr.s_addr = htonl(ip);
  s->dest.sin_port = htons(port);
  return HML_OK;
}

static hml_status esp_send(hml_sock_t *s, const void *buf, size_t n) {
  if (s == NULL || (buf == NULL && n != 0u)) return HML_ERR_ARG;
  if (s->fd < 0) return HML_ERR_STATE;
  if (n > 0xffffu) return HML_ERR_TOOLARGE;
  if (n == 0u) return HML_OK;

  ssize_t r = lwip_sendto(s->fd, buf, n, 0, (struct sockaddr *)&s->dest, sizeof(s->dest));
  if (r < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOMEM) return HML_ERR_AGAIN;
    return HML_ERR_IO;
  }
  if ((size_t)r != n) return HML_ERR_IO;
  return HML_OK;
}

static uint64_t esp_clock_us(void) {
  /* esp_timer_get_time() already returns monotonic microseconds since boot. */
  int64_t t = esp_timer_get_time();
  return (t > 0) ? (uint64_t)t : 0ull;
}

static hml_status esp_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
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
  uint64_t deadline = (timeout_ms > 0) ? (esp_clock_us() + (uint64_t)timeout_ms * 1000ull) : 0ull;
  for (;;) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s->fd, &rfds);
    struct timeval tv;
    struct timeval *tvp = NULL;
    if (timeout_ms > 0) {
      uint64_t now = esp_clock_us();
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

static void esp_close(hml_sock_t *s) {
  if (s == NULL) return;
  if (s->fd >= 0) {
    (void)lwip_close(s->fd);
    s->fd = -1;
  }
  free(s);
}

#else /* stub path: no ESP-IDF, no lwIP */

static uint64_t esp_stub_clock_us(void) {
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

static hml_status esp_stub_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                  bool broadcast) {
  (void)bind_ip; (void)bind_port; (void)broadcast;
  if (out == NULL) return HML_ERR_ARG;
  *out = NULL;
  return HML_ERR_NOTSUP;
}

static hml_status esp_stub_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  (void)ip; (void)port;
  if (s == NULL) return HML_ERR_ARG;
  return HML_ERR_NOTSUP;
}

static hml_status esp_stub_send(hml_sock_t *s, const void *buf, size_t n) {
  (void)buf; (void)n;
  if (s == NULL || (buf == NULL && n != 0)) return HML_ERR_ARG;
  return HML_ERR_NOTSUP;
}

static hml_status esp_stub_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  (void)buf; (void)cap; (void)timeout_ms;
  if (s == NULL || buf == NULL || n == NULL) return HML_ERR_ARG;
  if (n != NULL) *n = 0;
  return HML_ERR_NOTSUP;
}

static void esp_stub_close(hml_sock_t *s) { (void)s; }

#endif /* HML_PORT_HAVE_ESP_IDF || ESP_PLATFORM */

/* ------------------------------------------------------------------------- */
/* port-private surface: always compiled, always this port's behaviour       */
/* ------------------------------------------------------------------------- */

hml_status hml_port_esp_sock_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                        bool broadcast) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  return esp_udp_create(out, bind_ip, bind_port, broadcast);
#else
  return esp_stub_create(out, bind_ip, bind_port, broadcast);
#endif
}

hml_status hml_port_esp_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  return esp_set_dest(s, ip, port);
#else
  return esp_stub_set_dest(s, ip, port);
#endif
}

hml_status hml_port_esp_sock_send(hml_sock_t *s, const void *buf, size_t n) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  return esp_send(s, buf, n);
#else
  return esp_stub_send(s, buf, n);
#endif
}

hml_status hml_port_esp_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n,
                                  int timeout_ms) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  return esp_recv(s, buf, cap, n, timeout_ms);
#else
  return esp_stub_recv(s, buf, cap, n, timeout_ms);
#endif
}

void hml_port_esp_sock_close(hml_sock_t *s) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  esp_close(s);
#else
  esp_stub_close(s);
#endif
}

uint64_t hml_port_esp_clock_us(void) {
#if defined(HML_PORT_HAVE_ESP_IDF) || defined(ESP_PLATFORM)
  return esp_clock_us();
#else
  return esp_stub_clock_us();
#endif
}

/* ------------------------------------------------------------------------- */
/* public frozen API -- owned by this file only on an ESP-IDF target          */
/* ------------------------------------------------------------------------- */
#if !defined(HML_PORT_POSIX)

uint64_t hml_clock_us(void) { return hml_port_esp_clock_us(); }

hml_status hml_sock_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                               bool broadcast) {
  return hml_port_esp_sock_udp_create(out, bind_ip, bind_port, broadcast);
}

hml_status hml_sock_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  return hml_port_esp_sock_set_dest(s, ip, port);
}

hml_status hml_sock_send(hml_sock_t *s, const void *buf, size_t n) {
  return hml_port_esp_sock_send(s, buf, n);
}

hml_status hml_sock_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  return hml_port_esp_sock_recv(s, buf, cap, n, timeout_ms);
}

void hml_sock_close(hml_sock_t *s) { hml_port_esp_sock_close(s); }

#endif /* !HML_PORT_POSIX */
