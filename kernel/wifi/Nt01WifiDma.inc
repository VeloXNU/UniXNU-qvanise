#include "pcie/WifiPcieSmmu.h"
#include "AppsSmmuLock.h"

struct Nt01WifiDmaContext {
    Window regs;
    IOBufferMemoryDescriptor *arena, *tables;
    uint64_t arenaPa, tablePa;
    volatile uint32_t *root, *perst;
    gws_state state;
    DmaWindow aperture;
};
Nt01WifiDmaContext nt01WifiDma{};
constexpr size_t nt01WifiArenaBytes = 128u << 20;

void nt01WifiReleaseUnusedDma()
{
    auto &dma = nt01WifiDma;
    if (dma.state.active || dma.state.quarantined)
        return;
    release(dma.regs);
    OSSafeReleaseNULL(dma.arena);
    OSSafeReleaseNULL(dma.tables);
}

bool nt01WifiPrepareDma()
{
    auto &dma = nt01WifiDma;
    constexpr IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
        kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone;
    dma.arena = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, nt01WifiArenaBytes, 0x200000);
    dma.tables = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, 0x4000, 0x4000);
    if (dma.arena && dma.tables)
        return true;
    nt01WifiReleaseUnusedDma();
    return false;
}

uint64_t nt01WifiContiguousPhysicalSpan(IOBufferMemoryDescriptor *buffer, IOByteCount bytes)
{
    uint64_t base = 0;
    for (IOByteCount offset = 0; offset < bytes;) {
        IOByteCount length = 0;
        const uint64_t address = buffer->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!offset)
            base = address;
        if (!address || !length || length > bytes - offset || address != base + offset) {
            kprintf("NT01_WIFI_DMA discontinuity offset=%llx address=%llx length=%llx expected=%llx\n",
                    (unsigned long long)offset, (unsigned long long)address,
                    (unsigned long long)length, (unsigned long long)(base + offset));
            return 0;
        }
        offset += length;
    }
    return base;
}

bool nt01WifiMapDma(volatile uint32_t *root, volatile uint32_t *tlmm)
{
    using namespace Nt01Wifi;
    auto &dma = nt01WifiDma;
    if (dma.aperture.va)
        return true;
    if (dma.state.quarantined)
        return false;
    constexpr uint64_t iova = 0x10000000;
    dma.root = root;
    dma.perst = tlmm + (resetPin * 0x1000 + 4) / 4;
    int status = GWS_ARGUMENT;
    bool ready = false;
    const bool mapped = dma.arena && dma.tables && mapWindow(dma.regs, 0x15000000, 0xd0000);
    if (!mapped)
        kprintf("NT01_WIFI_DMA windows arena=%u tables=%u regs=%u\n", bool(dma.arena), bool(dma.tables), mapped);
    if (mapped) {
        dma.arenaPa = nt01WifiContiguousPhysicalSpan(dma.arena, nt01WifiArenaBytes);
        dma.tablePa = nt01WifiContiguousPhysicalSpan(dma.tables, 0x4000);
        auto *tables = static_cast<uint64_t *>(dma.tables->getBytesNoCopy());
        auto *arena = static_cast<uint8_t *>(dma.arena->getBytesNoCopy());
        kprintf("NT01_WIFI_DMA allocation arena=%llx table=%llx va=%u/%u\n",
                (unsigned long long)dma.arenaPa, (unsigned long long)dma.tablePa, bool(arena), bool(tables));
        if (arena && tables && dma.arenaPa && dma.tablePa) {
            const gws_io io{
                &dma,
                [](void *ctx, unsigned offset) {
                    return static_cast<Nt01WifiDmaContext *>(ctx)->regs.va[offset / 4];
                },
                [](void *ctx, unsigned offset, uint32_t word) {
                    static_cast<Nt01WifiDmaContext *>(ctx)->regs.va[offset / 4] = word;
                    __asm__ volatile("dsb sy" ::: "memory");
                },
                [](void *, unsigned usec) { IODelay(usec); },
                [](void *ctx) {
                    const auto &own = *static_cast<Nt01WifiDmaContext *>(ctx);
                    return static_cast<int>(!(*own.perst & (input | output)) && !(own.root[1] & 4u));
                },
                [](void *ctx, uint64_t pa, size_t bytes) {
                    const auto &own = *static_cast<Nt01WifiDmaContext *>(ctx);
                    return static_cast<int>((pa == own.arenaPa && bytes == nt01WifiArenaBytes) ||
                                            (pa == own.tablePa && bytes == 0x4000));
                },
                [](void *, void *va, size_t bytes) {
                    auto *p = static_cast<uint8_t *>(va);
                    for (size_t off = 0; off < bytes; off += 64)
                        __asm__ volatile("dc civac, %0" :: "r"(p + off) : "memory");
                    __asm__ volatile("dsb sy" ::: "memory");
                },
            };
            AppsSmmuLock smmuGuard;
            if (!smmuGuard.ready()) {
                status = GWS_BUSY;
            } else {
                kprintf("NT01_WIFI_SMMU ids=%x/%x/%x\n",
                        gws_r(&io, 0x20), gws_r(&io, 0x24), gws_r(&io, 0x28));
                status = gws_take(&io, &dma.state, tables, dma.tablePa, dma.arenaPa, iova, nt01WifiArenaBytes);
                if (!status) {
                    ready = gws_aperture_readback(&dma.state, tables);
                    if (ready) {
                        dma.aperture = {arena, iova, nt01WifiArenaBytes};
                    } else {
                        status = gws_restore(&io, &dma.state);
                        if (!status)
                            status = GWS_TABLE_READBACK_FAILED;
                    }
                }
            }
        }
    }
    kprintf("NT01_WIFI_DMA ready=%u status=%d cb=%u slot=%u check=%x/%x/%x\n",
            ready, status, dma.state.cb, dma.state.slot,
            dma.state.check_offset, dma.state.check_value, dma.state.check_expected);
    if (!ready)
        nt01WifiReleaseUnusedDma();
    return ready;
}
