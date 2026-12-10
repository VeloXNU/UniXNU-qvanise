/* SPDX-License-Identifier: MIT */
#ifndef QUL_NT01_BRIDGE_H
#define QUL_NT01_BRIDGE_H

#include "qul/protocol.h"
#include "qul/ring.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QUL_NT01_ARENA_PA   UINT64_C(0xD7EC0000)
#define QUL_NT01_ARENA_SIZE UINT32_C(0x000C0000)

/* NT01 control extensions over qul_ctrl_opcode (using qul_ctrl_header payload). */
#define QUL_CTRL_TOUCH_CMD UINT16_C(0x09)
#define QUL_CTRL_PHASE     UINT16_C(0x0A)

struct qul_bridge_ops {
    void *cookie;
    int (*snap_acquire_raw)(void *cookie, uint32_t scale,
                            uint32_t *out_w, uint32_t *out_h,
                            uint32_t *out_raw_bytes, const uint8_t **out_data);
    void (*snap_release)(void *cookie);
    void *(*alloc_mem)(void *cookie, size_t bytes);
    void (*free_mem)(void *cookie, void *ptr, size_t bytes);
    int (*touch_reserve)(void *cookie, uint16_t x0, uint16_t y0,
                         uint16_t x1, uint16_t y1, uint16_t frames);
    void (*touch_finish)(void *cookie, int committed);
    int (*phase_reserve)(void *cookie, const char *name);
    void (*phase_finish)(void *cookie, int committed);
};

/*
 * Capture single early kernel console character before MMIO / DWC3 init.
 * Lock-safe and zero-allocation; safe to call before arm_init/cpu_data.
 */
void qul_bridge_enqueue_putc(char c);

/*
 * Attach to UEFI QULR arena at `arena_va` (0xD7EC0000) and flush captured
 * pre-init kernel characters into the kernel ring. Returns 1 on success.
 */
int qul_bridge_init(void *arena_va, uint32_t arena_bytes, const struct qul_bridge_ops *ops);

/* Record an already-formed line/buffer directly into firmware or kernel ring. */
size_t qul_bridge_klog_write(const void *bytes, size_t count);

/*
 * Route console_write() output: deduplicates echoes already recorded via
 * qul_bridge_enqueue_putc(), and splits iOS userland/launchd log lines into
 * QUL_STREAM_IOS vs kernel lines into QUL_STREAM_KERN.
 */
size_t qul_bridge_console_write(const void *bytes, size_t count);

/*
 * Pump QUL1 wire frames into caller's DWC3 TX ring while caller owns USB.
 * Returns total framed bytes passed to `tx_queue`.
 */
typedef size_t (*qul_bridge_tx_avail_fn)(void *ctx);
typedef size_t (*qul_bridge_tx_queue_fn)(void *ctx, const void *bytes, size_t len);

size_t qul_bridge_tx_pump(qul_bridge_tx_avail_fn tx_avail,
                          qul_bridge_tx_queue_fn tx_queue,
                          void *ctx);

/* Feed bulk-OUT bytes from DWC3 RX into the QUL1 control decoder. */
void qul_bridge_rx_feed(const uint8_t *data, size_t len, uint32_t generation);

/* Returns non-zero while a binary screenshot transfer is in progress. */
int qul_bridge_snap_active(void);

/* Cancel any in-flight binary screenshot and schedule deferred free. */
void qul_bridge_cancel_snap(void);

/* Execute deferred memory frees outside IRQ-disabled USB lock (poll tail). */
void qul_bridge_service_deferred(void);

/* Flush partial line buffers into RAMCON rings and release held snapshot state. */
void qul_bridge_panic_prepare(void);
void qul_bridge_stop(void);

/* Inspection helper for host tests / diagnostics. */
QulArena *qul_bridge_arena(void);

#ifdef __cplusplus
}
#endif

#endif /* QUL_NT01_BRIDGE_H */
