#include "Nt01WifiDma.inc"

// The probe publishes these mappings only after it has verified the link.
// The worker starts once the RPMh transport has been returned to its owner.
struct Nt01WifiRuntime {
    Window atu, config, dbi, parf, tlmm;
    bool requested;
};
Nt01WifiRuntime nt01WifiRuntime{};

void nt01WifiStopEndpoint()
{
    using namespace Nt01Wifi;
    auto &hw = nt01WifiRuntime;
    if (hw.tlmm.va) {
        hw.tlmm.va[(resetPin * 0x1000 + 4) / 4] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(10);
        hw.tlmm.va[(enablePin * 0x1000 + 4) / 4] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    release(hw.atu);
    release(hw.config);
    release(hw.dbi);
    release(hw.parf);
    release(hw.tlmm);
    // Keep clocks, rail votes and the DMA arena until the Guard resets the
    // system. A failed initialization cannot prove all transactions drained.
}

void nt01WifiFirmwareStart()
{
    auto &hw = nt01WifiRuntime;
    auto *config = hw.config.va;
    auto *root = hw.dbi.va;
    auto *parf = hw.parf.va;
    Window bar{};
    unsigned stage = 1;
    do {
        if (!config || !root || !parf || !hw.atu.va || !hw.tlmm.va)
            break;
        const uint32_t command = config[1] & 0xffffu;
        const uint32_t rootCommand = root[1] & 0xffffu;
        if (config[0] != 0x110717cbu || command == 0xffffu || (command & 7) ||
            rootCommand == 0xffffu || (rootCommand & 4))
            break;

        stage = 2;
        // The freshly reset, dedicated root port owns this bypassed table.
        // BDF 01:00.0 hashes to slot 0x15; its stream is base 0x1400 + 1.
        auto &route = parf[0x2c00 / 4];
        const uint32_t bypass = route;
        if (bypass == UINT32_MAX || !(bypass & 1))
            break;
        auto *sid = parf + 0x2000 / 4;
        for (unsigned index = 0; index < 256; ++index)
            sid[index] = 0;
        if (!nt01WifiWrite(sid[0x15], 0x01000100u) ||
            !nt01WifiWrite(route, bypass & ~1u))
            break;

        stage = 3;
        // BAR sizing with Memory Space and Bus Master disabled.
        const uint32_t lo = config[4], hi = config[5];
        if ((lo & 7u) != 4u || hi == UINT32_MAX)
            break;
        config[4] = UINT32_MAX;
        config[5] = UINT32_MAX;
        __asm__ volatile("dsb sy" ::: "memory");
        const uint64_t mask = (uint64_t(config[5]) << 32) | (config[4] & ~15u);
        config[4] = lo;
        config[5] = hi;
        __asm__ volatile("dsb sy" ::: "memory");
        const uint64_t size = ~mask + 1;
        const uint64_t address = (kMemBase + size - 1) & ~(size - 1);
        if (size < 0x200000 || (size & (size - 1)) || size > kMemSize ||
            address < kMemBase || address > kMemBase + kMemSize - size)
            break;

        stage = 4;
        auto *memory = hw.atu.va + 0x200 / 4;
        const uint32_t region = memory[1];
        if (region == UINT32_MAX || (region & (1u << 31)))
            break;
        const uint32_t start = uint32_t(kMemBase), limit = uint32_t(kMemBase + kMemSize - 1);
        memory[0] = 0;
        memory[2] = start;
        memory[3] = 0;
        memory[4] = limit;
        memory[5] = start;
        memory[6] = 0;
        memory[8] = 0;
        memory[1] = 1u << 31;
        __asm__ volatile("dsb sy" ::: "memory");
        unsigned settle = 0;
        while (settle < 100 && memory[1] != (1u << 31)) {
            IODelay(100);
            ++settle;
        }
        if (settle == 100 || !nt01WifiWrite(root[0x20 / 4],
                (limit & 0xfff00000u) | ((start >> 16) & 0xfff0u)) ||
            !nt01WifiWrite(config[4], uint32_t(address) | (lo & 15u)) ||
            !nt01WifiWrite(config[5], 0) || !mapWindow(bar, address, 0x200000))
            break;
        stage = 5;
        // PCI status shares each Command dword and is write-one-to-clear.
        root[1] = rootCommand | 6u;
        config[1] = command | 6u;
        __asm__ volatile("dsb sy" ::: "memory");
        if ((root[1] & 0xffffu) != (rootCommand | 6u) ||
            (config[1] & 0xffffu) != (command | 6u))
            break;
        gCfg = config;
        gDbi = root;
        gBar0 = uint32_t(address) | (lo & 15u);
        nt01WifiRuntimeLog = true;
        native_wifi_stats[0] = 17;
        publishMac();
        uint32_t useMsi = 1;
        PE_parse_boot_argn("nt01-wifi-msi", &useMsi, sizeof(useMsi));
        if (useMsi) {
            constexpr uint32_t kParfIntAllMask = 0x22c, kParfIntMsiDev0_7 = 0x7f800000u;
            parf[kParfIntAllMask / 4] |= kParfIntMsiDev0_7;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        kprintf("NT01_WIFI_RUNTIME start bar=%x msi=%u parf_mask=%08x\n",
                gBar0, useMsi, parf[0x22c / 4]);
        wifiStack(bar.va, 0x200000, useMsi != 0,
                  nt01WifiDma.aperture.va ? &nt01WifiDma.aperture : nullptr, true);
    } while (false);
    nt01WifiRuntimeLog = false;
    kprintf("NT01_WIFI_RUNTIME stopped stage=%u\n", stage);
    nt01WifiStopEndpoint();
    release(bar);
}
