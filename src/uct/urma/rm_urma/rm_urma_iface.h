/**
* Copyright (C) Huawei Technologies Co., Ltd. 2026. ALL RIGHTS RESERVED.
*
* See file LICENSE for terms.
*/

#ifndef UCT_RM_URMA_IFACE_H
#define UCT_RM_URMA_IFACE_H

#include <uct/api/uct.h>
#include <uct/base/uct_iface.h>
#include <uct/urma/base/urma_def.h>
#include <uct/urma/base/urma_md.h>
#include <uct/urma/base/urma_iface.h>
#include <uct/base/uct_iov.inl>
#include <ucs/datastruct/ptr_array.h>
#include <ucs/datastruct/list.h>

#include <urma_api.h>

typedef struct uct_rm_urma_iface    uct_rm_urma_iface_t;

enum {
    UCT_RM_URMA_IFACE_STAT_RX_DL_CR_ERR,
    UCT_RM_URMA_IFACE_STAT_TX_DL_CR_ERR,
    UCT_RM_URMA_IFACE_STAT_RX_FC_REQ,
    UCT_RM_URMA_IFACE_STAT_TX_FC_GRANT,
    UCT_RM_URMA_IFACE_STAT_TX_KA_SUCCESS,
    UCT_RM_URMA_IFACE_STAT_TX_KA_FAIL,
    UCT_RM_URMA_IFACE_STAT_NO_CQE,
    UCT_RM_URMA_IFACE_STAT_LAST
};

enum {
    UCT_RM_URMA_FLUSH_MODE_RDMA_WRITE_0,
    UCT_RM_URMA_FLUSH_MODE_FLOW_CONTROL,
    UCT_RM_URMA_FLUSH_MODE_AUTO,
    UCT_RM_URMA_FLUSH_MODE_LAST
};

typedef struct uct_rm_urma_pending_req {
    uct_pending_req_t super;
    uct_ep_t          *ep;
} uct_rm_urma_pending_req_t;

/* The device address already carries EID and UASID. */
typedef struct uct_rm_urma_iface_addr {
    uint32_t jetty_id;
    uint8_t  version;
} UCS_S_PACKED uct_rm_urma_iface_addr_t;

#define UCT_RM_URMA_ADDR_VERSION 1
#define UCT_RM_URMA_CTP_SEG_SIZE 4096u

typedef struct uct_rm_urma_jetty {
    urma_jetty_t *jetty;
    int          available;
} uct_rm_urma_jetty_t;

typedef struct uct_rm_urma_target {
    ucs_list_link_t      list;
    urma_jetty_id_t      id;
    urma_target_jetty_t *jetty;
    unsigned             refs;
} uct_rm_urma_target_t;

struct uct_rm_urma_iface {
    uct_urma_iface_t             super;
    ucs_callback_t               progress;
    uct_rm_urma_jetty_t          jetty;
    ucs_list_link_t              targets;
    uct_urma_iface_send_desc_t   *fc_desc; /* used when max_inline is zero */
    struct {
        /* Threshold to send "soft" FC credit request. The peer will try to
         * piggy-back credits grant to the counter AM, if any. */
        int16_t                fc_soft_thresh;
        uint8_t                flush_by_fc;
        size_t                 max_put;
        size_t                 max_get;
    } config;
    struct {
        uint64_t               count;
        uint64_t               bytes;
        size_t                 largest;
    } rma[2]; /* successful posts: PUT, GET */
    struct {
        ucs_mpool_t            pending_mp; /* pool for FC grant and keepalive pending requests */
        ucs_arbiter_t          arbiter;
        ucs_list_link_t        retired;
        unsigned               progressing;
        ucs_status_t           error;
        ucs_arbiter_group_t    *pending_group; /* EP currently being dispatched */
    } tx;

    UCS_STATS_NODE_DECLARE(stats)
};

typedef struct uct_rm_urma_iface_config {
    uct_urma_iface_config_t    super;
    unsigned                   flush_mode;
    unsigned                   tx_jfc_len;
    unsigned                   ctp_priority;
    size_t                     rma_max_zcopy;
    double                     soft_thresh;
} uct_rm_urma_iface_config_t;

static UCS_F_ALWAYS_INLINE int
uct_rm_urma_have_jfc_avail(uct_rm_urma_iface_t* iface)
{
    return iface->super.tx.jfc_available > 0;
}

static UCS_F_ALWAYS_INLINE ucs_status_t
uct_rm_urma_iface_invoke_pending_cb(uct_rm_urma_iface_t *iface,
                                    ucs_arbiter_group_t *group, uct_pending_req_t *req)
{
    ucs_arbiter_group_t *prev = iface->tx.pending_group;
    ucs_status_t status;

    ucs_trace_data("Progressing pending request");
    iface->tx.pending_group = group;
    status = req->func(req);
    iface->tx.pending_group = prev;
    ucs_trace_data("Status returned from progress pending: %s",
                   ucs_status_string(status));

    return status;
}

/* A completion (e.g. RNDV GET -> ATS) can post before pending dispatch.
 * Only the currently dispatched EP may progress past its own queued work. */
static UCS_F_ALWAYS_INLINE int
uct_rm_urma_iface_pending_blocked(uct_rm_urma_iface_t *iface, ucs_arbiter_group_t *group)
{
    return !ucs_arbiter_group_is_empty(group) && (iface->tx.pending_group != group);
}

void uct_rm_urma_iface_gc(uct_rm_urma_iface_t *iface);
#endif
