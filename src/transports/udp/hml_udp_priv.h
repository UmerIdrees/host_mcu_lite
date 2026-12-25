#ifndef HML_UDP_PRIV_H
#define HML_UDP_PRIV_H

#include "hml/hml_port.h"
#include "hml/hml_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The "udp" hml_xport_ops vtable. */
const hml_xport_ops *hml_udp_ops(void);

/* Register "udp" in the hml_transport registry. Idempotent. */
hml_status hml_udp_register(void);

/*
 * hml_dest_cfg.ipv4 holds an IPv4 address as a host-order uint32_t with the
 * first octet in the MSB (e.g. 0x7F000001u for 127.0.0.1, serialized on the
 * wire via hml_put_be32), which is the exact format hml_sock_set_dest() takes
 * before applying htonl(). Return it unchanged on all host endiannesses.
 */
static inline uint32_t hml_ipv4_ne_to_host(uint32_t ip_ne) { return ip_ne; }

#ifdef __cplusplus
}
#endif

#endif /* HML_UDP_PRIV_H */
