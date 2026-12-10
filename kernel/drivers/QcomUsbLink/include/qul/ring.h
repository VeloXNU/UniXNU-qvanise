/* SPDX-License-Identifier: MIT */
#ifndef QUL_RING_H
#define QUL_RING_H

#if defined(QUL_USE_EDK2_TYPES)
#include <Uefi.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef UINTN  size_t;
#ifndef UINT32_C
#define UINT32_C(x) ((UINT32)(x##U))
#endif
#ifndef UINT64_C
#define UINT64_C(x) ((UINT64)(x##ULL))
#endif
#else
#include <stddef.h>
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define QUL_ARENA_MAGIC   UINT32_C(0x524c5551) /* "QULR" LE */
#define QUL_ARENA_VERSION UINT32_C(1)
#define QUL_STREAM_MAGIC  UINT32_C(0x534c5551) /* "QULS" LE */

#define QUL_STREAM_FW   0u
#define QUL_STREAM_KERN 1u
#define QUL_STREAM_IOS  2u
#define QUL_STREAM_COUNT 3u

#define QUL_RING_FLAG_WRAPPED 0x00000001u

/*
 * Cache-line aligned ring stream header living inside shared/reserved DRAM.
 * write_pos and read_pos are monotonic byte counters (modulo capacity for index).
 */
typedef struct QulLogStreamHeader {
    uint32_t magic;
    uint32_t capacity;
    volatile uint64_t write_pos;
    volatile uint64_t read_pos;
    volatile uint64_t dropped_bytes;
    volatile uint64_t overflow_events;
    volatile uint32_t flags;
    volatile uint32_t lock;
    uint8_t reserved[24];
} QulLogStreamHeader;

typedef struct QulSharedArenaHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t boot_tag;
    uint32_t arena_bytes;
    uint32_t fw_exported;
    uint32_t fw_offset;
    uint32_t fw_size;
    uint32_t kern_offset;
    uint32_t kern_size;
    uint32_t ios_offset;
    uint32_t ios_size;
    uint8_t reserved[20];
} QulSharedArenaHeader;

typedef struct QulRingStats {
    uint64_t capacity;
    uint64_t write_pos;
    uint64_t read_pos;
    uint64_t available;
    uint64_t dropped_bytes;
    uint64_t overflow_events;
    uint32_t flags;
} QulRingStats;

typedef struct QulArena {
    QulSharedArenaHeader *hdr;
    QulLogStreamHeader *streams[QUL_STREAM_COUNT];
    uint8_t *payloads[QUL_STREAM_COUNT];
} QulArena;

int qul_arena_init(QulArena *arena, void *base, uint32_t arena_bytes,
                   uint64_t boot_tag, uint32_t fw_size,
                   uint32_t kern_size, uint32_t ios_size);

int qul_arena_attach(QulArena *arena, void *base, uint32_t arena_bytes);

size_t qul_ring_write_atomic(QulLogStreamHeader *hdr, uint8_t *buf,
                             const void *data, size_t len);

size_t qul_ring_available(const QulLogStreamHeader *hdr);

size_t qul_ring_read(QulLogStreamHeader *hdr, const uint8_t *buf,
                     void *out, size_t max_len);

size_t qul_ring_peek_slice(const QulLogStreamHeader *hdr, const uint8_t *buf,
                           const uint8_t **ptr_out, size_t max_len);

void qul_ring_consume(QulLogStreamHeader *hdr, size_t len);

void qul_ring_stats(const QulLogStreamHeader *hdr, QulRingStats *out);

#ifdef __cplusplus
}
#endif

#endif /* QUL_RING_H */
