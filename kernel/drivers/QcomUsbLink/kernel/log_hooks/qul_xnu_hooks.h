/* SPDX-License-Identifier: MIT */
#ifndef QUL_XNU_HOOKS_H
#define QUL_XNU_HOOKS_H

#include "qul/ring.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum qul_oslog_level {
    QUL_OSLOG_DEFAULT = 0,
    QUL_OSLOG_INFO    = 1,
    QUL_OSLOG_DEBUG   = 2,
    QUL_OSLOG_ERROR   = 16,
    QUL_OSLOG_FAULT   = 17
};

#define QUL_FILTER_MAX_PROCS 8u
#define QUL_FILTER_PROC_LEN  32u

struct qul_oslog_filter {
    uint8_t enabled;
    uint8_t min_level; /* always allow >= min_level (default QUL_OSLOG_ERROR) */
    uint8_t allow_all; /* 1 = capture everything regardless of allowlist */
    uint8_t proc_count;
    char allow_procs[QUL_FILTER_MAX_PROCS][QUL_FILTER_PROC_LEN];
};

struct qul_xnu_log_ctx {
    QulArena *arena;
    struct qul_oslog_filter filter;
    uint64_t kern_lines;
    uint64_t kern_dedup_skipped;
    uint64_t ios_accepted;
    uint64_t ios_filtered;
    uint64_t last_kern_hash;
};

void qul_xnu_hooks_init(struct qul_xnu_log_ctx *ctx, QulArena *arena);

void qul_oslog_filter_default(struct qul_oslog_filter *f);

int qul_oslog_filter_add_proc(struct qul_oslog_filter *f, const char *proc_name);

int qul_oslog_filter_match(const struct qul_oslog_filter *f,
                           const char *proc_name, uint8_t level);

/*
 * Single deduplicated kernel log sink (from t=0.000s).
 * source_id differentiates PE_kputc (1) vs os_log/msgbuf mirror (2) so
 * identical adjacent messages are never logged twice.
 */
size_t qul_kern_log_write(struct qul_xnu_log_ctx *ctx,
                          uint32_t cpu_id, uint64_t ts_us,
                          uint8_t source_id, const char *msg, size_t len);

/*
 * XNU subr_oslog userland tap writing filtered entries to QUL_STREAM_IOS.
 */
size_t qul_ios_oslog_tap(struct qul_xnu_log_ctx *ctx,
                         int pid, const char *proc_name, uint8_t level,
                         uint64_t ts_us, const char *msg, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* QUL_XNU_HOOKS_H */
