/**
* Copyright (C) Huawei Technologies Co., Ltd. 2026. ALL RIGHTS RESERVED.
* Description: Data plane interface
* See file LICENSE for terms.
*/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "rm_urma_ep.h"

#include <ucs/time/time.h>
#include <uct/urma/base/urma_md.h>
#include <uct/api/uct.h>
#include <uct/base/uct_iface.h>
#include <ucs/arch/bitops.h>
#include <ucs/arch/cpu.h>
#include <ucs/type/class.h>
#include <ucs/type/cpu_set.h>
#include <ucs/debug/log.h>
#include <uct/base/uct_iov.inl>

static void UCS_F_ALWAYS_INLINE uct_rm_urma_init_base_wr(urma_jfs_wr_t *wr, uct_rm_urma_iface_t *iface,
                                                         urma_opcode_t opcode, uct_rm_urma_ep_t *ep,
                                                         uint32_t force_complete_enable, uint32_t inline_flag,
                                                         uint32_t solicited_flag)
{
    uct_urma_init_base_wr(wr, &iface->super, opcode, &ep->super, force_complete_enable, inline_flag, solicited_flag);

    wr->user_ctx = ep->super.ep_id;
    /* the upper 32bits is ep_id, and the lower 32 bit is sn */
    wr->user_ctx = (wr->user_ctx << UCT_URMA_EP_ID_OFFSET) | (ep->super.status.pi + 1);
    wr->tjetty = ep->tjetty;

    ucs_trace("Init wr, ep_id:%u, pi:%u, ci:%u, opcode:%u\n",
              ep->super.ep_id, ep->super.status.pi, ep->super.status.ci, opcode);
}

static inline void uct_rm_urma_update_tx_resources_status(uct_rm_urma_ep_t *ep, uct_rm_urma_iface_t *iface,
                                                          uint32_t complete_flag)
{
    if (complete_flag == 1) {
        ep->super.status.uncompltes = 0;
    } else {
        ep->super.status.uncompltes += 1;
    }

    ep->super.status.pi++;
    ep->rm_urma_jetty->available--;
    iface->super.tx.jfc_available--;
}

bool uct_rm_urma_ep_can_send(uct_rm_urma_ep_t *ep)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->super.super.super.iface,
                                                uct_rm_urma_iface_t);

    return ((iface->tx.error == UCS_OK) && !ep->closing &&
            uct_urma_fc_has_resources(&iface->super, &ep->super.fc) &&
            (uct_rm_urma_outstanding_queue_available(ep) > 0));
}

ucs_status_t uct_rm_urma_ep_am_short(uct_ep_h tl_ep, uint8_t id, uint64_t hdr,
                                     const void *buffer, unsigned length)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_urma_am_short_hdr_t *am = &iface->super.am_inl_hdr;
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    ucs_status_t ret = UCS_OK;
    urma_status_t status;

    if (ucs_unlikely((iface->super.config.max_inline < sizeof(*am)) ||
                     (length > iface->super.config.max_inline - sizeof(*am)))) {
        return UCS_ERR_EXCEEDS_LIMIT;
    }
    UCT_URMA_CHECK_AM_SHORT(id, length, uct_urma_am_short_hdr_t, iface->super.config.max_inline);
    UCT_RM_URMA_CHECK_RES_AND_FC(iface, ep, id);
    UCT_TL_EP_STAT_OP(&ep->super.super, AM, SHORT, sizeof(hdr) + length);

    am->am_hdr = hdr;
    am->urma_hdr.am_id = id;
    am->urma_hdr.ep_id = ep->super.dep_id;
    uct_urma_iface_fill_inl_sge(&iface->super, am, sizeof(*am), buffer, length);

    UCT_URMA_FILL_SRC_SGL_BUF(&wr->send.src, iface->super.inl_sge, iface->super.inline_num_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, 0, URMA_INLINE_ENABLE, URMA_SOLICITED_ENABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        ucs_warn("In function ep_am_short, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
        ret = ((status == URMA_EAGAIN) || (status == URMA_ENOMEM)) ?
              UCS_ERR_NO_RESOURCE : UCS_ERR_IO_ERROR;
        goto out;
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    UCT_RM_URMA_UPDATE_FC(iface, ep, id);

out:
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return ret;
}

ssize_t uct_rm_urma_ep_am_bcopy(uct_ep_h tl_ep, uint8_t id,
                                uct_pack_callback_t pack_cb, void *arg,
                                unsigned flags)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t sge;
    size_t length;

    UCT_CHECK_AM_ID(id);
    UCT_RM_URMA_CHECK_RES_AND_FC(iface, ep, id);
    UCT_URMA_IFACE_GET_TX_AM_BCOPY_DESC(&iface->super, &ep->super, &iface->super.tx.mp, desc,
                                      id, uct_urma_am_hdr_fill, uct_urma_hdr_t,
                                      pack_cb, arg, &length);
    if (ucs_unlikely(length > iface->super.config.seg_size - sizeof(uct_urma_hdr_t))) {
        ucs_mpool_put(desc);
        return UCS_ERR_EXCEEDS_LIMIT;
    }
    UCT_TL_EP_STAT_OP(&ep->super.super, AM, BCOPY, length);

    UCT_URMA_FILL_WR_SG_BUF(&wr->send.src, (uint64_t)(desc + 1),
                            length + sizeof(uct_urma_hdr_t), desc->tseg, 1, &sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, 0, URMA_INLINE_DISABLE, URMA_SOLICITED_ENABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_mpool_put(desc);
        ucs_warn("RM/CTP bcopy post failed: status=%d length=%zu",
                 status, length + sizeof(uct_urma_hdr_t));
        return ((status == URMA_EAGAIN) || (status == URMA_ENOMEM)) ?
               UCS_ERR_NO_RESOURCE : UCS_ERR_IO_ERROR;
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    UCT_RM_URMA_UPDATE_FC(iface, ep, id);
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return length;
}

ucs_status_t uct_rm_urma_ep_am_zcopy(uct_ep_h tl_ep, uint8_t id, const void *header,
                                     unsigned header_length, const uct_iov_t *iov,
                                     size_t iovcnt, unsigned flags,
                                     uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    uint32_t force_complete_enable;
    urma_sge_t sge[UCT_URMA_MAX_IOV];
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    size_t sge_cnt;

    /* 1 iov consumed by am header */
    UCT_CHECK_IOV_SIZE(iovcnt, iface->super.config.max_send_sge - 1, "uct_rm_urma_ep_am_zcopy");

    UCT_URMA_CHECK_AM_ZCOPY(id, header_length, uct_iov_total_length(iov, iovcnt),
                          iface->super.config.short_desc_size, iface->super.config.seg_size);
    UCT_RM_URMA_CHECK_RES_AND_FC(iface, ep, id);

    UCT_URMA_IFACE_GET_TX_AM_ZCOPY_DESC(&iface->super, &ep->super, &iface->super.tx.short_desc_mp,
                                        desc, id, header, header_length, comp,
                                        &force_complete_enable);
    UCT_TL_EP_STAT_OP(&ep->super.super, AM, ZCOPY, header_length +
                      uct_iov_total_length(iov, iovcnt));
    sge[0].len = sizeof(uct_urma_hdr_t) + header_length;
    sge[0].addr = (uint64_t)(desc + 1);
    sge[0].tseg = desc->tseg;
    sge_cnt = uct_urma_sge_fill_iov(sge + 1, iov, iovcnt);

    UCT_URMA_FILL_SRC_SGL_BUF(&wr->send.src, sge, sge_cnt + 1);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, force_complete_enable,
                             URMA_INLINE_DISABLE, URMA_SOLICITED_ENABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep am zcopy, urma_post_jetty_send_wr() failed, status:0x%x", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    UCT_RM_URMA_UPDATE_FC(iface, ep, id);
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return UCS_INPROGRESS;
}

ucs_status_t uct_rm_urma_ep_put_0bytes(uct_rm_urma_ep_t *ep, uct_rm_urma_iface_t *iface)
{
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    uint64_t dummy_paylaod;
    urma_status_t status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;

    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, (uint64_t)&dummy_paylaod, 0, NULL, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, (uint64_t)ep->ka_va_addr, 0, ep->ka_tseg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_WRITE, ep, 1, URMA_INLINE_ENABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep put_0bytes, urma_post_jetty_send_wr() failed, status:0x%x", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    ret = UCS_OK;

    return ret;
}

ucs_status_t uct_rm_urma_ep_put_short(uct_ep_h tl_ep, const void *payload,
                                      unsigned length, uint64_t remote_addr,
                                      uct_rkey_t rkey)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;

    UCT_CHECK_LENGTH(length, 0, iface->super.config.max_inline, "put_short");
    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_TL_EP_STAT_OP(&ep->super.super, PUT, SHORT, length);

    if (ucs_unlikely(length == 0)) {
        ret = uct_rm_urma_ep_put_0bytes(ep, iface);
        goto out;
    }

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep put short, get target seg failed");
        goto out;
    }

    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, (uint64_t)payload, length, NULL, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, remote_addr, length, target_seg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_WRITE, ep, 1, URMA_INLINE_ENABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep put short, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    ret = UCS_OK;

out:
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return ret;
}

ssize_t uct_rm_urma_ep_put_bcopy(uct_ep_h tl_ep, uct_pack_callback_t pack_cb,
                                 void *arg, uint64_t remote_addr, uct_rkey_t rkey)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;
    size_t length;

    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_URMA_IFACE_GET_TX_PUT_BCOPY_DESC(&iface->super, &iface->super.tx.mp,
                                       desc, pack_cb, arg, length);
    UCT_TL_EP_STAT_OP(&ep->super.super, PUT, BCOPY, length);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep put bcopy, get target seg failed");
        goto err_free_desc;
    }

    UCT_URMA_FILL_WR_SG_BUF(&(wr->rw.src), (uint64_t)(desc + 1), length, desc->tseg, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&(wr->rw.dst), remote_addr, length, target_seg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_WRITE, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep put bcopy, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);

    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return length;

err_free_desc:
    _UCT_RELEASE_DESC(_, desc);
    return ret;
}

ucs_status_t uct_rm_urma_ep_put_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov, size_t iovcnt,
                                      uint64_t remote_addr, uct_rkey_t rkey,
                                      uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    size_t total_length = uct_iov_total_length(iov, iovcnt);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_sge_t src_sge_buf[UCT_URMA_MAX_IOV] = {0};
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    ucs_status_t ret;
    size_t sge_cnt;

    ucs_trace_func("");

    UCT_CHECK_IOV_SIZE(iovcnt, iface->super.config.max_send_sge, "uct_rm_urma_ep_put_zcopy");
    UCT_CHECK_LENGTH(total_length, 0, UCT_URMA_MAX_MESSAGE_SIZE, "put_zcopy");
    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_SKIP_ZERO_LENGTH(total_length);
    UCT_TL_EP_STAT_OP(&ep->super.super, PUT, ZCOPY, total_length);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep put zcopy, get target tseg failed");
        goto out;
    }

    sge_cnt = uct_urma_sge_fill_iov(src_sge_buf, iov, iovcnt);

    UCT_URMA_FILL_SRC_SGL_BUF(&wr->rw.src, src_sge_buf, sge_cnt);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, remote_addr, total_length, target_seg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_WRITE, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        /* if status is URMA_ENOMEM, This error occurs in the following two scenarios:
            1.the status of qp is incorrect(only for 1822 card)
            2. the sq/cq queue overflows(1822 card and Mellanox card ) */
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep put zcopy, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_tx_outstanding_queue_add_send_comp(&iface->super, &ep->super.txqp, uct_urma_send_op_completion_handler,
                                                comp, ep->super.status.pi,
                                                0 | UCT_URMA_IFACE_SEND_OP_FLAG_ZCOPY, total_length);
    ret = UCS_INPROGRESS;

out:
    return ret;
}

ucs_status_t uct_rm_urma_ep_get_zero_bytes(uct_rm_urma_ep_t *ep, uct_rm_urma_iface_t *iface,
                                       uct_urma_iface_send_desc_t *desc)
{
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;

    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, (uint64_t)(desc + 1), 0, desc->tseg, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, (uint64_t)ep->ka_va_addr, 0, ep->ka_tseg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_READ, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep put_0bytes, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    ret = UCS_INPROGRESS;

    return ret;
}

ucs_status_t uct_rm_urma_ep_get_bcopy(uct_ep_h tl_ep,
                                      uct_unpack_callback_t unpack_cb,
                                      void *arg, size_t length,
                                      uint64_t remote_addr, uct_rkey_t rkey,
                                      uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;

    UCT_CHECK_LENGTH(length, 0, iface->super.config.seg_size, "get_bcopy");
    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_URMA_IFACE_GET_TX_GET_BCOPY_DESC(iface, &iface->super.tx.mp,
                                       desc, unpack_cb, comp, arg, length);
    UCT_TL_EP_STAT_OP(&ep->super.super, GET, BCOPY, length);

    if (ucs_unlikely(length == 0)) {
        ret = uct_rm_urma_ep_get_zero_bytes(ep, iface, desc);
        if (ret != UCS_INPROGRESS) {
            goto err_free_desc;
        }
        return ret;
    }

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep get bcopy, get target seg failed");
        goto err_free_desc;
    }

    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, (uint64_t)(desc + 1), length, desc->tseg, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, remote_addr, length, target_seg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_READ, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep get bcopy, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    UCT_URMA_READ_POSTED(iface, length);
    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);

    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return UCS_INPROGRESS;

err_free_desc:
    _UCT_RELEASE_DESC(_, desc);
    return ret;
}

ucs_status_t uct_rm_urma_ep_get_zcopy(uct_ep_h tl_ep, const uct_iov_t *iov,
                                      size_t iovcnt, uint64_t remote_addr,
                                      uct_rkey_t rkey, uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    size_t total_length = uct_iov_total_length(iov, iovcnt);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_sge_t src_sge_buf[UCT_URMA_MAX_IOV] = {0};
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_sge;
    ucs_status_t ret;
    size_t sge_cnt;

    UCT_CHECK_IOV_SIZE(iovcnt, iface->super.config.max_send_sge, "uct_rm_urma_ep_get_zcopy");
    UCT_CHECK_LENGTH(total_length, 0, iface->super.config.max_get_zcopy, "get_zcopy");
    UCT_SKIP_ZERO_LENGTH(total_length);
    UCT_RM_URMA_CHECK_RES(iface, ep);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep_get_zcopy, get target seg failed");
        goto out;
    }

    sge_cnt = uct_urma_sge_fill_iov(src_sge_buf, iov, iovcnt);

    UCT_URMA_FILL_SRC_SGL_BUF(&wr->rw.dst, src_sge_buf, sge_cnt);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, remote_addr, total_length, target_seg, 1, &dst_sge);
    UCT_TL_EP_STAT_OP(&ep->super.super, GET, ZCOPY, total_length);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_READ, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep_get_zcopy, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_tx_outstanding_queue_add_send_comp(&iface->super, &ep->super.txqp, uct_urma_ep_get_zcopy_completion_handler,
                                                comp, ep->super.status.pi,
                                                0 | UCT_URMA_IFACE_SEND_OP_FLAG_IOV, total_length);
    UCT_URMA_READ_POSTED(iface, total_length);
    ret = UCS_INPROGRESS;

out:
    return ret;
}

static UCS_F_ALWAYS_INLINE ucs_status_t
uct_rm_urma_ep_atomic_cswap(uct_rm_urma_ep_t *ep, unsigned opcode, void *result,
                            unsigned length, uint64_t remote_addr, uct_rkey_t rkey,
                            uint64_t compare_mask, uint64_t compare,
                            uint64_t swap_mask, uint64_t swap_add, uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->super.super.super.iface, uct_rm_urma_iface_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    ucs_status_t ret;
    urma_sge_t dst;
    urma_sge_t src;

    UCT_RM_URMA_CHECK_RES(iface, ep);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep_get_zcopy, get target seg failed");
        return ret;
    }

    if (comp == NULL) {
        UCT_URMA_IFACE_GET_TX_ATOMIC_DESC(&iface->super, &iface->super.tx.short_desc_mp, desc);
    } else {
        UCT_URMA_IFACE_GET_TX_ATOMIC_FETCH_DESC(&iface->super, &iface->super.tx.short_desc_mp,
                                              desc, uct_urma_iface_atomic_handler(&iface->super, length),
                                              result, comp);
    }

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_CAS, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    UCT_URMA_FILL_ATOMIC_WR(wr, (uint64_t)(desc + 1), remote_addr, compare, swap_add, length,
                            target_seg, desc->tseg, &dst, &src);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function uct_rm_urma_ep_atomic_cswap, urma_post_jetty_send_wr() failed, status:0x%x", status);
    }

    UCT_TL_EP_STAT_ATOMIC(&ep->super.super);

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return UCS_INPROGRESS;

}

ucs_status_t uct_rm_urma_ep_atomic_cswap64(uct_ep_h tl_ep, uint64_t compare, uint64_t swap,
                                           uint64_t remote_addr, uct_rkey_t rkey,
                                           uint64_t *result, uct_completion_t *comp)
{
    return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(tl_ep, uct_rm_urma_ep_t),
                                       UCT_ATOMIC_OP_CSWAP, result,
                                       sizeof(uint64_t), remote_addr, rkey, 0,
                                       compare, UINT64_MAX, swap, comp);
}

ucs_status_t uct_rm_urma_ep_atomic_cswap32(uct_ep_h tl_ep, uint32_t compare, uint32_t swap,
                                           uint64_t remote_addr, uct_rkey_t rkey,
                                           uint32_t *result, uct_completion_t *comp)
{
    return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(tl_ep, uct_rm_urma_ep_t),
                                       UCT_ATOMIC_OP_CSWAP, result,
                                       sizeof(uint32_t), remote_addr, rkey, UCS_MASK(32),
                                       compare, UINT64_MAX, swap, comp);
}

static ucs_status_t UCS_F_ALWAYS_INLINE
uct_rm_urma_ep_atomic_opcode_post(uct_ep_h tl_ep, unsigned opcode, unsigned size,
                                  uint64_t value, uint64_t remote_addr, uct_rkey_t rkey)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t src_buff;
    urma_sge_t dst_buff;
    ucs_status_t ret;

    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_URMA_CHECK_ATOMIC_OPS(opcode, size, UCT_URMA_ATOMIC_OPS);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep_atomic_opcode_post, get target seg failed");
        return ret;
    }

    UCT_URMA_IFACE_GET_TX_ATOMIC_DESC(&iface->super, &iface->super.tx.short_desc_mp, desc);

    UCT_URMA_FILL_FAA(wr, remote_addr, value, size,
                      (uint64_t)(desc + 1), desc->tseg, target_seg, &dst_buff, &src_buff);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_FADD, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep_atomic_opcode_post, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    UCT_TL_EP_STAT_ATOMIC(&ep->super.super);

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return UCS_OK;
}

ucs_status_t uct_rm_urma_ep_atomic64_post(uct_ep_h ep, unsigned opcode, uint64_t value,
                                          uint64_t remote_addr, uct_rkey_t rkey)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->iface, uct_rm_urma_iface_t);
    uct_urma_md_t *md = ucs_derived_of(iface->super.super.md, uct_urma_md_t);
    if (md->dev.urma_ctx->dev->type == URMA_TRANSPORT_UB && opcode != UCT_ATOMIC_OP_ADD) {
        return UCS_ERR_UNSUPPORTED;
    }

    if (opcode == UCT_ATOMIC_OP_SWAP) {
        return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(ep, uct_rm_urma_ep_t),
                                           UCT_ATOMIC_OP_SWAP, NULL,
                                           sizeof(uint64_t), remote_addr, rkey, 0,
                                           0, UINT64_MAX, value, NULL);
    }
    return uct_rm_urma_ep_atomic_opcode_post(ep, opcode, sizeof(value), value, remote_addr, rkey);
}

ucs_status_t uct_rm_urma_ep_atomic32_post(uct_ep_h ep, unsigned opcode, uint32_t value,
                                          uint64_t remote_addr, uct_rkey_t rkey)
{
    if (opcode == UCT_ATOMIC_OP_SWAP) {
        return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(ep, uct_rm_urma_ep_t),
                                           UCT_ATOMIC_OP_SWAP, NULL,
                                           sizeof(uint32_t), remote_addr, rkey, 0,
                                           0, UINT64_MAX, value, NULL);
    }

    return uct_rm_urma_ep_atomic_opcode_post(ep, opcode, sizeof(value), value, remote_addr, rkey);
}

static ucs_status_t UCS_F_ALWAYS_INLINE
uct_rm_urma_ep_atomic_opcode_fetch(uct_ep_h tl_ep, unsigned opcode, unsigned size,
                                   uint64_t value, void *result,
                                   uint64_t remote_addr, uct_rkey_t rkey,
                                   uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    uct_urma_iface_send_desc_t *desc = NULL;
    urma_target_seg_t *target_seg = NULL;
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t status;
    urma_sge_t dst_buff;
    urma_sge_t src_buff;
    ucs_status_t ret;

    UCT_RM_URMA_CHECK_RES(iface, ep);
    UCT_URMA_CHECK_ATOMIC_OPS(opcode, size, UCT_URMA_ATOMIC_OPS);

    ret = uct_urma_ep_get_tseg(&iface->super, rkey, &target_seg);
    if (ucs_unlikely(ret != UCS_OK)) {
        ucs_error("In function ep_atomic_opcode_fetch, get target seg failed");
        return ret;
    }

    UCT_URMA_IFACE_GET_TX_ATOMIC_FETCH_DESC(&iface->super, &iface->super.tx.short_desc_mp,
                                          desc, uct_urma_iface_atomic_handler(&iface->super, size),
                                          result, comp);

    UCT_URMA_FILL_FAA(wr, remote_addr, value, size,
                      (uint64_t)(desc + 1), desc->tseg, target_seg, &dst_buff, &src_buff);

    ucs_trace("Atomic fetch, value:%lu, token_id:%u, src_key_id:%u, size:%u\n",
              value,
              desc->tseg->seg.token_id, target_seg->seg.token_id, size);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_FADD, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_DISABLE);
    uct_urma_ep_fm(&iface->super, &ep->super, wr);

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function ep atomic opcode fetch, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    UCT_TL_EP_STAT_ATOMIC(&ep->super.super);

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, &desc->super, ep->super.status.pi);
    (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
    return UCS_INPROGRESS;

}

ucs_status_t uct_rm_urma_ep_atomic64_fetch(uct_ep_h ep, uct_atomic_op_t opcode,
                                           uint64_t value, uint64_t *result,
                                           uint64_t remote_addr, uct_rkey_t rkey,
                                           uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->iface, uct_rm_urma_iface_t);
    uct_urma_md_t *md = ucs_derived_of(iface->super.super.md, uct_urma_md_t);
    if (md->dev.urma_ctx->dev->type == URMA_TRANSPORT_UB && opcode != UCT_ATOMIC_OP_ADD) {
        return UCS_ERR_UNSUPPORTED;
    }

    if (opcode == UCT_ATOMIC_OP_SWAP) {
        return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(ep, uct_rm_urma_ep_t),
                                           UCT_ATOMIC_OP_SWAP, result,
                                           sizeof(uint64_t), remote_addr, rkey, 0,
                                           0, UINT64_MAX, value, comp);
    }

    return uct_rm_urma_ep_atomic_opcode_fetch(ep, opcode, sizeof(value), value, result,
                                              remote_addr, rkey, comp);
}

ucs_status_t uct_rm_urma_ep_atomic32_fetch(uct_ep_h ep, uct_atomic_op_t opcode,
                                           uint32_t value, uint32_t *result,
                                           uint64_t remote_addr, uct_rkey_t rkey,
                                           uct_completion_t *comp)
{

    if (opcode == UCT_ATOMIC_OP_SWAP) {
        return uct_rm_urma_ep_atomic_cswap(ucs_derived_of(ep, uct_rm_urma_ep_t),
                                           UCT_ATOMIC_OP_SWAP, result,
                                           sizeof(uint32_t), remote_addr, rkey, 0,
                                           0, UINT64_MAX, value, comp);
    }

    return uct_rm_urma_ep_atomic_opcode_fetch(ep, opcode, sizeof(value), value, result,
                                              remote_addr, rkey, comp);
}

ucs_status_t uct_rm_urma_ep_pending_add(uct_ep_h tl_ep, uct_pending_req_t *r, unsigned flags)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);

    /* ep can tx if
     * - iface has resources: cqe and tx skb
     * - jfs has resources
     */
    if (uct_urma_iface_has_tx_resources(&iface->super) &&
        uct_rm_urma_ep_can_send(ep) && iface->super.tx.jfc_available > 0) {
        return UCS_ERR_BUSY;
    }

    UCS_STATIC_ASSERT(sizeof(uct_pending_req_priv_arb_t) <=
                      UCT_PENDING_REQ_PRIV_LEN);
    uct_pending_req_arb_group_push(&ep->arb_group, r);
    UCT_TL_EP_STAT_PEND(&ep->super.super);

    /* A completion on any peer can free the shared send queue. */
    ucs_arbiter_group_schedule(&iface->tx.arbiter, &ep->arb_group);
    return UCS_OK;
}

ucs_status_t uct_rm_urma_ep_fc_ctrl(uct_ep_t *tl_ep, unsigned op,
                                    uct_rm_urma_pending_req_t *req)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    ucs_status_t ret = UCS_OK;
    uct_urma_hdr_t *hdr = NULL;
    urma_status_t status;
    urma_sge_t sge;

    if (!iface->fc_desc) {
        hdr = &iface->super.am_inl_hdr.urma_hdr;
        hdr->am_id = UCT_RM_URMA_EP_FC_PURE_GRANT;
        hdr->ep_id = ep->super.dep_id;
        iface->super.inl_sge[0].addr = (uintptr_t)hdr;
        iface->super.inl_sge[0].len = sizeof(*hdr);
        iface->super.inl_sge[0].tseg = NULL;
        iface->super.inline_num_sge = 1;
        UCT_URMA_FILL_SRC_SGL_BUF(&wr->send.src, iface->super.inl_sge, iface->super.inline_num_sge);
        uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, 1, URMA_INLINE_ENABLE, URMA_SOLICITED_ENABLE);
    } else {
        hdr = (uct_urma_hdr_t*)(iface->fc_desc + 1);
        hdr->ep_id =  ep->super.dep_id;
        UCT_URMA_FILL_WR_SG_BUF(&wr->send.src, (uint64_t)(iface->fc_desc + 1),
                              sizeof(uct_urma_hdr_t), iface->fc_desc->tseg, 1, &sge);
        uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, 1, URMA_INLINE_DISABLE, URMA_SOLICITED_ENABLE);
    }

    /* Only PURE grant is sent as a separate message. Other FC
     * messages are bundled with AM. */
    ucs_assert(op == UCT_RM_URMA_EP_FC_PURE_GRANT);

    /* Do not check FC WND here to avoid head-to-head deadlock.
     * Credits grant should be sent regardless of FC wnd state. */
    UCT_RM_URMA_CHECK_JFC_RET(iface, ep, UCS_ERR_NO_RESOURCE);
    UCT_RM_URMA_CHECK_TX_QUEUE_RET(ep, UCS_ERR_NO_RESOURCE);

    if (wr->opcode == URMA_OPC_READ) {
        uct_urma_ep_fm(&iface->super, &ep->super, wr);
    }

    status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (ucs_unlikely(status != URMA_SUCCESS)) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function fc_ctrl, urma_post_jetty_send_wr() failed, status:0x%x.\n", status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
out:
    return ret;
}

ucs_status_t uct_rm_urma_ep_fc_grant(uct_pending_req_t *self)
{
    uct_rm_urma_pending_req_t *freq = ucs_derived_of(self, uct_rm_urma_pending_req_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(freq->ep, uct_rm_urma_ep_t);
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->super.super.super.iface,
                                                uct_rm_urma_iface_t);
    ucs_status_t status;

    ucs_assert_always(iface->super.config.fc_enabled);
    status = uct_rm_urma_ep_fc_ctrl(&ep->super.super.super, UCT_RM_URMA_EP_FC_PURE_GRANT, NULL);
    if (status == UCS_OK) {
        UCS_STATS_UPDATE_COUNTER(ep->super.fc.stats, UCT_URMA_FC_STAT_TX_PURE_GRANT, 1);
        ucs_mpool_put(freq);
    }
    return status;
}

ucs_status_t uct_rm_urma_ep_post_flush_size_zero_bytes(uct_rm_urma_iface_t *iface, uct_rm_urma_ep_t *ep,
                                                       const void *payload, unsigned length, uint64_t remote_addr)
{
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t urma_status;
    urma_sge_t dst_sge;
    urma_sge_t src_sge;
    ucs_status_t ret;

    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.src, (uint64_t)payload, length, NULL, 1, &src_sge);
    UCT_URMA_FILL_WR_SG_BUF(&wr->rw.dst, remote_addr, length, ep->ka_tseg, 1, &dst_sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_WRITE, ep, 1, URMA_INLINE_ENABLE, URMA_SOLICITED_DISABLE);
    wr->next = NULL;

    urma_status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (urma_status != URMA_SUCCESS) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function uct_rm_urma_ep_post_flush_size_zero_bytes, urma_post_jetty_send_wr() failed code(0x%x)",
                  urma_status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    ret = UCS_OK;

    return ret;
}

ucs_status_t uct_rm_urma_ep_post_flush_by_fc(uct_rm_urma_iface_t *iface, uct_rm_urma_ep_t *ep)
{
    urma_jetty_t *jetty = ep->rm_urma_jetty->jetty;
    urma_jfs_wr_t *wr = &(iface->super.send_wr);
    urma_jfs_wr_t *bad_wr = NULL;
    urma_status_t urma_status;
    uct_urma_hdr_t *hdr = NULL;
    ucs_status_t ret;
    urma_sge_t sge;

    hdr = (uct_urma_hdr_t*)(iface->fc_desc + 1);
    hdr->ep_id = ep->super.dep_id;
    UCT_URMA_FILL_WR_SG_BUF(&wr->send.src, (uint64_t)(iface->fc_desc + 1),
                            sizeof(uct_urma_hdr_t), iface->fc_desc->tseg, 1, &sge);

    uct_rm_urma_init_base_wr(wr, iface, URMA_OPC_SEND, ep, 1, URMA_INLINE_ENABLE, URMA_SOLICITED_DISABLE);
    wr->next = NULL;

    urma_status = urma_post_jetty_send_wr(jetty, wr, &bad_wr);
    if (urma_status != URMA_SUCCESS) {
        (void)memset(wr, 0, sizeof(urma_jfs_wr_t));
        ucs_fatal("In function uct_rm_urma_ep_post_flush_by_fc, urma_post_jetty_send_wr() failed code(0x%x)", urma_status);
    }

    uct_rm_urma_update_tx_resources_status(ep, iface, wr->flag.bs.complete_enable);
    ret = UCS_OK;

    return ret;
}

static void uct_rm_urma_ep_post_flush(uct_rm_urma_ep_t *ep, uct_rm_urma_iface_t *iface)
{
    uint64_t dummy = 0;

    if (iface->config.flush_by_fc || (iface->super.config.max_inline == 0)) {
        uct_rm_urma_ep_post_flush_by_fc(iface, ep);
    } else {
        uct_rm_urma_ep_post_flush_size_zero_bytes(iface, ep, &dummy, 0, ep->ka_va_addr);
    }
}

static ucs_status_t uct_rm_urma_ep_check_internal(uct_ep_h tl_ep)
{
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);

    /* in case if no TX resources are available then there is at least
     * one signaled operation which provides actual peer status, in this case
     * just return without any actions */
    UCT_RM_URMA_CHECK_TX_QUEUE_RET(ep, UCS_OK);

    /* in case of not iface resources available then return NO_RESOURCE
     * to add request to pending queue */
    UCT_RM_URMA_CHECK_JFC_RET(iface, ep, UCS_ERR_NO_RESOURCE);

    uct_rm_urma_ep_post_flush(ep, iface);

    return UCS_OK;
}

static ucs_status_t uct_rm_urma_ep_check_progress(uct_pending_req_t *self)
{
    uct_rm_urma_pending_req_t *req = ucs_derived_of(self, uct_rm_urma_pending_req_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(req->ep, uct_rm_urma_ep_t);
    ucs_status_t status;

    ucs_assert(ep->super.flags & UCT_RM_URMA_EP_FLAG_KEEPALIVE_PENDING);

    status = uct_rm_urma_ep_check_internal(req->ep);
    if (status == UCS_OK) {
        ep->super.flags &= ~UCT_RM_URMA_EP_FLAG_KEEPALIVE_PENDING;
        ucs_mpool_put(req);
    } else {
        ucs_assert(status == UCS_ERR_NO_RESOURCE);
    }

    return status;
}

ucs_arbiter_cb_result_t uct_rm_urma_ep_arbiter_purge_cb(ucs_arbiter_t *arbiter, ucs_arbiter_group_t *group,
                                                        ucs_arbiter_elem_t *elem, void *arg)
{
    uct_rm_urma_ep_t UCS_V_UNUSED *ep = ucs_container_of(group, uct_rm_urma_ep_t, arb_group);
    uct_pending_req_t *req = ucs_container_of(elem, uct_pending_req_t, priv);
    uct_purge_cb_args_t *cb_args = arg;
    uct_pending_purge_callback_t cb = cb_args->cb;
    uct_rm_urma_pending_req_t *freq;

    if (req->func == uct_rm_urma_ep_check_progress) {
        ep->super.flags &= ~UCT_RM_URMA_EP_FLAG_KEEPALIVE_PENDING;
        ucs_mpool_put(req);
    } else if (ucs_likely(req->func != uct_rm_urma_ep_fc_grant)) {
        /* Invoke user's callback only if it is not internal FC message */
        if (cb != NULL) {
            cb(req, cb_args->arg);
        } else {
            ucs_debug("Ep cancelling user pending request");
        }
    } else {
        freq = ucs_derived_of(req, uct_rm_urma_pending_req_t);
        ucs_mpool_put(freq);
    }
    return UCS_ARBITER_CB_RESULT_REMOVE_ELEM;
}

void uct_rm_urma_ep_pending_purge(uct_ep_h tl_ep, uct_pending_purge_callback_t cb, void *arg)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_purge_cb_args_t args = { cb, arg };

    ucs_arbiter_group_purge(&iface->tx.arbiter, &ep->arb_group,
                            uct_rm_urma_ep_arbiter_purge_cb, &args);
}

ucs_status_t uct_rm_urma_ep_flush(uct_ep_h tl_ep, unsigned flags,
                                  uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_urma_iface_send_op_t *op;

    if (flags & UCT_FLUSH_FLAG_REMOTE) {
        return UCS_ERR_UNSUPPORTED;
    }
    if (iface->tx.error != UCS_OK) {
        return iface->tx.error;
    }
    if (flags & UCT_FLUSH_FLAG_CANCEL) {
        /* Cancellation still waits for local DMA completion. */
        ep->super.flags |= UCT_RM_URMA_EP_FLAG_FLUSH_CANCEL;
    }
    if (ep->super.status.pi == ep->super.status.ci) {
        UCT_TL_EP_STAT_FLUSH(&ep->super.super);
        return UCS_OK;
    }
    if (comp != NULL) {
        op = ucs_mpool_get(&iface->super.tx.send_op_mp);
        if (op == NULL) {
            return UCS_ERR_NO_MEMORY;
        }
        uct_urma_ep_init_send_op(op, 0, comp, uct_urma_ep_flush_op_completion_handler);
        op->iface = &iface->super;
        /* The common flush helper takes uint16_t; RM WR sequence is uint32_t. */
        uct_urma_outstanding_queue_add_send_op_sn(&ep->super.txqp, op,
                                              ep->super.status.pi);
    }
    UCT_TL_EP_STAT_FLUSH_WAIT(&ep->super.super);
    return UCS_INPROGRESS;
}

ucs_arbiter_cb_result_t uct_rm_urma_ep_process_pending(ucs_arbiter_t *arbiter, ucs_arbiter_group_t *group,
                                                       ucs_arbiter_elem_t *elem, void *arg)
{
    uct_pending_req_t *req = ucs_container_of(elem, uct_pending_req_t, priv);
    uct_rm_urma_ep_t *ep = ucs_container_of(group, uct_rm_urma_ep_t, arb_group);
    uct_rm_urma_iface_t *iface = ucs_derived_of(ep->super.super.super.iface, uct_rm_urma_iface_t);
    ucs_status_t status;

    status = uct_rm_urma_iface_invoke_pending_cb(iface, req);
    if (status == UCS_OK) {
        return UCS_ARBITER_CB_RESULT_REMOVE_ELEM;
    } else if (status == UCS_INPROGRESS) {
        return UCS_ARBITER_CB_RESULT_NEXT_GROUP;
    }

    /* Keep this EP scheduled while another peer owns the shared resources. */
    return UCS_ARBITER_CB_RESULT_STOP;
}

ucs_status_t uct_rm_urma_ep_fence(uct_ep_h tl_ep, unsigned flags)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);

    /* in case if fence is requested and enabled by configuration
     * we need to schedule fence for next RDMA operation */
    if (iface->super.config.fence_mode != UCT_URMA_FENCE_MODE_NONE) {
        ep->super.fi.fence_beat = iface->super.tx.fi.fence_beat - 1;
    }

    UCT_TL_EP_STAT_FENCE(ucs_derived_of(tl_ep, uct_base_ep_t));
    return UCS_OK;
}

ucs_status_t uct_rm_urma_ep_check(uct_ep_h tl_ep, unsigned flags, uct_completion_t *comp)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_rm_urma_pending_req_t *req = NULL;
    ucs_status_t status;

    UCT_EP_KEEPALIVE_CHECK_PARAM(flags, comp);

    ucs_assert(ep->super.flags & UCT_RM_URMA_EP_FLAG_CONNECTED);

    if (ep->super.flags & UCT_RM_URMA_EP_FLAG_KEEPALIVE_PENDING) {
        /* keepalive request is in pending queue and will be
         * processed when resources are available */
        return UCS_OK;
    }

    status = uct_rm_urma_ep_check_internal(tl_ep);
    if (status != UCS_ERR_NO_RESOURCE) {
        ucs_assert(status == UCS_OK);
        return status;
    }

    /* there are no iface resources, add pending request */
    req = ucs_mpool_get(&iface->tx.pending_mp);
    if (req == NULL) {
        return UCS_ERR_NO_MEMORY;
    }

    req->ep = &ep->super.super.super;
    req->super.func = uct_rm_urma_ep_check_progress;
    status = uct_rm_urma_ep_pending_add(tl_ep, &req->super, 0);
    ep->super.flags |= UCT_RM_URMA_EP_FLAG_KEEPALIVE_PENDING;
    ucs_assert_always(status == UCS_OK);

    return UCS_OK;
}

/* Each iface uses one token, order policy and TP type. Only the complete
 * remote Jetty ID varies between imports. The worker serializes this list. */
static ucs_status_t uct_rm_urma_ep_import(uct_rm_urma_iface_t *iface,
                                          uct_rm_urma_ep_t *ep,
                                          const uct_ep_params_t *params)
{
    uct_urma_device_t *dev = uct_urma_iface_device(&iface->super);
    uct_urma_address_pack_params_t remote = {0};
    uct_rm_urma_iface_addr_t addr;
    uct_rm_urma_target_t *target;
    urma_rjetty_t rjetty = {0};

    memcpy(&addr, params->iface_addr, sizeof(addr));
    if (addr.version != UCT_RM_URMA_ADDR_VERSION) {
        return UCS_ERR_UNSUPPORTED;
    }
    uct_urma_address_unpack((const uct_urma_address_t *)params->dev_addr, &remote);
    rjetty.jetty_id.eid   = remote.eid;
    rjetty.jetty_id.uasid = remote.uasid;
    rjetty.jetty_id.id    = addr.jetty_id;
    rjetty.trans_mode     = URMA_TM_RM;
    rjetty.type           = URMA_JETTY;
    rjetty.flag.bs.order_type = URMA_DEF_ORDER;
    rjetty.tp_type        = URMA_CTP;

    ucs_list_for_each(target, &iface->targets, list) {
        if ((target->id.id == addr.jetty_id) && (target->id.uasid == remote.uasid) &&
            !memcmp(target->id.eid.raw, remote.eid.raw, sizeof(remote.eid.raw))) {
            if (target->refs == 0) {
                return UCS_ERR_IO_ERROR;
            }
            ++target->refs;
            goto connected;
        }
    }

    target = ucs_malloc(sizeof(*target), "rm_target");
    if (target == NULL) {
        return UCS_ERR_NO_MEMORY;
    }
    target->id    = rjetty.jetty_id;
    target->refs  = 1;
    target->jetty = urma_import_jetty(dev->urma_ctx, &rjetty, &dev->token);
    if (target->jetty == NULL) {
        ucs_error("RM/CTP import failed: remote jetty=%u uasid=%u",
                  addr.jetty_id, remote.uasid);
        ucs_free(target);
        return UCS_ERR_IO_ERROR;
    }
    ucs_list_add_tail(&iface->targets, &target->list);
    ucs_info("rm_urma: imported RM/CTP target jetty=%u uasid=%u",
             addr.jetty_id, remote.uasid);

connected:
    ep->target = target;
    ep->tjetty = target->jetty;
    ep->super.dep_id = 0; /* AM delivery is iface-based, no remote RC EP ID. */
    ep->super.flags |= UCT_RM_URMA_EP_FLAG_CONNECTED;
    return UCS_OK;
}

ucs_status_t uct_rm_urma_iface_create_jetty(uct_rm_urma_iface_t *iface, unsigned priority)
{
    uct_rm_urma_jetty_t *jetty = &iface->jetty;
    uct_urma_device_t *dev = uct_urma_iface_device(&iface->super);

    urma_jetty_flag_t jetty_flag = {
        .bs = {.share_jfr = 1}  /* Shared jfr */
    };

    urma_jfs_cfg_t jfs_cfg = {
        .depth                  = iface->super.config.tx_max_wr,
        .flag = {
            .bs = {
                .lock_free      = 1,
                .order_type = URMA_DEF_ORDER
            }
        },
        .trans_mode             = URMA_TM_RM,
        .priority               = priority,
        .max_sge                = iface->super.config.max_send_sge,
        .max_inline_data        = iface->super.config.max_inline,
        .rnr_retry              = URMA_TYPICAL_RNR_RETRY,
        .err_timeout            = URMA_TYPICAL_ERR_TIMEOUT,
        .jfc                    = iface->super.jfc[UCT_URMA_DIR_TX],
        .user_ctx               = (uint64_t)NULL
    };

    /* Using shared jfr */
    urma_jetty_cfg_t jetty_cfg = {
        .id         = 0,
        .flag       = jetty_flag,
        .jfs_cfg    = jfs_cfg,
        .shared = {
            .jfr = iface->super.rx.jfr,
            .jfc = iface->super.jfc[UCT_URMA_DIR_RX],
        }
    };

    jetty->jetty = urma_create_jetty(dev->urma_ctx, &jetty_cfg);
    if (jetty->jetty == NULL) {
        ucs_error("Failed to create jetty "
                  "TX wr:%d inl:%ld  %m",
                  iface->super.config.tx_max_wr, iface->super.config.max_inline);
        return UCS_ERR_IO_ERROR;
    }
    jetty->available = iface->super.config.tx_max_wr - 1;
    ucs_info("rm_urma: shared RM jetty=%u priority=%u", jetty->jetty->jetty_id.id, priority);
    return UCS_OK;
}

void uct_rm_urma_ep_txqp_purge_outstanding(uct_rm_urma_iface_t *iface, uct_urma_tx_queue_t *txqp,
                                           ucs_status_t status, uint32_t sn, int warn)
{
    uct_urma_iface_send_op_t *op = NULL;
    ucs_status_t ret = UCS_OK;

    ucs_queue_for_each_extract(op, &txqp->outstanding, queue, UCS_CIRCULAR_COMPARE32(op->sn, <=, sn)) {
        ret = uct_urma_iface_txqp_purge_process(&iface->super, txqp, status, op, warn);
        if (ret != UCS_OK) {
            ucs_warn("RM_URMA urma purge outstanding failed");
        }
    }
}

UCS_CLASS_INIT_FUNC(uct_rm_urma_ep_t, const uct_ep_params_t *params)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(params->iface, uct_rm_urma_iface_t);
    ucs_status_t status;

    ucs_trace_func("");

    if (!ucs_test_all_flags(params->field_mask, UCT_EP_PARAM_FIELD_DEV_ADDR |
                            UCT_EP_PARAM_FIELD_IFACE_ADDR) ||
        (params->dev_addr == NULL) || (params->iface_addr == NULL)) {
        return UCS_ERR_INVALID_PARAM;
    }
    if (iface->tx.error != UCS_OK) {
        return iface->tx.error;
    }

    UCS_CLASS_CALL_SUPER_INIT(uct_urma_ep_t, &iface->super);
    self->rm_urma_jetty = &iface->jetty;
    self->closing = 0;
    self->ka_tseg = NULL;
    self->ka_va_addr = 0;
    status = uct_rm_urma_ep_import(iface, self, params);
    if (status != UCS_OK) {
        return status;
    }
    ucs_arbiter_group_init(&self->arb_group);
    return UCS_OK;
}

static UCS_CLASS_CLEANUP_FUNC(uct_rm_urma_ep_t)
{
    uct_rm_urma_iface_t *iface = ucs_derived_of(self->super.super.super.iface,
                                                uct_rm_urma_iface_t);
    uct_rm_urma_target_t *target = self->target;

    ucs_assert(self->super.status.pi == self->super.status.ci);
    uct_rm_urma_ep_txqp_purge_outstanding(iface, &self->super.txqp,
                                          UCS_ERR_CANCELED, self->super.status.pi, 0);
    ucs_arbiter_group_cleanup(&self->arb_group);
    if (--target->refs == 0) {
        if (urma_unimport_jetty(target->jetty) != URMA_SUCCESS) {
            ucs_warn("RM target unimport failed, retrying at iface close");
            return;
        }
        ucs_list_del(&target->list);
        ucs_free(target);
    }
}

void uct_rm_urma_ep_destroy(uct_ep_h tl_ep)
{
    uct_rm_urma_ep_t *ep = ucs_derived_of(tl_ep, uct_rm_urma_ep_t);
    uct_rm_urma_iface_t *iface = ucs_derived_of(tl_ep->iface, uct_rm_urma_iface_t);

    if (ep->closing) {
        return;
    }
    ep->closing = 1;
    uct_rm_urma_ep_pending_purge(tl_ep, NULL, NULL);
    /* Keep the EP ID, target and registered buffers until the last TX CQE. */
    ucs_list_add_tail(&iface->tx.retired, &ep->retired_list);
    if (!iface->tx.progressing) {
        uct_rm_urma_iface_gc(iface);
    }
}

UCS_CLASS_DEFINE(uct_rm_urma_ep_t, uct_urma_ep_t);
UCS_CLASS_DEFINE_NEW_FUNC(uct_rm_urma_ep_t, uct_ep_t, const uct_ep_params_t *);
UCS_CLASS_DEFINE_DELETE_FUNC(uct_rm_urma_ep_t, uct_ep_t);
