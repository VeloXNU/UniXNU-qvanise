// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8650 (qvanise / NT01) TLMM + PDC + APSS_GIC_SPI_CFG + NT01_SLEEP contracts.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NT01_SLEEP 1
#include "../Nt01TlmmPdcCore.h"
#include "../ShengSleep.h"

struct sim_tlmm {
    uint32_t cfg[NT01_TLMM_GPIO_COUNT];
    uint32_t io[NT01_TLMM_GPIO_COUNT];
    uint32_t intr_cfg[NT01_TLMM_GPIO_COUNT];
    uint32_t intr_status[NT01_TLMM_GPIO_COUNT];
    uint32_t stuck_status_gpio;
};

static uint32_t sim_rd(void *ctx, uint32_t gpio, uint32_t off)
{
    struct sim_tlmm *sim = (struct sim_tlmm *)ctx;
    assert(nt01_tlmm_pin_usable(gpio));
    switch (off) {
    case NT01_TLMM_REG_CFG: return sim->cfg[gpio];
    case NT01_TLMM_REG_IO: return sim->io[gpio];
    case NT01_TLMM_REG_INTR_CFG: return sim->intr_cfg[gpio];
    case NT01_TLMM_REG_INTR_STATUS: return sim->intr_status[gpio];
    default: abort();
    }
}

static void sim_wr(void *ctx, uint32_t gpio, uint32_t off, uint32_t val)
{
    struct sim_tlmm *sim = (struct sim_tlmm *)ctx;
    assert(nt01_tlmm_pin_usable(gpio));
    switch (off) {
    case NT01_TLMM_REG_CFG: sim->cfg[gpio] = val; break;
    case NT01_TLMM_REG_IO: sim->io[gpio] = val; break;
    case NT01_TLMM_REG_INTR_CFG: sim->intr_cfg[gpio] = val; break;
    case NT01_TLMM_REG_INTR_STATUS:
        if (gpio == sim->stuck_status_gpio && sim->stuck_status_gpio != 0 && (sim->intr_cfg[gpio] & NT01_TLMM_INTR_ENABLE)) {
            sim->intr_status[gpio] = 1u;
        } else {
            sim->intr_status[gpio] = val & 1u;
        }
        break;
    default: abort();
    }
}

static const struct nt01_tlmm_mmio kSimOps = {sim_rd, sim_wr};

struct pin_counter {
    uint32_t expected_gpio;
    uint32_t hits;
    uint32_t ack_on_hit;
    struct sim_tlmm *sim;
};

static void test_cb(uint32_t gpio, void *ctx)
{
    struct pin_counter *c = (struct pin_counter *)ctx;
    assert(gpio == c->expected_gpio);
    c->hits++;
    if (c->ack_on_hit && c->sim) {
        c->sim->intr_status[gpio] = 0u;
    }
}

static void test_reserved_and_bitfields(void)
{
    assert(nt01_tlmm_pin_usable(0));
    assert(nt01_tlmm_pin_usable(39));
    for (uint32_t g = 40; g <= 43; ++g) {
        assert(!nt01_tlmm_pin_usable(g));
    }
    assert(nt01_tlmm_pin_usable(44));
    assert(nt01_tlmm_pin_usable(209));
    assert(!nt01_tlmm_pin_usable(210));

    // Preserve WAKEUP_PRESENT / WAKEUP_EN while setting SM8650 TARGET=3<<8 and trigger fields.
    const uint32_t base = NT01_TLMM_INTR_WAKEUP_PRESENT | NT01_TLMM_INTR_WAKEUP_EN | (7u << 8);
    const uint32_t fall = nt01_tlmm_build_intr_cfg(base, NT01_TLMM_TRIG_FALLING, 1, 1, 1);
    assert((fall & NT01_TLMM_INTR_WAKEUP_PRESENT) != 0);
    assert((fall & NT01_TLMM_INTR_WAKEUP_EN) != 0);
    assert(((fall & NT01_TLMM_INTR_TARGET_MASK) >> NT01_TLMM_INTR_TARGET_SHIFT) == 3u);
    assert((fall & NT01_TLMM_INTR_ENABLE) != 0);
    assert((fall & NT01_TLMM_INTR_RAW_STATUS) != 0);
    assert(((fall & NT01_TLMM_INTR_DETECT_MASK) >> NT01_TLMM_INTR_DETECT_SHIFT) == 2u);
    assert((fall & NT01_TLMM_INTR_POLARITY) == 0);

    const uint32_t both = nt01_tlmm_build_intr_cfg(base, NT01_TLMM_TRIG_BOTH_EDGES, 1, 1, 1);
    assert(((both & NT01_TLMM_INTR_DETECT_MASK) >> NT01_TLMM_INTR_DETECT_SHIFT) == 3u);
    assert((both & NT01_TLMM_INTR_POLARITY) != 0);

    const uint32_t lvl_hi = nt01_tlmm_build_intr_cfg(0u, NT01_TLMM_TRIG_LEVEL_HIGH, 1, 1, 1);
    assert(((lvl_hi & NT01_TLMM_INTR_DETECT_MASK) >> NT01_TLMM_INTR_DETECT_SHIFT) == 0u);
    assert((lvl_hi & NT01_TLMM_INTR_POLARITY) != 0);
    assert((lvl_hi & NT01_TLMM_INTR_ENABLE) != 0);

    const uint32_t lvl_lo = nt01_tlmm_build_intr_cfg(0xffffffffu, NT01_TLMM_TRIG_LEVEL_LOW, 0, 1, 1);
    assert(((lvl_lo & NT01_TLMM_INTR_DETECT_MASK) >> NT01_TLMM_INTR_DETECT_SHIFT) == 0u);
    assert((lvl_lo & NT01_TLMM_INTR_POLARITY) == 0);
    assert((lvl_lo & NT01_TLMM_INTR_ENABLE) == 0);
    assert(((lvl_lo & NT01_TLMM_INTR_TARGET_MASK) >> NT01_TLMM_INTR_TARGET_SHIFT) == 3u);
}

static void test_pdc_ranges(void)
{
    assert(nt01_pdc_pin_to_gic_spi(0) == 480);
    assert(nt01_pdc_pin_to_gic_spi(NT01_PDC_PIN_SPMI) == 481);
    assert(nt01_pdc_pin_to_gic_spi(NT01_PDC_PIN_TOUCH) == 566);
    assert(nt01_pdc_pin_to_gic_spi(93) == 573);
    assert(nt01_pdc_pin_to_gic_spi(94) == 609);
    assert(nt01_pdc_pin_to_gic_spi(108) == 623);
    assert(nt01_pdc_pin_to_gic_spi(110) == 625);
    assert(nt01_pdc_pin_to_gic_spi(124) == 639);
    assert(nt01_pdc_pin_to_gic_spi(125) == 63);
    assert(nt01_pdc_pin_to_gic_spi(126) == 716);
    assert(nt01_pdc_pin_to_gic_spi(137) == 727);
    assert(nt01_pdc_pin_to_gic_spi(138) == 251);
    assert(nt01_pdc_pin_to_gic_spi(142) == 255);
    assert(nt01_pdc_pin_to_gic_spi(143) == 244);
    assert(nt01_pdc_pin_to_gic_spi(145) == 246);
    assert(nt01_pdc_pin_to_gic_spi(146) == 247);
    assert(nt01_pdc_pin_to_gic_spi(147) == -1);
    assert(nt01_pdc_pin_to_gic_spi(999) == -1);

    assert(nt01_pdc_is_edge(NT01_PDC_EDGE_RISING) == 1);
    assert(nt01_pdc_is_edge(NT01_PDC_EDGE_FALLING) == 1);
    assert(nt01_pdc_is_edge(NT01_PDC_EDGE_BOTH) == 1);
    assert(nt01_pdc_is_edge(NT01_PDC_LEVEL_HIGH) == 0);
    assert(nt01_pdc_is_edge(NT01_PDC_LEVEL_LOW) == 0);
}

static void test_concurrent_demux_quarantine_and_orphan(void)
{
    struct sim_tlmm sim;
    memset(&sim, 0, sizeof(sim));
    struct nt01_tlmm_dispatch_state st;
    nt01_tlmm_state_init(&st);

    struct pin_counter bt = {NT01_GPIO_BT_UART_RX, 0, 0, &sim};
    struct pin_counter h1 = {NT01_GPIO_HALL1, 0, 0, &sim};
    struct pin_counter h2 = {NT01_GPIO_HALL2, 0, 0, &sim};
    struct pin_counter sl = {NT01_GPIO_SLIDE_MUTE, 0, 0, &sim};

    // Reserved GPIO must be rejected.
    assert(nt01_tlmm_state_set_slot(&st, 40, NT01_TLMM_TRIG_BOTH_EDGES, 0, test_cb, &sl) == -1);

    assert(nt01_tlmm_state_set_slot(&st, NT01_GPIO_BT_UART_RX, NT01_TLMM_TRIG_FALLING, NT01_TLMM_FLAG_AUTO_MASK, test_cb, &bt) == 0);
    assert(nt01_tlmm_state_set_slot(&st, NT01_GPIO_HALL1, NT01_TLMM_TRIG_BOTH_EDGES, 0, test_cb, &h1) == 0);
    assert(nt01_tlmm_state_set_slot(&st, NT01_GPIO_HALL2, NT01_TLMM_TRIG_BOTH_EDGES, 0, test_cb, &h2) == 0);
    assert(nt01_tlmm_state_set_slot(&st, NT01_GPIO_SLIDE_MUTE, NT01_TLMM_TRIG_LEVEL_HIGH, 0, test_cb, &sl) == 0);

    sim.intr_cfg[NT01_GPIO_BT_UART_RX] = nt01_tlmm_build_intr_cfg(0, NT01_TLMM_TRIG_FALLING, 1, 1, 1);
    sim.intr_cfg[NT01_GPIO_HALL1] = nt01_tlmm_build_intr_cfg(0, NT01_TLMM_TRIG_BOTH_EDGES, 1, 1, 1);
    sim.intr_cfg[NT01_GPIO_HALL2] = nt01_tlmm_build_intr_cfg(0, NT01_TLMM_TRIG_BOTH_EDGES, 1, 1, 1);
    sim.intr_cfg[NT01_GPIO_SLIDE_MUTE] = nt01_tlmm_build_intr_cfg(0, NT01_TLMM_TRIG_LEVEL_HIGH, 1, 1, 1);

    // Concurrent batch: BT (auto-mask), HALL1 (edge), HALL2 (edge), SLIDE (level, acked inside finish_level).
    sim.intr_status[NT01_GPIO_BT_UART_RX] = 1;
    sim.intr_status[NT01_GPIO_HALL1] = 1;
    sim.intr_status[NT01_GPIO_HALL2] = 1;
    sim.intr_status[NT01_GPIO_SLIDE_MUTE] = 1;

    const unsigned fired = nt01_tlmm_dispatch(&st, &kSimOps, &sim);
    assert(fired == 4);
    assert(bt.hits == 1 && h1.hits == 1 && h2.hits == 1 && sl.hits == 1);
    // BT had AUTO_MASK: ENABLE must now be cleared in INTR_CFG and status cleared.
    assert((sim.intr_cfg[NT01_GPIO_BT_UART_RX] & NT01_TLMM_INTR_ENABLE) == 0);
    assert(sim.intr_status[NT01_GPIO_BT_UART_RX] == 0);
    // HALL1/HALL2 remain enabled, status cleared.
    assert((sim.intr_cfg[NT01_GPIO_HALL1] & NT01_TLMM_INTR_ENABLE) != 0);
    assert(sim.intr_status[NT01_GPIO_HALL1] == 0);

    // Test storm quarantine on stuck level-triggered SLIDE_MUTE while HALL1 stays healthy!
    st.storm_limit = 8;
    sim.stuck_status_gpio = NT01_GPIO_SLIDE_MUTE;
    sim.intr_status[NT01_GPIO_SLIDE_MUTE] = 1;
    for (unsigned i = 0; i < 7; ++i) {
        assert(nt01_tlmm_dispatch(&st, &kSimOps, &sim) == 1);
    }
    assert(st.slots[NT01_GPIO_SLIDE_MUTE].quarantined == 0);
    assert(sl.hits == 8);
    // 8th consecutive level interrupt hits storm_limit=8 -> quarantined & disabled; meanwhile HALL1 fires normally!
    sim.intr_status[NT01_GPIO_HALL1] = 1;
    const unsigned f2 = nt01_tlmm_dispatch(&st, &kSimOps, &sim);
    assert(f2 == 1);
    sim.stuck_status_gpio = 0;
    assert(h1.hits == 2);
    assert(sl.hits == 8);
    assert(st.slots[NT01_GPIO_SLIDE_MUTE].quarantined == 1);
    assert(st.quarantined_count == 1);
    assert((sim.intr_cfg[NT01_GPIO_SLIDE_MUTE] & NT01_TLMM_INTR_ENABLE) == 0);
    assert((sim.intr_cfg[NT01_GPIO_HALL1] & NT01_TLMM_INTR_ENABLE) != 0);

    // Test orphan pin cleanup after NT01_TLMM_ORPHAN_SCAN_AFTER spurious summary IRQs.
    const uint32_t orphan_gpio = 99u;
    sim.intr_cfg[orphan_gpio] = (3u << NT01_TLMM_INTR_TARGET_SHIFT) | NT01_TLMM_INTR_ENABLE;
    sim.intr_status[orphan_gpio] = 1u;
    for (unsigned i = 0; i < NT01_TLMM_ORPHAN_SCAN_AFTER; ++i) {
        assert(nt01_tlmm_dispatch(&st, &kSimOps, &sim) == 0);
    }
    assert(st.orphan_clears == 1);
    assert(st.last_orphan_gpio == orphan_gpio);
    assert((sim.intr_cfg[orphan_gpio] & NT01_TLMM_INTR_ENABLE) == 0);
    assert(sim.intr_status[orphan_gpio] == 0);

    // Clear slot cleanly.
    assert(nt01_tlmm_state_clear_slot(&st, NT01_GPIO_SLIDE_MUTE) == 0);
    assert(st.slots[NT01_GPIO_SLIDE_MUTE].active == 0);
}

static void test_nt01_sleep_contracts(void)
{
    assert(SHENG_SLEEP_LID_GPIO == 65u);
    assert(SHENG_SLEEP_RESERVED_FIRST == 40u);
    assert(SHENG_SLEEP_RESERVED_COUNT == 4u);
    for (uint32_t g = 40; g < 44; ++g) {
        assert(!sheng_sleep_pin_usable(g));
    }
    assert(sheng_sleep_pin_usable(36));
    assert(sheng_sleep_pin_usable(39));
    assert(sheng_sleep_pin_usable(65));

    uint32_t cfg[SHENG_SLEEP_GPIO_COUNT], out[SHENG_SLEEP_GPIO_COUNT];
    for (uint32_t i = 0; i < SHENG_SLEEP_GPIO_COUNT; ++i) {
        cfg[i] = (3u << 8) | (1u << 4) | 1u; // SM8650 APSS target = 3 << 8
    }
    cfg[12] = (4u << 8) | 1u; // non-APSS target (e.g. ADSP/modem) stays untouched
    sheng_sleep_tlmm_keep(cfg, out);
    assert((out[65] & SHENG_SLEEP_INTR_ENABLE) == 1u);
    assert((out[66] & SHENG_SLEEP_INTR_ENABLE) == 0u);
    assert((out[12] & SHENG_SLEEP_INTR_ENABLE) == 1u);
}

int main(void)
{
    test_reserved_and_bitfields();
    test_pdc_ranges();
    test_concurrent_demux_quarantine_and_orphan();
    test_nt01_sleep_contracts();
    puts("ALL NT01 TLMM PDC HOST TESTS PASSED");
    return 0;
}
