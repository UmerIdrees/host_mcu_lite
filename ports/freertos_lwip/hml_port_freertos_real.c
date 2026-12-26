/*
 * hml_port_freertos_real.c -- Real FreeRTOS + lwIP raw UDP backend.
 *
 * All lwIP pbuf/PCB mutations are guarded by LOCK_TCPIP_CORE() so calls from
 * application tasks stay synchronized with the tcpip_thread.
 */

#include "hml_port_freertos_priv.h"

#include <stdlib.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

#include "lwip/def.h"
#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#if defined(LWIP_TCPIP_CORE_LOCKING) && LWIP_TCPIP_CORE_LOCKING
#include "lwip/tcpip.h"
#define FRT_LWIP_LOCK()   LOCK_TCPIP_CORE()
#define FRT_LWIP_UNLOCK() UNLOCK_TCPIP_CORE()
#else
#error "hml_port_freertos raw UDP API requires LWIP_TCPIP_CORE_LOCKING=1 (set in lwipopts.h)"
#endif

#ifndef HML_PORT_FREERTOS_RXQ_LEN
#define HML_PORT_FREERTOS_RXQ_LEN 8u
#endif

typedef struct frt_rx_item {
  struct pbuf *p;
  u16_t len;
} frt_rx_item;

struct hml_sock {
  struct udp_pcb *pcb;
  QueueHandle_t rxq;
  ip4_addr_t dest_ip;
  u16_t dest_port;
  uint8_t bound;
  volatile uint32_t rx_drops; /* written by tcpip thread under lock */
};

static volatile uint32_t g_frt_rx_drops = 0u;
static TickType_t g_frt_last_tick = 0u;
static uint64_t g_frt_tick_high = 0ull;

static void frt_rx_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                      const ip_addr_t *addr, u16_t port) {
  hml_sock_t *s = (hml_sock_t *)arg;
  (void)pcb;
  (void)addr;
  (void)port;
  if (p == NULL) return;
  if (s == NULL || s->rxq == NULL) {
    g_frt_rx_drops++;
    pbuf_free(p);
    return;
  }
  frt_rx_item item;
  item.p = p;
  item.len = (u16_t)p->tot_len;
  /* Never block inside the tcpip thread; count queue overflows explicitly. */
  if (xQueueSend(s->rxq, &item, 0) != pdTRUE) {
    s->rx_drops++;
    g_frt_rx_drops++;
    pbuf_free(p);
  }
}

static TickType_t frt_ticks(int timeout_ms) {
  if (timeout_ms < 0) return portMAX_DELAY;
  if (timeout_ms == 0) return (TickType_t)0;
  TickType_t t = pdMS_TO_TICKS((uint32_t)timeout_ms);
  return (t == (TickType_t)0) ? (TickType_t)1 : t;
}

hml_status hml_frt_impl_udp_create(hml_sock_t **out, uint32_t bind_ip, uint16_t bind_port,
                                   bool broadcast) {
  if (out == NULL) return HML_ERR_ARG;
  *out = NULL;

  hml_sock_t *s = (hml_sock_t *)calloc(1, sizeof(*s));
  if (s == NULL) return HML_ERR_NOMEM;
  s->rxq = xQueueCreate(HML_PORT_FREERTOS_RXQ_LEN, sizeof(frt_rx_item));
  if (s->rxq == NULL) {
    free(s);
    return HML_ERR_NOMEM;
  }

  FRT_LWIP_LOCK();
  s->pcb = udp_new();
  if (s->pcb == NULL) {
    FRT_LWIP_UNLOCK();
    vQueueDelete(s->rxq);
    free(s);
    return HML_ERR_IO;
  }
#if defined(PCB_FLAG_BROADCAST)
  if (broadcast) s->pcb->flags |= PCB_FLAG_BROADCAST;
#else
  (void)broadcast;
#endif

  if (bind_port != 0) {
    ip_addr_t a;
    ip_addr_set_ip4_u32(&a, lwip_htonl(bind_ip));
    if (udp_bind(s->pcb, &a, bind_port) != ERR_OK) {
      udp_remove(s->pcb);
      FRT_LWIP_UNLOCK();
      vQueueDelete(s->rxq);
      free(s);
      return HML_ERR_IO;
    }
    s->bound = 1;
  }
  udp_recv(s->pcb, frt_rx_cb, s);
  FRT_LWIP_UNLOCK();
  *out = s;
  return HML_OK;
}

hml_status hml_frt_impl_set_dest(hml_sock_t *s, uint32_t ip, uint16_t port) {
  if (s == NULL) return HML_ERR_ARG;
  if (s->pcb == NULL) return HML_ERR_STATE;
  FRT_LWIP_LOCK();
  s->dest_ip.addr = lwip_htonl(ip);
  s->dest_port = port;
  FRT_LWIP_UNLOCK();
  return HML_OK;
}

hml_status hml_frt_impl_send(hml_sock_t *s, const void *buf, size_t n) {
  if (s == NULL || (buf == NULL && n != 0)) return HML_ERR_ARG;
  if (s->pcb == NULL) return HML_ERR_STATE;
  if (n > 0xffffu) return HML_ERR_TOOLARGE;
  if (n == 0) return HML_OK;

  FRT_LWIP_LOCK();
  struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM);
  if (p == NULL) {
    FRT_LWIP_UNLOCK();
    return HML_ERR_NOMEM;
  }
  if (pbuf_take(p, buf, (u16_t)n) != ERR_OK) {
    pbuf_free(p);
    FRT_LWIP_UNLOCK();
    return HML_ERR_IO;
  }
  /* udp_sendto() borrows our pbuf without freeing it. */
  ip_addr_t dip;
  ip_addr_set_ip4_u32(&dip, s->dest_ip.addr);
  err_t e = udp_sendto(s->pcb, p, &dip, s->dest_port);
  pbuf_free(p);
  FRT_LWIP_UNLOCK();

  if (e == ERR_OK) return HML_OK;
  if (e == ERR_MEM || e == ERR_RTE) return HML_ERR_AGAIN;
  return HML_ERR_IO;
}

hml_status hml_frt_impl_recv(hml_sock_t *s, void *buf, size_t cap, size_t *n, int timeout_ms) {
  if (s == NULL || buf == NULL || n == NULL) return HML_ERR_ARG;
  *n = 0;
  if (s->pcb == NULL) return HML_ERR_STATE;

  frt_rx_item item;
  if (xQueueReceive(s->rxq, &item, frt_ticks(timeout_ms)) != pdTRUE) {
    return (timeout_ms == 0) ? HML_ERR_AGAIN : HML_ERR_TIMEOUT;
  }
  size_t total = (size_t)item.len;
  size_t copy = (total < cap) ? total : cap;
  if (copy > 0) pbuf_copy_partial(item.p, buf, (u16_t)copy, 0);
  FRT_LWIP_LOCK();
  pbuf_free(item.p);
  FRT_LWIP_UNLOCK();
  *n = copy;
  return HML_OK;
}

void hml_frt_impl_close(hml_sock_t *s) {
  if (s == NULL) return;
  if (s->pcb != NULL) {
    FRT_LWIP_LOCK();
    udp_remove(s->pcb);
    FRT_LWIP_UNLOCK();
  }
  if (s->rxq != NULL) {
    frt_rx_item item;
    while (xQueueReceive(s->rxq, &item, 0) == pdTRUE) {
      if (item.p != NULL) {
        FRT_LWIP_LOCK();
        pbuf_free(item.p);
        FRT_LWIP_UNLOCK();
      }
    }
    vQueueDelete(s->rxq);
  }
  free(s);
}

uint64_t hml_frt_impl_clock_us(void) {
  /* Extend 16/32-bit TickType_t across rollovers and avoid uint64 overflow. */
  FRT_LWIP_LOCK();
  TickType_t now = xTaskGetTickCount();
  if (now < g_frt_last_tick) {
    g_frt_tick_high += (uint64_t)((TickType_t)~(TickType_t)0) + 1ull;
  }
  g_frt_last_tick = now;
  uint64_t total_ticks = g_frt_tick_high + (uint64_t)now;
  FRT_LWIP_UNLOCK();

#if defined(configTICK_RATE_HZ)
  const uint64_t rate = (uint64_t)configTICK_RATE_HZ;
  return (total_ticks / rate) * 1000000ull + ((total_ticks % rate) * 1000000ull) / rate;
#else
  return total_ticks * (uint64_t)portTICK_PERIOD_MS * 1000ull;
#endif
}

uint32_t hml_frt_impl_sock_rx_drops(const hml_sock_t *s) {
  if (s == NULL) return 0u;
  FRT_LWIP_LOCK();
  uint32_t drops = s->rx_drops;
  FRT_LWIP_UNLOCK();
  return drops;
}

uint32_t hml_frt_impl_total_rx_drops(void) {
  FRT_LWIP_LOCK();
  uint32_t drops = g_frt_rx_drops;
  FRT_LWIP_UNLOCK();
  return drops;
}
