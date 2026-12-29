#include "ism43362.h"
#include "stm32l475_hal_min.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Static TX/RX scratch buffers (keep stack small & avoid malloc churn). */
static uint8_t g_tx_buf[1504];
static uint8_t g_rx_buf[1600];

static bool wait_drdy(bool want_high, uint32_t timeout_ms) {
  uint32_t start = stm32_millis();
  while ((uint32_t)(stm32_millis() - start) < timeout_ms) {
    stm32_iwdg_kick();
    if (ism_pin_drdy() == want_high) return true;
  }
  return ism_pin_drdy() == want_high;
}

static size_t spi_read_resp(uint8_t *rx, size_t rx_cap, uint32_t timeout_ms) {
  if (!wait_drdy(true, timeout_ms)) return 0u;
  ism_pin_nss(true);
  stm32_delay_us(15u);

  size_t n = 0u;
  uint32_t start = stm32_millis();
  while (ism_pin_drdy()) {
    uint16_t hw = spi3_xfer16(0x0A0Au);
    if (rx && n + 2u < rx_cap) {
      rx[n++] = (uint8_t)(hw & 0xFFu);
      rx[n++] = (uint8_t)((hw >> 8) & 0xFFu);
    } else if (rx && n + 1u < rx_cap) {
      rx[n++] = (uint8_t)(hw & 0xFFu);
    }
    if ((uint32_t)(stm32_millis() - start) >= timeout_ms || n >= 2048u) break;
  }

  stm32_delay_us(5u);
  ism_pin_nss(false);
  if (rx && rx_cap > 0u) rx[n < rx_cap ? n : (rx_cap - 1u)] = '\0';
  return n;
}

static bool has_ok(const char *resp, size_t len) {
  if (!resp || len < 2u) return false;
  for (size_t i = 0u; i + 1u < len; i++) {
    if (resp[i] == 'O' && resp[i + 1u] == 'K') return true;
  }
  return false;
}

bool ism_reset(char *rx_dbg, size_t rx_dbg_cap) {
  ism_pin_wakeup(false);
  ism_pin_nss(false);
  ism_pin_rst(true);
  stm32_delay_ms(15u);
  ism_pin_rst(false);

  if (!wait_drdy(true, 3000u)) return false;

  uint8_t *dst = rx_dbg ? (uint8_t *)rx_dbg : g_rx_buf;
  size_t cap = rx_dbg ? rx_dbg_cap : sizeof(g_rx_buf);
  size_t n = spi_read_resp(dst, cap, 3000u);
  if (n < 2u) return false;

  /* Expect prompt ending with "> " (ignore trailing 0x15 NAK pad bytes). */
  for (size_t i = 0u; i < n; i++) {
    if (dst[i] == '>') return true;
  }
  return false;
}

int ism_cmd_ex(const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_cap, uint32_t timeout_ms) {
  if (!tx || tx_len == 0u) return -1;
  if (!wait_drdy(true, timeout_ms)) return -1;

  ism_pin_nss(true);
  stm32_delay_us(15u);

  /* Send pairs as little-endian 16-bit halfwords (lo byte transmitted first in SPI16?
   * NOTE: STM32 SPI16 sends MSB first on the wire; ISM43362 expects byte[0] in LSB
   * and byte[1] in MSB matching STM32CubeL4 es_wifi_io.c halfword cast). */
  size_t pairs = tx_len / 2u;
  for (size_t i = 0u; i < pairs; i++) {
    uint16_t hw = (uint16_t)tx[i * 2u] | ((uint16_t)tx[i * 2u + 1u] << 8);
    (void)spi3_xfer16(hw);
  }
  if (tx_len & 1u) {
    /* Pad final odd byte with 0x0A ('\n') per Inventek SPI protocol spec. */
    uint16_t hw = (uint16_t)tx[tx_len - 1u] | (0x0Au << 8);
    (void)spi3_xfer16(hw);
  }

  stm32_delay_us(5u);
  ism_pin_nss(false);

  /* Wait for CMD_DATA_RDY to drop LOW (module busy), then rise HIGH (response ready).
   * Note: very fast commands may already drop and rise within a few us, so keep the
   * LOW wait short and rely on the HIGH wait + prompt check. */
  (void)wait_drdy(false, 20u);
  size_t n = spi_read_resp(rx, rx_cap, timeout_ms);
  return (n > 0u) ? (int)n : -1;
}

int ism_at(const char *cmd, char *rx, size_t rx_cap, uint32_t timeout_ms) {
  if (!cmd) return -1;
  size_t len = strlen(cmd);
  uint8_t *dst = rx ? (uint8_t *)rx : g_rx_buf;
  size_t cap = rx ? rx_cap : sizeof(g_rx_buf);
  return ism_cmd_ex((const uint8_t *)cmd, len, dst, cap, timeout_ms);
}

bool ism_get_version(char *out, size_t cap) {
  int n = ism_at("I?\r", (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
  if (n <= 0) return false;
  if (out && cap > 0u) {
    size_t j = 0u;
    for (int i = 0; i < n && j + 1u < cap; i++) {
      uint8_t c = g_rx_buf[i];
      if (c == 0x15u || c == '\0') continue;
      if (c == '\r' || c == '\n') {
        if (j > 0u && out[j - 1u] != ' ') out[j++] = ' ';
      } else {
        out[j++] = (char)c;
      }
    }
    while (j > 0u && (out[j - 1u] == ' ' || out[j - 1u] == '>')) j--;
    out[j] = '\0';
  }
  return true;
}

void ism_ip_to_str(uint32_t ip, char *out, size_t cap) {
  if (!out || cap == 0u) return;
  snprintf(out, cap, "%u.%u.%u.%u",
           (unsigned)((ip >> 24) & 0xFFu),
           (unsigned)((ip >> 16) & 0xFFu),
           (unsigned)((ip >> 8) & 0xFFu),
           (unsigned)(ip & 0xFFu));
}

bool ism_parse_ip(const char *s, uint32_t *out) {
  if (!s || !out) return false;
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
  if (a > 255u || b > 255u || c > 255u || d > 255u) return false;
  *out = (a << 24) | (b << 16) | (c << 8) | d;
  return true;
}

static bool extract_ipv4_from_text(const char *txt, size_t len, uint32_t *ip_out) {
  for (size_t i = 0u; i < len; i++) {
    if (txt[i] >= '0' && txt[i] <= '9') {
      unsigned a = 0, b = 0, c = 0, d = 0;
      if (sscanf(txt + i, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
        if (a > 0u && a <= 255u && b <= 255u && c <= 255u && d <= 255u) {
          *ip_out = (a << 24) | (b << 16) | (c << 8) | d;
          return true;
        }
      }
    }
  }
  return false;
}

bool ism_wifi_join(const char *ssid, const char *pass, uint32_t *ip_out, char *ip_str,
                   size_t ip_str_cap) {
  if (!ssid || !pass) return false;
  char cmd[128];

  /* Disconnect any stale session first (ignore error). */
  (void)ism_at("CD\r", NULL, 0u, 2000u);

  snprintf(cmd, sizeof(cmd), "C1=%s\r", ssid);
  int n = ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
  if (n <= 0 || !has_ok((char *)g_rx_buf, (size_t)n)) return false;

  snprintf(cmd, sizeof(cmd), "C2=%s\r", pass);
  n = ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
  if (n <= 0 || !has_ok((char *)g_rx_buf, (size_t)n)) return false;

  /* Try WPA2-AES (4), then WPA2-Mixed (3), then Open (0) if password empty. */
  const int sec_modes[3] = { pass[0] ? 4 : 0, 3, 2 };
  bool joined = false;
  for (int i = 0; i < (pass[0] ? 3 : 1); i++) {
    snprintf(cmd, sizeof(cmd), "C3=%d\r", sec_modes[i]);
    n = ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
    if (n <= 0 || !has_ok((char *)g_rx_buf, (size_t)n)) continue;

    n = ism_at("C4=1\r", (char *)g_rx_buf, sizeof(g_rx_buf), 2000u); /* DHCP */
    if (n <= 0 || !has_ok((char *)g_rx_buf, (size_t)n)) continue;

    n = ism_at("C0\r", (char *)g_rx_buf, sizeof(g_rx_buf), 25000u);
    if (n > 0 && (has_ok((char *)g_rx_buf, (size_t)n) ||
                  strstr((char *)g_rx_buf, "Already connected") != NULL)) {
      joined = true;
      break;
    }
  }
  /* Even if C0 response raced or timed out slightly early, verify via C?. */
  uint32_t ip = 0u;
  for (int attempt = 0; attempt < 6; attempt++) {
    n = ism_at("C?\r", (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
    if (n > 0 && extract_ipv4_from_text((char *)g_rx_buf, (size_t)n, &ip)) {
      joined = true;
      break;
    }
    stm32_delay_ms(400u);
  }
  if (!joined || ip == 0u) return false;
  if (ip_out) *ip_out = ip;
  if (ip_str && ip_str_cap > 0u) ism_ip_to_str(ip, ip_str, ip_str_cap);
  return true;
}

bool ism_udp_server_start(uint16_t local_port) {
  char cmd[48];
  (void)ism_at("P0=0\r", NULL, 0u, 1000u);
  (void)ism_at("P5=0\r", NULL, 0u, 1000u);
  (void)ism_at("P6=0\r", NULL, 0u, 1000u);
  if (ism_at("P1=1\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  snprintf(cmd, sizeof(cmd), "P2=%u\r", (unsigned)local_port);
  if (ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  if (ism_at("R1=1460\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  if (ism_at("R2=50\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  if (ism_at("R3=0\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  if (ism_at("S2=1000\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;
  int n = ism_at("P5=1\r", (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
  return (n > 0 && has_ok((char *)g_rx_buf, (size_t)n));
}

bool ism_udp_server_stop(void) {
  (void)ism_at("P0=0\r", NULL, 0u, 1000u);
  int n = ism_at("P5=0\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u);
  return (n > 0 && has_ok((char *)g_rx_buf, (size_t)n));
}

/* Parse remote IP & port from ISM43362 "P?\r" response:
 * Typical format: "\r\n<proto>,<local_ip>,<local_port>,<remote_ip>,<remote_port>,..."
 * e.g. "\r\n1,192.168.100.42,55102,192.168.100.10,55101,..." */
static bool parse_peer_from_pquery(const char *txt, size_t len, uint32_t *peer_ip,
                                   uint16_t *peer_port) {
  const char *p = txt;
  const char *end = txt + len;
  while (p < end && (*p == '\r' || *p == '\n' || *p == 0x15 || *p == ' ')) p++;
  /* Expected fields separated by commas:
   * 0: proto (1=UDP)
   * 1: host/remote IP (wait: some fw versions print remote_ip first! Check both orders!) */
  const char *fields[8];
  size_t flens[8];
  int nf = 0;
  while (p < end && nf < 8) {
    if (*p == '\r' || *p == '\n' || *p == '\0') break;
    fields[nf] = p;
    const char *c = p;
    while (c < end && *c != ',' && *c != '\r' && *c != '\n') c++;
    flens[nf] = (size_t)(c - p);
    nf++;
    p = (c < end && *c == ',') ? (c + 1) : c;
  }
  /* Verified on ISM43362 C3.5.2.5.STM (B-L475E-IOT01A):
   *   P? -> "<proto>,<remote_ip>,<local_port>,<host_ip>,<remote_port>,..."
   *   e.g.  "1,192.168.100.28,55102,0.0.0.0,54469,0,1,1,0,0,0,7200000" */
  if (nf >= 5) {
    char ip_tmp[32];
    char port_tmp[16];
    size_t il = (flens[1] < sizeof(ip_tmp) - 1u) ? flens[1] : (sizeof(ip_tmp) - 1u);
    size_t pl = (flens[4] < sizeof(port_tmp) - 1u) ? flens[4] : (sizeof(port_tmp) - 1u);
    memcpy(ip_tmp, fields[1], il);
    ip_tmp[il] = '\0';
    memcpy(port_tmp, fields[4], pl);
    port_tmp[pl] = '\0';
    uint32_t rip = 0u;
    unsigned rport = (unsigned)strtoul(port_tmp, NULL, 10);
    if (ism_parse_ip(ip_tmp, &rip) && rip != 0u && rport > 0u && rport <= 65535u) {
      if (peer_ip) *peer_ip = rip;
      if (peer_port) *peer_port = (uint16_t)rport;
      return true;
    }
  }
  /* Fallback for alternate eS-WiFi firmware revisions. */
  uint32_t found_ip = 0u;
  uint16_t found_port = 0u;
  for (int i = 0; i < nf; i++) {
    char tmp[32];
    size_t tl = (flens[i] < sizeof(tmp) - 1u) ? flens[i] : (sizeof(tmp) - 1u);
    memcpy(tmp, fields[i], tl);
    tmp[tl] = '\0';
    uint32_t ip = 0u;
    if (ism_parse_ip(tmp, &ip) && ip != 0u && i + 1 < nf) {
      char ptmp[16];
      size_t pl = (flens[i + 1] < sizeof(ptmp) - 1u) ? flens[i + 1] : (sizeof(ptmp) - 1u);
      memcpy(ptmp, fields[i + 1], pl);
      ptmp[pl] = '\0';
      unsigned port = (unsigned)strtoul(ptmp, NULL, 10);
      if (port > 0u && port <= 65535u) {
        found_ip = ip;
        found_port = (uint16_t)port;
      }
    }
  }
  if (found_ip != 0u && found_port != 0u) {
    if (peer_ip) *peer_ip = found_ip;
    if (peer_port) *peer_port = found_port;
    return true;
  }
  return false;
}

int ism_udp_server_poll(uint8_t *buf, size_t cap, uint32_t *peer_ip, uint16_t *peer_port) {
  int n = ism_at("R0\r", (char *)g_rx_buf, sizeof(g_rx_buf), 300u);
  if (n <= 0) return 0;

  /* Trim trailing SPI pad (0x15 NAK) and whitespace after "\r\n> ". */
  int end = n;
  while (end > 0 && (g_rx_buf[end - 1] == 0x15u || g_rx_buf[end - 1] == ' ' ||
                     g_rx_buf[end - 1] == '>' || g_rx_buf[end - 1] == '\0')) {
    end--;
  }
  /* Find leading "\r\n" skipping any leading 0x15 pad. */
  int start = 0;
  while (start < end && (g_rx_buf[start] == 0x15u || g_rx_buf[start] == '\r' ||
                         g_rx_buf[start] == '\n')) {
    start++;
  }
  if (start >= end) return 0;

  /* Binary-safe: scan BACKWARD from end for the trailing "\r\nOK" marker so
   * arbitrary binary bytes (HMLC / HML1 OTA chunks) containing "\r\n" never
   * truncate the datagram. */
  int ok_pos = -1;
  for (int i = end - 4; i >= start; i--) {
    if (g_rx_buf[i] == '\r' && g_rx_buf[i + 1] == '\n' &&
        g_rx_buf[i + 2] == 'O' && g_rx_buf[i + 3] == 'K') {
      ok_pos = i;
      break;
    }
  }
  if (ok_pos <= start) return 0;
  if ((ok_pos - start) >= 5 && memcmp(g_rx_buf + start, "ERROR", 5) == 0) return 0;

  int dlen = ok_pos - start;
  if (dlen <= 0) return 0;
  if (buf && cap > 0u) {
    size_t copy = ((size_t)dlen < cap) ? (size_t)dlen : cap;
    memcpy(buf, g_rx_buf + start, copy);
    if (copy < cap) buf[copy] = '\0';
  }

  /* Query peer IP/port via P? while UDP server still holds last sender. */
  if (peer_ip || peer_port) {
    int pn = ism_at("P?\r", (char *)g_rx_buf, sizeof(g_rx_buf), 500u);
    if (pn > 0) {
      (void)parse_peer_from_pquery((char *)g_rx_buf, (size_t)pn, peer_ip, peer_port);
    }
  }
  return dlen;
}

bool ism_udp_client_open(uint16_t local_port, uint32_t dst_ip, uint16_t dst_port) {
  char cmd[48];
  char ip_s[20];
  ism_ip_to_str(dst_ip, ip_s, sizeof(ip_s));

  (void)ism_at("P0=0\r", NULL, 0u, 1000u);
  (void)ism_at("P5=0\r", NULL, 0u, 1000u);
  (void)ism_at("P6=0\r", NULL, 0u, 1000u);
  if (ism_at("P1=1\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;

  snprintf(cmd, sizeof(cmd), "P2=%u\r", (unsigned)local_port);
  if (ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;

  snprintf(cmd, sizeof(cmd), "P3=%s\r", ip_s);
  if (ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;

  snprintf(cmd, sizeof(cmd), "P4=%u\r", (unsigned)dst_port);
  if (ism_at(cmd, (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;

  if (ism_at("S2=1000\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u) <= 0) return false;

  int n = ism_at("P6=1\r", (char *)g_rx_buf, sizeof(g_rx_buf), 2000u);
  return (n > 0 && has_ok((char *)g_rx_buf, (size_t)n));
}

bool ism_udp_client_close(void) {
  (void)ism_at("P0=0\r", NULL, 0u, 1000u);
  int n = ism_at("P6=0\r", (char *)g_rx_buf, sizeof(g_rx_buf), 1000u);
  return (n > 0 && has_ok((char *)g_rx_buf, (size_t)n));
}

bool ism_udp_send(const uint8_t *data, size_t len) {
  if (!data || len == 0u || len > ISM_MAX_UDP_PAYLOAD) return false;
  int hlen = snprintf((char *)g_tx_buf, sizeof(g_tx_buf), "S3=%u\r", (unsigned)len);
  if (hlen <= 0 || (size_t)hlen + len > sizeof(g_tx_buf)) return false;
  memcpy(g_tx_buf + (size_t)hlen, data, len);
  size_t total = (size_t)hlen + len;

  int n = ism_cmd_ex(g_tx_buf, total, g_rx_buf, sizeof(g_rx_buf), 1000u);
  if (n > 0 && has_ok((char *)g_rx_buf, (size_t)n)) return true;
  /* Some eS-WiFi firmware prints byte count / error without OK; expose once via caller. */
  return false;
}
