/* SPDX-License-Identifier: MIT */
#ifndef QUL_DWC3_H
#define QUL_DWC3_H

#include "qul/config.h"
#include "qul_mmio.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QUL_DWC3_TX_SLOTS      16u
#define QUL_DWC3_TX_SLOT_BYTES 4096u
#define QUL_DWC3_TX_RING_BYTES (QUL_DWC3_TX_SLOTS * QUL_DWC3_TX_SLOT_BYTES) /* 64 KiB */

#define QUL_DWC3_RX_SLOTS      4u
#define QUL_DWC3_RX_SLOT_BYTES 4096u
#define QUL_DWC3_RX_RING_BYTES (QUL_DWC3_RX_SLOTS * QUL_DWC3_RX_SLOT_BYTES) /* 16 KiB */

#define QUL_DWC3_EVT_BYTES     4096u
#define QUL_DWC3_EP0_BUF_BYTES 512u
#define QUL_DWC3_NUM_EPS       6u

/* DWC3 TRB (16 bytes, hardware DMA layout) */
struct qul_dwc3_trb {
    uint32_t bpl;
    uint32_t bph;
    uint32_t size;
    uint32_t ctrl;
};

/*
 * Physically contiguous DMA arena for one QUL DWC3 instance.
 * Caller provides VA + DMA/IOVA (same when WB-ISH SMMU identity map is active).
 */
struct qul_dwc3_dma_arena {
    uint32_t event_ring[QUL_DWC3_EVT_BYTES / 4u];
    uint8_t  setup_pkt[64];
    uint8_t  ep0_buf[QUL_DWC3_EP0_BUF_BYTES];
    struct qul_dwc3_trb ep0_trb[2];
    struct qul_dwc3_trb ep1_trb[2];
    struct qul_dwc3_trb tx_trbs[QUL_DWC3_TX_SLOTS + 1u]; /* +1 for Link TRB */
    struct qul_dwc3_trb rx_trbs[QUL_DWC3_RX_SLOTS + 1u]; /* +1 for Link TRB */
    uint8_t  tx_bufs[QUL_DWC3_TX_SLOTS][QUL_DWC3_TX_SLOT_BYTES];
    uint8_t  rx_bufs[QUL_DWC3_RX_SLOTS][QUL_DWC3_RX_SLOT_BYTES];
};

enum qul_dwc3_speed {
    QUL_SPEED_UNKNOWN = 0,
    QUL_SPEED_FS = 1,
    QUL_SPEED_HS = 2,
    QUL_SPEED_SS = 3
};

struct qul_dwc3_identity {
    uint16_t vid;
    uint16_t pid;
    const char *manufacturer;
    const char *product;
    const char *serial;
};

struct qul_dwc3 {
    const struct qul_board_config *cfg;
    const struct qul_platform_ops *ops;
    struct qul_dwc3_dma_arena *dma;
    uint64_t dma_iova;

    uint16_t vid;
    uint16_t pid;
    char mfg_str[64];
    char prod_str[64];
    char ser_str[64];

    uint8_t initialized;
    uint8_t running;
    uint8_t irq_enabled;
    uint8_t ss_capable;
    uint8_t speed;
    uint8_t configured;
    uint8_t dtr;
    uint8_t dev_addr;
    uint8_t ep0_state;
    uint8_t ep0_three_stage;
    uint16_t ep0_len;
    uint16_t max_packet;
    uint8_t line_coding[7];

    uint32_t evt_offset;
    uint8_t  ep_rsc_idx[QUL_DWC3_NUM_EPS];
    uint8_t  ep_started[QUL_DWC3_NUM_EPS];

    /* TX ring state */
    uint8_t  tx_head;       /* next slot to submit to HW */
    uint8_t  tx_tail;       /* oldest slot waiting for XferInProgress/Complete */
    uint8_t  tx_inflight;
    uint8_t  tx_staging[QUL_DWC3_TX_RING_BYTES];
    uint32_t tx_staging_head;
    uint32_t tx_staging_tail;
    uint32_t tx_staging_used;

    /* RX ring state */
    uint8_t  rx_next;
    uint8_t  rx_buf[QUL_DWC3_RX_RING_BYTES];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_used;

    /* Stats */
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    uint64_t tx_dropped;
    uint64_t rx_overflow;
    uint32_t irq_count;
    uint32_t events_handled;
    uint32_t reset_count;
    int      last_error;
};

int qul_dwc3_init(struct qul_dwc3 *dev,
                  const struct qul_board_config *cfg,
                  const struct qul_platform_ops *ops,
                  struct qul_dwc3_dma_arena *dma,
                  uint64_t dma_iova,
                  const struct qul_dwc3_identity *id);

int qul_dwc3_start(struct qul_dwc3 *dev, int enable_irq);

int qul_dwc3_poll(struct qul_dwc3 *dev, unsigned max_events);

int qul_dwc3_irq(struct qul_dwc3 *dev);

size_t qul_dwc3_write(struct qul_dwc3 *dev, const void *data, size_t len);

size_t qul_dwc3_read(struct qul_dwc3 *dev, void *out, size_t max_len);

size_t qul_dwc3_tx_pending(const struct qul_dwc3 *dev);

size_t qul_dwc3_tx_free(const struct qul_dwc3 *dev);

int qul_dwc3_ready(const struct qul_dwc3 *dev);

/* Drain TX ring up to timeout_ms (polling mode, safe in panic or handoff). */
int qul_dwc3_drain(struct qul_dwc3 *dev, uint32_t timeout_ms);

/* Cleanly halt DWC3 & mask event IRQ so iOS AppleUSBXDCI can take over. */
int qul_dwc3_stop_for_handoff(struct qul_dwc3 *dev);

#ifdef __cplusplus
}
#endif

#endif /* QUL_DWC3_H */
