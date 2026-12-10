/* SPDX-License-Identifier: MIT */
#ifndef QUL_HANDOFF_H
#define QUL_HANDOFF_H

#include "qul/config.h"
#include "qul/protocol.h"
#include "qul_hal.h"
#include "qul_dwc3.h"
#include "qul_mux.h"
#include "qul_xnu_hooks.h"

#ifdef __cplusplus
extern "C" {
#endif

enum qul_lifecycle_state {
    QUL_STATE_INIT = 0,
    QUL_STATE_EARLY_ACTIVE = 1,
    QUL_STATE_HANDOFF_DRAINING = 2,
    QUL_STATE_IOS_ACTIVE = 3,
    QUL_STATE_PANIC_RECOVERY = 4
};

typedef int (*qul_ios_attach_fn)(void *cookie, const struct qul_hal_state *hal);
typedef int (*qul_input_cb_fn)(void *cookie, const struct qul_input_packet *pkt);
typedef int (*qul_snap_cb_fn)(void *cookie, uint32_t scale);
typedef void (*qul_reboot_cb_fn)(void *cookie);

struct qul_handoff_callbacks {
    void *cookie;
    qul_ios_attach_fn on_ios_attach;
    qul_input_cb_fn on_input;
    qul_snap_cb_fn on_snap_request;
    qul_reboot_cb_fn on_reboot;
};

struct qul_runtime {
    uint8_t mode;   /* enum qul_usb_mode */
    uint8_t state;  /* enum qul_lifecycle_state */
    uint8_t handoff_requested;
    uint8_t reserved;

    struct qul_hal_state hal;
    struct qul_dwc3 dwc3;
    struct qul_mux_scheduler sched;
    struct qul_mux_decoder rx_dec;
    struct qul_snap_streamer snap;
    struct qul_xnu_log_ctx logs;
    struct qul_handoff_callbacks cbs;
};

int qul_runtime_init(struct qul_runtime *rt,
                     enum qul_usb_mode mode,
                     const struct qul_board_config *cfg,
                     const struct qul_platform_ops *ops,
                     struct qul_dwc3_dma_arena *dma,
                     uint64_t dma_iova,
                     QulArena *arena,
                     const struct qul_dwc3_identity *id,
                     const struct qul_handoff_callbacks *cbs);

/* Periodic pump (called from IRQ handler or worker thread). */
size_t qul_runtime_tick(struct qul_runtime *rt);

/* Trigger clean handoff from early CDC-ACM mux to iOS AppleUSBXDCI/XHCI. */
int qul_runtime_handoff_to_ios(struct qul_runtime *rt, uint32_t reason);

/* Emergency panic drain (called from XNU panic path). */
void qul_runtime_panic_flush(struct qul_runtime *rt);

#ifdef __cplusplus
}
#endif

#endif /* QUL_HANDOFF_H */
