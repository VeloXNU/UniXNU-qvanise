// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8650 (NT01 / qvanise) safe EPSS CPU frequency boost for unvoted secondary clusters (d0, d1, d2).
// NOTE: On SM8650 (base-03.dts), 0x17d90000 belongs to qcom,cpucp / qcom,dcvs-hw (NOT SM8550 osm-l3), so NEVER touch 0x17d90000!
// d3 (0x17d94000, cpu2-4) is already voted to 3148 MHz by UEFI; d1 (cpu5-6) boots at 499 MHz and d2 (cpu7 X4) boots at 480 MHz.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/mach_time.h>

extern "C" {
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
Window gDomain[kDomains];
unsigned gMode;
uint32_t gCapKHz;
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

void voteDomain(unsigned d) {
    Window &w = gDomain[d];
    if (d == 3) {
        // d3 (cpu2-4) is already voted by UEFI to 3148 MHz; keep read-only!
        w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
        w.voted = -2;
        w.votedKHz = w.preKHz;
        return;
    }
    uint32_t khz = 0;
    const uint32_t cap = gCapKHz ? gCapKHz : 3150000u; // Match d3 3148 MHz ceiling; skipSingleCoreTurbo=true skips 1-core boost
    int level = pickLevel(w.va, true, cap, &khz);
    if (level < 0) return;
    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
    wr32(w.va, kRegPerfState, (uint32_t)level);
    if (rd32(w.va, kRegDcvsCtrl) & 1) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c)
            wr32(w.va, kRegPerfState + c * 4, (uint32_t)level);
    }
    w.voted = level;
    w.votedKHz = khz;
}

void refreshRow() {
    char *out = native_cpufreq_row;
    const size_t cap = sizeof(native_cpufreq_row);
    unsigned n = (unsigned)snprintf(out, cap, "CF4S");
    for (unsigned d = 0; d < kDomains && n < cap; ++d) {
        Window &w = gDomain[d];
        if (!w.va) { n += (unsigned)snprintf(out + n, cap - n, " d%u:nm", d); continue; }
        uint32_t state = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz / 1000;
        n += (unsigned)snprintf(out + n, cap - n, " d%u:%u/%u", d, state, w.votedKHz / 1000);
    }
}
} // namespace

extern "C" void sheng_cpufreq_poll(void) {
    if (!gMode || !gLock) return;
    IOLockLock(gLock);
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gDomain[d];
        if (w.va && gMode >= 3 && w.voted == -1 && (rd32(w.va, kRegEnable) & 1)) voteDomain(d);
    }
    refreshRow();
    native_cpufreq_stage = 2;
    IOLockUnlock(gLock);
}

extern "C" void nt01_cpufreq_log(const char *tag) {
    sheng_cpufreq_poll();
    if (!gLock) {
        IOLog("NT01_CPUFREQ [%s] disabled mode=%u\n", tag ? tag : "?", gMode);
        return;
    }
    IOLockLock(gLock);
    uint32_t st[kDomains] = {};
    for (unsigned d = 0; d < kDomains; ++d) {
        if (gDomain[d].va) st[d] = (rd32(gDomain[d].va, kRegDomainState) & 0xff) * kXoKHz / 1000;
    }
    IOLog("NT01_CF %s m%u %u %u %u %u\n",
          tag ? tag : "?", gMode, st[0], st[1], st[2], st[3]);
    IOLockUnlock(gLock);
}

extern "C" void sheng_cpufreq_probe(void) {
    unsigned mode = 0, capMHz = 3150; // Match d3 3148 MHz ceiling on d0..d2 (skipSingleCoreTurbo=true); opt-out via cpufreq=0
    PE_parse_boot_argn("cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("cpufreq-cap", &capMHz, sizeof(capMHz));
    if (!mode || gLock) return;
    gLock = IOLockAlloc();
    if (!gLock) return;
    native_cpufreq_stage = 1;
    gCapKHz = capMHz * 1000;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gDomain[d], kDomainBase[d]);
    gMode = mode;
    sheng_cpufreq_poll();
    nt01_cpufreq_log("probe");
}
