#pragma once
#include <stdint.h>

struct Nt01SdeFacts {
    uint32_t owners[4]; // GCC, DISPCC, MMCX, GIC
    uint32_t clocks[12];
    uint32_t supply;
    uint32_t irqOwner;
    uint32_t irq[3];
    uint64_t address[4];
    uint64_t length[4];
    uint64_t segmentLength[4];
};

static inline bool nt01SdeResourcesMatch(const Nt01SdeFacts &f)
{
    static const uint32_t ids[] = {18, 2, 61, 62, 73, 64};
    static const uint64_t address[] = {0xae00000, 0xaeb0000, 0xaf80000, 0x400000};
    static const uint64_t length[] = {0x84000, 0x2008, 0x7000, 0x2000};
    for (unsigned i = 0; i < 4; i++) {
        if (!f.owners[i] || f.address[i] != address[i] ||
            f.length[i] != length[i] || f.segmentLength[i] < length[i]) return false;
        for (unsigned j = 0; j < i; j++)
            if (f.owners[i] == f.owners[j]) return false;
    }
    for (unsigned i = 0; i < 6; i++)
        if (f.clocks[2*i] != f.owners[i ? 1 : 0] || f.clocks[2*i+1] != ids[i]) return false;
    return f.supply == f.owners[2] && f.irqOwner == f.owners[3] &&
        f.irq[0] == 0 && f.irq[1] == 83 && f.irq[2] == 4;
}
