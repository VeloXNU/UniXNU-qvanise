/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_UFS_DISKBENCH_SPEC_H
#define QCOM_UFS_DISKBENCH_SPEC_H

#include <stdint.h>

#define DISKBENCH_SMALL_COUNT 500U
#define DISKBENCH_SMALL_SYNC_COUNT 100U
#define DISKBENCH_SMALL_BYTES 4096U

#define DISKBENCH_LARGE_BYTES (64ULL * 1024ULL * 1024ULL)
#define DISKBENCH_LARGE_CHUNK (128U * 1024U)

/* Deterministic non-zero fill byte so flash/FS zero-dedup does not skew throughput. */
static inline uint8_t diskbench_pattern_byte(uint32_t file_idx, uint64_t offset)
{
  uint64_t v = (uint64_t)file_idx * 1315423911ULL ^ offset * 2654435761ULL ^ 0x5aA53cC3ULL;
  uint8_t b = (uint8_t)((v ^ (v >> 8) ^ (v >> 16)) & 0xffU);
  return b ? b : 0xa5U;
}

static inline void diskbench_fill_buffer(uint8_t *buf, uint32_t bytes, uint32_t file_idx, uint64_t base_offset)
{
  const uint8_t seed = diskbench_pattern_byte(file_idx, base_offset);
  for (uint32_t i = 0; i < bytes; ++i) {
    buf[i] = (uint8_t)(seed ^ (uint8_t)(i * 131U) ^ (uint8_t)(i >> 8));
  }
  buf[0] = diskbench_pattern_byte(file_idx, base_offset);
}

#endif /* QCOM_UFS_DISKBENCH_SPEC_H */
