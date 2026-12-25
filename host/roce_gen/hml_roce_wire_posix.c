#include "hml_roce_wire_posix.h"

#include "hml_roce_priv.h"

#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct posix_wire_ctx {
  int fd;
} posix_wire_ctx;

static uint32_t posix_resolve_src_ip(uint32_t dst_ip, uint16_t dst_port) {
  int pfd = socket(AF_INET, SOCK_DGRAM, 0);
  if (pfd < 0) return 0u;
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_addr.s_addr = htonl(dst_ip);
  dst.sin_port = htons(dst_port ? dst_port : (uint16_t)HML_ROCE_PORT);
  uint32_t resolved = 0u;
  if (connect(pfd, (const struct sockaddr *)&dst, sizeof(dst)) == 0) {
    struct sockaddr_in local;
    socklen_t llen = sizeof(local);
    if (getsockname(pfd, (struct sockaddr *)&local, &llen) == 0) {
      resolved = ntohl(local.sin_addr.s_addr);
    }
  }
  (void)close(pfd);
  return resolved;
}

static hml_status posix_wire_open(hml_roce_wire_mode mode, uint32_t dst_ip, uint16_t dst_port,
                                  uint32_t *src_ip_io, uint16_t *src_port_io, void **ctx_out) {
  if (!src_ip_io || !src_port_io || !ctx_out) return HML_ERR_ARG;
  *ctx_out = NULL;

  uint32_t src_ip = *src_ip_io;
  uint16_t src_port = *src_port_io;
  int fd = -1;

  if (mode == HML_ROCE_WIRE_UDP_PAYLOAD) {
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return HML_ERR_IO;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#if defined(SO_NO_CHECK)
    /* IBTA Annex A17 §A17.4.5.2: IPv4 RoCEv2 UDP checksum SHOULD be zero. */
    (void)setsockopt(fd, SOL_SOCKET, SO_NO_CHECK, &one, sizeof(one));
#endif
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
    /* RFC 6864: DF=1 forces Linux to emit ip_id=0, matching Annex A17 ICRC. */
    int pmtu_do = IP_PMTUDISC_DO;
    if (setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu_do, sizeof(pmtu_do)) < 0) {
      (void)close(fd);
      return HML_ERR_NOTSUP;
    }
#else
    (void)close(fd);
    return HML_ERR_NOTSUP;
#endif
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(src_ip);
    sa.sin_port = htons(src_port);
    if (bind(fd, (const struct sockaddr *)&sa, sizeof(sa)) < 0) {
      (void)close(fd);
      return HML_ERR_IO;
    }
    socklen_t slen = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
      if (src_port == 0u) src_port = ntohs(sa.sin_port);
      if (src_ip == 0u) src_ip = ntohl(sa.sin_addr.s_addr);
    }
    if (src_ip == 0u) {
      src_ip = posix_resolve_src_ip(dst_ip, dst_port);
    }
    if (src_ip == 0u) {
      (void)close(fd);
      return HML_ERR_IO;
    }
  } else if (mode == HML_ROCE_WIRE_RAW_IP) {
    fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    if (fd < 0) return HML_ERR_IO;
    int one = 1;
    if (setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &one, sizeof(one)) < 0) {
      (void)close(fd);
      return HML_ERR_IO;
    }
    if (src_ip == 0u) {
      src_ip = posix_resolve_src_ip(dst_ip, dst_port);
    }
    if (src_ip == 0u) {
      (void)close(fd);
      return HML_ERR_IO;
    }
  } else {
    return HML_ERR_ARG;
  }

  posix_wire_ctx *w = (posix_wire_ctx *)calloc(1, sizeof(*w));
  if (!w) {
    (void)close(fd);
    return HML_ERR_NOMEM;
  }
  w->fd = fd;
  *src_ip_io = src_ip;
  *src_port_io = src_port;
  *ctx_out = w;
  return HML_OK;
}

static hml_status posix_wire_send(void *ctx, hml_roce_wire_mode mode, uint32_t dst_ip,
                                  uint16_t dst_port, const uint8_t *dg, size_t len) {
  posix_wire_ctx *w = (posix_wire_ctx *)ctx;
  if (!w || w->fd < 0 || !dg) return HML_ERR_STATE;

  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_addr.s_addr = htonl(dst_ip);

  if (mode == HML_ROCE_WIRE_RAW_IP) {
    ssize_t r = sendto(w->fd, dg, len, 0, (const struct sockaddr *)&dst, sizeof(dst));
    if (r < 0)
      return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? HML_ERR_AGAIN
                                                                         : HML_ERR_IO;
    return ((size_t)r == len) ? HML_OK : HML_ERR_IO;
  }

  if (mode == HML_ROCE_WIRE_UDP_PAYLOAD) {
    if (len <= HML_ROCE_IC_HDR_LEN) return HML_ERR_ARG;
    dst.sin_port = htons(dst_port);
    const uint8_t *ib = dg + HML_ROCE_OFF_BTH;
    const size_t ib_len = len - HML_ROCE_IC_HDR_LEN;
    ssize_t r = sendto(w->fd, ib, ib_len, 0, (const struct sockaddr *)&dst, sizeof(dst));
    if (r < 0)
      return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? HML_ERR_AGAIN
                                                                         : HML_ERR_IO;
    return ((size_t)r == ib_len) ? HML_OK : HML_ERR_IO;
  }

  return HML_ERR_NOTSUP;
}

static void posix_wire_close(void *ctx) {
  posix_wire_ctx *w = (posix_wire_ctx *)ctx;
  if (!w) return;
  if (w->fd >= 0) (void)close(w->fd);
  free(w);
}

static const hml_roce_wire_ops g_posix_wire_ops = {
    .open = posix_wire_open,
    .send = posix_wire_send,
    .close = posix_wire_close,
};

void hml_roce_posix_wire_register(void) { hml_roce_set_wire_ops(&g_posix_wire_ops); }
