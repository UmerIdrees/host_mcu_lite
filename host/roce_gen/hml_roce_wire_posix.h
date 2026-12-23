#ifndef HML_ROCE_WIRE_POSIX_H
#define HML_ROCE_WIRE_POSIX_H

/*
 * POSIX wire backend for src/transports/rocev2/hml_rocev2.c.
 *
 * Lives under host/ (outside src/) so src/ stays 100% #ifdef-free and free of
 * POSIX socket headers (enforced by tests/m5_ports/test_core_no_ifdef.c).
 *
 * Provides:
 *   - HML_ROCE_WIRE_UDP_PAYLOAD: SOCK_DGRAM with IP_PMTUDISC_DO (DF=1, ip_id=0)
 *     + SO_NO_CHECK + getsockname()/route-probe src_ip/src_port resolution so
 *     the Annex A17 ICRC matches the kernel's outer IPv4/UDP header with zero
 *     root privileges (directly accepted by Linux rdma_rxe and ConnectX).
 *   - HML_ROCE_WIRE_RAW_IP: SOCK_RAW + IP_HDRINCL (root / CAP_NET_RAW).
 */

#ifdef __cplusplus
extern "C" {
#endif

void hml_roce_posix_wire_register(void);

#ifdef __cplusplus
}
#endif

#endif /* HML_ROCE_WIRE_POSIX_H */
