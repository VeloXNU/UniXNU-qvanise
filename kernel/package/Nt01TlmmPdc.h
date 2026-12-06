// SPDX-License-Identifier: BSD-2-Clause-Patent
// Centralized SM8650 (qvanise / NT01) TLMM Summary IRQ (INTID 240) and PDC + APSS_GIC_SPI_CFG interface.
#ifndef NT01_TLMM_PDC_H
#define NT01_TLMM_PDC_H

#include "Nt01TlmmPdcCore.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nt01_pdc_attach_info {
    uint32_t pdc_pin;
    int32_t gic_spi;
    uint32_t intid;
    uint32_t pdc_ver;
    uint32_t pdc_cfg;
    uint32_t spi_cfg_before;
    uint32_t spi_cfg_after;
    uint32_t gic_readback;
    uint64_t gic_router;
};

// [0] stage (0 uninit, 1 mapped, 2 ready, negative error), [1] summary irqs, [2] pin dispatches,
// [3] spurious, [4] orphan clears, [5] quarantined, [6] pdc attachments, [7] registered mask count,
// [8] stress done/pass (0/1/-err), [9] stress total pin irqs, [10] stress max_us, [11] quarantine test ok
extern volatile uint32_t nt01_tlmm_stats[12];

void nt01_tlmm_pdc_probe(void);
int nt01_tlmm_init(void);

int nt01_tlmm_read_in(uint32_t gpio, uint32_t *out_level);
int nt01_tlmm_read_cfg(uint32_t gpio, uint32_t *out_cfg, uint32_t *out_intr_cfg, uint32_t *out_intr_st);
int nt01_tlmm_config_input(uint32_t gpio, uint32_t pull);

int nt01_tlmm_register_irq(uint32_t gpio, uint32_t trig, uint32_t flags, nt01_tlmm_irq_cb cb, void *ctx);
int nt01_tlmm_set_irq_enabled(uint32_t gpio, int enable);
int nt01_tlmm_set_irq_trigger(uint32_t gpio, uint32_t trig, int enable);
int nt01_tlmm_unregister_irq(uint32_t gpio);

int nt01_pdc_configure_and_attach(
    uint32_t pdc_pin,
    uint32_t pdc_type,
    void (*handler)(void *),
    void *ctx,
    struct nt01_pdc_attach_info *info);
int nt01_pdc_set_enabled(uint32_t pdc_pin, int enable);

#ifdef __cplusplus
}
#endif

#endif
