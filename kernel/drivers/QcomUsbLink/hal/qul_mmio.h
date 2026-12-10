/* SPDX-License-Identifier: MIT */
#ifndef QUL_MMIO_H
#define QUL_MMIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Platform abstraction callbacks supplied by XNU, UEFI, or host unit-test mocks.
 * Addresses passed to read32/write32 are physical MMIO addresses.
 */
struct qul_platform_ops {
    void *cookie;
    uint32_t (*read32)(void *cookie, uint64_t phys_addr);
    void (*write32)(void *cookie, uint64_t phys_addr, uint32_t value);
    int (*spmi_read8)(void *cookie, uint8_t sid, uint16_t periph_addr, uint8_t *val_out);
    int (*spmi_write8)(void *cookie, uint8_t sid, uint16_t periph_addr, uint8_t val);
    int (*rpmh_vote_rail)(void *cookie, const char *rail_name, uint32_t mv);
    int (*rpmh_vote_xo)(void *cookie, uint32_t level);
    int (*smmu_map_wb_ish)(void *cookie, uint64_t smmu_base, uint32_t sid);
    void (*delay_us)(void *cookie, uint32_t us);
    void (*barrier)(void *cookie);
};

#ifdef __cplusplus
}
#endif

#endif /* QUL_MMIO_H */
