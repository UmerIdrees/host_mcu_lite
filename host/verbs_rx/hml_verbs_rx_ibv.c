/*
 * hml_verbs_rx_ibv.c -- Native libibverbs backend for hml_verbs_rx.
 *
 * Compiled only when CMake detects <infiniband/verbs.h> and libibverbs.
 */

#include "hml_verbs_rx_priv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Detect an IPv4-mapped RoCEv2 GID (::ffff:a.b.c.d with sysfs type "RoCE v2")
 * when the caller left gid_idx == 0 and GID[0] is IPv6 link-local. */
static uint8_t select_ipv4_rocev2_gid_idx(struct ibv_context *ctx, const char *dev_name,
                                          uint8_t port, uint8_t requested_idx) {
  if (requested_idx != 0u || !ctx || !dev_name) return requested_idx;
  struct ibv_port_attr pattr;
  if (ibv_query_port(ctx, port, &pattr) != 0) return requested_idx;
  int tbl_len = pattr.gid_tbl_len;
  if (tbl_len > 64) tbl_len = 64;

  uint8_t fallback_v4 = requested_idx;
  bool found_v4 = false;

  for (int idx = 0; idx < tbl_len; idx++) {
    union ibv_gid g;
    if (ibv_query_gid(ctx, port, idx, &g) != 0) continue;
    bool is_v4 = (g.raw[10] == 0xFFu && g.raw[11] == 0xFFu &&
                  (g.raw[12] | g.raw[13] | g.raw[14] | g.raw[15]) != 0u);
    for (int k = 0; k < 10 && is_v4; k++) {
      if (g.raw[k] != 0u) is_v4 = false;
    }
    if (!is_v4) continue;

    /* Linux ib_cache populates RoCE v1 then RoCE v2 per IP; retain latest as fallback. */
    fallback_v4 = (uint8_t)idx;
    found_v4 = true;

    char path[256];
    snprintf(path, sizeof(path), "/sys/class/infiniband/%s/ports/%u/gid_attrs/types/%d",
             dev_name, (unsigned)port, idx);
    FILE *fp = fopen(path, "r");
    if (fp) {
      char line[64] = {0};
      if (fgets(line, sizeof(line), fp) && strstr(line, "RoCE v2") != NULL) {
        (void)fclose(fp);
        return (uint8_t)idx;
      }
      (void)fclose(fp);
    }
  }
  return found_v4 ? fallback_v4 : requested_idx;
}

static hml_status modify_qp_to_rtr(struct ibv_qp *qp, hml_verbs_qp_type_t qp_type,
                                   uint8_t port, uint8_t gid_idx, uint8_t hop_limit,
                                   uint8_t sl, uint32_t remote_qp, uint32_t remote_psn,
                                   const uint8_t *remote_gid) {
  struct ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state               = IBV_QPS_RTR;
  attr.path_mtu               = IBV_MTU_1024;
  attr.dest_qp_num            = remote_qp & 0x00FFFFFFu;
  attr.rq_psn                 = remote_psn & 0x00FFFFFFu;
  attr.ah_attr.is_global      = 1;
  attr.ah_attr.port_num       = port;
  attr.ah_attr.sl             = sl;
  attr.ah_attr.grh.sgid_index = gid_idx;
  attr.ah_attr.grh.hop_limit  = hop_limit ? hop_limit : 64;
  if (remote_gid) memcpy(&attr.ah_attr.grh.dgid, remote_gid, 16);

  int flags = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN;
  if (qp_type == HML_VERBS_QP_RC) {
    attr.max_dest_rd_atomic = 1;
    attr.min_rnr_timer      = 12;
    flags |= IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
  }

  if (ibv_modify_qp(qp, &attr, flags) != 0) {
    fprintf(stderr, "hml_verbs_rx: ibv_modify_qp(RTR) failed: errno=%d (%s) port=%u gid_idx=%u\n",
            errno, strerror(errno), (unsigned)port, (unsigned)gid_idx);
    return HML_ERR_STATE;
  }
  return HML_OK;
}

static hml_status modify_qp_to_rts(struct ibv_qp *qp, hml_verbs_qp_type_t qp_type,
                                   uint32_t local_psn) {
  struct ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state = IBV_QPS_RTS;
  attr.sq_psn   = local_psn & 0x00FFFFFFu;

  int flags = IBV_QP_STATE | IBV_QP_SQ_PSN;
  if (qp_type == HML_VERBS_QP_RC) {
    attr.timeout       = 14;
    attr.retry_cnt     = 7;
    attr.rnr_retry     = 7;
    attr.max_rd_atomic = 1;
    flags |= IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC;
  }

  if (ibv_modify_qp(qp, &attr, flags) != 0) {
    fprintf(stderr, "hml_verbs_rx: ibv_modify_qp(RTS) failed: errno=%d (%s)\n",
            errno, strerror(errno));
    return HML_ERR_STATE;
  }
  return HML_OK;
}

void hml_verbs_ibv_close(hml_verbs_rx_t *rx) {
  if (rx->qp)       { ibv_destroy_qp(rx->qp); rx->qp = NULL; }
  if (rx->cq)       { ibv_destroy_cq(rx->cq); rx->cq = NULL; }
  if (rx->dummy_mr) { ibv_dereg_mr(rx->dummy_mr); rx->dummy_mr = NULL; }
  if (rx->mr)       { ibv_dereg_mr(rx->mr); rx->mr = NULL; }
  if (rx->pd)       { ibv_dealloc_pd(rx->pd); rx->pd = NULL; }
  if (rx->ctx)      { ibv_close_device(rx->ctx); rx->ctx = NULL; }
}

hml_status hml_verbs_ibv_open(hml_verbs_rx_t *rx) {
  int num_devs = 0;
  struct ibv_device **dev_list = ibv_get_device_list(&num_devs);
  if (!dev_list || num_devs == 0) {
    if (dev_list) ibv_free_device_list(dev_list);
    return HML_ERR_NOTSUP;
  }

  struct ibv_device *chosen = NULL;
  if (rx->cfg.dev_name && rx->cfg.dev_name[0] != '\0') {
    for (int i = 0; i < num_devs; i++) {
      if (strcmp(ibv_get_device_name(dev_list[i]), rx->cfg.dev_name) == 0) {
        chosen = dev_list[i];
        break;
      }
    }
  } else {
    chosen = dev_list[0];
  }
  if (!chosen) {
    ibv_free_device_list(dev_list);
    return HML_ERR_NOTSUP;
  }

  snprintf(rx->dev_name, sizeof(rx->dev_name), "%s", ibv_get_device_name(chosen));
  rx->ctx = ibv_open_device(chosen);
  ibv_free_device_list(dev_list);
  if (!rx->ctx) return HML_ERR_IO;

  rx->pd = ibv_alloc_pd(rx->ctx);
  if (!rx->pd) goto fail;

  int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE;
  if (rx->cfg.qp_type == HML_VERBS_QP_RC) {
    access |= IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_ATOMIC;
  }
  rx->mr = ibv_reg_mr(rx->pd, rx->buffer, rx->buffer_size, access);
  rx->dummy_mr = ibv_reg_mr(rx->pd, rx->dummy_buf, sizeof(rx->dummy_buf),
                            IBV_ACCESS_LOCAL_WRITE);
  uint32_t cqe = rx->cfg.cq_depth ? rx->cfg.cq_depth : 128u;
  if (cqe > 65536u) cqe = 65536u;
  rx->cq = ibv_create_cq(rx->ctx, (int)cqe, NULL, NULL, 0);
  if (!rx->mr || !rx->dummy_mr || !rx->cq) goto fail;

  struct ibv_qp_init_attr qp_init;
  memset(&qp_init, 0, sizeof(qp_init));
  qp_init.send_cq         = rx->cq;
  qp_init.recv_cq         = rx->cq;
  qp_init.qp_type         = (rx->cfg.qp_type == HML_VERBS_QP_RC) ? IBV_QPT_RC : IBV_QPT_UC;
  qp_init.cap.max_recv_wr = rx->cfg.max_rx_wr ? rx->cfg.max_rx_wr : 128;
  qp_init.cap.max_send_wr = 16;
  qp_init.cap.max_recv_sge = 1;
  qp_init.cap.max_send_sge = 1;

  rx->qp = ibv_create_qp(rx->pd, &qp_init);
  if (!rx->qp) goto fail;

  struct ibv_qp_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.qp_state        = IBV_QPS_INIT;
  attr.port_num        = rx->cfg.ib_port ? rx->cfg.ib_port : 1;
  attr.pkey_index      = 0;
  attr.qp_access_flags = access;
  if (ibv_modify_qp(rx->qp, &attr,
                    IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) != 0) {
    goto fail;
  }

  rx->qp_state = HML_VERBS_QPS_INIT;
  rx->qp_num   = rx->qp->qp_num;
  rx->rkey     = rx->mr->rkey;
  rx->lkey     = rx->mr->lkey;
  rx->cfg.gid_idx = select_ipv4_rocev2_gid_idx(rx->ctx, rx->dev_name,
                                               attr.port_num, rx->cfg.gid_idx);
  union ibv_gid tmp_gid;
  memset(&tmp_gid, 0, sizeof(tmp_gid));
  if (ibv_query_gid(rx->ctx, attr.port_num, rx->cfg.gid_idx, &tmp_gid) == 0) {
    memcpy(rx->local_gid, tmp_gid.raw, 16);
  }

  uint32_t to_post = rx->cfg.max_rx_wr ? rx->cfg.max_rx_wr : 128u;
  if (to_post > qp_init.cap.max_recv_wr) to_post = qp_init.cap.max_recv_wr;
  for (uint32_t i = 0; i < to_post; i++) {
    (void)hml_verbs_ibv_post_recv(rx, (uint64_t)(i + 1));
  }

  if (rx->remote_qp != 0u) {
    if (hml_verbs_ibv_connect(rx, rx->remote_qp, rx->remote_gid, rx->remote_psn) != HML_OK) {
      goto fail;
    }
  }
  rx->is_emulated = false;
  return HML_OK;

fail:
  hml_verbs_ibv_close(rx);
  return HML_ERR_STATE;
}

hml_status hml_verbs_ibv_connect(hml_verbs_rx_t *rx, uint32_t remote_qp,
                                 const uint8_t gid_copy[16], uint32_t psn24) {
  hml_status st = modify_qp_to_rtr(rx->qp, rx->qp_type, rx->cfg.ib_port ? rx->cfg.ib_port : 1,
                                   rx->cfg.gid_idx, rx->cfg.hop_limit, rx->cfg.sl,
                                   remote_qp, psn24, gid_copy);
  if (st != HML_OK) return st;
  rx->qp_state = HML_VERBS_QPS_RTR;

  st = modify_qp_to_rts(rx->qp, rx->qp_type, rx->local_psn);
  if (st != HML_OK) return st;

  rx->remote_qp = remote_qp;
  rx->remote_psn = psn24;
  memcpy(rx->remote_gid, gid_copy, 16);
  rx->qp_state = HML_VERBS_QPS_RTS;
  return HML_OK;
}

hml_status hml_verbs_ibv_post_recv(hml_verbs_rx_t *rx, uint64_t wr_id) {
  struct ibv_sge sge;
  memset(&sge, 0, sizeof(sge));
  sge.addr   = (uintptr_t)rx->dummy_buf;
  sge.length = sizeof(rx->dummy_buf);
  sge.lkey   = rx->dummy_mr ? rx->dummy_mr->lkey : 0;

  struct ibv_recv_wr wr;
  memset(&wr, 0, sizeof(wr));
  wr.wr_id   = wr_id;
  wr.sg_list = &sge;
  wr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = NULL;
  return (ibv_post_recv(rx->qp, &wr, &bad_wr) == 0) ? HML_OK : HML_ERR_IO;
}

int hml_verbs_ibv_poll_cq(hml_verbs_rx_t *rx, int max_entries, hml_verbs_wc *wc_list) {
  struct ibv_wc ibv_wcs[32];
  const int to_poll = max_entries < 32 ? max_entries : 32;
  int n = ibv_poll_cq(rx->cq, to_poll, ibv_wcs);
  if (n < 0) return -(int)HML_ERR_IO;

  for (int i = 0; i < n; i++) {
    memset(&wc_list[i], 0, sizeof(wc_list[i]));
    wc_list[i].wr_id  = ibv_wcs[i].wr_id;
    wc_list[i].qp_num = ibv_wcs[i].qp_num;
    if (ibv_wcs[i].status == IBV_WC_SUCCESS) {
      wc_list[i].status   = HML_VERBS_WC_SUCCESS;
      wc_list[i].byte_len = ibv_wcs[i].byte_len;
      wc_list[i].imm_data = ntohl(ibv_wcs[i].imm_data);
      wc_list[i].opcode   = (ibv_wcs[i].opcode == IBV_WC_RECV_RDMA_WITH_IMM)
                                ? HML_VERBS_WC_RECV_RDMA_WITH_IMM
                                : HML_VERBS_WC_RECV;
      if (rx->cfg.auto_repost_recv) {
        (void)hml_verbs_ibv_post_recv(rx, ibv_wcs[i].wr_id);
      }
    } else if (ibv_wcs[i].status == IBV_WC_LOC_LEN_ERR) {
      wc_list[i].status = HML_VERBS_WC_LOC_LEN_ERR;
    } else if (ibv_wcs[i].status == IBV_WC_REM_ACCESS_ERR) {
      wc_list[i].status = HML_VERBS_WC_REM_ACC_ERR;
    } else if (ibv_wcs[i].status == IBV_WC_WR_FLUSH_ERR) {
      wc_list[i].status = HML_VERBS_WC_WR_FLUSH_ERR;
    } else {
      wc_list[i].status = HML_VERBS_WC_GENERAL_ERR;
    }
  }
  return n;
}
