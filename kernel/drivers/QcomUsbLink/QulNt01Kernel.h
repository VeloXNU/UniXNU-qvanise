/* SPDX-License-Identifier: MIT */
#ifndef QUL_NT01_KERNEL_H
#define QUL_NT01_KERNEL_H

#include "qul/config.h"
#include "qul/ring.h"
#include "qul_handoff.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NT01_QUL_ARENA_PA   UINT64_C(0xD7EC0000)
#define NT01_QUL_ARENA_SIZE 0x000C0000u

enum qul_usb_mode qul_nt01_parse_mode(const char *arg_val);

int qul_nt01_early_attach(void *arena_va_override, uint32_t arena_bytes);

int qul_nt01_start(enum qul_usb_mode mode,
                   const struct qul_platform_ops *ops_override,
                   const struct qul_handoff_callbacks *cbs_override);

size_t qul_nt01_klog_write(uint32_t cpu_id, uint64_t ts_us,
                           uint8_t source_id, const char *msg, size_t len);

size_t qul_nt01_oslog_tap(int pid, const char *proc_name, uint8_t level,
                          uint64_t ts_us, const char *msg, size_t len);

void qul_nt01_tick(void);

void qul_nt01_panic_flush(void);

int qul_nt01_request_handoff(uint32_t reason);

struct qul_runtime *qul_nt01_runtime(void);

QulArena *qul_nt01_arena(void);

#ifdef __cplusplus
}
#endif

#endif /* QUL_NT01_KERNEL_H */
