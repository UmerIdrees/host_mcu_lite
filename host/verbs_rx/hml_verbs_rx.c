/*
 * hml_verbs_rx.c -- Public API surface and backend dispatch for Verbs Receiver.
 *
 * Backend implementations are split into separate files:
 *   - hml_verbs_rx_ibv.c : native libibverbs RDMA backend (when HML_HAVE_IBVERBS=1)
 *   - hml_verbs_rx_emu.c : portable in-memory software emulation fallback
 */

#include "hml_verbs_rx_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hml_verbs_cfg_default(hml_verbs_cfg *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  cfg->ib_port          = 1;
  cfg->gid_idx          = 0;
  cfg->hop_limit        = 64;
  cfg->sl               = 0;
  cfg->buffer_size      = 65536; /* 64 KiB default */
  cfg->user_buffer      = NULL;
  cfg->max_rx_wr        = 128;
  cfg->cq_depth         = 128;
  cfg->qp_type          = HML_VERBS_QP_RC;
  cfg->local_psn        = 0x1000;
  cfg->remote_qp        = 0;
  cfg->remote_psn       = 0x1000;
  cfg->auto_repost_recv = true;
  cfg->allow_emulation  = true;
  cfg->force_emulation  = false;
}

hml_status hml_verbs_rx_open(hml_verbs_rx_t **out, const hml_verbs_cfg *cfg) {
  if (!out) return HML_ERR_ARG;
  *out = NULL;

  hml_verbs_rx_t *rx = (hml_verbs_rx_t *)calloc(1, sizeof(*rx));
  if (!rx) return HML_ERR_NOMEM;

  if (cfg) {
    rx->cfg = *cfg;
  } else {
    hml_verbs_cfg_default(&rx->cfg);
  }

  rx->buffer_size = rx->cfg.buffer_size ? rx->cfg.buffer_size : 65536;
  if (rx->cfg.user_buffer) {
    rx->buffer = (uint8_t *)rx->cfg.user_buffer;
    rx->buffer_allocated = false;
  } else {
    void *ptr = NULL;
    if (posix_memalign(&ptr, 4096, rx->buffer_size) != 0 || !ptr) {
      ptr = malloc(rx->buffer_size);
    }
    if (!ptr) {
      free(rx);
      return HML_ERR_NOMEM;
    }
    memset(ptr, 0, rx->buffer_size);
    rx->buffer = (uint8_t *)ptr;
    rx->buffer_allocated = true;
  }

  rx->remote_addr = (uint64_t)(uintptr_t)rx->buffer;
  rx->local_psn   = rx->cfg.local_psn & 0x00FFFFFFu;
  rx->remote_psn  = rx->cfg.remote_psn & 0x00FFFFFFu;
  rx->remote_qp   = rx->cfg.remote_qp;
  rx->qp_type     = rx->cfg.qp_type;
  memcpy(rx->remote_gid, rx->cfg.remote_gid, 16);

#if HML_VERBS_NATIVE
  if (!rx->cfg.force_emulation && hml_verbs_ibv_open(rx) == HML_OK) {
    *out = rx;
    return HML_OK;
  }
#endif

  if (!rx->cfg.allow_emulation && !rx->cfg.force_emulation) {
    if (rx->buffer_allocated && rx->buffer) free(rx->buffer);
    free(rx);
    return HML_ERR_NOTSUP;
  }

  hml_status cst = hml_verbs_emu_open(rx);
  if (cst != HML_OK) {
    if (rx->buffer_allocated && rx->buffer) free(rx->buffer);
    free(rx);
    return cst;
  }
  *out = rx;
  return HML_OK;
}

hml_status hml_verbs_rx_connect(hml_verbs_rx_t *rx, uint32_t remote_qp,
                                const uint8_t *remote_gid, uint32_t remote_psn) {
  if (!rx || remote_qp == 0u) return HML_ERR_ARG;
  if (rx->qp_state != HML_VERBS_QPS_INIT) return HML_ERR_STATE;

  const uint32_t psn24 = remote_psn & 0x00FFFFFFu;
  uint8_t gid_copy[16];
  memcpy(gid_copy, remote_gid ? remote_gid : rx->remote_gid, 16);

#if HML_VERBS_NATIVE
  if (!rx->is_emulated && rx->qp) {
    return hml_verbs_ibv_connect(rx, remote_qp, gid_copy, psn24);
  }
#endif
  return hml_verbs_emu_connect(rx, remote_qp, gid_copy, psn24);
}

hml_status hml_verbs_post_recv(hml_verbs_rx_t *rx, uint64_t wr_id) {
  if (!rx) return HML_ERR_ARG;
#if HML_VERBS_NATIVE
  if (!rx->is_emulated && rx->qp) {
    return hml_verbs_ibv_post_recv(rx, wr_id);
  }
#endif
  return hml_verbs_emu_post_recv(rx, wr_id);
}

int hml_verbs_poll_cq(hml_verbs_rx_t *rx, int max_entries, hml_verbs_wc *wc_list) {
  if (!rx || max_entries <= 0 || !wc_list) return -(int)HML_ERR_ARG;

  /* Drain simulated CQ entries first (injected frames during self-test). */
  if (rx->cqe_count > 0) {
    return hml_verbs_emu_poll_cq(rx, max_entries, wc_list);
  }
#if HML_VERBS_NATIVE
  if (!rx->is_emulated && rx->cq) {
    return hml_verbs_ibv_poll_cq(rx, max_entries, wc_list);
  }
#endif
  return 0;
}

hml_status hml_verbs_poll_one(hml_verbs_rx_t *rx, hml_verbs_wc *wc_out) {
  if (!rx || !wc_out) return HML_ERR_ARG;
  int n = hml_verbs_poll_cq(rx, 1, wc_out);
  if (n < 0) return (hml_status)(-n);
  return (n == 0) ? HML_ERR_AGAIN : HML_OK;
}

hml_status hml_verbs_rx_get_info(const hml_verbs_rx_t *rx, hml_verbs_info *info) {
  if (!rx || !info) return HML_ERR_ARG;
  memset(info, 0, sizeof(*info));
  snprintf(info->dev_name, sizeof(info->dev_name), "%s", rx->dev_name);
  info->qp_num      = rx->qp_num;
  info->qp_type     = rx->qp_type;
  info->rkey        = rx->rkey;
  info->lkey        = rx->lkey;
  info->remote_addr = rx->remote_addr;
  info->buffer_size = rx->buffer_size;
  info->local_psn   = rx->local_psn;
  info->is_emulated = rx->is_emulated;
  info->qp_state    = rx->qp_state;
  memcpy(info->local_gid, rx->local_gid, 16);
  return HML_OK;
}

hml_status hml_verbs_rx_export_dest(const hml_verbs_rx_t *rx, uint32_t ipv4,
                                    uint32_t frame_size, hml_dest_cfg *out_dest) {
  if (!rx || !out_dest) return HML_ERR_ARG;
  memset(out_dest, 0, sizeof(*out_dest));
  out_dest->kind        = HML_XPORT_ROCEV2;
  out_dest->ipv4        = ipv4;
  out_dest->udp_port    = (uint16_t)HML_ROCE_PORT;
  out_dest->qp          = rx->qp_num;
  out_dest->rkey        = rx->rkey;
  out_dest->remote_addr = rx->remote_addr;
  out_dest->frame_size  = frame_size;
  size_t pages = (rx->buffer_size + 4095u) / 4096u;
  out_dest->window_len  = (pages > UINT16_MAX) ? UINT16_MAX : (uint16_t)pages;
  out_dest->psn         = rx->remote_psn & 0x00FFFFFFu;
  out_dest->hop_limit   = rx->cfg.hop_limit ? rx->cfg.hop_limit : 64;
  return HML_OK;
}

uint8_t *hml_verbs_rx_get_buffer(hml_verbs_rx_t *rx) {
  return rx ? rx->buffer : NULL;
}

size_t hml_verbs_rx_get_buffer_size(const hml_verbs_rx_t *rx) {
  return rx ? rx->buffer_size : 0;
}

hml_status hml_verbs_simulate_write_imm(hml_verbs_rx_t *rx, uint64_t offset,
                                        const void *src, size_t len,
                                        uint32_t imm_data) {
  if (!rx || (!src && len > 0)) return HML_ERR_ARG;
  if (offset > (uint64_t)rx->buffer_size || len > (size_t)((uint64_t)rx->buffer_size - offset)) {
    return HML_ERR_TOOLARGE;
  }
  if (rx->cqe_count >= HML_VERBS_MAX_CQE) return HML_ERR_BUSY;
  if (len > 0) memcpy(rx->buffer + offset, src, len);

  uint64_t wr_id = 0;
  if (rx->rx_wr_count > 0) {
    wr_id = rx->rx_wr_ids[rx->rx_wr_head];
    rx->rx_wr_head = (rx->rx_wr_head + 1) % HML_VERBS_MAX_RX_WR;
    rx->rx_wr_count--;
  }

  hml_verbs_wc *wc = &rx->cqe_queue[rx->cqe_tail];
  wc->wr_id    = wr_id;
  wc->imm_data = imm_data;
  wc->byte_len = (uint32_t)len;
  wc->qp_num   = rx->qp_num;
  wc->status   = HML_VERBS_WC_SUCCESS;
  wc->opcode   = HML_VERBS_WC_RECV_RDMA_WITH_IMM;
  rx->cqe_tail = (rx->cqe_tail + 1) % HML_VERBS_MAX_CQE;
  rx->cqe_count++;
  return HML_OK;
}

void hml_verbs_rx_close(hml_verbs_rx_t *rx) {
  if (!rx) return;
#if HML_VERBS_NATIVE
  hml_verbs_ibv_close(rx);
#endif
  if (rx->buffer_allocated && rx->buffer) {
    free(rx->buffer);
    rx->buffer = NULL;
  }
  free(rx);
}
