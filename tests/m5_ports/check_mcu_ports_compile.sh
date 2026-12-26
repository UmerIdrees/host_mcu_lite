#!/usr/bin/env bash
#
# check_mcu_ports_compile.sh -- Cross-compile verification for embedded C11 core
# and the real HML_PORT_HAVE_ESP_IDF / HML_PORT_HAVE_FREERTOS port paths.
#
# Uses arm-none-eabi-gcc (-Os, Cortex-M4 Thumb-2, -Wall -Wextra -Wpedantic -Werror)
# and prints exact Flash (.text/.rodata) and RAM (.data/.bss) footprints.
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"

CC="${CROSS_CC:-arm-none-eabi-gcc}"
SIZE_TOOL="${CROSS_SIZE:-arm-none-eabi-size}"

if ! command -v "${CC}" >/dev/null 2>&1; then
  echo "[SKIP] ${CC} not found; cannot cross-compile MCU targets." >&2
  exit 77
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

mkdir -p "${TMP_DIR}/obj" "${TMP_DIR}/mock/lwip" "${TMP_DIR}/mock/sys"

# Minimal POSIX/lwIP/FreeRTOS/ESP-IDF header shims purely to verify syntax,
# signatures, and zero-warning compilation of the real embedded port paths.
cat > "${TMP_DIR}/mock/esp_timer.h" <<'EOF'
#ifndef MOCK_ESP_TIMER_H
#define MOCK_ESP_TIMER_H
#include <stdint.h>
int64_t esp_timer_get_time(void);
#endif
EOF

cat > "${TMP_DIR}/mock/sys/select.h" <<'EOF'
#ifndef MOCK_SYS_SELECT_H
#define MOCK_SYS_SELECT_H
#ifndef FD_SETSIZE
#define FD_SETSIZE 64
#endif
typedef struct { unsigned long bits[4]; } fd_set;
struct timeval { long tv_sec; long tv_usec; };
#define FD_ZERO(p) ((void)sizeof(*(p)))
#define FD_SET(fd, p) ((void)(fd), (void)(p))
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/sockets.h" <<'EOF'
#ifndef MOCK_LWIP_SOCKETS_H
#define MOCK_LWIP_SOCKETS_H
#include <stddef.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/types.h>
typedef uint32_t socklen_t;
struct in_addr { uint32_t s_addr; };
struct sockaddr { uint16_t sa_family; char sa_data[14]; };
struct sockaddr_in { uint16_t sin_family; uint16_t sin_port; struct in_addr sin_addr; char sin_zero[8]; };
#define AF_INET 2
#define SOCK_DGRAM 2
#define IPPROTO_UDP 17
#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_BROADCAST 6
#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 1
#endif
#ifndef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN
#endif
uint32_t htonl(uint32_t x);
uint16_t htons(uint16_t x);
int lwip_socket(int domain, int type, int protocol);
int lwip_setsockopt(int s, int level, int optname, const void *optval, socklen_t optlen);
int lwip_bind(int s, const struct sockaddr *name, socklen_t namelen);
int lwip_fcntl(int s, int cmd, int val);
int lwip_close(int s);
ssize_t lwip_sendto(int s, const void *data, size_t size, int flags, const struct sockaddr *to, socklen_t tolen);
ssize_t lwip_recvfrom(int s, void *mem, size_t len, int flags, struct sockaddr *from, socklen_t *fromlen);
int lwip_select(int maxfdp1, fd_set *readset, fd_set *writeset, fd_set *exceptset, struct timeval *timeout);
#endif
EOF

cat > "${TMP_DIR}/mock/FreeRTOS.h" <<'EOF'
#ifndef MOCK_FREERTOS_H
#define MOCK_FREERTOS_H
#include <stdint.h>
typedef uint32_t TickType_t;
typedef long BaseType_t;
typedef void *QueueHandle_t;
#define pdTRUE ((BaseType_t)1)
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define configTICK_RATE_HZ 1000u
#define portTICK_PERIOD_MS ((TickType_t)1u)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#endif
EOF

cat > "${TMP_DIR}/mock/queue.h" <<'EOF'
#ifndef MOCK_QUEUE_H
#define MOCK_QUEUE_H
#include "FreeRTOS.h"
#include <stddef.h>
QueueHandle_t xQueueCreate(uint32_t len, size_t item_size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *buf, TickType_t wait);
void vQueueDelete(QueueHandle_t q);
#endif
EOF

cat > "${TMP_DIR}/mock/task.h" <<'EOF'
#ifndef MOCK_TASK_H
#define MOCK_TASK_H
#include "FreeRTOS.h"
TickType_t xTaskGetTickCount(void);
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/def.h" <<'EOF'
#ifndef MOCK_LWIP_DEF_H
#define MOCK_LWIP_DEF_H
#include <stdint.h>
uint32_t lwip_htonl(uint32_t x);
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/tcpip.h" <<'EOF'
#ifndef MOCK_LWIP_TCPIP_H
#define MOCK_LWIP_TCPIP_H
void sys_lock_tcpip_core(void);
void sys_unlock_tcpip_core(void);
#define LOCK_TCPIP_CORE()   sys_lock_tcpip_core()
#define UNLOCK_TCPIP_CORE() sys_unlock_tcpip_core()
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/err.h" <<'EOF'
#ifndef MOCK_LWIP_ERR_H
#define MOCK_LWIP_ERR_H
#include <stdint.h>
#define LWIP_TCPIP_CORE_LOCKING 1
typedef int8_t err_t;
typedef uint16_t u16_t;
#define ERR_OK 0
#define ERR_MEM (-1)
#define ERR_RTE (-4)
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/ip_addr.h" <<'EOF'
#ifndef MOCK_LWIP_IP_ADDR_H
#define MOCK_LWIP_IP_ADDR_H
#include <stdint.h>
typedef struct { uint32_t addr; } ip4_addr_t;
typedef struct { ip4_addr_t u_addr; uint8_t type; } ip_addr_t;
static inline void ip_addr_set_ip4_u32(ip_addr_t *a, uint32_t v) { a->u_addr.addr = v; a->type = 0; }
uint32_t htonl(uint32_t x);
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/pbuf.h" <<'EOF'
#ifndef MOCK_LWIP_PBUF_H
#define MOCK_LWIP_PBUF_H
#include "lwip/err.h"
typedef enum { PBUF_TRANSPORT = 0, PBUF_RAW = 4 } pbuf_layer;
typedef enum { PBUF_RAM = 0, PBUF_POOL = 2 } pbuf_type;
struct pbuf { u16_t tot_len; u16_t len; };
struct pbuf *pbuf_alloc(pbuf_layer l, u16_t length, pbuf_type type);
err_t pbuf_take(struct pbuf *buf, const void *dataptr, u16_t len);
u16_t pbuf_copy_partial(const struct pbuf *p, void *dataptr, u16_t len, u16_t offset);
uint8_t pbuf_free(struct pbuf *p);
#endif
EOF

cat > "${TMP_DIR}/mock/lwip/udp.h" <<'EOF'
#ifndef MOCK_LWIP_UDP_H
#define MOCK_LWIP_UDP_H
#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#define PCB_FLAG_BROADCAST 0x04u
struct udp_pcb { uint8_t flags; };
typedef void (*udp_recv_fn)(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
struct udp_pcb *udp_new(void);
err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg);
err_t udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port);
void udp_remove(struct udp_pcb *pcb);
#endif
EOF

COMMON_FLAGS=(
  -std=c11 -Os -mcpu=cortex-m4 -mthumb
  -Wall -Wextra -Wpedantic -Wshadow -Werror
  -DHML_NO_POSIX=1
  "-I${ROOT_DIR}/include"
  "-I${ROOT_DIR}/src/transports/udp"
  "-I${ROOT_DIR}/src/transports/rocev2"
  "-I${ROOT_DIR}/src/control"
  "-I${ROOT_DIR}/src/bridge"
)

echo "=== [1/3] Cross-compiling HML embedded library (ARM Cortex-M4 -Os) ==="
MCU_SRCS=(
  src/protocol/hml_crc.c
  src/protocol/hml_protocol.c
  src/core/hml_stream.c
  src/core/hml_transport.c
  src/core/hml_latency.c
  src/core/hml_reasm.c
  src/transports/udp/hml_udp.c
  src/transports/rocev2/hml_rocev2.c
  src/control/hml_ctrl_codec.c
  src/control/hml_discovery.c
  src/control/hml_control.c
  src/bridge/hml_bridge.c
  src/bridge/hml_bridge_control.c
)
for src in "${MCU_SRCS[@]}"; do
  "${CC}" "${COMMON_FLAGS[@]}" -c "${ROOT_DIR}/${src}" -o "${TMP_DIR}/obj/$(basename "${src}").o"
done
"${SIZE_TOOL}" -t "${TMP_DIR}/obj/"*.o

echo "=== [2/3] Cross-compiling real ESP-IDF port path (HML_PORT_HAVE_ESP_IDF=1) ==="
"${CC}" "${COMMON_FLAGS[@]}" -DHML_PORT_HAVE_ESP_IDF=1 "-I${TMP_DIR}/mock" "-I${ROOT_DIR}/ports/esp_idf" \
  -c "${ROOT_DIR}/ports/esp_idf/hml_port_esp.c" -o "${TMP_DIR}/obj/hml_port_esp.o"
"${CC}" "${COMMON_FLAGS[@]}" -DHML_PORT_HAVE_ESP_IDF=1 "-I${TMP_DIR}/mock" "-I${ROOT_DIR}/ports/esp_idf" \
  -c "${ROOT_DIR}/ports/esp_idf/hml_port_esp_real.c" -o "${TMP_DIR}/obj/hml_port_esp_real.o"
"${SIZE_TOOL}" -t "${TMP_DIR}/obj/hml_port_esp.o" "${TMP_DIR}/obj/hml_port_esp_real.o"

echo "=== [3/3] Cross-compiling real FreeRTOS+lwIP port path (HML_PORT_HAVE_FREERTOS=1) ==="
"${CC}" "${COMMON_FLAGS[@]}" -DHML_PORT_HAVE_FREERTOS=1 "-I${TMP_DIR}/mock" "-I${ROOT_DIR}/ports/freertos_lwip" \
  -c "${ROOT_DIR}/ports/freertos_lwip/hml_port_freertos.c" -o "${TMP_DIR}/obj/hml_port_freertos.o"
"${CC}" "${COMMON_FLAGS[@]}" -DHML_PORT_HAVE_FREERTOS=1 "-I${TMP_DIR}/mock" "-I${ROOT_DIR}/ports/freertos_lwip" \
  -c "${ROOT_DIR}/ports/freertos_lwip/hml_port_freertos_real.c" -o "${TMP_DIR}/obj/hml_port_freertos_real.o"
"${SIZE_TOOL}" -t "${TMP_DIR}/obj/hml_port_freertos.o" "${TMP_DIR}/obj/hml_port_freertos_real.o"

echo "PASS: Embedded core + real ESP-IDF & FreeRTOS ports cross-compiled cleanly with -Werror."
