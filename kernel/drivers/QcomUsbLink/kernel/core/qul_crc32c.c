/* SPDX-License-Identifier: MIT */
#include "qul/protocol.h"

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

static uint32_t crc32c_table[256];
static int crc32c_table_ready = 0;

static void crc32c_init_table(void)
{
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b)
            c = (c & 1u) ? ((c >> 1) ^ UINT32_C(0x82f63b78)) : (c >> 1);
        crc32c_table[i] = c;
    }
    __atomic_store_n(&crc32c_table_ready, 1, __ATOMIC_RELEASE);
}

uint32_t qul_crc32c(uint32_t init, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = ~init;

    if (!p || len == 0u)
        return init;

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    while (len >= 8u && (((uintptr_t)p) & 7u) == 0u) {
        uint64_t v = *(const uint64_t *)(const void *)p;
        crc = __crc32cd(crc, v);
        p += 8u;
        len -= 8u;
    }
    while (len > 0u) {
        crc = __crc32cb(crc, *p++);
        --len;
    }
    return ~crc;
#else
    if (!__atomic_load_n(&crc32c_table_ready, __ATOMIC_ACQUIRE))
        crc32c_init_table();

    while (len--) {
        crc = crc32c_table[(crc ^ *p++) & 0xffu] ^ (crc >> 8);
    }
    return ~crc;
#endif
}
