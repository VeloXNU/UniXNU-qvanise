// SPDX-License-Identifier: BSD-2-Clause-Patent
// Centralized SM8650 (qvanise / NT01) TLMM + PDC + APSS_GIC_SPI_CFG controller and Summary IRQ (INTID 240) dispatcher.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "Nt01TlmmPdc.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
extern "C" int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);

extern "C" {
volatile uint32_t nt01_tlmm_stats[12];
}

namespace {
struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

struct Nt01TlmmPdcRuntime {
    Region tlmm;
    Region pdc;
    Region apssSpiCfg;
    uint32_t pdcVer;
    bool summaryAttached;
    bool stressLaunched;
    struct nt01_tlmm_dispatch_state state;
};

// Keep static __DATA/__BSS minimal (~96 bytes) for XnuPrelink segment budget; heap-allocate runtime tables.
IOLock *gCtrlLock;
IOSimpleLock *gDispatchLock;
Nt01TlmmPdcRuntime *gRt;

inline void barrier() {
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapRegion(uint64_t base, uint64_t size, Region &out) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, size);
    out.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    out.va = out.map ? reinterpret_cast<volatile uint32_t *>(out.map->getVirtualAddress()) : nullptr;
    return out.va != nullptr;
}

uint32_t tlmmRd32(void *, uint32_t gpio, uint32_t off) {
    return gRt->tlmm.va[(static_cast<uintptr_t>(gpio) * NT01_TLMM_GPIO_STRIDE + off) / 4u];
}

void tlmmWr32(void *, uint32_t gpio, uint32_t off, uint32_t val) {
    gRt->tlmm.va[(static_cast<uintptr_t>(gpio) * NT01_TLMM_GPIO_STRIDE + off) / 4u] = val;
    barrier();
}

const struct nt01_tlmm_mmio kTlmmMmio = {tlmmRd32, tlmmWr32};

uint32_t activeSlotCount(const struct nt01_tlmm_dispatch_state *st) {
    uint32_t n = 0;
    for (unsigned w = 0; w < 4u; ++w) {
        n += static_cast<uint32_t>(__builtin_popcountll(st->reg_mask[w]));
    }
    return n;
}

uint64_t ticksToUs(uint64_t ticks) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}

void tlmmSummaryIrq(void *) {
    Nt01TlmmPdcRuntime *rt = gRt;
    if (!rt || !gDispatchLock) return;
    const uint64_t t0 = mach_absolute_time();

    struct nt01_tlmm_fired batch[NT01_TLMM_DISPATCH_BATCH];
    IOSimpleLockLock(gDispatchLock);
    const unsigned n = nt01_tlmm_dispatch_collect(&rt->state, &kTlmmMmio, nullptr, batch, NT01_TLMM_DISPATCH_BATCH);
    IOSimpleLockUnlock(gDispatchLock);

    for (unsigned i = 0; i < n; ++i) {
        if (batch[i].cb) {
            batch[i].cb(batch[i].gpio, batch[i].ctx);
        }
    }

    if (n > 0) {
        IOSimpleLockLock(gDispatchLock);
        nt01_tlmm_dispatch_finish_level(&rt->state, &kTlmmMmio, nullptr, batch, n);
        IOSimpleLockUnlock(gDispatchLock);
    }

    const uint64_t dtUs = ticksToUs(mach_absolute_time() - t0);
    if (dtUs > nt01_tlmm_stats[10]) {
        nt01_tlmm_stats[10] = static_cast<uint32_t>(dtUs > 0xffffffffULL ? 0xffffffffULL : dtUs);
    }
    nt01_tlmm_stats[1] = rt->state.total_summary_irqs;
    nt01_tlmm_stats[2] = rt->state.total_pin_events;
    nt01_tlmm_stats[3] = rt->state.spurious_irqs;
    nt01_tlmm_stats[4] = rt->state.orphan_clears;
    nt01_tlmm_stats[5] = rt->state.quarantined_count;
}

int ensureMappedLocked() {
    Nt01TlmmPdcRuntime *cur = __atomic_load_n(&gRt, __ATOMIC_ACQUIRE);
    if (cur && cur->tlmm.va && cur->pdc.va && cur->apssSpiCfg.va) {
        return 0;
    }
    Nt01TlmmPdcRuntime *rt = cur;
    if (!rt) {
        rt = static_cast<Nt01TlmmPdcRuntime *>(IOMallocData(sizeof(Nt01TlmmPdcRuntime)));
        if (!rt) {
            nt01_tlmm_stats[0] = static_cast<uint32_t>(-12);
            return kIOReturnNoMemory;
        }
        memset(rt, 0, sizeof(*rt));
        nt01_tlmm_state_init(&rt->state);
    }
    if (!rt->tlmm.va && !mapRegion(NT01_TLMM_BASE, NT01_TLMM_MAP_SIZE, rt->tlmm)) {
        nt01_tlmm_stats[0] = static_cast<uint32_t>(-13);
        return kIOReturnNoMemory;
    }
    if (!rt->pdc.va && !mapRegion(NT01_PDC_BASE, NT01_PDC_SIZE, rt->pdc)) {
        nt01_tlmm_stats[0] = static_cast<uint32_t>(-14);
        return kIOReturnNoMemory;
    }
    if (!rt->apssSpiCfg.va && !mapRegion(NT01_APSS_SPI_CFG_BASE, NT01_APSS_SPI_CFG_SIZE, rt->apssSpiCfg)) {
        nt01_tlmm_stats[0] = static_cast<uint32_t>(-15);
        return kIOReturnNoMemory;
    }
    rt->pdcVer = rt->pdc.va[NT01_PDC_VERSION_OFF / 4u];
    __atomic_store_n(&gRt, rt, __ATOMIC_RELEASE);
    if (static_cast<int32_t>(nt01_tlmm_stats[0]) < 1) {
        nt01_tlmm_stats[0] = 1;
    }
    return 0;
}

int ensureSummaryAttachedLocked() {
    const int rcMap = ensureMappedLocked();
    if (rcMap) return rcMap;
    if (gRt->summaryAttached) return 0;
    if (!armcpu_spi_share) {
        nt01_tlmm_stats[0] = static_cast<uint32_t>(-78);
        return kIOReturnUnsupported;
    }
    int rc = kIOReturnNotReady;
    for (unsigned tries = 0; tries <= 240; ++tries) {
        rc = armcpu_spi_share(NT01_TLMM_SUMMARY_INTID, tlmmSummaryIrq, nullptr);
        if (rc != kIOReturnNotReady) break;
        IOLockUnlock(gCtrlLock);
        IOSleep(250);
        IOLockLock(gCtrlLock);
        if (gRt->summaryAttached) return 0;
    }
    if (rc) {
        nt01_tlmm_stats[0] = static_cast<uint32_t>(-16);
        IOLog("NT01_TLMM summary_attach failed rc=0x%x intid=%u\n", rc, NT01_TLMM_SUMMARY_INTID);
        return rc;
    }
    gRt->summaryAttached = true;
    nt01_tlmm_stats[0] = 2;
    IOLog("NT01_TLMM summary_ready intid=%u pdcVer=0x%x\n", NT01_TLMM_SUMMARY_INTID, gRt->pdcVer);
    return 0;
}

void ensureLocks() {
    if (!gCtrlLock) gCtrlLock = IOLockAlloc();
    if (!gDispatchLock) gDispatchLock = IOSimpleLockAlloc();
}

// ---- Optional hardware concurrent stress test (boot-arg tlmm-stress=1) ----
struct StressPinCtx {
    uint32_t gpio;
    volatile uint32_t count;
    volatile uint32_t armLevelTrig;
    volatile uint32_t running;
    volatile uint32_t done;
};

void stressCb(uint32_t gpio, void *ctx) {
    StressPinCtx *sc = static_cast<StressPinCtx *>(ctx);
    if (sc && sc->gpio == gpio) {
        __atomic_fetch_add(&sc->count, 1u, __ATOMIC_RELAXED);
    }
}

void stressQuarantineNoopCb(uint32_t, void *) {
    // Intentionally leaves TLMM line asserting until dispatcher quarantines the pin.
}

void stressWorkerThread(void *arg, wait_result_t) {
    StressPinCtx *sc = static_cast<StressPinCtx *>(arg);
    const uint32_t gpio = sc->gpio;
    // Target ~1500 concurrent INTID 240 triggers per pin without starving the CPU.
    for (unsigned iter = 0; iter < 1500 && __atomic_load_n(&sc->running, __ATOMIC_RELAXED); ++iter) {
        const int rc = nt01_tlmm_set_irq_trigger(gpio, sc->armLevelTrig, 1);
        if (rc) break;
        // Brief yield so interrupts fire across all 3 pins and mix with BT/Touch/Wi-Fi.
        if ((iter & 31u) == 31u) {
            IOSleep(1);
        } else {
            IODelay(25);
        }
    }
    __atomic_store_n(&sc->done, 1u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void stressThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "nt01_tlmm_stress");
    // Wait until touch, BT, audio, buttons, and SpringBoard are well underway.
    IOSleep(8000);
    if (nt01_tlmm_init() != 0 || !gRt) {
        nt01_tlmm_stats[8] = static_cast<uint32_t>(-1);
        IOLog("NT01_TLMM_STRESS pass=0 err=init\n");
        thread_terminate(current_thread());
        return;
    }

    static const uint32_t kPins[3] = {NT01_GPIO_HALL1, NT01_GPIO_HALL2, NT01_GPIO_SLIDE_MUTE};
    struct nt01_tlmm_slot savedSlots[3];
    uint32_t savedIntrCfg[3] = {};
    StressPinCtx ctxs[3] = {};

    // Ensure pins are safely configured as inputs and snapshot prior slots (e.g. ButtonProbe).
    IOLockLock(gCtrlLock);
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t gpio = kPins[i];
        const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
        IOSimpleLockLock(gDispatchLock);
        savedSlots[i] = gRt->state.slots[gpio];
        savedIntrCfg[i] = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
        IOSimpleLockUnlock(gDispatchLock);
        ml_set_interrupts_enabled(irqPrev);

        ctxs[i].gpio = gpio;
        ctxs[i].running = 1;
        const uint32_t inLvl = (tlmmRd32(nullptr, gpio, NT01_TLMM_REG_IO) & NT01_TLMM_IO_IN_BIT) ? 1u : 0u;
        ctxs[i].armLevelTrig = inLvl ? NT01_TLMM_TRIG_LEVEL_HIGH : NT01_TLMM_TRIG_LEVEL_LOW;
    }
    IOLockUnlock(gCtrlLock);

    // Reset max_us watermark for clean measurement of concurrent stress.
    nt01_tlmm_stats[10] = 0;
    const uint32_t spurBefore = gRt->state.spurious_irqs;

    for (unsigned i = 0; i < 3; ++i) {
        const int rc = nt01_tlmm_register_irq(kPins[i], ctxs[i].armLevelTrig, NT01_TLMM_FLAG_AUTO_MASK, stressCb, &ctxs[i]);
        if (rc != 0) {
            IOLog("NT01_TLMM_STRESS pass=0 reg_rc=%d gpio=%u\n", rc, kPins[i]);
        }
    }

    for (unsigned i = 0; i < 3; ++i) {
        thread_t wt = nullptr;
        if (kernel_thread_start(stressWorkerThread, &ctxs[i], &wt) == KERN_SUCCESS) {
            thread_deallocate(wt);
        } else {
            ctxs[i].done = 1;
        }
    }

    for (unsigned waitMs = 0; waitMs < 5000; waitMs += 20) {
        if (__atomic_load_n(&ctxs[0].done, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&ctxs[1].done, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&ctxs[2].done, __ATOMIC_ACQUIRE)) {
            break;
        }
        IOSleep(20);
    }
    for (unsigned i = 0; i < 3; ++i) {
        __atomic_store_n(&ctxs[i].running, 0u, __ATOMIC_RELEASE);
    }
    IOSleep(20);

    // Phase B: controlled storm quarantine verification on GPIO 182 (non-AUTO_MASK matching level).
    int quarOk = 0;
    const uint32_t qGpio = NT01_GPIO_SLIDE_MUTE;
    const uint32_t qTrig = ctxs[2].armLevelTrig;
    const uint32_t prevLimit = gRt->state.storm_limit;
    const uint32_t quarBefore = gRt->state.quarantined_count;
    if (nt01_tlmm_register_irq(qGpio, qTrig, NT01_TLMM_FLAG_NONE, stressQuarantineNoopCb, nullptr) == 0) {
        const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
        IOSimpleLockLock(gDispatchLock);
        gRt->state.storm_limit = 64u;
        IOSimpleLockUnlock(gDispatchLock);
        ml_set_interrupts_enabled(irqPrev);

        nt01_tlmm_set_irq_trigger(qGpio, qTrig, 1);
        for (unsigned ms = 0; ms < 250; ms += 5) {
            if (gRt->state.slots[qGpio].quarantined != 0) break;
            IOSleep(5);
        }
        const uint32_t cfgAfter = tlmmRd32(nullptr, qGpio, NT01_TLMM_REG_INTR_CFG);
        if (gRt->state.slots[qGpio].quarantined == 1 &&
            (cfgAfter & NT01_TLMM_INTR_ENABLE) == 0 &&
            gRt->state.quarantined_count > quarBefore) {
            quarOk = 1;
        }
        const boolean_t irqPrev2 = ml_set_interrupts_enabled(FALSE);
        IOSimpleLockLock(gDispatchLock);
        gRt->state.storm_limit = prevLimit;
        IOSimpleLockUnlock(gDispatchLock);
        ml_set_interrupts_enabled(irqPrev2);
    }

    // Restore original slots (e.g. ButtonProbe's BOTH_EDGES handlers) cleanly.
    IOLockLock(gCtrlLock);
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t gpio = kPins[i];
        const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
        IOSimpleLockLock(gDispatchLock);
        if (savedSlots[i].active && savedSlots[i].cb) {
            nt01_tlmm_state_set_slot(&gRt->state, gpio, savedSlots[i].trig, savedSlots[i].flags, savedSlots[i].cb, savedSlots[i].ctx);
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, savedIntrCfg[i]);
        } else {
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, savedIntrCfg[i] & ~NT01_TLMM_INTR_ENABLE);
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
            nt01_tlmm_state_clear_slot(&gRt->state, gpio);
        }
        nt01_tlmm_stats[7] = activeSlotCount(&gRt->state);
        IOSimpleLockUnlock(gDispatchLock);
        ml_set_interrupts_enabled(irqPrev);
    }
    IOLockUnlock(gCtrlLock);

    const uint32_t p65 = __atomic_load_n(&ctxs[0].count, __ATOMIC_RELAXED);
    const uint32_t p68 = __atomic_load_n(&ctxs[1].count, __ATOMIC_RELAXED);
    const uint32_t p182 = __atomic_load_n(&ctxs[2].count, __ATOMIC_RELAXED);
    const uint32_t total = p65 + p68 + p182;
    const uint32_t spurDelta = gRt->state.spurious_irqs - spurBefore;
    const uint32_t maxUs = nt01_tlmm_stats[10];
    const int pass = (p65 >= 1000u && p68 >= 1000u && p182 >= 1000u && quarOk == 1 && maxUs < 5000u) ? 1 : 0;

    nt01_tlmm_stats[8] = pass ? 1u : 0xffffffffu;
    nt01_tlmm_stats[9] = total;
    nt01_tlmm_stats[11] = static_cast<uint32_t>(quarOk);

    IOLog("NT01_TLMM_STRESS pass=%d total=%u p65=%u p68=%u p182=%u max_us=%u spur=%u quar_ok=%d\n",
          pass, total, p65, p68, p182, maxUs, spurDelta, quarOk);
    thread_terminate(current_thread());
}
}  // namespace

extern "C" int nt01_tlmm_init(void) {
    ensureLocks();
    if (!gCtrlLock || !gDispatchLock) return kIOReturnNoMemory;
    IOLockLock(gCtrlLock);
    const int rc = ensureSummaryAttachedLocked();
    IOLockUnlock(gCtrlLock);
    return rc;
}

extern "C" int nt01_tlmm_read_in(uint32_t gpio, uint32_t *out_level) {
    if (!nt01_tlmm_pin_usable(gpio) || !out_level) return kIOReturnBadArgument;
    Nt01TlmmPdcRuntime *rt = __atomic_load_n(&gRt, __ATOMIC_ACQUIRE);
    if (rt && rt->tlmm.va) {
        *out_level = (rt->tlmm.va[(static_cast<uintptr_t>(gpio) * NT01_TLMM_GPIO_STRIDE + NT01_TLMM_REG_IO) / 4u] & NT01_TLMM_IO_IN_BIT) ? 1u : 0u;
        return kIOReturnSuccess;
    }
    ensureLocks();
    if (!gCtrlLock) return kIOReturnNoMemory;
    IOLockLock(gCtrlLock);
    const int rc = ensureMappedLocked();
    if (rc == 0) {
        *out_level = (tlmmRd32(nullptr, gpio, NT01_TLMM_REG_IO) & NT01_TLMM_IO_IN_BIT) ? 1u : 0u;
    }
    IOLockUnlock(gCtrlLock);
    return rc;
}

extern "C" int nt01_tlmm_read_cfg(uint32_t gpio, uint32_t *out_cfg, uint32_t *out_intr_cfg, uint32_t *out_intr_st) {
    if (!nt01_tlmm_pin_usable(gpio)) return kIOReturnBadArgument;
    ensureLocks();
    if (!gCtrlLock) return kIOReturnNoMemory;
    IOLockLock(gCtrlLock);
    const int rc = ensureMappedLocked();
    if (rc == 0) {
        if (out_cfg) *out_cfg = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_CFG);
        if (out_intr_cfg) *out_intr_cfg = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
        if (out_intr_st) *out_intr_st = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS);
    }
    IOLockUnlock(gCtrlLock);
    return rc;
}

extern "C" int nt01_tlmm_config_input(uint32_t gpio, uint32_t pull) {
    if (!nt01_tlmm_pin_usable(gpio)) return kIOReturnBadArgument;
    ensureLocks();
    if (!gCtrlLock) return kIOReturnNoMemory;
    IOLockLock(gCtrlLock);
    const int rc = ensureMappedLocked();
    if (rc == 0) {
        uint32_t cfg = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_CFG);
        cfg &= ~(NT01_TLMM_CFG_OE | NT01_TLMM_CFG_FUNC_MASK | NT01_TLMM_CFG_PULL_MASK);
        cfg |= (pull & NT01_TLMM_CFG_PULL_MASK);
        tlmmWr32(nullptr, gpio, NT01_TLMM_REG_CFG, cfg);
    }
    IOLockUnlock(gCtrlLock);
    return rc;
}

extern "C" int nt01_tlmm_register_irq(uint32_t gpio, uint32_t trig, uint32_t flags, nt01_tlmm_irq_cb cb, void *ctx) {
    if (!nt01_tlmm_pin_usable(gpio) || !cb) return kIOReturnBadArgument;
    const int rcInit = nt01_tlmm_init();
    if (rcInit) return rcInit;

    IOLockLock(gCtrlLock);
    const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
    IOSimpleLockLock(gDispatchLock);
    const uint32_t cur = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
    tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, cur & ~NT01_TLMM_INTR_ENABLE);
    tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
    const int rc = nt01_tlmm_state_set_slot(&gRt->state, gpio, trig, flags, cb, ctx);
    if (rc == 0) {
        const uint32_t next = nt01_tlmm_build_intr_cfg(cur, static_cast<enum nt01_tlmm_trig>(trig), 0, 1, 1);
        tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, next);
    }
    nt01_tlmm_stats[7] = activeSlotCount(&gRt->state);
    IOSimpleLockUnlock(gDispatchLock);
    ml_set_interrupts_enabled(irqPrev);
    IOLockUnlock(gCtrlLock);
    return rc == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
}

extern "C" int nt01_tlmm_set_irq_enabled(uint32_t gpio, int enable) {
    if (!nt01_tlmm_pin_usable(gpio) || !gRt || !gCtrlLock || !gDispatchLock) return kIOReturnBadArgument;
    const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
    IOSimpleLockLock(gDispatchLock);
    int rc = kIOReturnNotFound;
    if (gRt->state.slots[gpio].active) {
        struct nt01_tlmm_slot *slot = &gRt->state.slots[gpio];
        const uint32_t cur = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
        if (enable) {
            slot->quarantined = 0;
            slot->level_streak = 0;
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
            const uint32_t next = nt01_tlmm_build_intr_cfg(cur, static_cast<enum nt01_tlmm_trig>(slot->trig), 1, 1, 1);
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, next);
        } else {
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, cur & ~NT01_TLMM_INTR_ENABLE);
            tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
        }
        rc = kIOReturnSuccess;
    }
    IOSimpleLockUnlock(gDispatchLock);
    ml_set_interrupts_enabled(irqPrev);
    return rc;
}

extern "C" int nt01_tlmm_set_irq_trigger(uint32_t gpio, uint32_t trig, int enable) {
    if (!nt01_tlmm_pin_usable(gpio) || !gRt || !gCtrlLock || !gDispatchLock) return kIOReturnBadArgument;
    const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
    IOSimpleLockLock(gDispatchLock);
    int rc = kIOReturnNotFound;
    if (gRt->state.slots[gpio].active) {
        struct nt01_tlmm_slot *slot = &gRt->state.slots[gpio];
        slot->trig = trig;
        slot->quarantined = 0;
        slot->level_streak = 0;
        const uint32_t cur = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
        tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, cur & ~NT01_TLMM_INTR_ENABLE);
        tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
        const uint32_t next = nt01_tlmm_build_intr_cfg(cur, static_cast<enum nt01_tlmm_trig>(trig), enable, 1, 1);
        tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, next);
        rc = kIOReturnSuccess;
    }
    IOSimpleLockUnlock(gDispatchLock);
    ml_set_interrupts_enabled(irqPrev);
    return rc;
}

extern "C" int nt01_tlmm_unregister_irq(uint32_t gpio) {
    if (!nt01_tlmm_pin_usable(gpio) || !gRt || !gCtrlLock || !gDispatchLock) return kIOReturnBadArgument;
    IOLockLock(gCtrlLock);
    const boolean_t irqPrev = ml_set_interrupts_enabled(FALSE);
    IOSimpleLockLock(gDispatchLock);
    const uint32_t cur = tlmmRd32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG);
    tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_CFG, cur & ~NT01_TLMM_INTR_ENABLE);
    tlmmWr32(nullptr, gpio, NT01_TLMM_REG_INTR_STATUS, 0u);
    nt01_tlmm_state_clear_slot(&gRt->state, gpio);
    nt01_tlmm_stats[7] = activeSlotCount(&gRt->state);
    IOSimpleLockUnlock(gDispatchLock);
    ml_set_interrupts_enabled(irqPrev);
    IOLockUnlock(gCtrlLock);
    return kIOReturnSuccess;
}

extern "C" int nt01_pdc_configure_and_attach(
    uint32_t pdc_pin,
    uint32_t pdc_type,
    void (*handler)(void *),
    void *ctx,
    struct nt01_pdc_attach_info *info)
{
    if (!handler) return kIOReturnBadArgument;
    const int32_t gicSpi = nt01_pdc_pin_to_gic_spi(pdc_pin);
    if (gicSpi < 0) return kIOReturnBadArgument;
    const uint32_t intid = 32u + static_cast<uint32_t>(gicSpi);
    const bool isEdge = nt01_pdc_is_edge(pdc_type) != 0;

    ensureLocks();
    if (!gCtrlLock || !gDispatchLock) return kIOReturnNoMemory;
    IOLockLock(gCtrlLock);
    const int rcMap = ensureMappedLocked();
    if (rcMap) {
        IOLockUnlock(gCtrlLock);
        return rcMap;
    }

    // Step A: Mask PDC pin, set trigger type, and configure APSS_GIC_SPI_CFG (0=edge, 1=level).
    if (gRt->pdcVer >= 0x30200u) {
        gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u] = pdc_type;
    } else {
        volatile uint32_t *bank = gRt->pdc.va + NT01_PDC_ENABLE_BANK_OFF(pdc_pin) / 4u;
        *bank &= ~(1u << (pdc_pin % 32u));
        gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u] = pdc_type;
    }
    const uint32_t spiReg = NT01_APSS_SPI_CFG_REG(gicSpi);
    const uint32_t spiBit = NT01_APSS_SPI_CFG_BIT(gicSpi);
    const uint32_t spiBefore = gRt->apssSpiCfg.va[spiReg / 4u];
    const uint32_t spiAfter = isEdge ? (spiBefore & ~spiBit) : (spiBefore | spiBit);
    gRt->apssSpiCfg.va[spiReg / 4u] = spiAfter;
    barrier();

    // Step B: Wait for ArmCpu GIC readiness and attach exclusive GIC SPI.
    int rc = kIOReturnUnsupported;
    uint32_t gicRb = 0;
    uint64_t gicRtr = 0;
    if (armcpu_spi_attach) {
        for (unsigned tries = 0;; ++tries) {
            rc = armcpu_spi_attach(intid, isEdge, handler, ctx, &gicRb, &gicRtr);
            if (rc != kIOReturnNotReady || tries >= 240) break;
            IOLockUnlock(gCtrlLock);
            IOSleep(250);
            IOLockLock(gCtrlLock);
        }
    }

    // Step C: Enable PDC pin only after GIC attach succeeds.
    uint32_t pdcCfg = pdc_type;
    if (rc == 0) {
        if (gRt->pdcVer >= 0x30200u) {
            gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u] = NT01_PDC_CFG_ENABLE | pdc_type;
        } else {
            volatile uint32_t *bank = gRt->pdc.va + NT01_PDC_ENABLE_BANK_OFF(pdc_pin) / 4u;
            *bank |= (1u << (pdc_pin % 32u));
        }
        barrier();
        pdcCfg = gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u];
        nt01_tlmm_stats[6] = nt01_tlmm_stats[6] + 1;
    }

    if (info) {
        info->pdc_pin = pdc_pin;
        info->gic_spi = gicSpi;
        info->intid = intid;
        info->pdc_ver = gRt->pdcVer;
        info->pdc_cfg = pdcCfg;
        info->spi_cfg_before = spiBefore;
        info->spi_cfg_after = spiAfter;
        info->gic_readback = gicRb;
        info->gic_router = gicRtr;
    }

    IOLog("NT01_PDC attach pin=%u spi=%d intid=%u edge=%d ver=0x%x pdcCfg=0x%x spiCfg=0x%x->0x%x rc=%d\n",
          pdc_pin, gicSpi, intid, isEdge ? 1 : 0, gRt->pdcVer, pdcCfg, spiBefore, spiAfter, rc);
    IOLockUnlock(gCtrlLock);
    return rc;
}

extern "C" int nt01_pdc_set_enabled(uint32_t pdc_pin, int enable) {
    if (pdc_pin >= NT01_PDC_MAX_PINS || !gRt || !gRt->pdc.va) return kIOReturnBadArgument;
    const uint32_t cur = gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u];
    if (gRt->pdcVer >= 0x30200u) {
        gRt->pdc.va[NT01_PDC_IRQ_CFG_OFF(pdc_pin) / 4u] = enable ? (cur | NT01_PDC_CFG_ENABLE) : (cur & ~NT01_PDC_CFG_ENABLE);
    } else {
        volatile uint32_t *bank = gRt->pdc.va + NT01_PDC_ENABLE_BANK_OFF(pdc_pin) / 4u;
        const uint32_t bit = 1u << (pdc_pin % 32u);
        *bank = enable ? (*bank | bit) : (*bank & ~bit);
    }
    barrier();
    return kIOReturnSuccess;
}

extern "C" void nt01_tlmm_pdc_probe(void) {
    ensureLocks();
    if (!gCtrlLock || !gDispatchLock) return;
    IOLockLock(gCtrlLock);
    const int rc = ensureMappedLocked();
    if (rc == 0 && !gRt->stressLaunched) {
        unsigned stress = 0;
        if (PE_parse_boot_argn("tlmm-stress", &stress, sizeof stress) && stress == 1) {
            gRt->stressLaunched = true;
            thread_t t = nullptr;
            if (kernel_thread_start(stressThread, nullptr, &t) == KERN_SUCCESS) {
                thread_deallocate(t);
            } else {
                nt01_tlmm_stats[8] = static_cast<uint32_t>(-2);
            }
        }
    }
    IOLockUnlock(gCtrlLock);
}
