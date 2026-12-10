/* SPDX-License-Identifier: MIT */
#include "qul/ring.h"

#ifdef QUL_EXTERNAL_LOCK
static inline int ring_lock_acquire(QulLogStreamHeader *hdr)
{
    (void)hdr;
    return 1;
}

static inline void ring_lock_release(QulLogStreamHeader *hdr)
{
    (void)hdr;
}
#else
static inline int ring_lock_acquire(QulLogStreamHeader *hdr)
{
    uint32_t spins = 65536u;
    while (spins--) {
        if (__atomic_exchange_n(&hdr->lock, 1u, __ATOMIC_ACQUIRE) == 0u)
            return 1;
    }
    return 0;
}

static inline void ring_lock_release(QulLogStreamHeader *hdr)
{
    __atomic_store_n(&hdr->lock, 0u, __ATOMIC_RELEASE);
}
#endif

static void zero_bytes(void *dst, size_t len)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < len; ++i)
        p[i] = 0u;
}

int qul_arena_init(QulArena *arena, void *base, uint32_t arena_bytes,
                   uint64_t boot_tag, uint32_t fw_size,
                   uint32_t kern_size, uint32_t ios_size)
{
    uint32_t h_sz = (uint32_t)sizeof(QulSharedArenaHeader);
    uint32_t s_sz = (uint32_t)sizeof(QulLogStreamHeader);
    uint64_t needed;
    uint8_t *raw;
    QulSharedArenaHeader *ah;

    if (!arena || !base || fw_size < 1024u || kern_size < 1024u || ios_size < 1024u)
        return 0;

    needed = (uint64_t)h_sz + 3ull * s_sz + fw_size + kern_size + ios_size;
    if (needed > arena_bytes)
        return 0;

    raw = (uint8_t *)base;
    zero_bytes(raw, h_sz);

    ah = (QulSharedArenaHeader *)(void *)raw;
    ah->magic = QUL_ARENA_MAGIC;
    ah->version = QUL_ARENA_VERSION;
    ah->boot_tag = boot_tag;
    ah->arena_bytes = arena_bytes;
    ah->fw_exported = 0u;
    ah->fw_offset = h_sz;
    ah->fw_size = fw_size;
    ah->kern_offset = ah->fw_offset + s_sz + fw_size;
    ah->kern_size = kern_size;
    ah->ios_offset = ah->kern_offset + s_sz + kern_size;
    ah->ios_size = ios_size;

    uint32_t offsets[QUL_STREAM_COUNT] = {ah->fw_offset, ah->kern_offset, ah->ios_offset};
    uint32_t sizes[QUL_STREAM_COUNT]   = {ah->fw_size, ah->kern_size, ah->ios_size};

    arena->hdr = ah;
    for (uint32_t i = 0; i < QUL_STREAM_COUNT; ++i) {
        QulLogStreamHeader *sh = (QulLogStreamHeader *)(void *)(raw + offsets[i]);
        zero_bytes(sh, s_sz);
        sh->magic = QUL_STREAM_MAGIC;
        sh->capacity = sizes[i];
        arena->streams[i] = sh;
        arena->payloads[i] = raw + offsets[i] + s_sz;
    }
    return 1;
}

int qul_arena_attach(QulArena *arena, void *base, uint32_t arena_bytes)
{
    uint8_t *raw = (uint8_t *)base;
    QulSharedArenaHeader *ah;
    uint32_t s_sz = (uint32_t)sizeof(QulLogStreamHeader);

    if (!arena || !base || arena_bytes < sizeof(QulSharedArenaHeader))
        return 0;

    ah = (QulSharedArenaHeader *)(void *)raw;
    if (ah->magic != QUL_ARENA_MAGIC || ah->version != QUL_ARENA_VERSION ||
        ah->arena_bytes > arena_bytes)
        return 0;

    uint32_t offsets[QUL_STREAM_COUNT] = {ah->fw_offset, ah->kern_offset, ah->ios_offset};
    uint32_t sizes[QUL_STREAM_COUNT]   = {ah->fw_size, ah->kern_size, ah->ios_size};

    arena->hdr = ah;
    for (uint32_t i = 0; i < QUL_STREAM_COUNT; ++i) {
        if ((uint64_t)offsets[i] + s_sz + sizes[i] > ah->arena_bytes || sizes[i] < 1024u)
            return 0;
        QulLogStreamHeader *sh = (QulLogStreamHeader *)(void *)(raw + offsets[i]);
        if (sh->magic != QUL_STREAM_MAGIC || sh->capacity != sizes[i])
            return 0;
        arena->streams[i] = sh;
        arena->payloads[i] = raw + offsets[i] + s_sz;
    }
    return 1;
}

size_t qul_ring_write_atomic(QulLogStreamHeader *hdr, uint8_t *buf,
                             const void *data, size_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    if (!hdr || !buf || !src || len == 0u || hdr->magic != QUL_STREAM_MAGIC)
        return 0u;

    uint32_t cap = hdr->capacity;
    if (!cap) return 0u;

    if (!ring_lock_acquire(hdr))
        return 0u;

    size_t keep = len;
    size_t skip = 0u;
    if (keep > cap) {
        skip = keep - cap;
        keep = cap;
        hdr->dropped_bytes += skip;
        hdr->overflow_events += 1u;
        hdr->flags |= QUL_RING_FLAG_WRAPPED;
    }

    uint64_t wp = __atomic_load_n(&hdr->write_pos, __ATOMIC_RELAXED);
    uint64_t rp = __atomic_load_n(&hdr->read_pos, __ATOMIC_ACQUIRE);

    if (wp + keep - rp > cap) {
        uint64_t new_rp = wp + keep - cap;
        uint64_t adv = new_rp - rp;
        __atomic_store_n(&hdr->read_pos, new_rp, __ATOMIC_RELEASE);
        hdr->dropped_bytes += adv;
        hdr->overflow_events += 1u;
        hdr->flags |= QUL_RING_FLAG_WRAPPED;
    }

    size_t start = (size_t)(wp % cap);
    size_t first = cap - start;
    if (first > keep) first = keep;

    for (size_t i = 0; i < first; ++i)
        buf[start + i] = src[skip + i];
    for (size_t i = first; i < keep; ++i)
        buf[i - first] = src[skip + i];

    __atomic_store_n(&hdr->write_pos, wp + keep, __ATOMIC_RELEASE);
    ring_lock_release(hdr);
    return len;
}

size_t qul_ring_available(const QulLogStreamHeader *hdr)
{
    if (!hdr || hdr->magic != QUL_STREAM_MAGIC)
        return 0u;
    uint64_t wp = __atomic_load_n(&hdr->write_pos, __ATOMIC_ACQUIRE);
    uint64_t rp = __atomic_load_n(&hdr->read_pos, __ATOMIC_ACQUIRE);
    if (wp <= rp) return 0u;
    uint64_t avail = wp - rp;
    if (avail > hdr->capacity)
        avail = hdr->capacity;
    return (size_t)avail;
}

size_t qul_ring_peek_slice(const QulLogStreamHeader *hdr, const uint8_t *buf,
                           const uint8_t **ptr_out, size_t max_len)
{
    if (!hdr || !buf || !ptr_out || hdr->magic != QUL_STREAM_MAGIC || !hdr->capacity)
        return 0u;

    uint64_t wp = __atomic_load_n(&hdr->write_pos, __ATOMIC_ACQUIRE);
    uint64_t rp = __atomic_load_n(&hdr->read_pos, __ATOMIC_ACQUIRE);
    if (wp <= rp) return 0u;

    uint64_t avail = wp - rp;
    if (avail > hdr->capacity) {
        rp = wp - hdr->capacity;
        avail = hdr->capacity;
    }

    size_t idx = (size_t)(rp % hdr->capacity);
    size_t contiguous = (size_t)(hdr->capacity - idx);
    if (contiguous > avail) contiguous = (size_t)avail;
    if (max_len && contiguous > max_len) contiguous = max_len;

    *ptr_out = buf + idx;
    return contiguous;
}

void qul_ring_consume(QulLogStreamHeader *hdr, size_t len)
{
    if (!hdr || !len || hdr->magic != QUL_STREAM_MAGIC)
        return;
    if (!ring_lock_acquire(hdr))
        return;
    uint64_t wp = __atomic_load_n(&hdr->write_pos, __ATOMIC_RELAXED);
    uint64_t rp = __atomic_load_n(&hdr->read_pos, __ATOMIC_RELAXED);
    if (wp > rp) {
        uint64_t avail = wp - rp;
        uint64_t adv = len < avail ? len : avail;
        __atomic_store_n(&hdr->read_pos, rp + adv, __ATOMIC_RELEASE);
    }
    ring_lock_release(hdr);
}

size_t qul_ring_read(QulLogStreamHeader *hdr, const uint8_t *buf,
                     void *out, size_t max_len)
{
    uint8_t *dst = (uint8_t *)out;
    size_t total = 0u;

    if (!hdr || !buf || !dst || !max_len)
        return 0u;

    if (!ring_lock_acquire(hdr))
        return 0u;
    uint64_t wp = __atomic_load_n(&hdr->write_pos, __ATOMIC_RELAXED);
    uint64_t rp = __atomic_load_n(&hdr->read_pos, __ATOMIC_RELAXED);
    if (wp > rp) {
        uint64_t avail = wp - rp;
        if (avail > hdr->capacity) {
            rp = wp - hdr->capacity;
            avail = hdr->capacity;
        }
        size_t take = avail < max_len ? (size_t)avail : max_len;
        size_t cap = hdr->capacity;
        for (size_t i = 0; i < take; ++i)
            dst[i] = buf[(size_t)((rp + i) % cap)];
        __atomic_store_n(&hdr->read_pos, rp + take, __ATOMIC_RELEASE);
        total = take;
    }
    ring_lock_release(hdr);
    return total;
}

void qul_ring_stats(const QulLogStreamHeader *hdr, QulRingStats *out)
{
    if (!hdr || !out) return;
    out->capacity = hdr->capacity;
    out->write_pos = __atomic_load_n(&hdr->write_pos, __ATOMIC_ACQUIRE);
    out->read_pos = __atomic_load_n(&hdr->read_pos, __ATOMIC_ACQUIRE);
    out->available = qul_ring_available(hdr);
    out->dropped_bytes = hdr->dropped_bytes;
    out->overflow_events = hdr->overflow_events;
    out->flags = hdr->flags;
}
