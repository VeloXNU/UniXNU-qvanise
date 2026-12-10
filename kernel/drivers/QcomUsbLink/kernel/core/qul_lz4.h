/* SPDX-License-Identifier: MIT */
#ifndef QUL_LZ4_H
#define QUL_LZ4_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QUL_LZ4_HASH_ENTRIES 1024u

struct qul_lz4_scratch {
    uint32_t hash_table[QUL_LZ4_HASH_ENTRIES];
};

static inline size_t qul_lz4_compress_bound(size_t src_len)
{
    return src_len + (src_len / 255u) + 16u;
}

/*
 * Standard LZ4 block format compressor (zero dynamic allocation).
 * Returns compressed size, or 0 if output does not fit in dst_cap.
 */
size_t qul_lz4_compress(const void *src, size_t src_len,
                        void *dst, size_t dst_cap,
                        struct qul_lz4_scratch *scratch);

/*
 * Standard LZ4 block format decompressor.
 * Returns decompressed size, or 0 on malformed/truncated input or insufficient dst_cap.
 */
size_t qul_lz4_decompress(const void *src, size_t src_len,
                          void *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif /* QUL_LZ4_H */
