#include "Nt01WifiRails.h"
#include "pcie/WifiPcieCesta.h"
#include "Nt01WifiPhy.inc"

namespace {
struct Nt01WifiCestaBus {
    Window crm[3];
    volatile uint32_t *gcc;
    volatile uint32_t *tlmm;
    volatile uint32_t *parf;
};

int nt01WifiCestaTest(volatile uint32_t *gcc, volatile uint32_t *tlmm)
{
    using namespace Nt01Wifi;
    Window parf{};
    Nt01WifiCestaBus bus{{}, gcc, tlmm, nullptr};
    // /soc/crm@1d01000 and PCIe0 pcie_sm from NT01 1.0.31 active.dtb.
    bool mapped = mapWindow(bus.crm[GCE_CRM], 0x1d01000, 0x3000) &&
        mapWindow(bus.crm[GCE_SM], 0x1d07000, 0x7000) &&
        mapWindow(bus.crm[GCE_CLOCK], 0x1d05000, 0x2000) &&
        mapWindow(parf, kParf, 0x3000);
    int status = GCE_GEOMETRY;
    int phyStatus = 0;
    gce_state state{};
    if (mapped) {
        bus.parf = parf.va;
        const gce_io io{
            &bus,
            [](void *ctx, unsigned region, unsigned offset) {
                return static_cast<Nt01WifiCestaBus *>(ctx)->crm[region].va[offset / 4];
            },
            [](void *ctx, unsigned region, unsigned offset, unsigned value) {
                static_cast<Nt01WifiCestaBus *>(ctx)->crm[region].va[offset / 4] = value;
                __asm__ volatile("dsb sy" ::: "memory");
            },
            [](void *, unsigned usec) { IODelay(usec); },
            [](void *ctx) {
                auto &regs = *static_cast<Nt01WifiCestaBus *>(ctx);
                const uint32_t perst = regs.tlmm[(resetPin * 0x1000 + 4) / 4];
                if (perst == UINT32_MAX || (perst & (input | output)))
                    return 0;
                const uint32_t reset = regs.gcc[kPcieBcr / 4];
                if (reset == UINT32_MAX)
                    return 0;
                if (reset & 1)
                    return 1;
                const uint32_t ltssm = regs.parf[kParfLtssm / 4];
                return static_cast<int>(ltssm != UINT32_MAX && !(ltssm & (1u << 8)));
            },
        };
        status = gce_take(&io, &state);
        kprintf("NT01_WIFI_CESTA ready=%d stage=%u offset=%x value=%x perf=%u nodes=%u\n",
                status, state.region, state.offset, state.value, state.perf_count, state.node_count);
        if (!status) {
            unsigned testPhy = 0;
            PE_parse_boot_argn("nt01-wifi-phy", &testPhy, sizeof(testPhy));
            if (testPhy == 1 || flagEnabled("nt01-wifi-link"))
                phyStatus = nt01WifiPhyTest(gcc, parf.va, tlmm);
            if (phyStatus == powerRuntimeOwned) {
                nt01WifiRuntime.parf = parf;
                parf = {};
            } else {
                status = gce_restore(&io, &state);
            }
        }
    }
    const int result = state.retained ? powerRestoreUncertain : status ? 19 : 0;
    if (phyStatus == powerRuntimeOwned)
        kprintf("NT01_WIFI_CESTA held=1\n");
    else
        kprintf("NT01_WIFI_CESTA complete=%d status=%d retained=%u\n", result, status, state.retained);
    release(parf);
    for (auto &window : bus.crm)
        release(window);
    return phyStatus == powerRestoreUncertain || phyStatus == powerRuntimeOwned
        ? phyStatus : result ? result : phyStatus;
}
}
