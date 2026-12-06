// QCOM pineapple GCC and TCSR clock tables, against NT01 active.dtb.
static int nt01WifiClockCheck(volatile uint32_t *gcc, volatile uint32_t *tlmm) {
    constexpr uint32_t gccVote0 = 0x52000, gccVote8 = 0x52008;
    constexpr uint32_t vote0 = (1u << 12) | (1u << 19) | (1u << 20) | (1u << 22);
    // Keep PIPE disabled until the PHY is initialized.
    constexpr uint32_t vote8 = 0x6f;
    constexpr uint32_t branches[] = {
        0x10064, 0x10074, 0x10050, 0x6b054, 0x6b020,
        0x6b02c, 0x6b038, 0x6b03c, 0x6b01c, 0x10058,
    };
    constexpr uint32_t aux = 0x6b074, rateChange = 0x6b058;
    constexpr uint32_t srcMode = 0x371f, xo = 1, hwControl = 1u << 20;
    constexpr uint32_t clockOff = 1u << 31;
    // CFG AHB and AUX run before training. AXI clocks can remain gated.
    constexpr unsigned requiredBranches = (1u << 6) | (1u << 7);
    Window refclk{};
    // /soc/clock-controller@1f40000 + tcsr_pcie_0_clkref_en at 0xb1100.
    if (!mapWindow(refclk, 0x1ff1000, 0x1000))
        return 15;
    auto *ref = refclk.va + 0x100 / 4;
    const uint32_t refWord = *ref;
    const uint32_t vote0Word = gcc[gccVote0 / 4], vote8Word = gcc[gccVote8 / 4];
    const uint32_t auxBefore = gcc[(aux + 4) / 4];
    const uint32_t rateBefore = gcc[(rateChange + 4) / 4];
    if (refWord == UINT32_MAX || vote0Word == UINT32_MAX || vote8Word == UINT32_MAX ||
        auxBefore == UINT32_MAX || rateBefore == UINT32_MAX) {
        release(refclk);
        return 15;
    }
    const uint32_t refBefore = refWord & 1;
    const uint32_t vote0Before = vote0Word & vote0;
    const uint32_t vote8Before = vote8Word & vote8;
    auto setBits = [](volatile uint32_t &reg, uint32_t mask, uint32_t bits) {
        const uint32_t current = reg;
        if ((current & mask) != bits)
            reg = (current & ~mask) | bits;
        return (reg & mask) == bits;
    };
    auto update = [&](uint32_t rcg, uint32_t cfg) {
        auto &cmd = gcc[rcg / 4];
        if (cmd & 1)
            return false;
        gcc[(rcg + 4) / 4] = cfg;
        cmd |= 1;
        return waitClear(&cmd, 1, 50) && gcc[(rcg + 4) / 4] == cfg;
    };
    bool auxChanged = false, rateChanged = false;
    bool ok = true;
    // QCOM RCG treats both HID=0 and HID=1 as divide-by-one when
    // SRC_SEL and M/N mode are zero. Keep the inherited XO configuration.
    if ((auxBefore & srcMode) > xo) {
        ok = !(vote8Before & (1u << 3)) && (gcc[0x6b03c / 4] & clockOff);
        if (ok) {
            auxChanged = true;
            ok = update(aux, (auxBefore & ~srcMode) | xo | hwControl);
        }
    }
    const bool auxReady = ok;
    if (ok && (rateBefore & srcMode) > xo) {
        ok = !(vote0Before & (1u << 22)) && (gcc[0x6b054 / 4] & clockOff);
        if (ok) {
            rateChanged = true;
            ok = update(rateChange, (rateBefore & ~srcMode) | xo | hwControl);
        }
    }
    const bool rateReady = ok;
    unsigned off = (1u << (sizeof(branches) / sizeof(branches[0]))) - 1;
    bool refReady = false, vote0Ready = false, vote8Ready = false;
    if (ok) {
        refReady = setBits(*ref, 1, 1);
        vote0Ready = refReady && setBits(gcc[gccVote0 / 4], vote0, vote0);
        vote8Ready = vote0Ready && setBits(gcc[gccVote8 / 4], vote8, vote8);
        ok = vote8Ready;
    }
    if (ok) {
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            off = (*ref & clockOff) ? 1u << 10 : 0;
            for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); ++i)
                if (gcc[branches[i] / 4] & clockOff)
                    off |= 1u << i;
            if (!(off & requiredBranches))
                break;
            IODelay(10);
        }
    }
    int cesta = 0;
    unsigned checkCesta = 0;
    PE_parse_boot_argn("nt01-wifi-cesta", &checkCesta, sizeof(checkCesta));
    if (ok && !(off & requiredBranches) &&
        (checkCesta == 1 || Nt01Wifi::flagEnabled("nt01-wifi-link"))) {
        cesta = nt01WifiCestaTest(gcc, tlmm);
    }
    if (cesta == Nt01Wifi::powerRestoreUncertain || cesta == Nt01Wifi::powerRuntimeOwned) {
        release(refclk);
        return cesta;
    }
    bool restored = setBits(gcc[gccVote8 / 4], vote8, vote8Before);
    restored = setBits(gcc[gccVote0 / 4], vote0, vote0Before) && restored;
    restored = setBits(*ref, 1, refBefore) && restored;
    if (rateChanged)
        restored = update(rateChange, rateBefore) && restored;
    if (auxChanged)
        restored = update(aux, auxBefore) && restored;
    release(refclk);
    const int result = !restored ? 17 : !ok || (off & requiredBranches) ? 16 : 0;
    kprintf("NT01_WIFI_CLOCKS complete=%d off=%03x aux=%08x rchng=%08x ok=%u/%u/%u/%u/%u\n",
            result, off, auxBefore, rateBefore, auxReady, rateReady, refReady, vote0Ready, vote8Ready);
    return result ? result : cesta;
}
