namespace {
// The v9 collection has limited space for kernel constants.
struct __attribute__((packed)) gw_phy_word {
    uint16_t offset;
    uint8_t value;
};
#include "pcie/WifiPciePhy.h"

constexpr bool nt01WifiPhyTableValid()
{
    for (const auto &step : gw_phy_sequence) {
        if ((step.offset & 3) || step.offset >= 0x2000)
            return false;
    }
    return sizeof(gw_phy_sequence) / sizeof(*gw_phy_sequence) == 114;
}
static_assert(nt01WifiPhyTableValid(), "NT01 PCIe PHY init sequence");

__attribute__((noinline)) bool nt01WifiWrite(volatile uint32_t &reg, uint32_t value)
{
    reg = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return reg == value;
}

bool nt01WifiReset(volatile uint32_t &reg, uint32_t old)
{
    if (!nt01WifiWrite(reg, old | 1u))
        return false;
    IODelay(1000);
    if (!nt01WifiWrite(reg, old & ~1u))
        return false;
    IODelay(1000);
    return true;
}

#include "Nt01WifiLink.inc"

int nt01WifiPhyTest(volatile uint32_t *gcc, volatile uint32_t *parf, volatile uint32_t *tlmm)
{
    constexpr uint32_t pipeMask = 1u << 4, pipeVote = 0x52008;
    constexpr uint32_t pcsStatus = 0x214, pcsPower = 0x240, pcsStart = 0x244, pcsReset = 0x200;
    auto &coreReset = gcc[kPcieBcr / 4], &phyReset = gcc[kPhyBcr / 4];
    auto &mux = gcc[kPipeMux / 4], &vote = gcc[pipeVote / 4];
    const uint32_t oldCore = coreReset, oldPhy = phyReset, oldMux = mux, oldVote = vote;
    if (oldCore == UINT32_MAX || oldPhy == UINT32_MAX || oldMux == UINT32_MAX ||
        oldVote == UINT32_MAX || (oldVote & pipeMask) || ((oldMux & 3) != 0 && (oldMux & 3) != 2)) {
        kprintf("NT01_WIFI_PHY guarded\n");
        return 20;
    }

    Window phy{}, dbi{};
    if (!mapWindow(phy, kPhy, 0x2000) || !mapWindow(dbi, kDbi, 0x1000)) {
        release(dbi);
        release(phy);
        return 20;
    }

    // Stock PCIe0 PARF setup. PERST stays asserted for the whole test.
    struct ParfWrite { uint16_t offset; uint32_t clear, set; };
    constexpr ParfWrite setup[] = {
        {0x1000, UINT32_MAX, 4}, {0x20, 1u << 5, 0}, {0x40, 1, 0},
        {0x350, UINT32_MAX, 0}, {0x0, UINT32_MAX, 0x365e},
        {0x174, 0, 1u << 4}, {0x22c, UINT32_MAX, 0}, {0x508, UINT32_MAX, 0},
        {0x358, UINT32_MAX, 0x4000000}, {0x1a8, 0, 1u << 31},
    };
    uint32_t before[sizeof(setup) / sizeof(*setup)]{};
    unsigned written = 0;
    uint32_t status = UINT32_MAX, root = UINT32_MAX;
    bool ok = nt01WifiReset(coreReset, oldCore) && nt01WifiReset(phyReset, oldPhy);
    if (ok) {
        const uint32_t ltssm = parf[kParfLtssm / 4];
        ok = ltssm != UINT32_MAX && !(ltssm & (1u << 8));
    }
    while (ok && written < sizeof(setup) / sizeof(*setup)) {
        const auto &step = setup[written];
        auto &reg = parf[step.offset / 4];
        const uint32_t old = reg;
        if (old == UINT32_MAX) {
            ok = false;
            break;
        }
        before[written++] = old;
        ok = nt01WifiWrite(reg, (old & ~step.clear) | step.set);
    }
    const bool phyStarted = ok;
    if (phyStarted) {
        for (const auto &step : gw_phy_sequence) {
            phy.va[step.offset / 4] = step.value;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        IODelay(1000);
        ok = nt01WifiWrite(mux, oldMux & ~3u) && nt01WifiWrite(vote, vote | pipeMask);
    }
    if (ok) {
        for (unsigned attempt = 0; attempt <= GW_STOCK_PHY_POLLS; ++attempt) {
            status = phy.va[pcsStatus / 4];
            if (status != UINT32_MAX && !(status & (1u << 6)))
                break;
            if (attempt < GW_STOCK_PHY_POLLS)
                IODelay(1000);
        }
        ok = status != UINT32_MAX && !(status & (1u << 6));
        if (ok) {
            root = dbi.va[0];
            ok = (root & 0xffffu) == 0x17cbu;
        }
    }

    const bool phyReady = ok;
    bool restored = true, linkReady = true;
    if (phyReady && Nt01Wifi::flagEnabled("nt01-wifi-link"))
        linkReady = nt01WifiLinkTest(parf, dbi.va, tlmm, restored);
    if (nt01WifiRuntime.config.va) {
        nt01WifiRuntime.dbi = dbi;
        release(phy);
        kprintf("NT01_WIFI_PHY complete=0 status=%08x root=%08x held=1\n", status, root);
        return Nt01Wifi::powerRuntimeOwned;
    }
    if (phyStarted) {
        const bool pipeOff = nt01WifiWrite(vote, vote & ~pipeMask);
        restored = pipeOff && restored;
        if (pipeOff) {
            restored = nt01WifiWrite(mux, (mux & ~3u) | (oldMux & 3u)) && restored;
            restored = nt01WifiWrite(phy.va[pcsStart / 4], 0) && restored;
            restored = nt01WifiWrite(phy.va[pcsReset / 4], 1) && restored;
            restored = nt01WifiWrite(phy.va[pcsPower / 4], 0) && restored;
        }
    }
    while (written) {
        --written;
        restored = nt01WifiWrite(parf[setup[written].offset / 4], before[written]) && restored;
    }
    restored = nt01WifiWrite(phyReset, oldPhy) && restored;
    restored = nt01WifiWrite(coreReset, oldCore) && restored;
    kprintf("NT01_WIFI_PHY complete=%d status=%08x root=%08x restored=%d\n",
            phyReady && restored ? 0 : 20, status, root, restored);
    release(dbi);
    release(phy);
    return !restored ? Nt01Wifi::powerRestoreUncertain : !phyReady ? 20 : linkReady ? 0 : 21;
}
}
