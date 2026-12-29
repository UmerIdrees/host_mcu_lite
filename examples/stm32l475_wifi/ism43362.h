#ifndef ISM43362_H
#define ISM43362_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ISM_MAX_UDP_PAYLOAD 1460u

/* Hardware reset & drain initial "\r\n> " prompt. Returns true on success. */
bool ism_reset(char *rx_dbg, size_t rx_dbg_cap);

/* Raw command transaction over 16-bit SPI3. Returns received byte count or -1. */
int ism_cmd_ex(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_cap, uint32_t timeout_ms);

/* Convenience wrapper for NUL-terminated ASCII AT commands (must include '\r'). */
int ism_at(const char *cmd, char *rx, size_t rx_cap, uint32_t timeout_ms);

/* Query firmware version string via "I?\r". */
bool ism_get_version(char *out, size_t cap);

/* Join WPA2/WPA/Open Wi-Fi network using DHCP; outputs IPv4 (host byte order) and dotted string. */
bool ism_wifi_join(const char *ssid, const char *pass, uint32_t *ip_out, char *ip_str,
                   size_t ip_str_cap);

/* Start UDP server listener on socket 0 at local_port. */
bool ism_udp_server_start(uint16_t local_port);

/* Poll UDP server for one incoming datagram. If received, fills buf and queries peer IP/port. */
int ism_udp_server_poll(uint8_t *buf, size_t cap, uint32_t *peer_ip, uint16_t *peer_port);

/* Stop UDP server on socket 0. */
bool ism_udp_server_stop(void);

/* Open UDP client on socket 0 bound to local_port targeting dst_ip:dst_port. */
bool ism_udp_client_open(uint16_t local_port, uint32_t dst_ip, uint16_t dst_port);

/* Close UDP client on socket 0. */
bool ism_udp_client_close(void);

/* Send one UDP datagram (max 1460 B) on currently open client socket 0. */
bool ism_udp_send(const uint8_t *data, size_t len);

/* Format host-byte-order IPv4 address as dotted-quad string. */
void ism_ip_to_str(uint32_t ip, char *out, size_t cap);

/* Parse dotted-quad string into host-byte-order IPv4 address. */
bool ism_parse_ip(const char *s, uint32_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ISM43362_H */
