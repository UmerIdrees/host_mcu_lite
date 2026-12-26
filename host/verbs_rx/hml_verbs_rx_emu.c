/*
 * hml_verbs_rx_emu.c -- Portable software emulation backend for hml_verbs_rx.
 *
 * Used automatically when no RDMA HCA is present (or when force_emulation is
 * set), enabling host CI and pipeline self-tests without kernel modules.
 */

#include "hml_verbs_rx_priv.h"

#include <stdio.h>
#include <string.h>

hml_status hml_verbs_emu_open(hml_verbs_rx_t *rx) {
  rx->is_emulated = true;
  snprintf(rx->dev_name, sizeof(rx->dev_name), "%s",
           (rx->cfg.dev_name && rx->cfg.dev_name[0]) ? rx->cfg.dev_name : "soft_rxe_sim");

  rx->qp_num   = 0x10001;
  rx->rkey     = 0x20261013;
  rx->lkey     = 0x20261013;
  rx->qp_state = HML_VERBS_QPS_INIT;

  /* Synthetic local GID: fe80::2026:1013 */
  rx->local_gid[0]  = 0xfe;
  rx->local_gid[1]  = 0x80;
  rx->local_gid[12] = 0x20;
  rx->local_gid[13] = 0x26;
  rx->local_gid[14] = 0x10;
  rx->local_gid[15] = 0x13;

  uint32_t to_post = rx->cfg.max_rx_wr ? rx->cfg.max_rx_wr : 128u;
  if (to_post > HML_VERBS_MAX_RX_WR) to_post = HML_VERBS_MAX_RX_WR;
  for (uint32_t i = 0; i < to_post; i++) {
    (void)hml_verbs_emu_post_recv(rx, (uint64_t)(i + 1));
  }

  if (rx->remote_qp != 0u) {
    return hml_verbs_emu_connect(rx, rx->remote_qp, rx->remote_gid, rx->remote_psn);
  }
  return HML_OK;
}

hml_status hml_verbs_emu_connect(hml_verbs_rx_t *rx, uint32_t remote_qp,
                                 const uint8_t gid_copy[16], uint32_t psn24) {
  rx->remote_qp = remote_qp;
  rx->remote_psn = psn24;
  memcpy(rx->remote_gid, gid_copy, 16);
  rx->qp_state = HML_VERBS_QPS_RTS;
  return HML_OK;
}

hml_status hml_verbs_emu_post_recv(hml_verbs_rx_t *rx, uint64_t wr_id) {
  if (rx->rx_wr_count >= HML_VERBS_MAX_RX_WR) {
    return HML_ERR_BUSY;
  }
  rx->rx_wr_ids[rx->rx_wr_tail] = wr_id;
  rx->rx_wr_tail = (rx->rx_wr_tail + 1) % HML_VERBS_MAX_RX_WR;
  rx->rx_wr_count++;
  return HML_OK;
}

int hml_verbs_emu_poll_cq(hml_verbs_rx_t *rx, int max_entries, hml_verbs_wc *wc_list) {
  int reaped = 0;
  while (reaped < max_entries && rx->cqe_count > 0) {
    wc_list[reaped] = rx->cqe_queue[rx->cqe_head];
    rx->cqe_head = (rx->cqe_head + 1) % HML_VERBS_MAX_CQE;
    rx->cqe_count--;

    /* Repost simulated WR slot into emulation ring only (never push hardware WRs). */
    if (rx->cfg.auto_repost_recv && wc_list[reaped].status == HML_VERBS_WC_SUCCESS &&
        rx->rx_wr_count < HML_VERBS_MAX_RX_WR) {
      rx->rx_wr_ids[rx->rx_wr_tail] = wc_list[reaped].wr_id;
      rx->rx_wr_tail = (rx->rx_wr_tail + 1) % HML_VERBS_MAX_RX_WR;
      rx->rx_wr_count++;
    }
    reaped++;
  }
  return reaped;
}
