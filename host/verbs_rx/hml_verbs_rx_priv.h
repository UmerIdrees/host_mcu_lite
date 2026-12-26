#ifndef HML_VERBS_RX_PRIV_H
#define HML_VERBS_RX_PRIV_H

/*
 * hml_verbs_rx_priv.h -- Internal shared struct and backend declarations for
 * the split Verbs Receiver backends:
 *   - hml_verbs_rx_emu.c : portable in-memory software emulation backend
 *   - hml_verbs_rx_ibv.c : native libibverbs backend (compiled if HML_HAVE_IBVERBS=1)
 *   - hml_verbs_rx.c     : public API surface and backend dispatch
 */

#include "hml_verbs_rx.h"

#if defined(HML_HAVE_IBVERBS) && HML_HAVE_IBVERBS
#include <infiniband/verbs.h>
#define HML_VERBS_NATIVE 1
#else
#define HML_VERBS_NATIVE 0
#endif

#define HML_VERBS_MAX_RX_WR 256
#define HML_VERBS_MAX_CQE   256

struct hml_verbs_rx {
  hml_verbs_cfg       cfg;
  hml_verbs_qp_type_t qp_type;
  bool                is_emulated;
  int                 qp_state;

  uint8_t      *buffer;
  size_t        buffer_size;
  bool          buffer_allocated;

  uint32_t      qp_num;
  uint32_t      rkey;
  uint32_t      lkey;
  uint64_t      remote_addr;

  uint8_t       local_gid[16];
  uint32_t      local_psn;

  uint32_t      remote_qp;
  uint32_t      remote_psn;
  uint8_t       remote_gid[16];

  char          dev_name[64];

#if HML_VERBS_NATIVE
  struct ibv_context *ctx;
  struct ibv_pd      *pd;
  struct ibv_mr      *mr;
  struct ibv_cq      *cq;
  struct ibv_qp      *qp;
  struct ibv_mr      *dummy_mr;
  uint8_t             dummy_buf[64];
#endif

  /* Emulated WR pool & Completion Queue */
  uint64_t      rx_wr_ids[HML_VERBS_MAX_RX_WR];
  uint32_t      rx_wr_head;
  uint32_t      rx_wr_tail;
  uint32_t      rx_wr_count;

  hml_verbs_wc  cqe_queue[HML_VERBS_MAX_CQE];
  uint32_t      cqe_head;
  uint32_t      cqe_tail;
  uint32_t      cqe_count;
};

/* Software emulation backend (always compiled). */
hml_status hml_verbs_emu_open(hml_verbs_rx_t *rx);
hml_status hml_verbs_emu_connect(hml_verbs_rx_t *rx, uint32_t remote_qp,
                                 const uint8_t gid_copy[16], uint32_t psn24);
hml_status hml_verbs_emu_post_recv(hml_verbs_rx_t *rx, uint64_t wr_id);
int        hml_verbs_emu_poll_cq(hml_verbs_rx_t *rx, int max_entries, hml_verbs_wc *wc_list);

#if HML_VERBS_NATIVE
/* Native libibverbs backend (compiled only when HML_ENABLE_IBVERBS=1). */
hml_status hml_verbs_ibv_open(hml_verbs_rx_t *rx);
hml_status hml_verbs_ibv_connect(hml_verbs_rx_t *rx, uint32_t remote_qp,
                                 const uint8_t gid_copy[16], uint32_t psn24);
hml_status hml_verbs_ibv_post_recv(hml_verbs_rx_t *rx, uint64_t wr_id);
int        hml_verbs_ibv_poll_cq(hml_verbs_rx_t *rx, int max_entries, hml_verbs_wc *wc_list);
void       hml_verbs_ibv_close(hml_verbs_rx_t *rx);
#endif

#endif  /* HML_VERBS_RX_PRIV_H */
