// The PHY test owns PCIe0, has reset the controller, and holds PERST low.
// Train the link and read configuration space while endpoint DMA stays off.
bool nt01WifiSetLtssm(volatile uint32_t &reg, bool enabled)
{
    constexpr uint32_t enable = 1u << 8;
    const uint32_t before = reg, wanted = enabled ? enable : 0;
    if (before == UINT32_MAX)
        return false;
    reg = (before & ~enable) | wanted;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t after = reg;
    return after != UINT32_MAX && (after & enable) == wanted;
}

// NativeUfs establishes the separate stream-0x1401 aperture before root mount.
// Check the installed translation and its page-by-page test before enabling DMA.
bool nt01WifiDmaReady()
{
    if (!&native_ufs_extra_stream || !&native_ufs_extra_va || !&native_ufs_extra_bytes ||
        !&native_ufs_extra_iova || !&native_ufs_extra_atos)
        return false;
    const uint32_t stream = native_ufs_extra_stream, iova = native_ufs_extra_iova;
    const uint32_t bytes = native_ufs_extra_bytes, tested = native_ufs_extra_atos[0];
    const uint32_t faults = native_ufs_extra_atos[1], mismatch = native_ufs_extra_atos[2];
    const bool ready = (stream & (1u << 31)) && native_ufs_extra_va && bytes == (128u << 20) &&
        iova == 0x10000000u && tested == bytes / 4096 && !faults && !mismatch &&
        !native_ufs_extra_atos[3];
    kprintf("NT01_WIFI_DMA ready=%u stream=%08x iova=%08x bytes=%u pages=%u faults=%u mismatches=%u\n",
            ready, stream, iova, bytes, tested, faults, mismatch);
    return ready;
}

#include "Nt01WifiRuntime.inc"

bool nt01WifiLinkTest(volatile uint32_t *parf, volatile uint32_t *dbi,
                      volatile uint32_t *tlmm, bool &restored)
{
    using namespace Nt01Wifi;
    constexpr unsigned clkreqPin = 95;
    constexpr uint32_t ltssmEnable = 1u << 8, atuEnable = 1u << 31;
    auto &perst = tlmm[(resetPin * 0x1000 + 4) / 4];
    auto &clkreq = tlmm[clkreqPin * 0x1000 / 4];
    auto &ltssm = parf[kParfLtssm / 4];
    const uint32_t clkreqBefore = clkreq, ltssmBefore = ltssm, perstBefore = perst;
    if (clkreqBefore == UINT32_MAX || (clkreqBefore & outputEnable) ||
        ((clkreqBefore & muxMask) > (1u << 2)) ||
        ltssmBefore == UINT32_MAX || (ltssmBefore & ltssmEnable) ||
        perstBefore == UINT32_MAX || (perstBefore & (input | output)))
        return false;

    Window atu{}, config{};
    bool ok = mapWindow(atu, kAtu, 0x1000) && mapWindow(config, kConfig, 0x1000);
    uint32_t vendor = UINT32_MAX, command = UINT32_MAX, subsystem = UINT32_MAX;
    uint32_t debug = UINT32_MAX, link = UINT32_MAX;
    uint64_t states = 0;
    uint32_t atuBefore[9]{};
    uint32_t gen2Before = 0, resetBefore = 0, timerBefore = 0, busesBefore = 0;
    bool pinsChanged = false, rootChanged = false, atuChanged = false;
    unsigned stage = 1;
    if (ok) {
        for (unsigned index = 0; index < 9; ++index) {
            if (index != 7)
                atuBefore[index] = atu.va[index];
        }
        ok = atuBefore[1] != UINT32_MAX && !(atuBefore[1] & atuEnable);
    }
    if (ok) {
        // GPIO95 pinctrl from NT01 stock DT: PCIe mux, pull-up, 2 mA.
        pinsChanged = true;
        ok = nt01WifiWrite(clkreq, (clkreqBefore & ~gpioFields) | 7u);
    }
    if (ok) {
        stage = 2;
        // Stock RC setup keeps its link capability and programs one lane for initial training.
        const uint32_t port = dbi[0x710 / 4];
        auto &resetOverride = parf[0x2c4 / 4];
        gen2Before = dbi[0x80c / 4];
        resetBefore = resetOverride;
        timerBefore = dbi[0x714 / 4];
        busesBefore = dbi[0x18 / 4];
        rootChanged = port != UINT32_MAX && gen2Before != UINT32_MAX && timerBefore != UINT32_MAX &&
            resetBefore != UINT32_MAX && busesBefore != UINT32_MAX && (port & 0xa0) == 0x20;
        ok = rootChanged &&
            nt01WifiWrite(dbi[0x80c / 4], (gen2Before & ~0x1f00u) | 0x100) &&
            nt01WifiWrite(resetOverride, (resetBefore & ~1u) | (1u << 8)) &&
            nt01WifiWrite(dbi[0x714 / 4], timerBefore | (1u << 5));
    }
    if (ok) {
        stage = 3;
        if (nt01WifiRuntime.requested && !nt01WifiDmaReady())
            ok = nt01WifiMapDma(dbi, tlmm);
    }
    if (ok) {
        IOSleep(100);
        perst = output;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(GW_STOCK_PERST_DELAY_US);
        ok = (perst & (input | output)) == (input | output) &&
            nt01WifiSetLtssm(ltssm, true);
    }
    if (ok) {
        stage = 4;
        ok = false;
        for (unsigned attempt = 0; attempt < GW_STOCK_LINK_POLLS; ++attempt) {
            IOSleep(5);
            debug = dbi[0xf28 / 4];
            link = dbi[0x80 / 4];
            if (debug == UINT32_MAX || link == UINT32_MAX)
                continue;
            states |= 1ull << ((debug >> 12) & 63);
            if ((debug & (1u << 10)) && (link & (1u << 29))) {
                ok = true;
                break;
            }
        }
    }
    if (ok) {
        stage = 5;
        auto *a = atu.va;
        ok = nt01WifiWrite(dbi[0x18 / 4], (busesBefore & 0xff000000u) | 0x10100);
        if (ok) {
            atuChanged = true;
            a[0] = 4;                          // outbound CFG0
            a[2] = static_cast<uint32_t>(kConfig);
            a[3] = 0;
            a[4] = static_cast<uint32_t>(kConfig + 0xfff);
            a[5] = 1u << 24;                   // bus 1, device 0, function 0
            a[6] = 0;
            a[8] = 0;                          // upper limit
            a[1] = atuEnable;
            __asm__ volatile("dsb sy" ::: "memory");
            ok = false;
            for (unsigned attempt = 0; attempt < 100; ++attempt) {
                const uint32_t ready = a[1];
                if (ready != UINT32_MAX && (ready & atuEnable)) {
                    ok = true;
                    break;
                }
                IODelay(100);
            }
        }
    }
    if (ok) {
        stage = 6;
        vendor = config.va[0];
        if (vendor == 0x110717cbu) {
            command = config.va[1] & 0xffffu;
            subsystem = config.va[0x2c / 4];
        }
        ok = vendor == 0x110717cbu && command != 0xffffu && !(command & 4);
        unsigned dmaProbe = 0;
        if (ok && PE_parse_boot_argn("nt01-wifi-dma", &dmaProbe, sizeof(dmaProbe)) && dmaProbe == 1)
            nt01WifiDmaReady();
        if (ok && nt01WifiRuntime.requested) {
            nt01WifiRuntime.atu = atu;
            nt01WifiRuntime.config = config;
            kprintf("NT01_WIFI_LINK result=0 stage=6 ep=%08x cmd=%x sub=%08x held=1\n",
                    vendor, command, subsystem);
            return true;
        }
    }
    unsigned cleanup = 0;
    if (pinsChanged) {
        perst = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(10);
        if (perst & (input | output))
            cleanup |= 1;
        if (!nt01WifiSetLtssm(ltssm, false))
            cleanup |= 2;
        if (!nt01WifiWrite(clkreq, clkreqBefore))
            cleanup |= 4;
    }
    if (atuChanged) {
        if (!nt01WifiWrite(atu.va[1], atuBefore[1])) {
            cleanup |= 8;
        } else {
            for (unsigned index = 0; index < 9; ++index) {
                if (index != 1 && index != 7 && !nt01WifiWrite(atu.va[index], atuBefore[index]))
                    cleanup |= 16;
            }
        }
    }
    if (rootChanged) {
        bool rootRestored = nt01WifiWrite(dbi[0x18 / 4], busesBefore);
        rootRestored = nt01WifiWrite(dbi[0x80c / 4], gen2Before) && rootRestored;
        rootRestored = nt01WifiWrite(dbi[0x714 / 4], timerBefore) && rootRestored;
        rootRestored = nt01WifiWrite(parf[0x2c4 / 4], resetBefore) && rootRestored;
        if (!rootRestored)
            cleanup |= 32;
    }
    restored = !cleanup && restored;
    release(config);
    release(atu);
    kprintf("NT01_WIFI_LINK result=%u stage=%u ep=%08x cmd=%x sub=%08x debug=%08x lnk=%08x states=%llx clean=%x\n",
            ok ? 0u : 1u, stage, vendor, command, subsystem, debug, link, (unsigned long long)states, cleanup);
    return ok;
}
