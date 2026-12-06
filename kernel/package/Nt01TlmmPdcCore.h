// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11 SM8650 (qvanise / NT01 / pineapple) TLMM + PDC register geometry,
// qcom,pdc-ranges SPI mapper, and Summary IRQ (INTID 240) demux/quarantine state machine.
// Zero IOKit/XNU dependencies so host tests (ASan/UBSan) exercise the exact same code.
#ifndef NT01_TLMM_PDC_CORE_H
#define NT01_TLMM_PDC_CORE_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- NT01 active.dts / pinctrl-pineapple.ko / qcom-pdc.ko hardware facts ----
#define NT01_TLMM_BASE              0x0f100000ULL
#define NT01_TLMM_GPIO_STRIDE       0x1000u
#define NT01_TLMM_GPIO_COUNT        210u
#define NT01_TLMM_MAP_SIZE          ((uint64_t)NT01_TLMM_GPIO_COUNT * NT01_TLMM_GPIO_STRIDE)
// active.dts pinctrl@f000000: qcom,gpios-reserved = <0x28 0x29 0x2a 0x2b> (40..43)
#define NT01_TLMM_RESERVED_FIRST    40u
#define NT01_TLMM_RESERVED_COUNT    4u

#define NT01_TLMM_REG_CFG           0x0u
#define NT01_TLMM_REG_IO            0x4u
#define NT01_TLMM_REG_INTR_CFG      0x8u
#define NT01_TLMM_REG_INTR_STATUS   0xcu

// pinctrl-pineapple.ko pineapple_groups[] (+0x40 = 0x024198e8) & active.dts:
// bit 0 ENABLE, bit 1 POLARITY, bits 3:2 DETECT, bit 4 RAW_STATUS,
// bit 6 WAKEUP_PRESENT, bit 7 WAKEUP_EN, bits 10:8 INTR_TARGET (3 = APSS/KPSS).
#define NT01_TLMM_INTR_ENABLE           (1u << 0)
#define NT01_TLMM_INTR_POLARITY         (1u << 1)
#define NT01_TLMM_INTR_DETECT_SHIFT     2u
#define NT01_TLMM_INTR_DETECT_MASK      (3u << NT01_TLMM_INTR_DETECT_SHIFT)
#define NT01_TLMM_INTR_RAW_STATUS       (1u << 4)
#define NT01_TLMM_INTR_WAKEUP_PRESENT   (1u << 6)
#define NT01_TLMM_INTR_WAKEUP_EN        (1u << 7)
#define NT01_TLMM_INTR_TARGET_SHIFT     8u
#define NT01_TLMM_INTR_TARGET_MASK      (7u << NT01_TLMM_INTR_TARGET_SHIFT)
#define NT01_TLMM_INTR_TARGET_APSS      3u

#define NT01_TLMM_CFG_PULL_MASK         3u
#define NT01_TLMM_CFG_FUNC_MASK         (15u << 2)
#define NT01_TLMM_CFG_OE                (1u << 9)
#define NT01_TLMM_IO_IN_BIT             (1u << 0)
#define NT01_TLMM_IO_OUT_BIT            (1u << 1)

// active.dts pinctrl@f000000: interrupts = <0x00 0xd0 0x04> -> SPI 208 -> INTID 240.
#define NT01_TLMM_SUMMARY_SPI           208u
#define NT01_TLMM_SUMMARY_INTID         (32u + NT01_TLMM_SUMMARY_SPI)

// active.dts interrupt-controller@b220000
#define NT01_PDC_BASE                   0x0b220000ULL
#define NT01_PDC_SIZE                   0x10000ULL
#define NT01_PDC_VERSION_OFF            0x1000u
#define NT01_PDC_ENABLE_BANK_OFF(pin)   (0x10u + 4u * ((uint32_t)(pin) / 32u))
#define NT01_PDC_IRQ_CFG_OFF(pin)       (0x110u + 4u * (uint32_t)(pin))
#define NT01_PDC_CFG_ENABLE             (1u << 3)
#define NT01_PDC_MAX_PINS               147u

// qcom-pdc.c enum pdc_irq_config_bits
#define NT01_PDC_LEVEL_LOW              0u
#define NT01_PDC_EDGE_FALLING           2u
#define NT01_PDC_LEVEL_HIGH             4u
#define NT01_PDC_EDGE_RISING            6u
#define NT01_PDC_EDGE_BOTH              7u

// active.dts interrupt-controller@b220000 reg[1]: 0x174000f0 size 0x64 (APSS GIC SPI CFG)
#define NT01_APSS_SPI_CFG_BASE          0x17400000ULL
#define NT01_APSS_SPI_CFG_SIZE          0x1000ULL
#define NT01_APSS_SPI_CFG_OFF           0x0f0u
#define NT01_APSS_SPI_CFG_REG(spi)      (NT01_APSS_SPI_CFG_OFF + 4u * ((uint32_t)(spi) / 32u))
#define NT01_APSS_SPI_CFG_BIT(spi)      (1u << ((uint32_t)(spi) % 32u))

// NT01 board GPIO assignments (active.dts)
#define NT01_GPIO_BT_UART_RX            27u
#define NT01_GPIO_HALL1                 65u
#define NT01_GPIO_HALL2                 68u
#define NT01_GPIO_TOUCH_IRQ             162u
#define NT01_GPIO_SLIDE_MUTE            182u

#define NT01_PDC_PIN_SPMI               1u
#define NT01_PDC_PIN_TOUCH              86u

#define NT01_TLMM_STORM_LIMIT           2048u
#define NT01_TLMM_ORPHAN_SCAN_AFTER     16u
#define NT01_TLMM_DISPATCH_BATCH        16u

enum nt01_tlmm_trig {
    NT01_TLMM_TRIG_NONE        = 0,
    NT01_TLMM_TRIG_LEVEL_LOW   = 1,
    NT01_TLMM_TRIG_LEVEL_HIGH  = 2,
    NT01_TLMM_TRIG_RISING      = 3,
    NT01_TLMM_TRIG_FALLING     = 4,
    NT01_TLMM_TRIG_BOTH_EDGES  = 5,
};

enum nt01_tlmm_irq_flags {
    NT01_TLMM_FLAG_NONE        = 0,
    // Disable pin INTR_ENABLE and clear INTR_STATUS before invoking cb (one-shot wakeups).
    NT01_TLMM_FLAG_AUTO_MASK   = (1u << 0),
};

typedef void (*nt01_tlmm_irq_cb)(uint32_t gpio, void *ctx);

struct nt01_tlmm_slot {
    nt01_tlmm_irq_cb cb;
    void *ctx;
    uint32_t trig;
    uint32_t flags;
    uint32_t count;
    uint32_t level_streak;
    uint8_t active;
    uint8_t quarantined;
};

struct nt01_tlmm_fired {
    uint32_t gpio;
    nt01_tlmm_irq_cb cb;
    void *ctx;
    uint32_t trig;
    uint32_t flags;
};

struct nt01_tlmm_mmio {
    uint32_t (*rd32)(void *io_ctx, uint32_t gpio, uint32_t reg_off);
    void (*wr32)(void *io_ctx, uint32_t gpio, uint32_t reg_off, uint32_t val);
};

struct nt01_tlmm_dispatch_state {
    uint64_t reg_mask[4];
    struct nt01_tlmm_slot slots[NT01_TLMM_GPIO_COUNT];
    uint32_t total_summary_irqs;
    uint32_t total_pin_events;
    uint32_t spurious_irqs;
    uint32_t spurious_streak;
    uint32_t orphan_clears;
    uint32_t quarantined_count;
    uint32_t storm_limit;
    uint32_t last_orphan_gpio;
};

static inline int nt01_tlmm_pin_usable(uint32_t gpio)
{
    if (gpio >= NT01_TLMM_GPIO_COUNT) {
        return 0;
    }
    if (gpio >= NT01_TLMM_RESERVED_FIRST &&
        gpio < NT01_TLMM_RESERVED_FIRST + NT01_TLMM_RESERVED_COUNT) {
        return 0;
    }
    return 1;
}

static inline int nt01_tlmm_trig_is_level(uint32_t trig)
{
    return trig == NT01_TLMM_TRIG_LEVEL_LOW || trig == NT01_TLMM_TRIG_LEVEL_HIGH;
}

static inline uint32_t nt01_tlmm_build_intr_cfg(
    uint32_t cur,
    enum nt01_tlmm_trig trig,
    int enable,
    int raw_status,
    int route_apss)
{
    uint32_t v = cur;
    v &= ~(NT01_TLMM_INTR_ENABLE |
           NT01_TLMM_INTR_POLARITY |
           NT01_TLMM_INTR_DETECT_MASK |
           NT01_TLMM_INTR_RAW_STATUS);
    if (route_apss) {
        v = (v & ~NT01_TLMM_INTR_TARGET_MASK) |
            (NT01_TLMM_INTR_TARGET_APSS << NT01_TLMM_INTR_TARGET_SHIFT);
    }
    switch (trig) {
    case NT01_TLMM_TRIG_LEVEL_LOW:
        break;
    case NT01_TLMM_TRIG_LEVEL_HIGH:
        v |= NT01_TLMM_INTR_POLARITY;
        break;
    case NT01_TLMM_TRIG_RISING:
        v |= (1u << NT01_TLMM_INTR_DETECT_SHIFT) | NT01_TLMM_INTR_POLARITY;
        break;
    case NT01_TLMM_TRIG_FALLING:
        v |= (2u << NT01_TLMM_INTR_DETECT_SHIFT);
        break;
    case NT01_TLMM_TRIG_BOTH_EDGES:
        v |= (3u << NT01_TLMM_INTR_DETECT_SHIFT) | NT01_TLMM_INTR_POLARITY;
        break;
    case NT01_TLMM_TRIG_NONE:
    default:
        enable = 0;
        break;
    }
    if (raw_status) {
        v |= NT01_TLMM_INTR_RAW_STATUS;
    }
    if (enable) {
        v |= NT01_TLMM_INTR_ENABLE;
    }
    return v;
}

// active.dts qcom,pdc-ranges =
//   <0x00 0x1e0 0x5e  0x5e 0x261 0x1f  0x7d 0x3f 0x01
//    0x7e 0x2cc 0x0c  0x8a 0xfb 0x05   0x8f 0xf4 0x04>
static inline int32_t nt01_pdc_pin_to_gic_spi(uint32_t pdc_pin)
{
    if (pdc_pin < 0x5eu) {
        return (int32_t)(0x1e0u + pdc_pin);
    }
    if (pdc_pin < 0x5eu + 0x1fu) {
        return (int32_t)(0x261u + (pdc_pin - 0x5eu));
    }
    if (pdc_pin == 0x7du) {
        return 0x3f;
    }
    if (pdc_pin >= 0x7eu && pdc_pin < 0x7eu + 0x0cu) {
        return (int32_t)(0x2ccu + (pdc_pin - 0x7eu));
    }
    if (pdc_pin >= 0x8au && pdc_pin < 0x8au + 0x05u) {
        return (int32_t)(0xfbu + (pdc_pin - 0x8au));
    }
    if (pdc_pin >= 0x8fu && pdc_pin < 0x8fu + 0x04u) {
        return (int32_t)(0xf4u + (pdc_pin - 0x8fu));
    }
    return -1;
}

static inline int nt01_pdc_is_edge(uint32_t pdc_type)
{
    return pdc_type == NT01_PDC_EDGE_FALLING ||
           pdc_type == NT01_PDC_EDGE_RISING ||
           pdc_type == NT01_PDC_EDGE_BOTH;
}

static inline void nt01_tlmm_state_init(struct nt01_tlmm_dispatch_state *st)
{
    memset(st, 0, sizeof(*st));
    st->storm_limit = NT01_TLMM_STORM_LIMIT;
}

static inline int nt01_tlmm_state_set_slot(
    struct nt01_tlmm_dispatch_state *st,
    uint32_t gpio,
    uint32_t trig,
    uint32_t flags,
    nt01_tlmm_irq_cb cb,
    void *ctx)
{
    if (!nt01_tlmm_pin_usable(gpio) || !cb) {
        return -1;
    }
    struct nt01_tlmm_slot *slot = &st->slots[gpio];
    slot->cb = cb;
    slot->ctx = ctx;
    slot->trig = trig;
    slot->flags = flags;
    slot->count = 0;
    slot->level_streak = 0;
    slot->quarantined = 0;
    slot->active = 1;
    st->reg_mask[gpio >> 6] |= (1ULL << (gpio & 63u));
    return 0;
}

static inline int nt01_tlmm_state_clear_slot(
    struct nt01_tlmm_dispatch_state *st,
    uint32_t gpio)
{
    if (!nt01_tlmm_pin_usable(gpio)) {
        return -1;
    }
    st->reg_mask[gpio >> 6] &= ~(1ULL << (gpio & 63u));
    memset(&st->slots[gpio], 0, sizeof(st->slots[gpio]));
    return 0;
}

// Phase 1 (called under dispatch spinlock): walk only active registered pins,
// apply AUTO_MASK or edge ack before callbacks, enforce per-pin storm quarantine,
// and run bounded orphan cleanup when repeated spurious summary IRQs occur.
static inline unsigned nt01_tlmm_dispatch_collect(
    struct nt01_tlmm_dispatch_state *st,
    const struct nt01_tlmm_mmio *io,
    void *io_ctx,
    struct nt01_tlmm_fired *out,
    unsigned cap)
{
    unsigned n_fired = 0;
    const uint32_t limit = st->storm_limit ? st->storm_limit : NT01_TLMM_STORM_LIMIT;
    st->total_summary_irqs++;

    for (unsigned w = 0; w < 4u; ++w) {
        uint64_t mask = st->reg_mask[w];
        while (mask) {
            const unsigned bit = (unsigned)__builtin_ctzll(mask);
            mask &= mask - 1ULL;
            const uint32_t gpio = (w << 6) + bit;
            if (!nt01_tlmm_pin_usable(gpio)) {
                continue;
            }
            struct nt01_tlmm_slot *slot = &st->slots[gpio];
            if (!slot->active || !slot->cb || slot->quarantined) {
                continue;
            }
            const uint32_t cfg = io->rd32(io_ctx, gpio, NT01_TLMM_REG_INTR_CFG);
            const uint32_t status = io->rd32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS);
            if (!(cfg & NT01_TLMM_INTR_ENABLE) || !(status & 1u)) {
                slot->level_streak = 0;
                continue;
            }
            if ((slot->flags & NT01_TLMM_FLAG_AUTO_MASK) != 0) {
                io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_CFG, cfg & ~NT01_TLMM_INTR_ENABLE);
                io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
                slot->level_streak = 0;
            } else {
                const uint32_t streak = ++slot->level_streak;
                if (streak >= limit) {
                    io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_CFG, cfg & ~NT01_TLMM_INTR_ENABLE);
                    io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
                    slot->quarantined = 1;
                    st->quarantined_count++;
                    continue;
                }
                if (!nt01_tlmm_trig_is_level(slot->trig)) {
                    io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
                    slot->level_streak = 0;
                }
            }
            slot->count++;
            st->total_pin_events++;
            if (n_fired < cap) {
                out[n_fired].gpio = gpio;
                out[n_fired].cb = slot->cb;
                out[n_fired].ctx = slot->ctx;
                out[n_fired].trig = slot->trig;
                out[n_fired].flags = slot->flags;
                n_fired++;
            }
        }
    }

    if (n_fired > 0) {
        st->spurious_streak = 0;
        return n_fired;
    }

    st->spurious_irqs++;
    if (++st->spurious_streak >= NT01_TLMM_ORPHAN_SCAN_AFTER) {
        st->spurious_streak = 0;
        for (uint32_t gpio = 0; gpio < NT01_TLMM_GPIO_COUNT; ++gpio) {
            if (!nt01_tlmm_pin_usable(gpio)) {
                continue;
            }
            if ((st->reg_mask[gpio >> 6] & (1ULL << (gpio & 63u))) != 0) {
                continue;
            }
            const uint32_t cfg = io->rd32(io_ctx, gpio, NT01_TLMM_REG_INTR_CFG);
            if (!(cfg & NT01_TLMM_INTR_ENABLE)) {
                continue;
            }
            const uint32_t target = (cfg & NT01_TLMM_INTR_TARGET_MASK) >> NT01_TLMM_INTR_TARGET_SHIFT;
            if (target != NT01_TLMM_INTR_TARGET_APSS) {
                continue;
            }
            const uint32_t status = io->rd32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS);
            if (status & 1u) {
                io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_CFG, cfg & ~NT01_TLMM_INTR_ENABLE);
                io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
                st->orphan_clears++;
                st->last_orphan_gpio = gpio;
            }
        }
    }
    return 0;
}

// Phase 2 (called under dispatch spinlock after level callback completes):
// acknowledge status and clear streak if the hardware line deasserted.
static inline void nt01_tlmm_dispatch_finish_level(
    struct nt01_tlmm_dispatch_state *st,
    const struct nt01_tlmm_mmio *io,
    void *io_ctx,
    const struct nt01_tlmm_fired *fired,
    unsigned n_fired)
{
    for (unsigned i = 0; i < n_fired; ++i) {
        const uint32_t gpio = fired[i].gpio;
        if ((fired[i].flags & NT01_TLMM_FLAG_AUTO_MASK) != 0) {
            continue;
        }
        if (!nt01_tlmm_trig_is_level(fired[i].trig)) {
            continue;
        }
        if (!nt01_tlmm_pin_usable(gpio)) {
            continue;
        }
        io->wr32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
        if ((io->rd32(io_ctx, gpio, NT01_TLMM_REG_INTR_STATUS) & 1u) == 0) {
            st->slots[gpio].level_streak = 0;
        }
    }
}

// Convenience single-call helper used by host tests (and callers that allow callbacks in lock).
static inline unsigned nt01_tlmm_dispatch(
    struct nt01_tlmm_dispatch_state *st,
    const struct nt01_tlmm_mmio *io,
    void *io_ctx)
{
    struct nt01_tlmm_fired batch[NT01_TLMM_DISPATCH_BATCH];
    const unsigned n = nt01_tlmm_dispatch_collect(st, io, io_ctx, batch, NT01_TLMM_DISPATCH_BATCH);
    for (unsigned i = 0; i < n; ++i) {
        if (batch[i].cb) {
            batch[i].cb(batch[i].gpio, batch[i].ctx);
        }
    }
    nt01_tlmm_dispatch_finish_level(st, io, io_ctx, batch, n);
    return n;
}

#ifdef __cplusplus
}
#endif

#endif
