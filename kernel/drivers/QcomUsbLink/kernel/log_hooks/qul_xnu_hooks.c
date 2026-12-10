/* SPDX-License-Identifier: MIT */
#include "qul_xnu_hooks.h"

static int str_eq_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    size_t i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
        ++i;
    }
    return a[i] == '\0' && b[i] == '\0';
}

static size_t append_str(char *dst, size_t cap, size_t pos, const char *s)
{
    if (!s) return pos;
    while (*s && pos < cap)
        dst[pos++] = *s++;
    return pos;
}

static size_t append_u64(char *dst, size_t cap, size_t pos, uint64_t v)
{
    char tmp[24];
    unsigned n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    while (n && pos < cap)
        dst[pos++] = tmp[--n];
    return pos;
}

static size_t append_ts_us(char *dst, size_t cap, size_t pos, uint64_t ts_us)
{
    uint64_t sec = ts_us / 1000000u;
    uint64_t frac = ts_us % 1000000u;
    pos = append_str(dst, cap, pos, "[");
    pos = append_u64(dst, cap, pos, sec);
    pos = append_str(dst, cap, pos, ".");
    for (uint64_t div = 100000u; div >= 1u && pos < cap; div /= 10u) {
        dst[pos++] = (char)('0' + ((frac / div) % 10u));
    }
    pos = append_str(dst, cap, pos, "]");
    return pos;
}

static const char *oslog_level_tag(uint8_t level)
{
    switch (level) {
    case QUL_OSLOG_FAULT: return "FAULT";
    case QUL_OSLOG_ERROR: return "ERR";
    case QUL_OSLOG_INFO:  return "INFO";
    case QUL_OSLOG_DEBUG: return "DBG";
    default:              return "LOG";
    }
}

static uint64_t fnv1a_bytes(const char *p, size_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint8_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

void qul_oslog_filter_default(struct qul_oslog_filter *f)
{
    static const char *const kDefaultProcs[] = {
        "launchd",
        "backboardd",
        "SpringBoard",
        "NativeAdreno",
        "bluetoothd",
        "wifid"
    };
    if (!f) return;
    f->enabled = 1u;
    f->min_level = QUL_OSLOG_ERROR;
    f->allow_all = 0u;
    f->proc_count = 0u;
    for (size_t i = 0u; i < sizeof(kDefaultProcs) / sizeof(kDefaultProcs[0]); ++i)
        (void)qul_oslog_filter_add_proc(f, kDefaultProcs[i]);
}

int qul_oslog_filter_add_proc(struct qul_oslog_filter *f, const char *proc_name)
{
    if (!f || !proc_name || !proc_name[0] || f->proc_count >= QUL_FILTER_MAX_PROCS)
        return 0;
    size_t i = 0u;
    while (i + 1u < QUL_FILTER_PROC_LEN && proc_name[i] != '\0') {
        f->allow_procs[f->proc_count][i] = proc_name[i];
        ++i;
    }
    f->allow_procs[f->proc_count][i] = '\0';
    f->proc_count++;
    return 1;
}

int qul_oslog_filter_match(const struct qul_oslog_filter *f,
                           const char *proc_name, uint8_t level)
{
    if (!f || !f->enabled)
        return 0;
    if (f->allow_all || level >= f->min_level)
        return 1;
    if (proc_name && proc_name[0]) {
        for (uint8_t i = 0u; i < f->proc_count; ++i) {
            if (str_eq_ci(f->allow_procs[i], proc_name))
                return 1;
        }
    }
    return 0;
}

void qul_xnu_hooks_init(struct qul_xnu_log_ctx *ctx, QulArena *arena)
{
    if (!ctx) return;
    ctx->arena = arena;
    qul_oslog_filter_default(&ctx->filter);
    ctx->kern_lines = 0u;
    ctx->kern_dedup_skipped = 0u;
    ctx->ios_accepted = 0u;
    ctx->ios_filtered = 0u;
    ctx->last_kern_hash = 0u;
}

size_t qul_kern_log_write(struct qul_xnu_log_ctx *ctx,
                          uint32_t cpu_id, uint64_t ts_us,
                          uint8_t source_id, const char *msg, size_t len)
{
    if (!ctx || !ctx->arena || !ctx->arena->streams[QUL_STREAM_KERN] || !msg || len == 0u)
        return 0u;

    /* Trim trailing newline so we always emit clean single-line atomic records */
    size_t clean_len = len;
    while (clean_len > 0u && (msg[clean_len - 1u] == '\n' || msg[clean_len - 1u] == '\r'))
        --clean_len;
    if (clean_len == 0u)
        return 0u;

    /* Deduplicate identical message mirrored between PE_kputc (1) and msgbuf (2) */
    uint64_t h = fnv1a_bytes(msg, clean_len);
    uint64_t prev = __atomic_exchange_n(&ctx->last_kern_hash, h, __ATOMIC_ACQ_REL);
    if (source_id != 0u && h == prev) {
        __atomic_fetch_add(&ctx->kern_dedup_skipped, 1u, __ATOMIC_RELAXED);
        return 0u;
    }

    char line[512];
    size_t pos = 0u;
    pos = append_ts_us(line, sizeof(line) - 1u, pos, ts_us);
    pos = append_str(line, sizeof(line) - 1u, pos, "[c");
    pos = append_u64(line, sizeof(line) - 1u, pos, cpu_id);
    pos = append_str(line, sizeof(line) - 1u, pos, "] ");

    size_t copy_len = clean_len;
    if (pos + copy_len >= sizeof(line))
        copy_len = sizeof(line) - 1u - pos;
    for (size_t i = 0u; i < copy_len; ++i)
        line[pos + i] = msg[i];
    pos += copy_len;
    line[pos++] = '\n';

    __atomic_fetch_add(&ctx->kern_lines, 1u, __ATOMIC_RELAXED);
    return qul_ring_write_atomic(ctx->arena->streams[QUL_STREAM_KERN],
                                 ctx->arena->payloads[QUL_STREAM_KERN],
                                 line, pos);
}

size_t qul_ios_oslog_tap(struct qul_xnu_log_ctx *ctx,
                         int pid, const char *proc_name, uint8_t level,
                         uint64_t ts_us, const char *msg, size_t len)
{
    if (!ctx || !ctx->arena || !ctx->arena->streams[QUL_STREAM_IOS] || !msg || len == 0u)
        return 0u;

    if (!qul_oslog_filter_match(&ctx->filter, proc_name, level)) {
        __atomic_fetch_add(&ctx->ios_filtered, 1u, __ATOMIC_RELAXED);
        return 0u;
    }

    size_t clean_len = len;
    while (clean_len > 0u && (msg[clean_len - 1u] == '\n' || msg[clean_len - 1u] == '\r'))
        --clean_len;
    if (clean_len == 0u)
        return 0u;

    char line[512];
    size_t pos = 0u;
    pos = append_ts_us(line, sizeof(line) - 1u, pos, ts_us);
    pos = append_str(line, sizeof(line) - 1u, pos, "[");
    pos = append_str(line, sizeof(line) - 1u, pos, (proc_name && proc_name[0]) ? proc_name : "unknown");
    pos = append_str(line, sizeof(line) - 1u, pos, ":");
    pos = append_u64(line, sizeof(line) - 1u, pos, pid >= 0 ? (uint64_t)pid : 0u);
    pos = append_str(line, sizeof(line) - 1u, pos, "][");
    pos = append_str(line, sizeof(line) - 1u, pos, oslog_level_tag(level));
    pos = append_str(line, sizeof(line) - 1u, pos, "] ");

    size_t copy_len = clean_len;
    if (pos + copy_len >= sizeof(line))
        copy_len = sizeof(line) - 1u - pos;
    for (size_t i = 0u; i < copy_len; ++i)
        line[pos + i] = msg[i];
    pos += copy_len;
    line[pos++] = '\n';

    __atomic_fetch_add(&ctx->ios_accepted, 1u, __ATOMIC_RELAXED);
    return qul_ring_write_atomic(ctx->arena->streams[QUL_STREAM_IOS],
                                 ctx->arena->payloads[QUL_STREAM_IOS],
                                 line, pos);
}
