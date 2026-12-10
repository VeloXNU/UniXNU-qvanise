/* SPDX-License-Identifier: MIT */
/*
 * Pure C header-only firmware logger for UEFI / EDK2 / DarwinBoot / Guard.
 * Zero libc, heap, or DXE protocol dependencies. Logs land in the reserved
 * QulSharedArena slot 0 (QUL_STREAM_FW) so XNU can replay them intact as
 * firmware.log as soon as USB comes up.
 */
#ifndef QUL_FW_LOG_H
#define QUL_FW_LOG_H

#include "qul/ring.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void qul_fw_barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static inline size_t qul_fw_strlen(const char *s)
{
    size_t n = 0;
    if (!s) return 0u;
    while (s[n] != '\0') ++n;
    return n;
}

typedef struct QulFwLog {
    QulSharedArenaHeader *arena;
    QulLogStreamHeader *stream;
    uint8_t *payload;
    uint32_t capacity;
} QulFwLog;

static inline int qul_fw_log_init(QulFwLog *fw, void *arena_base,
                                  uint32_t arena_bytes, uint64_t boot_tag,
                                  uint32_t fw_bytes, uint32_t kern_bytes,
                                  uint32_t ios_bytes)
{
    uint32_t h_sz = (uint32_t)sizeof(QulSharedArenaHeader);
    uint32_t s_sz = (uint32_t)sizeof(QulLogStreamHeader);
    uint64_t needed;
    QulSharedArenaHeader *ah;
    QulLogStreamHeader *sh;
    uint8_t *raw;

    if (!fw || !arena_base || fw_bytes < 1024u || kern_bytes < 1024u || ios_bytes < 1024u)
        return 0;

    needed = (uint64_t)h_sz + 3ull * s_sz + fw_bytes + kern_bytes + ios_bytes;
    if (needed > arena_bytes)
        return 0;

    raw = (uint8_t *)arena_base;
    {
        volatile uint8_t *vraw = (volatile uint8_t *)arena_base;
        for (uint32_t i = 0; i < h_sz + s_sz; ++i)
            vraw[i] = 0u;
    }

    ah = (QulSharedArenaHeader *)(void *)raw;
    ah->magic = QUL_ARENA_MAGIC;
    ah->version = QUL_ARENA_VERSION;
    ah->boot_tag = boot_tag;
    ah->arena_bytes = arena_bytes;
    ah->fw_exported = 0u;
    ah->fw_offset = h_sz;
    ah->fw_size = fw_bytes;
    ah->kern_offset = ah->fw_offset + s_sz + fw_bytes;
    ah->kern_size = kern_bytes;
    ah->ios_offset = ah->kern_offset + s_sz + kern_bytes;
    ah->ios_size = ios_bytes;

    /* Pre-initialize all 3 stream headers so XNU can attach immediately. */
    uint32_t offsets[QUL_STREAM_COUNT] = {ah->fw_offset, ah->kern_offset, ah->ios_offset};
    uint32_t sizes[QUL_STREAM_COUNT] = {ah->fw_size, ah->kern_size, ah->ios_size};
    for (uint32_t i = 0; i < QUL_STREAM_COUNT; ++i) {
        QulLogStreamHeader *s = (QulLogStreamHeader *)(void *)(raw + offsets[i]);
        volatile uint8_t *vs = (volatile uint8_t *)s;
        for (uint32_t j = 0; j < s_sz; ++j)
            vs[j] = 0u;
        s->magic = QUL_STREAM_MAGIC;
        s->capacity = sizes[i];
    }

    sh = (QulLogStreamHeader *)(void *)(raw + ah->fw_offset);
    fw->arena = ah;
    fw->stream = sh;
    fw->payload = raw + ah->fw_offset + s_sz;
    fw->capacity = sh->capacity;
    qul_fw_barrier();
    return 1;
}

static inline size_t qul_fw_log_write(QulFwLog *fw, const void *data, size_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    uint64_t wp;
    uint32_t cap;
    size_t keep;
    size_t skip = 0u;

    if (!fw || !fw->stream || !fw->payload || !src || len == 0u)
        return 0u;

    cap = fw->capacity;
    if (!cap) return 0u;

    keep = len;
    if (keep > cap) {
        skip = keep - cap;
        keep = cap;
        fw->stream->dropped_bytes += skip;
        fw->stream->overflow_events += 1u;
    }

    wp = fw->stream->write_pos;
    if (wp + keep - fw->stream->read_pos > cap) {
        uint64_t new_rp = wp + keep - cap;
        uint64_t adv = new_rp - fw->stream->read_pos;
        fw->stream->read_pos = new_rp;
        fw->stream->dropped_bytes += adv;
        fw->stream->overflow_events += 1u;
        fw->stream->flags |= QUL_RING_FLAG_WRAPPED;
    }

    for (size_t i = 0; i < keep; ++i)
        fw->payload[(size_t)((wp + i) % cap)] = src[skip + i];

    qul_fw_barrier();
    fw->stream->write_pos = wp + keep;
    qul_fw_barrier();
    return len;
}

static inline size_t qul_fw_log_puts(QulFwLog *fw, const char *s)
{
    return qul_fw_log_write(fw, s, qul_fw_strlen(s));
}

static inline size_t qul_fw_log_u64_dec(QulFwLog *fw, uint64_t val)
{
    char buf[24];
    unsigned n = 0u;
    do {
        buf[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    } while (val);
    for (unsigned i = 0; i < n / 2u; ++i) {
        char tmp = buf[i];
        buf[i] = buf[n - 1u - i];
        buf[n - 1u - i] = tmp;
    }
    return qul_fw_log_write(fw, buf, n);
}

static inline size_t qul_fw_log_u64_hex(QulFwLog *fw, uint64_t val, int prefix)
{
    static const char hex[] = "0123456789abcdef";
    char buf[20];
    unsigned pos = 0u;
    if (prefix) {
        buf[pos++] = '0';
        buf[pos++] = 'x';
    }
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        unsigned nib = (unsigned)((val >> shift) & 0xfu);
        if (nib || started || shift == 0) {
            started = 1;
            buf[pos++] = hex[nib];
        }
    }
    return qul_fw_log_write(fw, buf, pos);
}

static inline size_t qul_fw_log_line(QulFwLog *fw, uint64_t ms, const char *msg)
{
    size_t total = 0u;
    total += qul_fw_log_puts(fw, "[FW +");
    total += qul_fw_log_u64_dec(fw, ms);
    total += qul_fw_log_puts(fw, "ms] ");
    total += qul_fw_log_puts(fw, msg);
    total += qul_fw_log_puts(fw, "\n");
    return total;
}

#ifdef __cplusplus
}
#endif

#endif /* QUL_FW_LOG_H */
