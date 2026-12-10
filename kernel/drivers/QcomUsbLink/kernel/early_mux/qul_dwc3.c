/* SPDX-License-Identifier: MIT */
#include "qul_dwc3.h"

/* Synopsys DWC3 register offsets from dwc3_base */
#define DWC3_GSBUSCFG0     0xc100u
#define DWC3_GSBUSCFG1     0xc104u
#define DWC3_GCTL          0xc110u
#define DWC3_GSNPSID       0xc120u
#define DWC3_GHWPARAMS3    0xc14cu
#define DWC3_GUSB2PHYCFG0  0xc200u
#define DWC3_GUSB3PIPECTL0 0xc2c0u
#define DWC3_GEVNTADRLO(n) (0xc400u + (uint32_t)(n) * 0x10u)
#define DWC3_GEVNTADRHI(n) (0xc404u + (uint32_t)(n) * 0x10u)
#define DWC3_GEVNTSIZ(n)   (0xc408u + (uint32_t)(n) * 0x10u)
#define DWC3_GEVNTCOUNT(n) (0xc40cu + (uint32_t)(n) * 0x10u)

#define DWC3_DCFG          0xc700u
#define DWC3_DCTL          0xc704u
#define DWC3_DEVTEN        0xc708u
#define DWC3_DSTS          0xc70cu
#define DWC3_DALEPENA      0xc720u

#define DWC3_DEPCMDPAR2(n) (0xc800u + (uint32_t)(n) * 0x10u)
#define DWC3_DEPCMDPAR1(n) (0xc804u + (uint32_t)(n) * 0x10u)
#define DWC3_DEPCMDPAR0(n) (0xc808u + (uint32_t)(n) * 0x10u)
#define DWC3_DEPCMD(n)     (0xc80cu + (uint32_t)(n) * 0x10u)

/* Bit fields */
#define DWC3_GCTL_CORESOFTRESET     (1u << 11)
#define DWC3_GCTL_PRTCAPDIR_MASK    (3u << 12)
#define DWC3_GCTL_PRTCAP_DEVICE     (2u << 12)
#define DWC3_GCTL_DSBLCLKGTNG       (1u << 0)

#define DWC3_GUSB2PHYCFG_PHYSOFTRST (1u << 31)
#define DWC3_GUSB3PIPECTL_PHYSOFTRST (1u << 31)

#define DWC3_GEVNTSIZ_INTMASK       (1u << 31)
#define DWC3_GEVNTCOUNT_MASK        0xfffcu

#define DWC3_DCFG_SPEED_MASK        7u
#define DWC3_DCFG_HIGHSPEED         0u
#define DWC3_DCFG_SUPERSPEED        4u
#define DWC3_DCFG_DEVADDR_SHIFT     3u
#define DWC3_DCFG_DEVADDR_MASK      (0x7fu << 3)
#define DWC3_DCFG_LPM_CAP           (1u << 22)

#define DWC3_DCTL_RUN_STOP          (1u << 31)
#define DWC3_DCTL_CSFTRST           (1u << 30)

#define DWC3_DSTS_CONNECTSPD        7u
#define DWC3_DSTS_HIGHSPEED         0u
#define DWC3_DSTS_FULLSPEED1        1u
#define DWC3_DSTS_FULLSPEED2        3u
#define DWC3_DSTS_SUPERSPEED        4u
#define DWC3_DSTS_DEVCTRLHLT        (1u << 22)

#define DWC3_DEVTEN_DISCONN         (1u << 0)
#define DWC3_DEVTEN_USBRST          (1u << 1)
#define DWC3_DEVTEN_CONNECTDONE     (1u << 2)
#define DWC3_DEVTEN_ULSTCNGEN       (1u << 3)

#define DWC3_DEPCMD_SETEPCONFIG     0x01u
#define DWC3_DEPCMD_SETTRANSFRESOURCE 0x02u
#define DWC3_DEPCMD_SETSTALL        0x04u
#define DWC3_DEPCMD_CLEARSTALL      0x05u
#define DWC3_DEPCMD_STARTTRANSFER   0x06u
#define DWC3_DEPCMD_UPDATETRANSFER  0x07u
#define DWC3_DEPCMD_ENDTRANSFER     0x08u
#define DWC3_DEPCMD_STARTNEWCFG     0x09u
#define DWC3_DEPCMD_CMDACT          (1u << 10)
#define DWC3_DEPCMD_CMDIOC          (1u << 8)
#define DWC3_DEPCMD_PARAM_SHIFT     16u

#define DWC3_EP_TYPE_CONTROL        0u
#define DWC3_EP_TYPE_BULK           2u
#define DWC3_EP_TYPE_INTR           3u

/* TRB control bits */
#define DWC3_TRB_CTRL_HWO           (1u << 0)
#define DWC3_TRB_CTRL_LST           (1u << 1)
#define DWC3_TRB_CTRL_CHN           (1u << 2)
#define DWC3_TRB_CTRL_CSP           (1u << 3)
#define DWC3_TRB_CTRL_TRBCTL_SHIFT  4u
#define DWC3_TRB_CTRL_ISP_IMI       (1u << 10)
#define DWC3_TRB_CTRL_IOC           (1u << 11)

#define DWC3_TRBCTL_NORMAL          1u
#define DWC3_TRBCTL_CONTROL_SETUP   2u
#define DWC3_TRBCTL_CONTROL_STATUS2 3u
#define DWC3_TRBCTL_CONTROL_STATUS3 4u
#define DWC3_TRBCTL_CONTROL_DATA    5u
#define DWC3_TRBCTL_LINK            8u

/* Event types */
#define DWC3_EVT_DEVT_MASK          1u
#define DWC3_DEPEVT_XFERCOMPLETE    1u
#define DWC3_DEPEVT_XFERINPROGRESS  2u
#define DWC3_DEPEVT_XFERNOTREADY    3u
#define DWC3_DEVT_DISCONN           0u
#define DWC3_DEVT_USBRST            1u
#define DWC3_DEVT_CONNECTDONE       2u

/* Physical endpoint numbers matching CDC-ACM layout */
#define EP0_OUT 0u
#define EP0_IN  1u
#define EP_NOTIFY 3u /* EP1 IN */
#define EP_OUT  4u   /* EP2 OUT */
#define EP_IN   5u   /* EP2 IN */

enum ep0_state {
    EP0_SETUP = 0,
    EP0_DATA_IN = 1,
    EP0_DATA_OUT = 2,
    EP0_STATUS_IN = 3,
    EP0_STATUS_OUT = 4
};

#define SS_CFG_MAX_MA 900u
#define CDC_CFG_LEN_HS 67u
#define CDC_CFG_LEN_SS 85u

static const uint8_t kCdcCfgHs[CDC_CFG_LEN_HS] = {
    9, 2, 67, 0, 2, 1, 0, 0x80, 250,
    9, 4, 0, 0, 1, 2, 2, 1, 0,
    5, 0x24, 0, 0x10, 1,
    5, 0x24, 1, 0, 1,
    4, 0x24, 2, 2,
    5, 0x24, 6, 0, 1,
    7, 5, 0x81, 3, 16, 0, 10,
    9, 4, 1, 0, 2, 0x0a, 0, 0, 0,
    7, 5, 0x02, 2, 0x00, 0x02, 0,
    7, 5, 0x82, 2, 0x00, 0x02, 0
};

static const uint8_t kCdcCfgFs[CDC_CFG_LEN_HS] = {
    9, 2, 67, 0, 2, 1, 0, 0x80, 250,
    9, 4, 0, 0, 1, 2, 2, 1, 0,
    5, 0x24, 0, 0x10, 1,
    5, 0x24, 1, 0, 1,
    4, 0x24, 2, 2,
    5, 0x24, 6, 0, 1,
    7, 5, 0x81, 3, 16, 0, 10,
    9, 4, 1, 0, 2, 0x0a, 0, 0, 0,
    7, 5, 0x02, 2, 64, 0, 0,
    7, 5, 0x82, 2, 64, 0, 0
};

static const uint8_t kCdcCfgSs[CDC_CFG_LEN_SS] = {
    9, 2, 85, 0, 2, 1, 0, 0x80, SS_CFG_MAX_MA / 8u,
    9, 4, 0, 0, 1, 2, 2, 1, 0,
    5, 0x24, 0, 0x10, 1,
    5, 0x24, 1, 0, 1,
    4, 0x24, 2, 2,
    5, 0x24, 6, 0, 1,
    7, 5, 0x81, 3, 16, 0, 10, 6, 0x30, 0, 0, 16, 0,
    9, 4, 1, 0, 2, 0x0a, 0, 0, 0,
    7, 5, 0x02, 2, 0x00, 0x04, 0, 6, 0x30, 15, 0, 0, 0,
    7, 5, 0x82, 2, 0x00, 0x04, 0, 6, 0x30, 15, 0, 0, 0
};

static const uint8_t kBosDesc[22] = {
    5, 15, 22, 0, 2,
    7, 16, 2, 2, 0, 0, 0,
    10, 16, 3, 0, 0x0e, 0, 1, 10, 0xff, 7
};

static const uint8_t kLangDesc[4] = {4, 3, 9, 4};

static inline uint32_t dwc_rd(const struct qul_dwc3 *d, uint32_t off)
{
    return d->ops->read32(d->ops->cookie, d->cfg->dwc3_base + off);
}

static inline void dwc_wr(const struct qul_dwc3 *d, uint32_t off, uint32_t val)
{
    d->ops->write32(d->ops->cookie, d->cfg->dwc3_base + off, val);
    if (d->ops->barrier) d->ops->barrier(d->ops->cookie);
}

static inline void dwc_delay(const struct qul_dwc3 *d, uint32_t us)
{
    if (d->ops->delay_us) d->ops->delay_us(d->ops->cookie, us);
}

static inline uint64_t dma_addr_of(const struct qul_dwc3 *d, const void *ptr)
{
    uintptr_t off = (uintptr_t)ptr - (uintptr_t)d->dma;
    return d->dma_iova + (uint64_t)off;
}

static void copy_str_safe(char *dst, size_t cap, const char *src, const char *fallback)
{
    const char *s = (src && src[0]) ? src : fallback;
    size_t i = 0u;
    while (i + 1u < cap && s[i] != '\0') {
        dst[i] = s[i];
        ++i;
    }
    dst[i] = '\0';
}

static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0u; i < n; ++i) dst[i] = src[i];
}

static int ep_cmd(struct qul_dwc3 *d, uint8_t ep, uint32_t cmd,
                  uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *status_out)
{
    dwc_wr(d, DWC3_DEPCMDPAR2(ep), p2);
    dwc_wr(d, DWC3_DEPCMDPAR1(ep), p1);
    dwc_wr(d, DWC3_DEPCMDPAR0(ep), p0);
    dwc_wr(d, DWC3_DEPCMD(ep), cmd | DWC3_DEPCMD_CMDACT);
    for (unsigned i = 0; i < 2000u; ++i) {
        uint32_t v = dwc_rd(d, DWC3_DEPCMD(ep));
        if (!(v & DWC3_DEPCMD_CMDACT)) {
            if (status_out) *status_out = (v >> 12) & 0xfu;
            if (cmd == DWC3_DEPCMD_STARTTRANSFER)
                d->ep_rsc_idx[ep] = (uint8_t)((v >> 16) & 0x7fu);
            return 0;
        }
        dwc_delay(d, 5u);
    }
    return -1;
}

static int configure_ep(struct qul_dwc3 *d, uint8_t ep, uint8_t type,
                        uint16_t mps, uint8_t burst, uint8_t intr_num)
{
    uint32_t p0 = ((uint32_t)type << 1) | ((uint32_t)mps << 3) |
                  ((uint32_t)burst << 22);
    uint32_t p1 = ((uint32_t)ep << 25) | (1u << 8) | (1u << 9) |
                  ((uint32_t)intr_num << 0);
    if (ep > 1u)
        p1 |= (1u << 10); /* XferInProgress enabled for multi-TRB bulk */
    return ep_cmd(d, ep, DWC3_DEPCMD_SETEPCONFIG, p0, p1, 0u, NULL);
}

static int start_ep0_setup(struct qul_dwc3 *d)
{
    uint64_t trb_pa = dma_addr_of(d, &d->dma->ep0_trb[0]);
    uint64_t setup_pa = dma_addr_of(d, &d->dma->setup_pkt[0]);
    d->dma->ep0_trb[0].bpl = (uint32_t)setup_pa;
    d->dma->ep0_trb[0].bph = (uint32_t)(setup_pa >> 32);
    d->dma->ep0_trb[0].size = 8u;
    d->dma->ep0_trb[0].ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST |
                              DWC3_TRB_CTRL_IOC |
                              (DWC3_TRBCTL_CONTROL_SETUP << DWC3_TRB_CTRL_TRBCTL_SHIFT);
    if (d->ops->barrier) d->ops->barrier(d->ops->cookie);
    d->ep0_state = EP0_SETUP;
    return ep_cmd(d, EP0_OUT, DWC3_DEPCMD_STARTTRANSFER,
                  (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0u, NULL);
}

static int start_ep0_transfer(struct qul_dwc3 *d, uint8_t ep, uint32_t trbctl, uint32_t len)
{
    struct qul_dwc3_trb *trb = (ep == EP0_IN) ? &d->dma->ep1_trb[0] : &d->dma->ep0_trb[0];
    uint64_t trb_pa = dma_addr_of(d, trb);
    uint64_t buf_pa = dma_addr_of(d, &d->dma->ep0_buf[0]);
    trb->bpl = (uint32_t)buf_pa;
    trb->bph = (uint32_t)(buf_pa >> 32);
    trb->size = len;
    trb->ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC |
                (trbctl << DWC3_TRB_CTRL_TRBCTL_SHIFT);
    if (d->ops->barrier) d->ops->barrier(d->ops->cookie);
    return ep_cmd(d, ep, DWC3_DEPCMD_STARTTRANSFER,
                  (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0u, NULL);
}

static void init_bulk_rings(struct qul_dwc3 *d)
{
    /* TX ring with Link TRB back to slot 0 */
    for (uint32_t i = 0u; i < QUL_DWC3_TX_SLOTS; ++i) {
        uint64_t buf_pa = dma_addr_of(d, &d->dma->tx_bufs[i][0]);
        d->dma->tx_trbs[i].bpl = (uint32_t)buf_pa;
        d->dma->tx_trbs[i].bph = (uint32_t)(buf_pa >> 32);
        d->dma->tx_trbs[i].size = 0u;
        d->dma->tx_trbs[i].ctrl = 0u;
    }
    {
        uint64_t tx0_pa = dma_addr_of(d, &d->dma->tx_trbs[0]);
        d->dma->tx_trbs[QUL_DWC3_TX_SLOTS].bpl = (uint32_t)tx0_pa;
        d->dma->tx_trbs[QUL_DWC3_TX_SLOTS].bph = (uint32_t)(tx0_pa >> 32);
        d->dma->tx_trbs[QUL_DWC3_TX_SLOTS].size = 0u;
        d->dma->tx_trbs[QUL_DWC3_TX_SLOTS].ctrl =
            DWC3_TRB_CTRL_HWO | (DWC3_TRBCTL_LINK << DWC3_TRB_CTRL_TRBCTL_SHIFT);
    }

    /* RX ring with all 4 x 4 KiB TRBs armed immediately + Link TRB */
    for (uint32_t i = 0u; i < QUL_DWC3_RX_SLOTS; ++i) {
        uint64_t buf_pa = dma_addr_of(d, &d->dma->rx_bufs[i][0]);
        d->dma->rx_trbs[i].bpl = (uint32_t)buf_pa;
        d->dma->rx_trbs[i].bph = (uint32_t)(buf_pa >> 32);
        d->dma->rx_trbs[i].size = QUL_DWC3_RX_SLOT_BYTES;
        d->dma->rx_trbs[i].ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_IOC |
                                  DWC3_TRB_CTRL_CSP |
                                  (DWC3_TRBCTL_NORMAL << DWC3_TRB_CTRL_TRBCTL_SHIFT);
    }
    {
        uint64_t rx0_pa = dma_addr_of(d, &d->dma->rx_trbs[0]);
        d->dma->rx_trbs[QUL_DWC3_RX_SLOTS].bpl = (uint32_t)rx0_pa;
        d->dma->rx_trbs[QUL_DWC3_RX_SLOTS].bph = (uint32_t)(rx0_pa >> 32);
        d->dma->rx_trbs[QUL_DWC3_RX_SLOTS].size = 0u;
        d->dma->rx_trbs[QUL_DWC3_RX_SLOTS].ctrl =
            DWC3_TRB_CTRL_HWO | (DWC3_TRBCTL_LINK << DWC3_TRB_CTRL_TRBCTL_SHIFT);
    }

    d->tx_head = 0u;
    d->tx_tail = 0u;
    d->tx_inflight = 0u;
    d->rx_next = 0u;
    d->ep_started[EP_IN] = 0u;
    d->ep_started[EP_OUT] = 0u;
}

static int arm_rx_ring(struct qul_dwc3 *d)
{
    uint64_t trb_pa = dma_addr_of(d, &d->dma->rx_trbs[0]);
    if (d->ops->barrier) d->ops->barrier(d->ops->cookie);
    int rc = ep_cmd(d, EP_OUT, DWC3_DEPCMD_STARTTRANSFER,
                    (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0u, NULL);
    if (rc == 0) d->ep_started[EP_OUT] = 1u;
    return rc;
}

static void pump_tx_ring(struct qul_dwc3 *d)
{
    if (!d->configured || !d->dtr || !d->running)
        return;

    /* Reclaim completed TX slots whose HWO bit has been cleared by DWC3 */
    while (d->tx_inflight > 0u) {
        struct qul_dwc3_trb *trb = &d->dma->tx_trbs[d->tx_tail];
        if (trb->ctrl & DWC3_TRB_CTRL_HWO)
            break;
        d->tx_tail = (uint8_t)((d->tx_tail + 1u) % QUL_DWC3_TX_SLOTS);
        d->tx_inflight--;
    }

    uint32_t submitted = 0u;
    while (d->tx_staging_used > 0u && d->tx_inflight < QUL_DWC3_TX_SLOTS) {
        uint8_t slot = d->tx_head;
        uint32_t chunk = d->tx_staging_used;
        if (chunk > QUL_DWC3_TX_SLOT_BYTES) chunk = QUL_DWC3_TX_SLOT_BYTES;

        uint32_t first = QUL_DWC3_TX_RING_BYTES - d->tx_staging_tail;
        if (first > chunk) first = chunk;
        copy_bytes(&d->dma->tx_bufs[slot][0], &d->tx_staging[d->tx_staging_tail], first);
        if (chunk > first) {
            copy_bytes(&d->dma->tx_bufs[slot][first], &d->tx_staging[0], chunk - first);
        }
        d->tx_staging_tail = (d->tx_staging_tail + chunk) % QUL_DWC3_TX_RING_BYTES;
        d->tx_staging_used -= chunk;

        struct qul_dwc3_trb *trb = &d->dma->tx_trbs[slot];
        trb->size = chunk;
        trb->ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_IOC |
                    (DWC3_TRBCTL_NORMAL << DWC3_TRB_CTRL_TRBCTL_SHIFT);
        d->tx_head = (uint8_t)((slot + 1u) % QUL_DWC3_TX_SLOTS);
        d->tx_inflight++;
        d->tx_bytes += chunk;
        submitted++;
    }

    if (submitted > 0u) {
        if (d->ops->barrier) d->ops->barrier(d->ops->cookie);
        if (!d->ep_started[EP_IN]) {
            uint64_t trb_pa = dma_addr_of(d, &d->dma->tx_trbs[d->tx_tail]);
            if (ep_cmd(d, EP_IN, DWC3_DEPCMD_STARTTRANSFER,
                       (uint32_t)(trb_pa >> 32), (uint32_t)trb_pa, 0u, NULL) == 0) {
                d->ep_started[EP_IN] = 1u;
            }
        } else {
            uint32_t cmd = DWC3_DEPCMD_UPDATETRANSFER |
                           ((uint32_t)d->ep_rsc_idx[EP_IN] << DWC3_DEPCMD_PARAM_SHIFT);
            (void)ep_cmd(d, EP_IN, cmd, 0u, 0u, 0u, NULL);
        }
    }
}

static uint16_t fill_string_desc(uint8_t *out, const char *s)
{
    size_t len = 0u;
    while (s[len] != '\0' && len < 60u) ++len;
    out[0] = (uint8_t)(2u + len * 2u);
    out[1] = 3u;
    for (size_t i = 0u; i < len; ++i) {
        out[2u + i * 2u] = (uint8_t)s[i];
        out[3u + i * 2u] = 0u;
    }
    return (uint16_t)(2u + len * 2u);
}

static void build_device_desc(const struct qul_dwc3 *d, uint8_t out[18])
{
    uint8_t is_ss = (d->speed == QUL_SPEED_SS);
    out[0] = 18u;
    out[1] = 1u;
    out[2] = is_ss ? 0x00u : (d->ss_capable ? 0x10u : 0x00u);
    out[3] = is_ss ? 0x03u : 0x02u;
    out[4] = 2u;   /* CDC */
    out[5] = 0u;
    out[6] = 0u;
    out[7] = is_ss ? 9u : 64u; /* bMaxPacketSize0: 512 (2^9) in SS */
    out[8] = (uint8_t)(d->vid & 0xffu);
    out[9] = (uint8_t)(d->vid >> 8);
    out[10] = (uint8_t)(d->pid & 0xffu);
    out[11] = (uint8_t)(d->pid >> 8);
    out[12] = 0x00u;
    out[13] = 0x01u;
    out[14] = 1u;
    out[15] = 2u;
    out[16] = 3u;
    out[17] = 1u;
}

static void handle_setup(struct qul_dwc3 *d)
{
    const uint8_t *s = d->dma->setup_pkt;
    uint8_t bmReq = s[0];
    uint8_t bReq  = s[1];
    uint16_t wVal = (uint16_t)s[2] | ((uint16_t)s[3] << 8);
    uint16_t wLen = (uint16_t)s[6] | ((uint16_t)s[7] << 8);
    int ok = 0;

    d->ep0_three_stage = (wLen != 0u);
    d->ep0_len = 0u;

    if (bmReq == 0x80u && bReq == 6u) {
        /* GET_DESCRIPTOR */
        uint8_t dtype = (uint8_t)(wVal >> 8);
        uint8_t didx  = (uint8_t)(wVal & 0xffu);
        if (dtype == 1u && didx == 0u) {
            build_device_desc(d, d->dma->ep0_buf);
            d->ep0_len = 18u;
            ok = 1;
        } else if (dtype == 2u && didx == 0u) {
            const uint8_t *cfg = (d->speed == QUL_SPEED_SS) ? kCdcCfgSs :
                                 (d->speed == QUL_SPEED_FS) ? kCdcCfgFs : kCdcCfgHs;
            uint16_t clen = (d->speed == QUL_SPEED_SS) ? CDC_CFG_LEN_SS : CDC_CFG_LEN_HS;
            copy_bytes(d->dma->ep0_buf, cfg, clen);
            d->ep0_len = clen;
            ok = 1;
        } else if (dtype == 15u && didx == 0u && d->ss_capable) {
            copy_bytes(d->dma->ep0_buf, kBosDesc, sizeof(kBosDesc));
            d->ep0_len = sizeof(kBosDesc);
            ok = 1;
        } else if (dtype == 3u) {
            if (didx == 0u) {
                copy_bytes(d->dma->ep0_buf, kLangDesc, sizeof(kLangDesc));
                d->ep0_len = sizeof(kLangDesc);
                ok = 1;
            } else if (didx == 1u) {
                d->ep0_len = fill_string_desc(d->dma->ep0_buf, d->mfg_str);
                ok = 1;
            } else if (didx == 2u) {
                d->ep0_len = fill_string_desc(d->dma->ep0_buf, d->prod_str);
                ok = 1;
            } else if (didx == 3u) {
                d->ep0_len = fill_string_desc(d->dma->ep0_buf, d->ser_str);
                ok = 1;
            }
        }
    } else if (bmReq == 0x00u && bReq == 5u) {
        /* SET_ADDRESS */
        d->dev_addr = (uint8_t)(wVal & 0x7fu);
        uint32_t dcfg = dwc_rd(d, DWC3_DCFG);
        dcfg = (dcfg & ~DWC3_DCFG_DEVADDR_MASK) | ((uint32_t)d->dev_addr << DWC3_DCFG_DEVADDR_SHIFT);
        dwc_wr(d, DWC3_DCFG, dcfg);
        ok = 1;
    } else if (bmReq == 0x00u && bReq == 9u) {
        /* SET_CONFIGURATION */
        d->configured = (uint8_t)(wVal ? 1u : 0u);
        uint32_t ep_mask = 3u;
        if (d->configured) {
            ep_mask |= (1u << EP_NOTIFY) | (1u << EP_OUT) | (1u << EP_IN);
        }
        dwc_wr(d, DWC3_DALEPENA, ep_mask);
        if (d->configured) {
            init_bulk_rings(d);
            (void)arm_rx_ring(d);
        }
        ok = 1;
    } else if (bmReq == 0x00u && (bReq == 48u || bReq == 49u)) {
        /* SET_SEL / SET_ISOCH_DELAY (USB3 standard) */
        ok = 1;
    } else if (bmReq == 0x21u && bReq == 0x20u && wLen == 7u) {
        /* CDC SET_LINE_CODING */
        d->ep0_len = 7u;
        ok = 1;
    } else if (bmReq == 0xa1u && bReq == 0x21u && wLen >= 7u) {
        /* CDC GET_LINE_CODING */
        copy_bytes(d->dma->ep0_buf, d->line_coding, 7u);
        d->ep0_len = 7u;
        ok = 1;
    } else if (bmReq == 0x21u && bReq == 0x22u) {
        /* CDC SET_CONTROL_LINE_STATE */
        d->dtr = (uint8_t)(wVal & 1u);
        ok = 1;
    } else if (bmReq == 0x80u && bReq == 0u && wLen == 2u) {
        /* GET_STATUS */
        d->dma->ep0_buf[0] = 0u;
        d->dma->ep0_buf[1] = 0u;
        d->ep0_len = 2u;
        ok = 1;
    }

    if (!ok) {
        (void)ep_cmd(d, EP0_OUT, DWC3_DEPCMD_SETSTALL, 0u, 0u, 0u, NULL);
        (void)start_ep0_setup(d);
        return;
    }

    if (d->ep0_len > wLen) d->ep0_len = wLen;

    if (!d->ep0_three_stage) {
        d->ep0_state = EP0_STATUS_IN;
        (void)start_ep0_transfer(d, EP0_IN, DWC3_TRBCTL_CONTROL_STATUS2, 0u);
    } else if (bmReq & 0x80u) {
        d->ep0_state = EP0_DATA_IN;
        (void)start_ep0_transfer(d, EP0_IN, DWC3_TRBCTL_CONTROL_DATA, d->ep0_len);
    } else {
        d->ep0_state = EP0_DATA_OUT;
        uint32_t rx_len = (d->speed == QUL_SPEED_SS) ? 512u : 64u;
        (void)start_ep0_transfer(d, EP0_OUT, DWC3_TRBCTL_CONTROL_DATA, rx_len);
    }
}

static void handle_ep0_event(struct qul_dwc3 *d, uint8_t ep, uint8_t evt_type)
{
    if (evt_type == DWC3_DEPEVT_XFERCOMPLETE) {
        if (d->ep0_state == EP0_SETUP && ep == EP0_OUT) {
            handle_setup(d);
        } else if (d->ep0_state == EP0_DATA_IN && ep == EP0_IN) {
            d->ep0_state = EP0_STATUS_OUT;
            (void)start_ep0_transfer(d, EP0_OUT, DWC3_TRBCTL_CONTROL_STATUS3, 0u);
        } else if (d->ep0_state == EP0_DATA_OUT && ep == EP0_OUT) {
            copy_bytes(d->line_coding, d->dma->ep0_buf, 7u);
            d->ep0_state = EP0_STATUS_IN;
            (void)start_ep0_transfer(d, EP0_IN, DWC3_TRBCTL_CONTROL_STATUS3, 0u);
        } else if ((d->ep0_state == EP0_STATUS_IN && ep == EP0_IN) ||
                   (d->ep0_state == EP0_STATUS_OUT && ep == EP0_OUT)) {
            (void)start_ep0_setup(d);
            pump_tx_ring(d);
        }
    }
}

static void handle_bulk_out_event(struct qul_dwc3 *d)
{
    while (1) {
        uint8_t slot = d->rx_next;
        struct qul_dwc3_trb *trb = &d->dma->rx_trbs[slot];
        if (trb->ctrl & DWC3_TRB_CTRL_HWO)
            break;

        uint32_t rem = trb->size & 0x00ffffffu;
        uint32_t got = (rem <= QUL_DWC3_RX_SLOT_BYTES) ? (QUL_DWC3_RX_SLOT_BYTES - rem) : 0u;
        if (got > 0u) {
            uint32_t free_space = QUL_DWC3_RX_RING_BYTES - d->rx_used;
            if (got > free_space) {
                d->rx_overflow += (got - free_space);
                got = free_space;
            }
            for (uint32_t i = 0u; i < got; ++i) {
                d->rx_buf[d->rx_head] = d->dma->rx_bufs[slot][i];
                d->rx_head = (d->rx_head + 1u) % QUL_DWC3_RX_RING_BYTES;
            }
            d->rx_used += got;
            d->rx_bytes += got;
        }

        /* Re-arm TRB back to hardware */
        trb->size = QUL_DWC3_RX_SLOT_BYTES;
        trb->ctrl = DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_CSP |
                    (DWC3_TRBCTL_NORMAL << DWC3_TRB_CTRL_TRBCTL_SHIFT);
        d->rx_next = (uint8_t)((slot + 1u) % QUL_DWC3_RX_SLOTS);

        if (d->ep_started[EP_OUT]) {
            uint32_t cmd = DWC3_DEPCMD_UPDATETRANSFER |
                           ((uint32_t)d->ep_rsc_idx[EP_OUT] << DWC3_DEPCMD_PARAM_SHIFT);
            (void)ep_cmd(d, EP_OUT, cmd, 0u, 0u, 0u, NULL);
        }
    }
}

static void handle_device_event(struct qul_dwc3 *d, uint32_t evt)
{
    uint32_t code = (evt >> 8) & 0xfu;
    if (code == DWC3_DEVT_USBRST || code == DWC3_DEVT_DISCONN) {
        d->configured = 0u;
        d->dtr = 0u;
        d->dev_addr = 0u;
        d->reset_count++;
        dwc_wr(d, DWC3_DCFG, dwc_rd(d, DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
        dwc_wr(d, DWC3_DALEPENA, 3u);
        init_bulk_rings(d);
        (void)start_ep0_setup(d);
    } else if (code == DWC3_DEVT_CONNECTDONE) {
        uint32_t spd = dwc_rd(d, DWC3_DSTS) & DWC3_DSTS_CONNECTSPD;
        if (spd == DWC3_DSTS_SUPERSPEED && d->ss_capable) {
            d->speed = QUL_SPEED_SS;
            d->max_packet = 1024u;
        } else if (spd == DWC3_DSTS_FULLSPEED1 || spd == DWC3_DSTS_FULLSPEED2) {
            d->speed = QUL_SPEED_FS;
            d->max_packet = 64u;
        } else {
            d->speed = QUL_SPEED_HS;
            d->max_packet = 512u;
        }
        uint16_t ep0_mps = (d->speed == QUL_SPEED_SS) ? 512u : 64u;
        uint8_t burst = (d->speed == QUL_SPEED_SS) ? 15u : 0u;
        (void)ep_cmd(d, EP0_OUT, DWC3_DEPCMD_STARTNEWCFG, 0u, 0u, 0u, NULL);
        (void)configure_ep(d, EP0_OUT, DWC3_EP_TYPE_CONTROL, ep0_mps, 0u, 0u);
        (void)configure_ep(d, EP0_IN,  DWC3_EP_TYPE_CONTROL, ep0_mps, 0u, 0u);
        (void)configure_ep(d, EP_NOTIFY, DWC3_EP_TYPE_INTR, 16u, 0u, 0u);
        (void)configure_ep(d, EP_OUT,  DWC3_EP_TYPE_BULK, d->max_packet, burst, 0u);
        (void)configure_ep(d, EP_IN,   DWC3_EP_TYPE_BULK, d->max_packet, burst, 0u);
        (void)start_ep0_setup(d);
    }
}

int qul_dwc3_init(struct qul_dwc3 *dev,
                  const struct qul_board_config *cfg,
                  const struct qul_platform_ops *ops,
                  struct qul_dwc3_dma_arena *dma,
                  uint64_t dma_iova,
                  const struct qul_dwc3_identity *id)
{
    if (!dev || !cfg || !ops || !ops->read32 || !ops->write32 || !dma)
        return 0;

    uint8_t *raw = (uint8_t *)dev;
    for (size_t i = 0u; i < sizeof(*dev); ++i) raw[i] = 0u;

    uint8_t *dma_raw = (uint8_t *)dma;
    for (size_t i = 0u; i < sizeof(*dma); ++i) dma_raw[i] = 0u;

    dev->cfg = cfg;
    dev->ops = ops;
    dev->dma = dma;
    dev->dma_iova = dma_iova;
    dev->vid = (id && id->vid) ? id->vid : 0x1209u;
    dev->pid = (id && id->pid) ? id->pid : 0x316eu;
    copy_str_safe(dev->mfg_str, sizeof(dev->mfg_str), id ? id->manufacturer : NULL, "QcomUsbLink");
    copy_str_safe(dev->prod_str, sizeof(dev->prod_str), id ? id->product : NULL, "QUL HighSpeed Mux");
    copy_str_safe(dev->ser_str, sizeof(dev->ser_str), id ? id->serial : NULL, "QUL0001");

    /* 115200 8N1 default CDC line coding */
    dev->line_coding[0] = 0x00u;
    dev->line_coding[1] = 0xc2u;
    dev->line_coding[2] = 0x01u;
    dev->line_coding[3] = 0x00u;
    dev->line_coding[4] = 0u;
    dev->line_coding[5] = 0u;
    dev->line_coding[6] = 8u;

    /* Soft reset device controller */
    dwc_wr(dev, DWC3_DCTL, DWC3_DCTL_CSFTRST);
    for (unsigned i = 0; i < 2000u; ++i) {
        if (!(dwc_rd(dev, DWC3_DCTL) & DWC3_DCTL_CSFTRST)) break;
        dwc_delay(dev, 10u);
    }

    uint32_t hw3 = dwc_rd(dev, DWC3_GHWPARAMS3);
    dev->ss_capable = (uint8_t)((hw3 & 3u) != 0u);

    /* Ensure PHY soft resets are released */
    dwc_wr(dev, DWC3_GUSB2PHYCFG0, dwc_rd(dev, DWC3_GUSB2PHYCFG0) & ~DWC3_GUSB2PHYCFG_PHYSOFTRST);
    dwc_wr(dev, DWC3_GUSB3PIPECTL0, dwc_rd(dev, DWC3_GUSB3PIPECTL0) & ~DWC3_GUSB3PIPECTL_PHYSOFTRST);

    /* Set device mode */
    uint32_t gctl = dwc_rd(dev, DWC3_GCTL);
    gctl = (gctl & ~DWC3_GCTL_PRTCAPDIR_MASK) | DWC3_GCTL_PRTCAP_DEVICE | DWC3_GCTL_DSBLCLKGTNG;
    dwc_wr(dev, DWC3_GCTL, gctl);

    /* Configure DCFG speed capability */
    uint32_t dcfg = dwc_rd(dev, DWC3_DCFG);
    dcfg = (dcfg & ~(DWC3_DCFG_SPEED_MASK | DWC3_DCFG_DEVADDR_MASK | DWC3_DCFG_LPM_CAP)) |
           (dev->ss_capable ? (DWC3_DCFG_SUPERSPEED | DWC3_DCFG_LPM_CAP) : DWC3_DCFG_HIGHSPEED);
    dwc_wr(dev, DWC3_DCFG, dcfg);

    /* Program event buffer */
    uint64_t evt_pa = dma_addr_of(dev, &dev->dma->event_ring[0]);
    dwc_wr(dev, DWC3_GEVNTADRLO(0), (uint32_t)evt_pa);
    dwc_wr(dev, DWC3_GEVNTADRHI(0), (uint32_t)(evt_pa >> 32));
    dwc_wr(dev, DWC3_GEVNTSIZ(0), QUL_DWC3_EVT_BYTES | DWC3_GEVNTSIZ_INTMASK);
    dwc_wr(dev, DWC3_GEVNTCOUNT(0), 0u);
    dev->evt_offset = 0u;

    /* Initial EP0 setup */
    (void)ep_cmd(dev, EP0_OUT, DWC3_DEPCMD_STARTNEWCFG, 0u, 0u, 0u, NULL);
    (void)configure_ep(dev, EP0_OUT, DWC3_EP_TYPE_CONTROL, dev->ss_capable ? 512u : 64u, 0u, 0u);
    (void)configure_ep(dev, EP0_IN,  DWC3_EP_TYPE_CONTROL, dev->ss_capable ? 512u : 64u, 0u, 0u);
    (void)ep_cmd(dev, EP0_OUT, DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL);
    (void)ep_cmd(dev, EP0_IN,  DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL);
    (void)ep_cmd(dev, EP_NOTIFY, DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL);
    (void)ep_cmd(dev, EP_OUT,  DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL);
    (void)ep_cmd(dev, EP_IN,   DWC3_DEPCMD_SETTRANSFRESOURCE, 1u, 0u, 0u, NULL);
    dwc_wr(dev, DWC3_DALEPENA, 3u);
    dwc_wr(dev, DWC3_DEVTEN, DWC3_DEVTEN_DISCONN | DWC3_DEVTEN_USBRST | DWC3_DEVTEN_CONNECTDONE);

    init_bulk_rings(dev);
    dev->initialized = 1u;
    return 1;
}

int qul_dwc3_start(struct qul_dwc3 *dev, int enable_irq)
{
    if (!dev || !dev->initialized)
        return 0;

    if (start_ep0_setup(dev) != 0)
        return 0;

    dev->irq_enabled = enable_irq ? 1u : 0u;
    uint32_t evtsiz = QUL_DWC3_EVT_BYTES | (enable_irq ? 0u : DWC3_GEVNTSIZ_INTMASK);
    dwc_wr(dev, DWC3_GEVNTSIZ(0), evtsiz);
    dwc_wr(dev, DWC3_DCTL, dwc_rd(dev, DWC3_DCTL) | DWC3_DCTL_RUN_STOP);
    dev->running = 1u;
    return 1;
}

int qul_dwc3_poll(struct qul_dwc3 *dev, unsigned max_events)
{
    if (!dev || !dev->running)
        return -1;

    uint32_t cnt = dwc_rd(dev, DWC3_GEVNTCOUNT(0)) & DWC3_GEVNTCOUNT_MASK;
    unsigned handled = 0u;

    while (cnt >= 4u && handled < max_events) {
        uint32_t evt = dev->dma->event_ring[dev->evt_offset / 4u];
        dev->evt_offset = (dev->evt_offset + 4u) % QUL_DWC3_EVT_BYTES;
        dwc_wr(dev, DWC3_GEVNTCOUNT(0), 4u);
        cnt -= 4u;
        handled++;
        dev->events_handled++;

        if (evt & DWC3_EVT_DEVT_MASK) {
            handle_device_event(dev, evt);
        } else {
            uint8_t ep = (uint8_t)((evt >> 1) & 0x1fu);
            uint8_t evt_type = (uint8_t)((evt >> 6) & 0xfu);
            if (ep <= 1u) {
                handle_ep0_event(dev, ep, evt_type);
            } else if (ep == EP_OUT &&
                       (evt_type == DWC3_DEPEVT_XFERCOMPLETE ||
                        evt_type == DWC3_DEPEVT_XFERINPROGRESS)) {
                handle_bulk_out_event(dev);
            } else if (ep == EP_IN &&
                       (evt_type == DWC3_DEPEVT_XFERCOMPLETE ||
                        evt_type == DWC3_DEPEVT_XFERINPROGRESS)) {
                pump_tx_ring(dev);
            }
        }
    }

    pump_tx_ring(dev);
    return (int)handled;
}

int qul_dwc3_irq(struct qul_dwc3 *dev)
{
    if (!dev || !dev->running)
        return 0;
    dev->irq_count++;
    /* Mask while draining event ring, then unmask */
    dwc_wr(dev, DWC3_GEVNTSIZ(0), QUL_DWC3_EVT_BYTES | DWC3_GEVNTSIZ_INTMASK);
    int n = qul_dwc3_poll(dev, 256u);
    if (dev->irq_enabled && dev->running)
        dwc_wr(dev, DWC3_GEVNTSIZ(0), QUL_DWC3_EVT_BYTES);
    return n;
}

size_t qul_dwc3_write(struct qul_dwc3 *dev, const void *data, size_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    if (!dev || !src || len == 0u || !dev->running)
        return 0u;

    size_t avail = QUL_DWC3_TX_RING_BYTES - dev->tx_staging_used;
    if (len > avail) {
        dev->tx_dropped += (len - avail);
        len = avail;
    }
    for (size_t i = 0u; i < len; ++i) {
        dev->tx_staging[dev->tx_staging_head] = src[i];
        dev->tx_staging_head = (dev->tx_staging_head + 1u) % QUL_DWC3_TX_RING_BYTES;
    }
    dev->tx_staging_used += (uint32_t)len;
    pump_tx_ring(dev);
    return len;
}

size_t qul_dwc3_read(struct qul_dwc3 *dev, void *out, size_t max_len)
{
    uint8_t *dst = (uint8_t *)out;
    if (!dev || !dst || max_len == 0u || dev->rx_used == 0u)
        return 0u;

    size_t take = dev->rx_used < max_len ? dev->rx_used : max_len;
    for (size_t i = 0u; i < take; ++i) {
        dst[i] = dev->rx_buf[dev->rx_tail];
        dev->rx_tail = (dev->rx_tail + 1u) % QUL_DWC3_RX_RING_BYTES;
    }
    dev->rx_used -= (uint32_t)take;
    return take;
}

size_t qul_dwc3_tx_pending(const struct qul_dwc3 *dev)
{
    if (!dev) return 0u;
    return dev->tx_staging_used + (size_t)dev->tx_inflight * QUL_DWC3_TX_SLOT_BYTES;
}

size_t qul_dwc3_tx_free(const struct qul_dwc3 *dev)
{
    if (!dev) return 0u;
    return QUL_DWC3_TX_RING_BYTES - dev->tx_staging_used;
}

int qul_dwc3_ready(const struct qul_dwc3 *dev)
{
    return dev && dev->running && dev->configured && dev->dtr;
}

int qul_dwc3_drain(struct qul_dwc3 *dev, uint32_t timeout_ms)
{
    if (!dev || !dev->running)
        return 0;

    uint32_t steps = timeout_ms * 10u;
    if (steps == 0u) steps = 1u;
    for (uint32_t i = 0u; i < steps; ++i) {
        (void)qul_dwc3_poll(dev, 64u);
        if (dev->tx_staging_used == 0u && dev->tx_inflight == 0u)
            return 1;
        dwc_delay(dev, 100u);
    }
    return (dev->tx_staging_used == 0u && dev->tx_inflight == 0u) ? 1 : 0;
}

int qul_dwc3_stop_for_handoff(struct qul_dwc3 *dev)
{
    if (!dev || !dev->initialized)
        return 0;

    if (dev->running) {
        (void)qul_dwc3_drain(dev, 200u);
        dev->irq_enabled = 0u;
        dwc_wr(dev, DWC3_GEVNTSIZ(0), QUL_DWC3_EVT_BYTES | DWC3_GEVNTSIZ_INTMASK);
        dwc_wr(dev, DWC3_DCTL, dwc_rd(dev, DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
        for (unsigned i = 0; i < 2000u; ++i) {
            if (dwc_rd(dev, DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) break;
            dwc_delay(dev, 50u);
        }
        dev->running = 0u;
    }

    dev->configured = 0u;
    dev->dtr = 0u;
    return 1;
}
