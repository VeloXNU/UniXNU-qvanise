// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8650 (NT01 / qvanise) safe EPSS CPU frequency boost across all clusters (d0..d3) with per-CPU revote.
// NOTE: On SM8650 (base-03.dts), 0x17d90000 belongs to qcom,cpucp / qcom,dcvs-hw (NOT SM8550 osm-l3), so NEVER touch 0x17d90000!
// d3 (0x17d94000, cpu2-4) has 3 per-CPU perf-state slots (0x320, 0x324, 0x328); vote and auto-revote all of them at 3148 MHz unless cpufreq-d3-cap is set.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

struct proc;

extern "C" {
extern unsigned int vm_page_free_count __attribute__((weak));
extern unsigned int vm_page_active_count __attribute__((weak));
extern unsigned int vm_page_inactive_count __attribute__((weak));
extern unsigned int vm_page_wire_count __attribute__((weak));
extern unsigned int vm_page_speculative_count __attribute__((weak));
char native_cpufreq_row[120];
volatile uint32_t native_cpufreq_stage;
volatile uint32_t native_cpufreq_gov[9];
volatile uint32_t native_cpufreq_boosts;
volatile uint32_t native_cpufreq_frame[2];
volatile uint32_t native_cpufreq_throttle[9];
volatile uint32_t native_cpufreq_ramp[9];
struct native_cpufreq_rec {uint64_t abs; uint16_t vote_mhz[3], state_mhz[3], busy_pm[3]; uint16_t flags; uint32_t reserved;};
struct native_cpufreq_rec *native_cpufreq_ring;
volatile uint32_t native_cpufreq_count;
void sheng_cpufreq_poll(void);
void sheng_cpufreq_probe(void);
void nt01_cpufreq_log(const char *tag);
uint64_t sheng_cpu_idle_mach(int cpu) __attribute__((weak_import));
void *cpu_datap(int cpu) __attribute__((weak_import));
processor_t cpu_to_processor(int cpu) __attribute__((weak_import));
void *get_bsdtask_info(task_t t) __attribute__((weak_import));
int proc_pid(struct proc *p) __attribute__((weak_import));
void proc_name(int pid, char *buf, int size) __attribute__((weak_import));
struct Nt01IpiStats {
    uint64_t sig_cnt[16];
    uint64_t mat[8][8];
};
constexpr unsigned kSipiSlots = 64;
struct Nt01SipiStats {
    uint64_t ref_addr;
    uint64_t ev[16];
    uint64_t tid[kSipiSlots];
    uint64_t cnt[kSipiSlots];
    uint64_t cont[kSipiSlots];
    uint64_t param[kSipiSlots];
    uint64_t pri[kSipiSlots];
    uint64_t w_ra[kSipiSlots][6];
    uint64_t src_tid[kSipiSlots];
    uint64_t src_cnt[kSipiSlots];
    uint64_t src_pri[kSipiSlots];
    uint64_t s_ra[kSipiSlots][6];
    char w_name[kSipiSlots][16];
    char s_name[kSipiSlots][16];
};
constexpr unsigned kTcallSlots = 32;
struct Nt01TcallStats {
    uint64_t func[kTcallSlots];
    uint64_t cnt[kTcallSlots];
};
extern Nt01IpiStats *nt01_ipi_stats_ptr __attribute__((weak_import));
extern Nt01SipiStats *nt01_sipi_stats_ptr __attribute__((weak_import));
extern Nt01TcallStats *nt01_tcall_stats_ptr __attribute__((weak_import));
extern void *nt01_amx_task __attribute__((weak_import));
void nt01_amx_register(void *task, uint32_t pid);
void nt01_amx_on_launchd_send(uint32_t msg_id, uint64_t user_data, uint32_t send_size);
void thread_get_thread_name(thread_t th, char *name) __attribute__((weak_import));
unsigned armcpu_stats_row(unsigned index, char *row, unsigned size) __attribute__((weak_import));
}
static_assert(sizeof(native_cpufreq_rec) == 32, "cpufreq record");

namespace {
constexpr unsigned kDomains = 4;
constexpr uint64_t kDomainBase[kDomains] = {0x17d91000ULL, 0x17d92000ULL, 0x17d93000ULL, 0x17d94000ULL};
constexpr unsigned kDomainCpus[kDomains] = {2, 2, 1, 3};
constexpr uint64_t kWindowSize = 0x1000ULL;
constexpr uint32_t kRegEnable = 0x0, kRegDomainState = 0x20, kRegDcvsCtrl = 0xb0, kRegFreqLut = 0x100, kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;

struct Window {
    IOMemoryMap *map;
    uintptr_t va;
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
};
constexpr unsigned kCpus = 8;
constexpr unsigned kHotSweeps = 4;
struct HotSnap {
    thread_t th;
    int32_t st;
    int32_t pri;
    unsigned isIdle;
    int pid;
    uint64_t tid;
    uintptr_t cont;
    char pname[32];
};
struct State {
    Window domain[kDomains];
    uint64_t lastIdleAbs;
    uint64_t lastIdle[kCpus];
    uint64_t lastIrq[kCpus];
    uint64_t lastIpi[kCpus];
    uint64_t lastTmr[kCpus];
    uint64_t lastIpiSig[16];
    uint64_t lastMat[kCpus][kCpus];
    uint64_t lastSipiEv[16];
    Nt01IpiStats ipiStats;
    Nt01SipiStats sipiStats;
    Nt01SipiStats sipiSnap;
    Nt01TcallStats tcallStats;
    Nt01TcallStats tcallSnap;
    bool refLogged;
    uint32_t amxCapEnabled;
    uint32_t amxPid;
    uint64_t amxStartAbs;
    uint64_t amxGraceAbs;
    uint64_t amxOneSecAbs;
    uint64_t amxWinStartAbs;
    uint64_t amxWinCnt;
    uint64_t amxSleeps;
    uint32_t amxLogged;
    HotSnap hotSnaps[kCpus][kHotSweeps];
};
State *gState;
unsigned gMode;
uint32_t gCapKHz;
uint32_t gD0CapKHz;
uint32_t gD3CapKHz;
unsigned gX4Turbo;
uint32_t gRevotes;
IOLock *gLock;

uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
uint32_t lutKHz(uint32_t row) { return (row >> 30) ? kXoKHz * (row & 0xff) : kGpllHalfKHz; }

int pickLevel(uintptr_t va, bool skipSingleCoreTurbo, uint32_t capKHz, uint32_t *khzOut) {
    int best = -1, bestAny = -1;
    uint32_t bestKHz = 0, bestAnyKHz = 0, prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        uint32_t row = rd32(va, kRegFreqLut + i * 4);
        uint32_t khz = lutKHz(row);
        if (i > 0 && khz == prev) break;
        prev = khz;
        if (capKHz && khz > capKHz) continue;
        if (khz >= bestAnyKHz) { bestAny = (int)i; bestAnyKHz = khz; }
        if (skipSingleCoreTurbo && ((row >> 16) & 7) == 1) continue;
        if (khz >= bestKHz) { best = (int)i; bestKHz = khz; }
    }
    if (best < 0) { best = bestAny; bestKHz = bestAnyKHz; }
    if (khzOut) *khzOut = bestKHz;
    return best;
}

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, kWindowSize);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    w.voted = -1;
    return w.va != 0;
}

void writePerfState(uintptr_t va, unsigned d, uint32_t level) {
    wr32(va, kRegPerfState, level);
    if (rd32(va, kRegDcvsCtrl) & 1) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c)
            wr32(va, kRegPerfState + c * 4, level);
    }
}

bool perfStateNeedsRevote(uintptr_t va, unsigned d, uint32_t level) {
    if ((rd32(va, kRegPerfState) & 0xff) != level) return true;
    if (rd32(va, kRegDcvsCtrl) & 1) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c) {
            if ((rd32(va, kRegPerfState + c * 4) & 0xff) != level) return true;
        }
    }
    return false;
}

void voteDomain(unsigned d) {
    Window &w = gState->domain[d];
    uint32_t khz = 0;
    const bool x4Turbo = (d == 2 && gX4Turbo == 1);
    const bool d3Default = (d == 3 && !gD3CapKHz);
    uint32_t cap = x4Turbo ? 3400000u : (gCapKHz ? gCapKHz : 3150000u); // Match d3 3148 MHz ceiling unless cpufreq-x4-turbo=1 unlocks d2 X4 3302 MHz
    if (d == 0 && gD0CapKHz) cap = gD0CapKHz;
    if (d == 3) cap = gD3CapKHz ? gD3CapKHz : 3150000u; // Keep d3 at 3148 MHz across cpu2-4 unless cpufreq-d3-cap overrides it
    int level = pickLevel(w.va, !x4Turbo && !d3Default, cap, &khz);
    if (level < 0) return;
    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
    writePerfState(w.va, d, (uint32_t)level);
    w.voted = level;
    w.votedKHz = khz;
}

struct DomainSnap {
    uint32_t st[kDomains];
    uint32_t en[kDomains];
    uint32_t ctrl[kDomains];
    uint32_t ps[kDomains][3];
};

void sampleDomains(DomainSnap &snap) {
    for (unsigned d = 0; d < kDomains; ++d) {
        snap.st[d] = 0;
        snap.en[d] = 0;
        snap.ctrl[d] = 0;
        for (unsigned c = 0; c < 3; ++c) snap.ps[d][c] = 0;
        if (!gState->domain[d].va) continue;
        snap.st[d] = (rd32(gState->domain[d].va, kRegDomainState) & 0xff) * kXoKHz / 1000;
        snap.en[d] = rd32(gState->domain[d].va, kRegEnable) & 1;
        snap.ctrl[d] = rd32(gState->domain[d].va, kRegDcvsCtrl);
        for (unsigned c = 0; c < kDomainCpus[d]; ++c) {
            snap.ps[d][c] = rd32(gState->domain[d].va, kRegPerfState + c * 4) & 0xff;
        }
    }
}

void refreshRow() {
    char *out = native_cpufreq_row;
    const size_t cap = sizeof(native_cpufreq_row);
    unsigned n = (unsigned)snprintf(out, cap, "CF4S");
    for (unsigned d = 0; d < kDomains && n < cap; ++d) {
        Window &w = gState->domain[d];
        if (!w.va) { n += (unsigned)snprintf(out + n, cap - n, " d%u:nm", d); continue; }
        uint32_t state = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz / 1000;
        n += (unsigned)snprintf(out + n, cap - n, " d%u:%u/%u", d, state, w.votedKHz / 1000);
    }
}
} // namespace

extern "C" void sheng_cpufreq_poll(void) {
    if (!gMode || !gLock || !gState) return;
    IOLockLock(gLock);
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gState->domain[d];
        if (!w.va || gMode < 3 || !(rd32(w.va, kRegEnable) & 1)) continue;
        if (w.voted == -1) {
            voteDomain(d);
        } else if (w.voted >= 0 && perfStateNeedsRevote(w.va, d, (uint32_t)w.voted)) {
            writePerfState(w.va, d, (uint32_t)w.voted);
            ++gRevotes;
        }
    }
    refreshRow();
    native_cpufreq_stage = 2;
    IOLockUnlock(gLock);
}

extern "C" void nt01_cpufreq_log(const char *tag) {
    sheng_cpufreq_poll();
    if (!gLock || !gState) {
        IOLog("NT01_CPUFREQ [%s] disabled mode=%u\n", tag ? tag : "?", gMode);
        return;
    }
    IOLockLock(gLock);
    DomainSnap snap;
    sampleDomains(snap);
    unsigned busy[kCpus] = {};
    uint64_t dirq[kCpus] = {};
    uint64_t dipi[kCpus] = {};
    uint64_t dtmr[kCpus] = {};
    uint64_t dsig[16] = {};
    uint64_t dsipi[16] = {};
    uint64_t matSrc[kCpus] = {};
    uint64_t matTo2[kCpus] = {};
    uint64_t sipiRefAddr = 0;
    bool logRef = false;
    const uint64_t now = mach_absolute_time();
    const uint64_t dt = gState->lastIdleAbs ? (now - gState->lastIdleAbs) : 0;
    if (cpu_datap != nullptr) {
        for (unsigned c = 0; c < kCpus; ++c) {
            const void *cd = cpu_datap((int)c);
            if (!cd) continue;
            const uint64_t irq = *reinterpret_cast<const uint64_t *>(reinterpret_cast<uintptr_t>(cd) + 0x210);
            const uint64_t ipi = *reinterpret_cast<const uint64_t *>(reinterpret_cast<uintptr_t>(cd) + 0x220);
            const uint64_t tmr = *reinterpret_cast<const uint64_t *>(reinterpret_cast<uintptr_t>(cd) + 0x230);
            if (dt > 0) {
                dirq[c] = irq - gState->lastIrq[c];
                dipi[c] = ipi - gState->lastIpi[c];
                dtmr[c] = tmr - gState->lastTmr[c];
            }
            gState->lastIrq[c] = irq;
            gState->lastIpi[c] = ipi;
            gState->lastTmr[c] = tmr;
        }
    }
    const bool hasIpi = (&nt01_ipi_stats_ptr != nullptr);
    const bool hasSipi = (&nt01_sipi_stats_ptr != nullptr);
    const bool hasTcall = (&nt01_tcall_stats_ptr != nullptr);
    if (hasIpi) {
        for (unsigned i = 0; i < 16; ++i) {
            const uint64_t v = __atomic_load_n(&gState->ipiStats.sig_cnt[i], __ATOMIC_RELAXED);
            if (dt > 0) dsig[i] = v - gState->lastIpiSig[i];
            gState->lastIpiSig[i] = v;
        }
        for (unsigned s = 0; s < kCpus; ++s) {
            for (unsigned d = 0; d < kCpus; ++d) {
                const uint64_t v = __atomic_load_n(&gState->ipiStats.mat[s][d], __ATOMIC_RELAXED);
                const uint64_t delta = (dt > 0) ? (v - gState->lastMat[s][d]) : 0ULL;
                gState->lastMat[s][d] = v;
                matSrc[s] += delta;
                if (d == 2u) matTo2[s] = delta;
            }
        }
    }
    if (hasSipi) {
        sipiRefAddr = __atomic_load_n(&gState->sipiStats.ref_addr, __ATOMIC_RELAXED);
        if (sipiRefAddr && !gState->refLogged) {
            gState->refLogged = true;
            logRef = true;
        }
        for (unsigned i = 0; i < 16; ++i) {
            const uint64_t v = __atomic_load_n(&gState->sipiStats.ev[i], __ATOMIC_RELAXED);
            if (dt > 0) dsipi[i] = v - gState->lastSipiEv[i];
            gState->lastSipiEv[i] = v;
        }
        for (unsigned i = 0; i < kSipiSlots; ++i) {
            gState->sipiSnap.cnt[i] = __atomic_exchange_n(&gState->sipiStats.cnt[i], 0ULL, __ATOMIC_RELAXED);
            gState->sipiSnap.cont[i] = __atomic_load_n(&gState->sipiStats.cont[i], __ATOMIC_RELAXED);
            gState->sipiSnap.param[i] = __atomic_load_n(&gState->sipiStats.param[i], __ATOMIC_RELAXED);
            gState->sipiSnap.pri[i] = __atomic_load_n(&gState->sipiStats.pri[i], __ATOMIC_RELAXED);
            for (unsigned fi = 0; fi < 6; ++fi) {
                gState->sipiSnap.w_ra[i][fi] = __atomic_load_n(&gState->sipiStats.w_ra[i][fi], __ATOMIC_RELAXED);
            }
            memcpy(gState->sipiSnap.w_name[i], gState->sipiStats.w_name[i], 16);
            gState->sipiSnap.w_name[i][15] = '\0';
            gState->sipiSnap.tid[i] = __atomic_exchange_n(&gState->sipiStats.tid[i], 0ULL, __ATOMIC_RELAXED);
            gState->sipiSnap.src_cnt[i] = __atomic_exchange_n(&gState->sipiStats.src_cnt[i], 0ULL, __ATOMIC_RELAXED);
            gState->sipiSnap.src_pri[i] = __atomic_load_n(&gState->sipiStats.src_pri[i], __ATOMIC_RELAXED);
            for (unsigned fi = 0; fi < 6; ++fi) {
                gState->sipiSnap.s_ra[i][fi] = __atomic_load_n(&gState->sipiStats.s_ra[i][fi], __ATOMIC_RELAXED);
            }
            memcpy(gState->sipiSnap.s_name[i], gState->sipiStats.s_name[i], 16);
            gState->sipiSnap.s_name[i][15] = '\0';
            gState->sipiSnap.src_tid[i] = __atomic_exchange_n(&gState->sipiStats.src_tid[i], 0ULL, __ATOMIC_RELAXED);
        }
    }
    if (hasTcall) {
        for (unsigned i = 0; i < kTcallSlots; ++i) {
            gState->tcallSnap.cnt[i] = __atomic_exchange_n(&gState->tcallStats.cnt[i], 0ULL, __ATOMIC_RELAXED);
            gState->tcallSnap.func[i] = __atomic_exchange_n(&gState->tcallStats.func[i], 0ULL, __ATOMIC_RELAXED);
        }
    }
    if (sheng_cpu_idle_mach != nullptr) {
        for (unsigned c = 0; c < kCpus; ++c) {
            const uint64_t idle = sheng_cpu_idle_mach((int)c);
            const uint64_t spent = idle - gState->lastIdle[c];
            gState->lastIdle[c] = idle;
            if (dt > 0) {
                busy[c] = spent >= dt ? 0u : (unsigned)(1000ULL - (spent * 1000ULL) / dt);
            }
        }
        gState->lastIdleAbs = now;
    }
    IOLog("NT01_CF %s m%u %u/%u %u/%u %u/%u %u/%u revotes=%u\n",
          tag ? tag : "?", gMode,
          snap.st[0], snap.ps[0][0], snap.st[1], snap.ps[1][0],
          snap.st[2], snap.ps[2][0], snap.st[3], snap.ps[3][0], gRevotes);
    IOLog("NT01_CF_X %s c=%x,%x,%x,%x d0=%u,%u d1=%u,%u d3=%u,%u,%u busy=%u,%u,%u,%u,%u,%u,%u,%u\n",
          tag ? tag : "?", snap.ctrl[0], snap.ctrl[1], snap.ctrl[2], snap.ctrl[3],
          snap.ps[0][0], snap.ps[0][1], snap.ps[1][0], snap.ps[1][1],
          snap.ps[3][0], snap.ps[3][1], snap.ps[3][2],
          busy[0], busy[1], busy[2], busy[3], busy[4], busy[5], busy[6], busy[7]);
    if (cpu_datap != nullptr && dt > 0) {
        IOLog("NT01_CF_IRQ %s irq=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu tmr=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu ipi=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
              tag ? tag : "?",
              (unsigned long long)dirq[0], (unsigned long long)dirq[1], (unsigned long long)dirq[2], (unsigned long long)dirq[3],
              (unsigned long long)dirq[4], (unsigned long long)dirq[5], (unsigned long long)dirq[6], (unsigned long long)dirq[7],
              (unsigned long long)dtmr[0], (unsigned long long)dtmr[1], (unsigned long long)dtmr[2], (unsigned long long)dtmr[3],
              (unsigned long long)dtmr[4], (unsigned long long)dtmr[5], (unsigned long long)dtmr[6], (unsigned long long)dtmr[7],
              (unsigned long long)dipi[0], (unsigned long long)dipi[1], (unsigned long long)dipi[2], (unsigned long long)dipi[3],
              (unsigned long long)dipi[4], (unsigned long long)dipi[5], (unsigned long long)dipi[6], (unsigned long long)dipi[7]);
    }
    if (dt > 0 && hasIpi) {
        IOLog("NT01_CF_IPI %s tot=%llu nop=%llu ast=%llu xcall=%llu ximm=%llu tloc=%llu def=%llu mnt=%llu oth=%llu defer=%llu self=%llu\n",
              tag ? tag : "?",
              (unsigned long long)dsig[0], (unsigned long long)dsig[1], (unsigned long long)dsig[2],
              (unsigned long long)dsig[3], (unsigned long long)dsig[4], (unsigned long long)dsig[5],
              (unsigned long long)dsig[6], (unsigned long long)dsig[7], (unsigned long long)dsig[8],
              (unsigned long long)dsig[9], (unsigned long long)dsig[10]);
        IOLog("NT01_CF_MAT %s src=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu to2=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
              tag ? tag : "?",
              (unsigned long long)matSrc[0], (unsigned long long)matSrc[1], (unsigned long long)matSrc[2], (unsigned long long)matSrc[3],
              (unsigned long long)matSrc[4], (unsigned long long)matSrc[5], (unsigned long long)matSrc[6], (unsigned long long)matSrc[7],
              (unsigned long long)matTo2[0], (unsigned long long)matTo2[1], (unsigned long long)matTo2[2], (unsigned long long)matTo2[3],
              (unsigned long long)matTo2[4], (unsigned long long)matTo2[5], (unsigned long long)matTo2[6], (unsigned long long)matTo2[7]);
    }
    if (logRef) {
        IOLog("NT01_CF_REF sched_ipi_action=0x%llx\n", (unsigned long long)sipiRefAddr);
    }
    if (dt > 0 && hasSipi) {
        IOLog("NT01_CF_SIPI %s spill=%llu/%llu smt=%llu/%llu rebal=%llu/%llu bnd=%llu/%llu rt=%llu/%llu prt=%llu/%llu pnrt=%llu/%llu\n",
              tag ? tag : "?",
              (unsigned long long)dsipi[0], (unsigned long long)dsipi[1],
              (unsigned long long)dsipi[2], (unsigned long long)dsipi[3],
              (unsigned long long)dsipi[4], (unsigned long long)dsipi[5],
              (unsigned long long)dsipi[6], (unsigned long long)dsipi[7],
              (unsigned long long)dsipi[8], (unsigned long long)dsipi[9],
              (unsigned long long)dsipi[10], (unsigned long long)dsipi[11],
              (unsigned long long)dsipi[12], (unsigned long long)dsipi[13]);
        unsigned topW[6] = {}, topS[6] = {};
        auto pickTop6 = [](const uint64_t *vals, unsigned *outIdx) {
            bool used[kSipiSlots] = {};
            for (unsigned k = 0; k < 6; ++k) {
                unsigned best = 0;
                uint64_t bestVal = 0;
                bool found = false;
                for (unsigned i = 0; i < kSipiSlots; ++i) {
                    if (used[i]) continue;
                    if (!found || vals[i] > bestVal) {
                        best = i;
                        bestVal = vals[i];
                        found = true;
                    }
                }
                used[best] = true;
                outIdx[k] = best;
            }
        };
        pickTop6(gState->sipiSnap.cnt, topW);
        pickTop6(gState->sipiSnap.src_cnt, topS);
        auto fmtKey = [](uint64_t key, char *buf, size_t cap) {
            if (key & (1ULL << 63)) snprintf(buf, cap, "c%llu", (unsigned long long)(key & 7ULL));
            else snprintf(buf, cap, "%llu", (unsigned long long)key);
        };
        char wb[6][24];
        for (unsigned i = 0; i < 6; ++i) fmtKey(gState->sipiSnap.tid[topW[i]], wb[i], sizeof(wb[i]));
        auto nmStr = [](const char *s) -> const char * { return (s && s[0]) ? s : "?"; };
        IOLog("NT01_CF_SIPI_W %s %s/%s(%llu):%llu %s/%s(%llu):%llu %s/%s(%llu):%llu %s/%s(%llu):%llu %s/%s(%llu):%llu %s/%s(%llu):%llu\n",
              tag ? tag : "?",
              nmStr(gState->sipiSnap.w_name[topW[0]]), wb[0], (unsigned long long)gState->sipiSnap.pri[topW[0]], (unsigned long long)gState->sipiSnap.cnt[topW[0]],
              nmStr(gState->sipiSnap.w_name[topW[1]]), wb[1], (unsigned long long)gState->sipiSnap.pri[topW[1]], (unsigned long long)gState->sipiSnap.cnt[topW[1]],
              nmStr(gState->sipiSnap.w_name[topW[2]]), wb[2], (unsigned long long)gState->sipiSnap.pri[topW[2]], (unsigned long long)gState->sipiSnap.cnt[topW[2]],
              nmStr(gState->sipiSnap.w_name[topW[3]]), wb[3], (unsigned long long)gState->sipiSnap.pri[topW[3]], (unsigned long long)gState->sipiSnap.cnt[topW[3]],
              nmStr(gState->sipiSnap.w_name[topW[4]]), wb[4], (unsigned long long)gState->sipiSnap.pri[topW[4]], (unsigned long long)gState->sipiSnap.cnt[topW[4]],
              nmStr(gState->sipiSnap.w_name[topW[5]]), wb[5], (unsigned long long)gState->sipiSnap.pri[topW[5]], (unsigned long long)gState->sipiSnap.cnt[topW[5]]);
        IOLog("NT01_CF_SIPI_S %s %s/%llu(%llu):%llu %s/%llu(%llu):%llu %s/%llu(%llu):%llu %s/%llu(%llu):%llu %s/%llu(%llu):%llu %s/%llu(%llu):%llu\n",
              tag ? tag : "?",
              nmStr(gState->sipiSnap.s_name[topS[0]]), (unsigned long long)gState->sipiSnap.src_tid[topS[0]], (unsigned long long)gState->sipiSnap.src_pri[topS[0]], (unsigned long long)gState->sipiSnap.src_cnt[topS[0]],
              nmStr(gState->sipiSnap.s_name[topS[1]]), (unsigned long long)gState->sipiSnap.src_tid[topS[1]], (unsigned long long)gState->sipiSnap.src_pri[topS[1]], (unsigned long long)gState->sipiSnap.src_cnt[topS[1]],
              nmStr(gState->sipiSnap.s_name[topS[2]]), (unsigned long long)gState->sipiSnap.src_tid[topS[2]], (unsigned long long)gState->sipiSnap.src_pri[topS[2]], (unsigned long long)gState->sipiSnap.src_cnt[topS[2]],
              nmStr(gState->sipiSnap.s_name[topS[3]]), (unsigned long long)gState->sipiSnap.src_tid[topS[3]], (unsigned long long)gState->sipiSnap.src_pri[topS[3]], (unsigned long long)gState->sipiSnap.src_cnt[topS[3]],
              nmStr(gState->sipiSnap.s_name[topS[4]]), (unsigned long long)gState->sipiSnap.src_tid[topS[4]], (unsigned long long)gState->sipiSnap.src_pri[topS[4]], (unsigned long long)gState->sipiSnap.src_cnt[topS[4]],
              nmStr(gState->sipiSnap.s_name[topS[5]]), (unsigned long long)gState->sipiSnap.src_tid[topS[5]], (unsigned long long)gState->sipiSnap.src_pri[topS[5]], (unsigned long long)gState->sipiSnap.src_cnt[topS[5]]);
        for (unsigned k = 0; k < 3; ++k) {
            const unsigned idx = topW[k];
            if (gState->sipiSnap.cnt[idx] == 0) break;
            IOLog("NT01_CF_WK %s #%u nm=%s k=%s pri=%llu cnt=%llu cont=0x%llx p=0x%llx ra=0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx\n",
                  tag ? tag : "?", k, nmStr(gState->sipiSnap.w_name[idx]), wb[k],
                  (unsigned long long)gState->sipiSnap.pri[idx],
                  (unsigned long long)gState->sipiSnap.cnt[idx],
                  (unsigned long long)gState->sipiSnap.cont[idx],
                  (unsigned long long)gState->sipiSnap.param[idx],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][0],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][1],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][2],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][3],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][4],
                  (unsigned long long)gState->sipiSnap.w_ra[idx][5]);
        }
        for (unsigned k = 0; k < 3; ++k) {
            const unsigned idx = topS[k];
            if (gState->sipiSnap.src_cnt[idx] == 0) break;
            IOLog("NT01_CF_SR %s #%u nm=%s tid=%llu pri=%llu cnt=%llu ra=0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx\n",
                  tag ? tag : "?", k, nmStr(gState->sipiSnap.s_name[idx]),
                  (unsigned long long)gState->sipiSnap.src_tid[idx],
                  (unsigned long long)gState->sipiSnap.src_pri[idx],
                  (unsigned long long)gState->sipiSnap.src_cnt[idx],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][0],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][1],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][2],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][3],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][4],
                  (unsigned long long)gState->sipiSnap.s_ra[idx][5]);
        }
    }
    if (dt > 0 && hasTcall) {
        unsigned topT[6] = {};
        bool usedT[kTcallSlots] = {};
        for (unsigned k = 0; k < 6; ++k) {
            unsigned best = 0;
            uint64_t bestVal = 0;
            bool found = false;
            for (unsigned i = 0; i < kTcallSlots; ++i) {
                if (usedT[i]) continue;
                if (!found || gState->tcallSnap.cnt[i] > bestVal) {
                    best = i;
                    bestVal = gState->tcallSnap.cnt[i];
                    found = true;
                }
            }
            usedT[best] = true;
            topT[k] = best;
        }
        IOLog("NT01_CF_TCALL %s 0x%llx:%llu 0x%llx:%llu 0x%llx:%llu 0x%llx:%llu 0x%llx:%llu 0x%llx:%llu\n",
              tag ? tag : "?",
              (unsigned long long)gState->tcallSnap.func[topT[0]], (unsigned long long)gState->tcallSnap.cnt[topT[0]],
              (unsigned long long)gState->tcallSnap.func[topT[1]], (unsigned long long)gState->tcallSnap.cnt[topT[1]],
              (unsigned long long)gState->tcallSnap.func[topT[2]], (unsigned long long)gState->tcallSnap.cnt[topT[2]],
              (unsigned long long)gState->tcallSnap.func[topT[3]], (unsigned long long)gState->tcallSnap.cnt[topT[3]],
              (unsigned long long)gState->tcallSnap.func[topT[4]], (unsigned long long)gState->tcallSnap.cnt[topT[4]],
              (unsigned long long)gState->tcallSnap.func[topT[5]], (unsigned long long)gState->tcallSnap.cnt[topT[5]]);
    }
    if (armcpu_stats_row != nullptr) {
        char wakeRow[192];
        wakeRow[0] = '\0';
        if (armcpu_stats_row(0, wakeRow, sizeof(wakeRow)) && wakeRow[0]) {
            IOLog("NT01_CF_WAKE %s %s\n", tag ? tag : "?", wakeRow);
        }
    }
    if (dt > 0 && cpu_to_processor != nullptr) {
        bool anyHot = false;
        for (unsigned c = 0; c < kCpus; ++c) {
            if (busy[c] >= 450u) { anyHot = true; break; }
        }
        if (anyHot) {
            memset(gState->hotSnaps, 0, sizeof(gState->hotSnaps));
            for (unsigned s = 0; s < kHotSweeps; ++s) {
                if (s > 0) IODelay(400);
                for (unsigned c = 0; c < kCpus; ++c) {
                    if (busy[c] < 450u) continue;
                    HotSnap &hs = gState->hotSnaps[c][s];
                    processor_t p = cpu_to_processor((int)c);
                    if (!p) continue;
                    const void *cd = cpu_datap ? cpu_datap((int)c) : nullptr;
                    const uintptr_t pAddr = reinterpret_cast<uintptr_t>(p);
                    hs.st = *reinterpret_cast<const int32_t *>(pAddr + 0x00);
                    hs.pri = *reinterpret_cast<const int32_t *>(pAddr + 0x28);
                    thread_t pActTh = *reinterpret_cast<const thread_t *>(pAddr + 0x08);
                    thread_t idleTh = *reinterpret_cast<const thread_t *>(pAddr + 0x10);
                    thread_t cdActTh = cd ? *reinterpret_cast<const thread_t *>(reinterpret_cast<uintptr_t>(cd) + 0x30) : nullptr;
                    thread_t actTh = cdActTh ? cdActTh : pActTh;
                    hs.th = actTh;
                    hs.isIdle = (actTh == nullptr || actTh == idleTh) ? 1u : 0u;
                    strlcpy(hs.pname, "idle", sizeof(hs.pname));
                    if (!hs.isIdle && actTh != nullptr) {
                        strlcpy(hs.pname, "kern", sizeof(hs.pname));
                        hs.tid = thread_tid(actTh);
                        hs.cont = *reinterpret_cast<const uintptr_t *>(reinterpret_cast<uintptr_t>(actTh) + 0xe0);
                        task_t task = get_threadtask(actTh);
                        struct proc *proc = (task && get_bsdtask_info) ? reinterpret_cast<struct proc *>(get_bsdtask_info(task)) : nullptr;
                        hs.pid = (proc && proc_pid) ? proc_pid(proc) : 0;
                        if (hs.pid > 0 && proc_name) {
                            hs.pname[0] = '\0';
                            proc_name(hs.pid, hs.pname, sizeof(hs.pname));
                            if (!hs.pname[0]) strlcpy(hs.pname, "?", sizeof(hs.pname));
                        } else if (hs.pid == 0 && thread_get_thread_name != nullptr) {
                            char tname[64];
                            tname[0] = '\0';
                            thread_get_thread_name(actTh, tname);
                            if (tname[0]) snprintf(hs.pname, sizeof(hs.pname), "k:%s", tname);
                        }
                    }
                }
            }
        }
    }
    IOLockUnlock(gLock);
    if (dt > 0 && cpu_to_processor != nullptr) {
        for (unsigned c = 0; c < kCpus; ++c) {
            if (busy[c] < 450u) continue;
            for (unsigned s = 0; s < kHotSweeps; ++s) {
                const HotSnap &hs = gState->hotSnaps[c][s];
                bool dup = false;
                for (unsigned p = 0; p < s; ++p) {
                    const HotSnap &prev = gState->hotSnaps[c][p];
                    if (prev.isIdle == hs.isIdle && prev.pid == hs.pid && prev.tid == hs.tid) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                IOLog("NT01_CF_HOT %s c=%u s=%u busy=%u st=%d pri=%d idle=%u pid=%d tid=%llu cont=0x%llx name=%s dirq=%llu dtmr=%llu dipi=%llu\n",
                      tag ? tag : "?", c, s, busy[c], hs.st, hs.pri, hs.isIdle, hs.pid,
                      (unsigned long long)hs.tid, (unsigned long long)hs.cont, hs.pname,
                      (unsigned long long)dirq[c], (unsigned long long)dtmr[c], (unsigned long long)dipi[c]);
            }
        }
    }
    const unsigned freeMb = (&vm_page_free_count ? vm_page_free_count : 0u) >> 8;
    const unsigned actMb  = (&vm_page_active_count ? vm_page_active_count : 0u) >> 8;
    const unsigned inaMb  = (&vm_page_inactive_count ? vm_page_inactive_count : 0u) >> 8;
    const unsigned wirMb  = (&vm_page_wire_count ? vm_page_wire_count : 0u) >> 8;
    const unsigned spcMb  = (&vm_page_speculative_count ? vm_page_speculative_count : 0u) >> 8;
    IOLog("NT01_MEM %s free=%u act=%u inact=%u wire=%u spec=%u used=%u\n",
          tag ? tag : "?", freeMb, actMb, inaMb, wirMb, spcMb, actMb + wirMb);
    if (gState->amxCapEnabled) {
        IOLog("NT01_AMX %s pid=%u sleeps=%llu\n",
              tag ? tag : "?", gState->amxPid,
              (unsigned long long)__atomic_load_n(&gState->amxSleeps, __ATOMIC_RELAXED));
    }
}

extern "C" void nt01_amx_register(void *task, uint32_t pid) {
    if (!gState || !gState->amxCapEnabled || !task) return;
    gState->amxPid = pid;
    __atomic_store_n(&gState->amxStartAbs, mach_absolute_time(), __ATOMIC_RELEASE);
    __atomic_store_n(&gState->amxWinStartAbs, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&gState->amxWinCnt, 0ULL, __ATOMIC_RELEASE);
    if (&nt01_amx_task != nullptr) {
        __atomic_store_n(&nt01_amx_task, task, __ATOMIC_RELEASE);
    }
    IOLog("NT01_AMX reg pid=%u cap=%u\n", pid, gState->amxCapEnabled);
}

extern "C" void nt01_amx_on_launchd_send(uint32_t msg_id, uint64_t user_data, uint32_t send_size) {
    if (!gState || !gState->amxCapEnabled) return;
    if (user_data == 0 || send_size < 24u) return;

    const uint64_t now = mach_absolute_time();
    const uint64_t startAbs = __atomic_load_n(&gState->amxStartAbs, __ATOMIC_ACQUIRE);
    if (startAbs == 0 || now < startAbs + gState->amxGraceAbs) return;

    uint8_t raw[160];
    const size_t nbytes = send_size > sizeof(raw) ? sizeof(raw) : (size_t)send_size;
    if (copyin(user_data, raw, nbytes) != 0) return;

    // Only rate-limit the AudioAccessoryCommunication XPC storm; leave powerdxpc and other audio IPC unthrottled.
    static constexpr char kTarget[] = "AudioAccessory";
    static constexpr size_t kTargetLen = sizeof(kTarget) - 1;
    bool isTarget = false;
    if (nbytes >= 24u + kTargetLen) {
        for (size_t i = 24; i + kTargetLen <= nbytes; ++i) {
            if (memcmp(raw + i, kTarget, kTargetLen) == 0) {
                isTarget = true;
                break;
            }
        }
    }
    if (!isTarget) return;

    const uint64_t ws = __atomic_load_n(&gState->amxWinStartAbs, __ATOMIC_RELAXED);
    bool shouldSleep = false;
    if (ws == 0 || now < ws || (now - ws) >= gState->amxOneSecAbs) {
        __atomic_store_n(&gState->amxWinStartAbs, now, __ATOMIC_RELAXED);
        __atomic_store_n(&gState->amxWinCnt, 1ULL, __ATOMIC_RELAXED);
    } else {
        const uint64_t n = __atomic_add_fetch(&gState->amxWinCnt, 1ULL, __ATOMIC_RELAXED);
        if (n > 5ULL) {
            shouldSleep = true;
        }
    }
    if (!shouldSleep) return;

    const uint32_t logIdx = __atomic_fetch_add(&gState->amxLogged, 1u, __ATOMIC_RELAXED);
    if (logIdx < 5u) {
        char ascii[96];
        unsigned out = 0;
        unsigned run = 0;
        for (size_t i = 24; i < nbytes && out + 2 < sizeof(ascii); ++i) {
            const uint8_t ch = raw[i];
            if (ch >= 0x20 && ch <= 0x7e) {
                ascii[out++] = (char)ch;
                ++run;
            } else if (run > 0) {
                ascii[out++] = ' ';
                run = 0;
            }
        }
        ascii[out] = '\0';
        IOLog("NT01_AMX_MSG #%u id=0x%x sz=%u s=\"%s\"\n", logIdx, msg_id, send_size, ascii);
    }

    __atomic_add_fetch(&gState->amxSleeps, 1ULL, __ATOMIC_RELAXED);
    IOSleep(2000);
    __atomic_store_n(&gState->amxWinStartAbs, mach_absolute_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&gState->amxWinCnt, 0ULL, __ATOMIC_RELAXED);
}

extern "C" void sheng_cpufreq_probe(void) {
    unsigned mode = 0, capMHz = 3150, d0CapMHz = 0, d3CapMHz = 0, amxCap = 0; // Match d3 3148 MHz ceiling on d0..d2 (skipSingleCoreTurbo=true); opt-out via cpufreq=0
    PE_parse_boot_argn("cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("cpufreq-d0-cap", &d0CapMHz, sizeof(d0CapMHz));
    PE_parse_boot_argn("cpufreq-d3-cap", &d3CapMHz, sizeof(d3CapMHz));
    PE_parse_boot_argn("cpufreq-x4-turbo", &gX4Turbo, sizeof(gX4Turbo));
    PE_parse_boot_argn("nt01-amx-cap", &amxCap, sizeof(amxCap));
    gD0CapKHz = d0CapMHz * 1000;
    gD3CapKHz = d3CapMHz * 1000;
    if (!mode || gLock) return;
    gLock = IOLockAlloc();
    if (!gLock) return;
    gState = static_cast<State *>(IOMallocData(sizeof(State)));
    if (!gState) return;
    memset(gState, 0, sizeof(State));
    gState->amxCapEnabled = amxCap;
    nanoseconds_to_absolutetime(8000000000ULL, &gState->amxGraceAbs);
    nanoseconds_to_absolutetime(1000000000ULL, &gState->amxOneSecAbs);
    if (&nt01_ipi_stats_ptr != nullptr) __atomic_store_n(&nt01_ipi_stats_ptr, &gState->ipiStats, __ATOMIC_RELEASE);
    if (&nt01_sipi_stats_ptr != nullptr) __atomic_store_n(&nt01_sipi_stats_ptr, &gState->sipiStats, __ATOMIC_RELEASE);
    if (&nt01_tcall_stats_ptr != nullptr) __atomic_store_n(&nt01_tcall_stats_ptr, &gState->tcallStats, __ATOMIC_RELEASE);
    native_cpufreq_stage = 1;
    gCapKHz = capMHz * 1000;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gState->domain[d], kDomainBase[d]);
    {
        DomainSnap pre;
        sampleDomains(pre);
        IOLog("NT01_CF_PRE d0=%u/%u/%x:%u,%u d1=%u/%u/%x:%u,%u d2=%u/%u/%x:%u d3=%u/%u/%x:%u,%u,%u\n",
              pre.st[0], pre.en[0], pre.ctrl[0], pre.ps[0][0], pre.ps[0][1],
              pre.st[1], pre.en[1], pre.ctrl[1], pre.ps[1][0], pre.ps[1][1],
              pre.st[2], pre.en[2], pre.ctrl[2], pre.ps[2][0],
              pre.st[3], pre.en[3], pre.ctrl[3], pre.ps[3][0], pre.ps[3][1], pre.ps[3][2]);
    }
    gMode = mode;
    sheng_cpufreq_poll();
    IOLog("NT01_CF_VOTED d0=%u/%d d1=%u/%d d2=%u/%d d3=%u/%d\n",
          gState->domain[0].votedKHz / 1000, gState->domain[0].voted,
          gState->domain[1].votedKHz / 1000, gState->domain[1].voted,
          gState->domain[2].votedKHz / 1000, gState->domain[2].voted,
          gState->domain[3].votedKHz / 1000, gState->domain[3].voted);
    nt01_cpufreq_log("probe");
}
