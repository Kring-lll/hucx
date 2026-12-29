/**
* Copyright (C) Huawei Technologies Co., Ltd. 2026. ALL RIGHTS RESERVED.
*
* See file LICENSE for terms.
*/

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include <uct/urma/rm_urma/rm_urma_iface.h>
#include <uct/urma/base/urma_device.h>
#include <uct/urma/rm_urma/rm_urma_ep.h>

#include <uct/api/uct.h>
#include <uct/base/uct_md.h>
#include <uct/base/uct_iface.h>
#include <ucs/arch/bitops.h>
#include <ucs/arch/cpu.h>
#include <ucs/type/class.h>
#include <ucs/type/cpu_set.h>
#include <ucs/debug/log.h>
#include <ucs/sys/string.h>

static void UCS_CLASS_DELETE_FUNC_NAME(uct_rm_urma_iface_t)(uct_iface_t*);

static const char *uct_rm_urma_flush_mode_names[] = {
    [UCT_RM_URMA_FLUSH_MODE_RDMA_WRITE_0] = "write0",
    [UCT_RM_URMA_FLUSH_MODE_FLOW_CONTROL] = "fc",
    [UCT_RM_URMA_FLUSH_MODE_AUTO]         = "auto",
    [UCT_RM_URMA_FLUSH_MODE_LAST]         = NULL
};

#ifdef ENABLE_STATS
static ucs_stats_class_t uct_rm_urma_iface_stats_class = {
    .name = "rm_urma_iface",
    .num_counters = UCT_RM_URMA_IFACE_STAT_LAST,
    .counter_names = {
        [UCT_RM_URMA_IFACE_STAT_RX_DL_CR_ERR]       = "rx_deal_cr_err",
        [UCT_RM_URMA_IFACE_STAT_TX_DL_CR_ERR]       = "tx_deal_cr_err",
        [UCT_RM_URMA_IFACE_STAT_RX_FC_REQ]          = "rx_fc_req",
        [UCT_RM_URMA_IFACE_STAT_TX_FC_GRANT]        = "tx_fc_grant",
        [UCT_RM_URMA_IFACE_STAT_TX_KA_SUCCESS]      = "tx_ka_success",
        [UCT_RM_URMA_IFACE_STAT_TX_KA_FAIL]         = "tx_ka_fail",
        [UCT_RM_URMA_IFACE_STAT_NO_CQE]             = "no_cqe"
    }
};
#endif /* ENABLE_STATS */

ucs_config_field_t uct_rm_urma_iface_config_table[] = {
    {"RM_URMA_", "MAX_NUM_EPS=48;SEG_SIZE=4096", NULL,
     ucs_offsetof(uct_rm_urma_iface_config_t, super),
     UCS_CONFIG_TYPE_TABLE(uct_urma_iface_config_table)},

    {"CTP_PRIORITY", "1",
     "JFS priority for the RM/CTP Jetty. Must be a CTP priority on the device.",
     ucs_offsetof(uct_rm_urma_iface_config_t, ctp_priority), UCS_CONFIG_TYPE_UINT},

    {"RMA_MAX_ZCOPY", "0",
     "Experimental RM rendezvous PUT/GET limit per WR. 0 disables both.",
     ucs_offsetof(uct_rm_urma_iface_config_t, rma_max_zcopy), UCS_CONFIG_TYPE_MEMUNITS},

    {"TX_JFC_LEN", "4096",
     "Length of send completion queue. This limits the total number of outstanding signaled sends.",
     ucs_offsetof(uct_rm_urma_iface_config_t, tx_jfc_len), UCS_CONFIG_TYPE_UINT},

    {"FLUSH_MODE", "auto",
     "Method to use for posting flush operation:\n"
     " - write0 : Post empty RDMA_WRITE\n"
     " - fc     : Send flow control message\n"
     " - auto   : Select automatically based on device support",
     ucs_offsetof(uct_rm_urma_iface_config_t, flush_mode),
     UCS_CONFIG_TYPE_ENUM(uct_rm_urma_flush_mode_names)},

    {"FC_SOFT_THRESH", "0.5",
     "Threshold for sending soft request for FC credits to the peer. This value\n"
     "refers to the percentage of the FC_WND_SIZE value. (must be > HARD_THRESH and < 1)",
     ucs_offsetof(uct_rm_urma_iface_config_t, soft_thresh), UCS_CONFIG_TYPE_DOUBLE},

    {NULL}
};

ucs_status_t uct_rm_urma_iface_flush(uct_iface_h tl_iface, unsigned flags, uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = NULL;
    ucs_status_t status;
    int count = 0;
    int i;

    if (iface->tx.error != UCS_OK) {
        return iface->tx.error;
    }
    if ((comp != NULL) || (flags & UCT_FLUSH_FLAG_REMOTE)) {
        return UCS_ERR_UNSUPPORTED;
    }

    for (i = 0; i < iface->super.eps.size; i++) {
        if (__ucs_ptr_array_is_free(iface->super.eps.start[i])) {
            continue;
        }
        ep = ucs_derived_of((uct_urma_ep_t *)iface->super.eps.start[i], uct_rm_urma_ep_t);
        status = uct_ep_flush(&ep->super.super.super, flags, NULL);
        if ((status == UCS_ERR_NO_RESOURCE) || (status == UCS_INPROGRESS)) {
            ++count;
        } else if (status != UCS_OK) {
            return status;
        }
    }

    if (count != 0) {
        UCT_TL_IFACE_STAT_FLUSH_WAIT(&iface->super.super);
        return UCS_INPROGRESS;
    }

    UCT_TL_IFACE_STAT_FLUSH(&iface->super.super);

    return UCS_OK;
}

static void uct_rm_urma_iface_common_progress_enable(uct_iface_h tl_iface, unsigned flags)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_iface, uct_rm_urma_iface_t);

    uct_base_iface_progress_enable_cb(&iface->super.super, iface->progress, flags);
}

static ucs_status_t uct_rm_urma_iface_query(uct_iface_h tl_iface, uct_iface_attr_t *iface_attr)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_iface, uct_rm_urma_iface_t);

    ucs_status_t status = uct_urma_base_iface_query(&(iface->super), iface_attr);
    if (status != UCS_OK) {
        return status;
    }

    status = uct_urma_iface_cap_query(&(iface->super), iface_attr);
    if (status != UCS_OK) {
        return status;
    }

    /* Keep AM zcopy, short/bcopy RMA and atomics disabled. */
    iface_attr->iface_addr_len = sizeof(uct_rm_urma_iface_addr_t);
    iface_attr->ep_addr_len    = 0;
    iface_attr->cap.flags &= UCT_IFACE_FLAG_AM_SHORT | UCT_IFACE_FLAG_AM_BCOPY |
                             UCT_IFACE_FLAG_PENDING  | UCT_IFACE_FLAG_CB_SYNC;
    iface_attr->cap.flags |= UCT_IFACE_FLAG_CONNECT_TO_IFACE;
    if (iface->config.max_put > 0) {
        iface_attr->cap.flags |= UCT_IFACE_FLAG_PUT_ZCOPY;
        iface_attr->cap.put.max_zcopy = iface->config.max_put;
        iface_attr->cap.put.max_iov   = 1;
    }
    if (iface->config.max_get > 0) {
        iface_attr->cap.flags |= UCT_IFACE_FLAG_GET_ZCOPY;
        iface_attr->cap.get.max_zcopy = iface->config.max_get;
        iface_attr->cap.get.max_iov   = 1;
    }
    /* The AM short path uses separate SGEs for the header and payload. */
    if ((iface->super.config.max_send_sge < 2) ||
        (iface->super.config.max_inline < sizeof(uct_urma_am_short_hdr_t))) {
        iface_attr->cap.flags &= ~UCT_IFACE_FLAG_AM_SHORT;
        iface_attr->cap.am.max_short = 0;
    }
    memset(&iface_attr->cap.atomic32, 0, sizeof(iface_attr->cap.atomic32));
    memset(&iface_attr->cap.atomic64, 0, sizeof(iface_attr->cap.atomic64));
    iface_attr->overhead = 75e-9; /* Software overhead */

    return UCS_OK;
}

static UCS_F_ALWAYS_INLINE void uct_rm_urma_update_tx_res(uct_rm_urma_iface_t *iface, uct_rm_urma_ep_t *ep,
                                                          unsigned count)
{
    /* Per-EP consumer index, shared SQ and CQ credits. */
    ep->super.status.ci += count;
    uct_urma_iface_update_reads(&(iface->super));
    iface->jetty.available += count;
    iface->super.tx.jfc_available += count;
}

static UCS_F_ALWAYS_INLINE uct_urma_iface_find_ep_t
uct_rm_urma_get_ep_by_cr(uct_rm_urma_iface_t *iface, urma_cr_t *cr,
                       uct_rm_urma_ep_t **ep)
{
    uint32_t id = cr->user_ctx >> UCT_URMA_EP_ID_OFFSET;
    uct_urma_ep_t *base_ep;

    if (id >= iface->super.eps.size) {
        return UCT_URMA_EP_NOT_EXIST;
    }
    base_ep = (uct_urma_ep_t *)iface->super.eps.start[id];
    if (__ucs_ptr_array_is_free(base_ep)) {
        return UCT_URMA_EP_NOT_EXIST;
    }
    *ep = ucs_derived_of(base_ep, uct_rm_urma_ep_t);
    return UCT_URMA_FIND_DATA_EP;
}

void uct_rm_urma_iface_set_failed(uct_rm_urma_iface_t *iface, ucs_status_t status)
{
    urma_jetty_attr_t attr = { .mask = JETTY_STATE,
                               .state = URMA_JETTY_STATE_ERROR };
    uct_rm_urma_ep_t *ep;
    unsigned i;

    if (iface->tx.error != UCS_OK) {
        return;
    }
    iface->tx.error = status;
    ++iface->tx.progressing;
    if (urma_modify_jetty(iface->jetty.jetty, &attr) != URMA_SUCCESS) {
        ucs_warn("Failed to stop RM shared Jetty; retaining outstanding buffers");
    }
    /* A shared-Jetty failure conservatively affects all its EPs. No recovery
     * or per-peer fault isolation is claimed by R1. This scan is error-only. */
    for (i = 0; i < iface->super.eps.size; ++i) {
        if (__ucs_ptr_array_is_free(iface->super.eps.start[i])) {
            continue;
        }
        ep = (uct_rm_urma_ep_t *)iface->super.eps.start[i];
        if (ep->closing || (ep->super.flags & UCT_RM_URMA_EP_FLAG_ERR_HANDLER_INVOKED)) {
            continue;
        }
        ep->super.flags |= UCT_RM_URMA_EP_FLAG_ERR_HANDLER_INVOKED;
        ucs_arbiter_group_desched(&iface->tx.arbiter, &ep->arb_group);
        uct_iface_handle_ep_err(&iface->super.super.super,
                               &ep->super.super.super, status);
    }
    --iface->tx.progressing;
}

static void uct_rm_urma_handle_failure(uct_urma_iface_t *urma_iface, urma_cr_t *cr)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(urma_iface, uct_rm_urma_iface_t);
    ucs_status_t status = (cr->status == URMA_CR_ACK_TIMEOUT_ERR ||
                          cr->status == URMA_CR_RNR_RETRY_CNT_EXC_ERR) ?
                         UCS_ERR_ENDPOINT_TIMEOUT : UCS_ERR_IO_ERROR;
    ucs_error("RM/CTP completion error: status=%u", cr->status);
    uct_rm_urma_iface_set_failed(iface, status);
}

void uct_rm_urma_iface_gc(uct_rm_urma_iface_t *iface)
{
    uct_rm_urma_ep_t *ep, *tmp;

    ++iface->tx.progressing;
    ucs_list_for_each_safe(ep, tmp, &iface->tx.retired, retired_list) {
        if (ep->super.status.pi != ep->super.status.ci) {
            continue;
        }
        ucs_list_del(&ep->retired_list);
        UCS_CLASS_DELETE(uct_rm_urma_ep_t, ep);
    }
    --iface->tx.progressing;
}

ucs_status_t uct_rm_urma_iface_fc_handler(uct_urma_iface_t *urma_iface, void *arg, urma_cr_t *cr, unsigned flags)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(urma_iface, uct_rm_urma_iface_t);
    uct_rm_urma_pending_req_t *fc_req = NULL;
    uct_urma_hdr_t *hdr = (uct_urma_hdr_t *)arg;
    uct_rm_urma_ep_t *ep = NULL;
    uint32_t ep_id = hdr->ep_id;
    ucs_status_t status;
    int16_t cur_wnd;
    unsigned length;
    uint8_t fc_hdr;

    length = cr->completion_len - sizeof(*hdr);
    fc_hdr = uct_rm_urma_fc_get_fc_hdr(hdr->am_id);

    if (!iface->super.config.fc_enabled || (ep_id >= iface->super.eps.size)) {
        return UCS_ERR_INVALID_PARAM;
    }

    ep = (uct_rm_urma_ep_t *)(iface->super.eps.start[ep_id]);
    if ((__ucs_ptr_array_is_free(ep)) || (ep->super.flags & UCT_RM_URMA_EP_FLAG_FLUSH_CANCEL)) {
        /* We get fc for ep which is being removed or canceled so should ignore it */
        goto out;
    }

    if (fc_hdr & UCT_RM_URMA_EP_FLAG_FC_GRANT) {
        UCS_STATS_UPDATE_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_RX_GRANT, 1);

        /* Got either grant flag or special FC grant message */
        cur_wnd = ep->super.fc.fc_wnd;

        /* Peer granted resources, so update wnd */
        ep->super.fc.fc_wnd = iface->super.config.fc_wnd_size;
        UCS_STATS_SET_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_FC_WND, ep->super.fc.fc_wnd);

        /* To preserve ordering we have to dispatch all pending
         * operations if current fc_wnd is <= 0
         * (otherwise it will be dispatched by tx progress) */
        if (cur_wnd <= 0) {
            ucs_arbiter_group_schedule(&iface->tx.arbiter, &ep->arb_group);
            ucs_arbiter_dispatch(&iface->tx.arbiter, 1,
                                 uct_rm_urma_ep_process_pending, NULL);
        }
        if (fc_hdr == UCT_RM_URMA_EP_FC_PURE_GRANT) {
            /* Special FC grant message can't be bundled with any other FC
             * request. Stop processing this AM and do not invoke AM handler */
            UCS_STATS_UPDATE_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_RX_PURE_GRANT, 1);
            return UCS_OK;
        }
    }

    if (fc_hdr & UCT_RM_URMA_EP_FLAG_FC_SOFT_REQ) {
        UCS_STATS_UPDATE_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_RX_SOFT_REQ, 1);

        /* Got soft credit request. Mark ep that it needs to grant
         * credits to the peer in outgoing AM (if any). */
        ep->super.flags |= UCT_RM_URMA_EP_FLAG_FC_GRANT;

    } else if (fc_hdr & UCT_RM_URMA_EP_FLAG_FC_HARD_REQ) {
        UCS_STATS_UPDATE_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_RX_HARD_REQ, 1);
        fc_req = ucs_mpool_get(&iface->tx.pending_mp);
        if (ucs_unlikely(fc_req == NULL)) {
            ucs_error("Failed to allocate FC request. "
                      "Grant will not be sent on ep");
            return UCS_ERR_NO_MEMORY;
        }
        fc_req->ep = &ep->super.super.super;
        fc_req->super.func = uct_rm_urma_ep_fc_grant;

        /* Got hard credit request. Send grant to the peer immediately */
        status = uct_rm_urma_ep_fc_grant(&fc_req->super);

        if (status == UCS_ERR_NO_RESOURCE){
            /* force add request to group & schedule group to eliminate
             * FC deadlock */
            uct_pending_req_arb_group_push_head(&ep->arb_group, &fc_req->super);
            ucs_arbiter_group_schedule(&iface->tx.arbiter, &ep->arb_group);
        } else {
            ucs_assertv_always(status == UCS_OK, "Failed to send FC grant msg: %s",
                               ucs_status_string(status));
        }
    }

out:
    return uct_iface_invoke_am(&iface->super.super,
                               (hdr->am_id & ~UCT_RM_URMA_EP_FC_MASK),
                               hdr + 1, length, flags);
}

static void uct_rm_urma_iface_jfc_destroy(uct_urma_iface_t *iface, uint8_t direction)
{
    uct_urma_destroy_jfc(iface->jfc[direction]);
}

static uct_urma_iface_ops_t uct_rm_urma_iface_ops = {
    .super = {
        .iface_estimate_perf   = uct_base_iface_estimate_perf,
        .iface_vfs_refresh     = (uct_iface_vfs_refresh_func_t)ucs_empty_function,
        .ep_query              = (uct_ep_query_func_t)ucs_empty_function_return_unsupported,
        .ep_invalidate         = (uct_ep_invalidate_func_t)ucs_empty_function_return_unsupported,
        .ep_connect_to_ep_v2   = ucs_empty_function_return_unsupported,
        .iface_is_reachable_v2 = uct_urma_iface_is_reachable
    },
    .create_jfc     = uct_urma_create_jfc,
    .arm_jfc        = uct_urma_iface_arm_jfc,
    .handle_failure = uct_rm_urma_handle_failure,
    .fc_handler     = uct_rm_urma_iface_fc_handler,
    .destroy_jfc    = uct_rm_urma_iface_jfc_destroy,
};

static unsigned uct_rm_urma_iface_do_progress(uct_iface_h tl_iface)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_iface, uct_rm_urma_iface_t);
    return iface->progress(iface);
}

static ucs_status_t uct_rm_urma_iface_get_address(uct_iface_h tl_iface, uct_iface_addr_t *addr)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_iface, uct_rm_urma_iface_t);
    uct_rm_urma_iface_addr_t remote = {
        .jetty_id = iface->jetty.jetty->jetty_id.id,
        .version  = UCT_RM_URMA_ADDR_VERSION
    };

    memcpy(addr, &remote, sizeof(remote));
    return UCS_OK;
}

static uct_iface_ops_t uct_rm_urma_iface_tl_ops = {
    .ep_put_short             = uct_rm_urma_ep_put_short,
    .ep_put_bcopy             = uct_rm_urma_ep_put_bcopy,
    .ep_put_zcopy             = uct_rm_urma_ep_put_zcopy,
    .ep_get_bcopy             = uct_rm_urma_ep_get_bcopy,
    .ep_get_zcopy             = uct_rm_urma_ep_get_zcopy,
    .ep_am_short              = uct_rm_urma_ep_am_short,
    .ep_am_bcopy              = uct_rm_urma_ep_am_bcopy,
    .ep_am_zcopy              = uct_rm_urma_ep_am_zcopy,
    .ep_atomic_cswap64        = uct_rm_urma_ep_atomic_cswap64,
    .ep_atomic_cswap32        = uct_rm_urma_ep_atomic_cswap32,
    .ep_atomic32_post         = uct_rm_urma_ep_atomic32_post,
    .ep_atomic64_post         = uct_rm_urma_ep_atomic64_post,
    .ep_atomic32_fetch        = uct_rm_urma_ep_atomic32_fetch,
    .ep_atomic64_fetch        = uct_rm_urma_ep_atomic64_fetch,
    .ep_pending_add           = uct_rm_urma_ep_pending_add,
    .ep_pending_purge         = uct_rm_urma_ep_pending_purge,
    .ep_flush                 = uct_rm_urma_ep_flush,
    .ep_fence                 = uct_rm_urma_ep_fence,
    .ep_check                 = ucs_empty_function_return_unsupported,
    .ep_create                = UCS_CLASS_NEW_FUNC_NAME(uct_rm_urma_ep_t),
    .ep_destroy               = uct_rm_urma_ep_destroy,
    .ep_get_address           = ucs_empty_function_return_unsupported,
    .ep_connect_to_ep         = ucs_empty_function_return_unsupported,
    .iface_flush              = uct_rm_urma_iface_flush,
    .iface_fence              = uct_urma_iface_fence,
    .iface_progress_enable    = uct_rm_urma_iface_common_progress_enable,
    .iface_progress_disable   = uct_base_iface_progress_disable,
    .iface_progress           = uct_rm_urma_iface_do_progress,
    .iface_event_fd_get       = uct_urma_iface_event_fd_get,
    .iface_event_arm          = uct_urma_iface_event_arm,
    .iface_close              = UCS_CLASS_DELETE_FUNC_NAME(uct_rm_urma_iface_t),
    .iface_query              = uct_rm_urma_iface_query,
    .iface_get_device_address = uct_urma_iface_get_device_address,
    .iface_get_address        = uct_rm_urma_iface_get_address,
    .iface_is_reachable       = uct_urma_base_iface_is_reachable
};

static ucs_status_t uct_rm_urma_iface_check_validity(const uct_iface_params_t *params,
                                                     const uct_rm_urma_iface_config_t *config,
                                                     const uct_worker_h worker)
{
    ucs_status_t ret;

    ret = uct_urma_iface_check_validity(params, worker);
    if (ret != UCS_OK) {
        return ret;
    }

    /* RC credit grants are addressed to a remote EP ID. RM exchanges only
     * iface addresses, so do not accept an RC-only credit configuration. */
    if (config->super.fc.enable) {
        ucs_error("RM/CTP does not support RC FC_ENABLE");
        return UCS_ERR_UNSUPPORTED;
    }
    if ((config->ctp_priority > URMA_MAX_PRIORITY) || (config->tx_jfc_len < 2) ||
        (config->super.seg_size <= sizeof(uct_urma_hdr_t)) ||
        (config->super.seg_size > UCT_RM_URMA_CTP_SEG_SIZE)) {
        return UCS_ERR_INVALID_PARAM;
    }
    return UCS_OK;
}

static ucs_status_t uct_rm_urma_create_urma_resources(uct_rm_urma_iface_t *iface, const uct_urma_device_t *dev,
                                                      unsigned priority)
{
    ucs_status_t status;

    urma_jfr_cfg_t jfr_cfg = {
        .id                     = 0,
        .depth                  = iface->super.config.rx_queue_depth,
        .flag = {
            .bs = {
                .tag_matching = URMA_NO_TAG_MATCHING,
                .lock_free = 1,
                .order_type = URMA_DEF_ORDER
            }
        },
        .trans_mode             = URMA_TM_RM,
        .max_sge                = 1,
        .min_rnr_timer          = URMA_TYPICAL_MIN_RNR_TIMER,
        .jfc                    = iface->super.jfc[UCT_URMA_DIR_RX],
        .token_value            = dev->token
    };

    status = uct_urma_iface_create_jfr(&iface->super, &jfr_cfg);
    if (status != UCS_OK) {
        return status;
    }

    status = uct_rm_urma_iface_create_jetty(iface, priority);
    if (status != UCS_OK) {
        uct_urma_destroy_jfr(iface->super.rx.jfr);
    }
    return status;
}

static void uct_rm_urma_deal_with_send_cr(uct_rm_urma_iface_t *iface,
                                        urma_cr_t *cr, int count)
{
    uct_rm_urma_ep_t *ep;
    unsigned completed;
    int i;

    for (i = 0; i < count; ++i) {
        if (((cr[i].status == URMA_CR_WR_SUSPEND_DONE) &&
             !cr[i].flag.bs.suspend_done) ||
            ((cr[i].status == URMA_CR_WR_FLUSH_ERR_DONE) &&
             !cr[i].flag.bs.flush_err_done)) {
            /* These synthetic CRs have no valid user_ctx. */
            uct_rm_urma_handle_failure(&iface->super, &cr[i]);
            continue;
        }
        if (uct_rm_urma_get_ep_by_cr(iface, &cr[i], &ep) == UCT_URMA_EP_NOT_EXIST) {
            ucs_error("RM/CTP TX completion has no matching EP, status=%u", cr[i].status);
            uct_rm_urma_iface_set_failed(iface, UCS_ERR_IO_ERROR);
            continue;
        }
        completed = uct_urma_iface_get_tx_res_count(&ep->super, &cr[i]);
        /* Every submitted WR requests a CQE and outorder_comp is disabled.
         * Reject stale/out-of-order completions instead of over-crediting. */
        if ((completed != 1) || (ep->super.status.pi == ep->super.status.ci)) {
            ucs_error("Unexpected RM/CTP completion: ep=%u pi=%u ci=%u count=%u status=%u",
                      ep->super.ep_id, ep->super.status.pi, ep->super.status.ci,
                      completed, cr[i].status);
            uct_rm_urma_iface_set_failed(iface, UCS_ERR_IO_ERROR);
            continue;
        }
        uct_rm_urma_update_tx_res(iface, ep, 1);
        if (cr[i].status != URMA_CR_SUCCESS) {
            uct_rm_urma_handle_failure(&iface->super, &cr[i]);
        }
        if ((cr[i].status != URMA_CR_SUCCESS) ||
            ep->closing || (ep->super.flags & UCT_RM_URMA_EP_FLAG_FLUSH_CANCEL)) {
            uct_rm_urma_ep_txqp_purge_outstanding(iface, &ep->super.txqp,
                                                 UCS_ERR_CANCELED,
                                                 ep->super.status.ci, 0);
        } else {
            /* Credit first; callbacks may send or request EP destruction. */
            uct_urma_iface_txqp_completion_desc(&ep->super.txqp,
                                             ep->super.status.ci);
            uct_urma_iface_update_reads(&iface->super);
        }
    }
}

static UCS_F_ALWAYS_INLINE unsigned uct_rm_urma_iface_poll_tx(uct_rm_urma_iface_t *iface)
{
    int cr_cnt = iface->super.config.tx_max_poll;
    urma_cr_t cr[cr_cnt];
    int count;

    count = urma_poll_jfc(iface->super.jfc[UCT_URMA_DIR_TX], cr_cnt, cr);
    if (ucs_unlikely(count < 0)) {
        uct_rm_urma_iface_set_failed(iface, UCS_ERR_IO_ERROR);
        return 0;
    }
    if (count == 0) {
        return 0;
    }

    UCS_STATS_UPDATE_COUNTER(iface->super.stats, UCT_URMA_IFACE_STAT_TX_COMPLETION, count);
    uct_rm_urma_deal_with_send_cr(iface, cr, count);

    return (unsigned)count;
}

static unsigned uct_rm_urma_iface_progress(void *arg)
{
    uct_rm_urma_iface_t *iface = arg;
    unsigned count;

    if (iface->tx.progressing) {
        return 0;
    }
    ++iface->tx.progressing;
    count = uct_urma_iface_poll_rx(&iface->super, UCT_RM_URMA_EP_FC_MASK);
    count += uct_rm_urma_iface_poll_tx(iface);
    if ((iface->tx.error == UCS_OK) && !ucs_arbiter_is_empty(&iface->tx.arbiter)) {
        ucs_arbiter_dispatch(&iface->tx.arbiter, 1, uct_rm_urma_ep_process_pending, NULL);
    }
    uct_rm_urma_iface_gc(iface);
    --iface->tx.progressing;
    return count;
}

static UCS_F_ALWAYS_INLINE ucs_status_t uct_rm_urma_iface_fc_init(uct_rm_urma_iface_t *iface,
                                                                  const uct_rm_urma_iface_config_t *config)
{
    uct_urma_iface_fc_init(&iface->super, &config->super);

    /* Check FC parameters correctness */
    if ((config->soft_thresh <= config->super.fc.hard_thresh) ||
        (config->soft_thresh >= 1)) {
        ucs_error("The factor for soft FC threshold should be bigger"
                  " than FC_HARD_THRESH value and less than 1 (s=%f, h=%f)",
                  config->soft_thresh, config->super.fc.hard_thresh);
        return UCS_ERR_INVALID_PARAM;
    }

    if (config->super.fc.enable) {
        iface->config.fc_soft_thresh = ucs_max((int)(iface->super.config.fc_wnd_size *
                                               config->soft_thresh), 1);
    } else {
        iface->config.fc_soft_thresh = 0;
    }
    return UCS_OK;
}

static UCS_F_ALWAYS_INLINE ucs_status_t uct_rm_urma_init_iface_attr(uct_rm_urma_iface_t *iface,
                                                                    const uct_rm_urma_iface_config_t *config,
                                                                    const uct_iface_params_t *params)
{
    uct_urma_hdr_t *hdr = NULL;
    char *dev_name = NULL;
    ucs_status_t status;

    iface->tx.pending_group = NULL;

    iface->progress = uct_rm_urma_iface_progress;
    ucs_arbiter_init(&iface->tx.arbiter);
    ucs_list_head_init(&iface->targets);
    ucs_list_head_init(&iface->tx.retired);
    iface->tx.progressing = 0;
    iface->tx.error = UCS_OK;
    iface->fc_desc = NULL;
    /* Per-EP moderation could fill a shared SQ without generating a CQE. */
    iface->super.config.tx_jfc_moderation = 0;
    iface->super.config.max_inline = ucs_min(iface->super.config.max_inline,
                                              iface->super.config.seg_size);
    if ((iface->super.config.tx_max_wr < 2) || (iface->super.tx.jfc_available <= 0)) {
        return UCS_ERR_INVALID_PARAM;
    }

    /* SEND's segment limit does not define the RMA work request limit. */
    iface->config.max_put = ucs_min(config->rma_max_zcopy, UCT_URMA_MAX_MESSAGE_SIZE);
    iface->config.max_put = ucs_min(iface->config.max_put,
                                    uct_urma_iface_device(&iface->super)->dev_attr.dev_cap.max_msg_size);
    iface->config.max_get = ucs_min(iface->config.max_put, iface->super.config.max_get_zcopy);
    if (iface->super.tx.reads_available <= 0) {
        iface->config.max_get = 0;
    }
    memset(iface->rma, 0, sizeof(iface->rma));

    /* Flush mode */
    if (config->flush_mode == UCT_RM_URMA_FLUSH_MODE_AUTO) {
        /* Use flow control for flush on older devices */
        dev_name = &(uct_urma_iface_device(&iface->super)->dev_name[0]);
        iface->config.flush_by_fc = (strstr(dev_name, "mthca") == dev_name);
    } else {
        iface->config.flush_by_fc = (config->flush_mode == UCT_RM_URMA_FLUSH_MODE_FLOW_CONTROL);
    }

    status = uct_rm_urma_iface_fc_init(iface, config);
    if (status != UCS_OK) {
        return status;
    }

    if ((iface->super.config.max_inline < sizeof(*hdr)) || iface->config.flush_by_fc) {
        iface->fc_desc = ucs_mpool_get(&iface->super.tx.short_desc_mp);
        ucs_assert_always(iface->fc_desc != NULL);
        hdr = (uct_urma_hdr_t*)(iface->fc_desc + 1);
        hdr->am_id = UCT_RM_URMA_EP_FC_PURE_GRANT;
    } else {
        iface->fc_desc = NULL;
    }

    return UCS_OK;
}

static ucs_mpool_ops_t uct_rm_urma_pending_mpool_ops = {
    .chunk_alloc   = ucs_mpool_chunk_malloc,
    .chunk_release = ucs_mpool_chunk_free,
    .obj_init      = NULL,
    .obj_cleanup   = NULL
};

static ucs_status_t uct_rm_urma_iface_pending_mpool_init(uct_rm_urma_iface_t *iface)
{
    ucs_mpool_params_t mp_params;
    ucs_status_t status;

    /* Create memory pool for flush completions. Can't just alloc a certain
     * size buffer, because number of simultaneous flushes is not limited by
     * CQ or QP resources. */
    ucs_mpool_params_reset(&mp_params);
    mp_params.elem_size = sizeof(uct_rm_urma_pending_req_t);
    mp_params.elems_per_chunk = 128;
    mp_params.alignment = 1;
    mp_params.ops = &uct_rm_urma_pending_mpool_ops;
    mp_params.name = "pending-ops";
    status = ucs_mpool_init(&mp_params, &iface->tx.pending_mp);

    return status;
}

static UCS_CLASS_INIT_FUNC(uct_rm_urma_iface_t, uct_md_h tl_md, uct_worker_h worker,
                           const uct_iface_params_t *params,
                           const uct_iface_config_t *tl_config)
{
    uct_rm_urma_iface_config_t *config = ucs_derived_of(tl_config, uct_rm_urma_iface_config_t);
    uct_urma_md_t *urma_md = ucs_derived_of(tl_md, uct_urma_md_t);
    uct_urma_iface_ops_t *ops = &uct_rm_urma_iface_ops;
    uct_urma_iface_init_attr_t init_attr = {};
    uct_urma_device_t *dev = &urma_md->dev;
    ucs_status_t status = UCS_OK;

    ucs_trace_func("");

    status = uct_rm_urma_iface_check_validity(params, config, worker);
    if (status != UCS_OK) {
        goto err;
    }

    init_attr.jfc_depth[UCT_URMA_DIR_TX] = ucs_min(config->tx_jfc_len, dev->dev_attr.dev_cap.max_jfc_depth);
    init_attr.jfc_depth[UCT_URMA_DIR_RX] = ucs_min(config->super.rx.depth, dev->dev_attr.dev_cap.max_jfc_depth);
    init_attr.rx_hdr_len               = sizeof(uct_urma_hdr_t);
    init_attr.use_min_seg              = 0;

    UCS_CLASS_CALL_SUPER_INIT(uct_urma_iface_t, ops, &uct_rm_urma_iface_tl_ops, tl_md, worker,
                              params, tl_config, &init_attr);

    status = UCS_STATS_NODE_ALLOC(&self->stats, &uct_rm_urma_iface_stats_class, self->super.stats, "-%p", self);
    if (status != UCS_OK) {
        goto err;
    }

    status = uct_rm_urma_init_iface_attr(self, config, params);
    if (status != UCS_OK) {
        goto err_destroy_stats;
    }

    status = uct_rm_urma_create_urma_resources(self, dev, config->ctp_priority);
    if (status != UCS_OK) {
        ucs_error("rm_urma: failed to create URMA resources");
        goto err_destroy_stats;
    }

    status = uct_rm_urma_iface_pending_mpool_init(self);
    if (status != UCS_OK) {
        ucs_warn("Init pending memory pool err:%m");
        goto err_destroy_mempool;
    }

    uct_urma_iface_init_recv_queue(&self->super, self->super.config.rx_queue_depth);

    return UCS_OK;

err_destroy_mempool:
    if (urma_delete_jetty(self->jetty.jetty) != URMA_SUCCESS) {
        ucs_fatal("Failed to stop RM Jetty during rollback");
    }
    uct_urma_destroy_jfr(self->super.rx.jfr);
err_destroy_stats:
    if (self->fc_desc != NULL) {
        ucs_mpool_put(self->fc_desc);
    }
    ucs_arbiter_cleanup(&self->tx.arbiter);
    UCS_STATS_NODE_FREE(self->stats);
err:
    return status;
}

static UCS_CLASS_CLEANUP_FUNC(uct_rm_urma_iface_t)
{
    uct_rm_urma_ep_t *ep;
    uct_rm_urma_target_t *target, *tmp;
    unsigned i;

    ucs_trace_func("");

    uct_base_iface_progress_disable(&self->super.super.super, UCT_PROGRESS_SEND | UCT_PROGRESS_RECV);
    ++self->tx.progressing;
    self->tx.error = UCS_ERR_CANCELED;
    for (i = 0; i < 2; ++i) {
        if (self->rma[i].count != 0) {
            ucs_info("rm_urma: RMA posts op=%s wr=%" PRIu64 " bytes=%" PRIu64 " max=%zu",
                     i ? "GET" : "PUT", self->rma[i].count, self->rma[i].bytes,
                     self->rma[i].largest);
        }
    }
    /* Release DMA buffers and remote targets only after stopping the SQ. */
    if (urma_delete_jetty(self->jetty.jetty) != URMA_SUCCESS) {
        ucs_fatal("Failed to stop RM shared Jetty");
    }
    ucs_list_for_each(ep, &self->tx.retired, retired_list) {
        ep->super.status.ci = ep->super.status.pi;
    }
    uct_rm_urma_iface_gc(self);
    ucs_list_for_each_safe(target, tmp, &self->targets, list) {
        ucs_assert(target->refs == 0);
        if (urma_unimport_jetty(target->jetty) != URMA_SUCCESS) {
            ucs_warn("Failed to unimport RM target at iface close");
        }
        ucs_list_del(&target->list);
        ucs_free(target);
    }
    uct_urma_destroy_jfr(self->super.rx.jfr);
    ucs_arbiter_cleanup(&self->tx.arbiter);
    UCS_STATS_NODE_FREE(self->stats);
    ucs_mpool_cleanup(&self->tx.pending_mp, 1);
    if (self->fc_desc != NULL) {
        ucs_mpool_put(self->fc_desc);
    }
}

UCS_CLASS_DEFINE(uct_rm_urma_iface_t, uct_urma_iface_t);
static UCS_CLASS_DEFINE_NEW_FUNC(uct_rm_urma_iface_t, uct_iface_t, uct_md_h,
                                 uct_worker_h, const uct_iface_params_t*,
                                 const uct_iface_config_t*);

static UCS_CLASS_DEFINE_DELETE_FUNC(uct_rm_urma_iface_t, uct_iface_t);

static ucs_status_t uct_rm_urma_query_tl_devices(uct_md_h md,
                                                 uct_tl_device_resource_t **tl_devices_p,
                                                 unsigned *num_tl_devices_p)
{
    uct_urma_md_t *urma_md = ucs_derived_of(md, uct_urma_md_t);
    int flags = 0;

    return uct_urma_device_query_ports(&urma_md->dev, flags, tl_devices_p,
                                       num_tl_devices_p);
}

UCT_TL_DEFINE(&uct_urma_component, rm_urma, uct_rm_urma_query_tl_devices,
                    uct_rm_urma_iface_t, "RM_URMA_", uct_rm_urma_iface_config_table,
                    uct_rm_urma_iface_config_t);
