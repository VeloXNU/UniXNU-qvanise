/* SPDX-License-Identifier: MIT */
#include "qul_handoff.h"

static size_t dwc3_sink(void *cookie, const void *bytes, size_t len)
{
    struct qul_dwc3 *d = (struct qul_dwc3 *)cookie;
    return qul_dwc3_write(d, bytes, len);
}

static void pack_ctrl_rsp(uint8_t out[12], uint16_t opcode, uint16_t status,
                          uint32_t arg0, uint32_t arg1)
{
    qul_put_le16(out + 0, opcode);
    qul_put_le16(out + 2, status);
    qul_put_le32(out + 4, arg0);
    qul_put_le32(out + 8, arg1);
}

static void on_rx_frame(void *cookie, const struct qul_wire_header *hdr,
                        const uint8_t *payload)
{
    struct qul_runtime *rt = (struct qul_runtime *)cookie;
    uint8_t rsp[12];

    if (hdr->channel == QUL_CH_INPUT && hdr->length >= 16u) {
        struct qul_input_packet pkt;
        pkt.type     = payload[0];
        pkt.action   = payload[1];
        pkt.slot     = payload[2];
        pkt.reserved = payload[3];
        pkt.x0       = qul_get_le16(payload + 4);
        pkt.y0       = qul_get_le16(payload + 6);
        pkt.x1       = qul_get_le16(payload + 8);
        pkt.y1       = qul_get_le16(payload + 10);
        pkt.frames   = qul_get_le16(payload + 12);
        pkt.code     = qul_get_le16(payload + 14);
        uint16_t st = QUL_STATUS_ERR_UNSUP;
        if (rt->cbs.on_input)
            st = rt->cbs.on_input(rt->cbs.cookie, &pkt) ? QUL_STATUS_OK : QUL_STATUS_ERR_BAD_ARG;
        pack_ctrl_rsp(rsp, QUL_CTRL_PING, st, pkt.type, pkt.action);
        (void)qul_mux_enqueue_ctrl(&rt->sched, QUL_CH_CTRL_RSP, 0u, rsp, sizeof(rsp));
        return;
    }

    if (hdr->channel == QUL_CH_CTRL_REQ && hdr->length >= 12u) {
        uint16_t opcode = qul_get_le16(payload + 0);
        uint32_t arg0   = qul_get_le32(payload + 4);
        uint32_t arg1   = qul_get_le32(payload + 8);
        uint16_t st     = QUL_STATUS_OK;
        uint32_t r0 = 0u, r1 = 0u;

        switch (opcode) {
        case QUL_CTRL_HELLO:
            r0 = 1u; /* protocol version 1 */
            r1 = rt->hal.gsnpsid;
            break;
        case QUL_CTRL_PING:
            r0 = (uint32_t)rt->dwc3.tx_bytes;
            r1 = (uint32_t)rt->dwc3.rx_bytes;
            break;
        case QUL_CTRL_STATS:
            r0 = (uint32_t)rt->logs.kern_lines;
            r1 = (uint32_t)rt->logs.ios_accepted;
            break;
        case QUL_CTRL_REPLAY_FW:
            rt->sched.fw_eof_sent = 0u;
            break;
        case QUL_CTRL_SET_OSLOG_FILTER:
            rt->logs.filter.enabled   = (uint8_t)((arg0 & 1u) != 0u);
            rt->logs.filter.allow_all = (uint8_t)((arg0 & 2u) != 0u);
            rt->logs.filter.min_level = (uint8_t)(arg1 & 0xffu);
            break;
        case QUL_CTRL_SNAP_REQ:
            if (!rt->cbs.on_snap_request) {
                st = QUL_STATUS_ERR_UNSUP;
            } else if (!rt->cbs.on_snap_request(rt->cbs.cookie, arg0 ? arg0 : 1u)) {
                st = QUL_STATUS_ERR_BUSY;
            }
            break;
        case QUL_CTRL_HANDOFF_IOS:
            rt->handoff_requested = 1u;
            break;
        case QUL_CTRL_REBOOT:
            if (rt->cbs.on_reboot)
                rt->cbs.on_reboot(rt->cbs.cookie);
            else
                st = QUL_STATUS_ERR_UNSUP;
            break;
        default:
            st = QUL_STATUS_ERR_UNSUP;
            break;
        }
        pack_ctrl_rsp(rsp, opcode, st, r0, r1);
        (void)qul_mux_enqueue_ctrl(&rt->sched, QUL_CH_CTRL_RSP, QUL_FLAG_URGENT, rsp, sizeof(rsp));
    }
}

int qul_runtime_init(struct qul_runtime *rt,
                     enum qul_usb_mode mode,
                     const struct qul_board_config *cfg,
                     const struct qul_platform_ops *ops,
                     struct qul_dwc3_dma_arena *dma,
                     uint64_t dma_iova,
                     QulArena *arena,
                     const struct qul_dwc3_identity *id,
                     const struct qul_handoff_callbacks *cbs)
{
    if (!rt || !cfg || !ops || mode == QUL_MODE_OFF)
        return 0;

    uint8_t *raw = (uint8_t *)rt;
    for (size_t i = 0u; i < sizeof(*rt); ++i) raw[i] = 0u;

    rt->mode = (uint8_t)mode;
    rt->state = QUL_STATE_INIT;
    if (cbs) rt->cbs = *cbs;

    if (!qul_hal_bring_up(&rt->hal, cfg, ops))
        return 0;
    (void)qul_hal_set_vbus(&rt->hal, 1);
    (void)qul_hal_set_role(&rt->hal, 0, 0);

    qul_xnu_hooks_init(&rt->logs, arena);
    qul_snap_streamer_init(&rt->snap);
    qul_mux_scheduler_init(&rt->sched, arena, &rt->snap);
    qul_mux_decoder_init(&rt->rx_dec);

    if (mode == QUL_MODE_IOS) {
        rt->state = QUL_STATE_IOS_ACTIVE;
        if (rt->cbs.on_ios_attach)
            return rt->cbs.on_ios_attach(rt->cbs.cookie, &rt->hal);
        return 1;
    }

    if (!qul_dwc3_init(&rt->dwc3, cfg, ops, dma, dma_iova, id))
        return 0;
    if (!qul_dwc3_start(&rt->dwc3, 1))
        return 0;

    rt->state = QUL_STATE_EARLY_ACTIVE;
    return 1;
}

size_t qul_runtime_tick(struct qul_runtime *rt)
{
    if (!rt) return 0u;
    if (rt->state != QUL_STATE_EARLY_ACTIVE)
        return 0u;

    (void)qul_dwc3_poll(&rt->dwc3, 64u);

    uint8_t rx_tmp[512];
    size_t rlen = qul_dwc3_read(&rt->dwc3, rx_tmp, sizeof(rx_tmp));
    if (rlen > 0u)
        (void)qul_mux_decoder_feed(&rt->rx_dec, rx_tmp, rlen, on_rx_frame, rt);

    size_t sent = 0u;
    if (qul_dwc3_ready(&rt->dwc3)) {
        size_t space = qul_dwc3_tx_free(&rt->dwc3);
        if (space > QUL_WIRE_HEADER_BYTES)
            sent = qul_mux_scheduler_step(&rt->sched, dwc3_sink, &rt->dwc3, space);
    }

    if (rt->handoff_requested) {
        rt->handoff_requested = 0u;
        (void)qul_runtime_handoff_to_ios(rt, 1u);
    }
    return sent;
}

int qul_runtime_handoff_to_ios(struct qul_runtime *rt, uint32_t reason)
{
    if (!rt || rt->state != QUL_STATE_EARLY_ACTIVE)
        return 0;

    rt->state = QUL_STATE_HANDOFF_DRAINING;

    /* 1. Flush any buffered early logs & notify host of mode switch to 05ac:12ab */
    uint8_t notice[16];
    qul_put_le32(notice + 0, QUL_MODE_IOS);
    qul_put_le32(notice + 4, reason);
    qul_put_le32(notice + 8, 0x05acu);
    qul_put_le32(notice + 12, 0x12abu);
    (void)qul_mux_enqueue_ctrl(&rt->sched, QUL_CH_HANDOFF, QUL_FLAG_URGENT | QUL_FLAG_EOF,
                               notice, sizeof(notice));
    if (qul_dwc3_ready(&rt->dwc3)) {
        (void)qul_mux_scheduler_step(&rt->sched, dwc3_sink, &rt->dwc3,
                                     qul_dwc3_tx_free(&rt->dwc3));
    }

    /* 2. Drain and cleanly halt early DWC3 */
    (void)qul_dwc3_stop_for_handoff(&rt->dwc3);

    /* 3. Hand controller over to iOS AppleUSBXDCI / AppleUSBXHCI */
    rt->state = QUL_STATE_IOS_ACTIVE;
    if (rt->cbs.on_ios_attach)
        return rt->cbs.on_ios_attach(rt->cbs.cookie, &rt->hal);
    return 1;
}

void qul_runtime_panic_flush(struct qul_runtime *rt)
{
    if (!rt) return;
    rt->state = QUL_STATE_PANIC_RECOVERY;
    if (!rt->dwc3.running)
        return;

    if (qul_dwc3_ready(&rt->dwc3)) {
        for (unsigned round = 0u; round < 32u; ++round) {
            size_t space = qul_dwc3_tx_free(&rt->dwc3);
            size_t sent = qul_mux_scheduler_step(&rt->sched, dwc3_sink, &rt->dwc3, space);
            (void)qul_dwc3_poll(&rt->dwc3, 64u);
            if (sent == 0u && qul_dwc3_tx_pending(&rt->dwc3) == 0u)
                break;
        }
        (void)qul_dwc3_drain(&rt->dwc3, 200u);
    }
}
