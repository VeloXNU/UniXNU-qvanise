/* SPDX-License-Identifier: MIT */
#include "qul_lz4.h"
#include "qul/protocol.h"

#define LZ4_MIN_MATCH     4u
#define LZ4_LAST_LITERALS 5u
#define LZ4_MF_LIMIT      12u
#define LZ4_MAX_OFFSET    65535u
#define LZ4_HASH_SHIFT    10u

static inline uint32_t lz4_read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t lz4_hash(uint32_t seq)
{
    return (seq * UINT32_C(2654435761)) >> (32u - LZ4_HASH_SHIFT);
}

static inline int lz4_write_len(uint8_t **op, uint8_t *oend, size_t len)
{
    while (len >= 255u) {
        if (*op >= oend) return 0;
        *(*op)++ = 255u;
        len -= 255u;
    }
    if (*op >= oend) return 0;
    *(*op)++ = (uint8_t)len;
    return 1;
}

size_t qul_lz4_compress(const void *src_void, size_t src_len,
                        void *dst_void, size_t dst_cap,
                        struct qul_lz4_scratch *scratch)
{
    const uint8_t *src = (const uint8_t *)src_void;
    uint8_t *dst = (uint8_t *)dst_void;
    struct qul_lz4_scratch local_scratch;
    struct qul_lz4_scratch *sc = scratch ? scratch : &local_scratch;

    if (!dst || dst_cap == 0u) return 0u;
    if (src_len == 0u) {
        dst[0] = 0u;
        return 1u;
    }
    if (!src) return 0u;

    for (size_t i = 0; i < QUL_LZ4_HASH_ENTRIES; ++i)
        sc->hash_table[i] = 0u;

    uint8_t *op = dst;
    uint8_t *oend = dst + dst_cap;
    size_t ip = 0u;
    size_t anchor = 0u;

    if (src_len >= LZ4_MF_LIMIT + 1u) {
        size_t limit = src_len - LZ4_MF_LIMIT;
        ip = 1u;
        while (ip <= limit) {
            uint32_t seq = lz4_read32(src + ip);
            uint32_t h = lz4_hash(seq);
            size_t ref = sc->hash_table[h];
            sc->hash_table[h] = (uint32_t)ip;

            if (ref < ip && (ip - ref) <= LZ4_MAX_OFFSET &&
                lz4_read32(src + ref) == seq) {
                /* Compute match length up to src_len - LZ4_LAST_LITERALS */
                size_t match_limit = src_len - LZ4_LAST_LITERALS;
                size_t lit_len = ip - anchor;
                size_t mlen = LZ4_MIN_MATCH;
                while (ip + mlen < match_limit &&
                       src[ref + mlen] == src[ip + mlen]) {
                    ++mlen;
                }

                if (op >= oend) return 0u;
                uint8_t *token = op++;
                size_t extra_m = mlen - LZ4_MIN_MATCH;
                uint8_t tok_lit = (uint8_t)(lit_len >= 15u ? 15u : lit_len);
                uint8_t tok_m   = (uint8_t)(extra_m >= 15u ? 15u : extra_m);
                *token = (uint8_t)((tok_lit << 4) | tok_m);

                if (lit_len >= 15u) {
                    if (!lz4_write_len(&op, oend, lit_len - 15u)) return 0u;
                }
                if ((size_t)(oend - op) < lit_len + 2u) return 0u;
                for (size_t i = 0; i < lit_len; ++i)
                    op[i] = src[anchor + i];
                op += lit_len;

                uint16_t offset = (uint16_t)(ip - ref);
                op[0] = (uint8_t)(offset & 0xffu);
                op[1] = (uint8_t)(offset >> 8);
                op += 2u;

                if (extra_m >= 15u) {
                    if (!lz4_write_len(&op, oend, extra_m - 15u)) return 0u;
                }

                ip += mlen;
                anchor = ip;
                if (ip <= limit && ip >= 2u) {
                    uint32_t prev_seq = lz4_read32(src + ip - 2u);
                    sc->hash_table[lz4_hash(prev_seq)] = (uint32_t)(ip - 2u);
                }
                continue;
            }
            ++ip;
        }
    }

    /* Emit remaining last literals */
    {
        size_t last_lit = src_len - anchor;
        if (op >= oend) return 0u;
        uint8_t *token = op++;
        *token = (uint8_t)((last_lit >= 15u ? 15u : last_lit) << 4);
        if (last_lit >= 15u) {
            if (!lz4_write_len(&op, oend, last_lit - 15u)) return 0u;
        }
        if ((size_t)(oend - op) < last_lit) return 0u;
        for (size_t i = 0; i < last_lit; ++i)
            op[i] = src[anchor + i];
        op += last_lit;
    }

    return (size_t)(op - dst);
}

size_t qul_lz4_decompress(const void *src_void, size_t src_len,
                          void *dst_void, size_t dst_cap)
{
    const uint8_t *ip = (const uint8_t *)src_void;
    const uint8_t *iend = ip + src_len;
    uint8_t *op = (uint8_t *)dst_void;
    uint8_t *ostart = op;
    uint8_t *oend = op + dst_cap;

    if (!ip || !op || src_len == 0u) return 0u;

    while (ip < iend) {
        uint8_t token = *ip++;
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15u) {
            uint8_t b;
            do {
                if (ip >= iend) return 0u;
                b = *ip++;
                lit_len += b;
            } while (b == 255u);
        }

        if ((size_t)(iend - ip) < lit_len || (size_t)(oend - op) < lit_len)
            return 0u;
        for (size_t i = 0; i < lit_len; ++i)
            op[i] = ip[i];
        ip += lit_len;
        op += lit_len;

        if (ip == iend)
            break;

        if ((size_t)(iend - ip) < 2u) return 0u;
        size_t offset = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2u;
        if (offset == 0u || offset > (size_t)(op - ostart))
            return 0u;

        size_t match_len = (size_t)(token & 0x0fu) + LZ4_MIN_MATCH;
        if ((token & 0x0fu) == 15u) {
            uint8_t b;
            do {
                if (ip >= iend) return 0u;
                b = *ip++;
                match_len += b;
            } while (b == 255u);
        }

        if ((size_t)(oend - op) < match_len)
            return 0u;

        /* Byte-by-byte copy handles overlapping matches (RLE-like runs) safely. */
        const uint8_t *match = op - offset;
        for (size_t i = 0; i < match_len; ++i)
            op[i] = match[i];
        op += match_len;
    }

    return (size_t)(op - ostart);
}
