#pragma once
#include <stddef.h>
#include <stdint.h>
namespace nt01power {
constexpr uint32_t offsets[] = {
#include "Nt01PowerOffsets.inc"
};
constexpr unsigned pairs=sizeof(offsets)/sizeof(offsets[0]);
static_assert(pairs==74, "NT01 Gen7.9.x cold list");
struct ColdPage { uint32_t words[1024]; };
static_assert(sizeof(ColdPage)==4096, "KGSL page allocation");
// Call once on private zeroed memory, prior to publication to GPU. Caller owns the
// validated GX read view and has completed normal gen7_start register programming.
template<class ReadRegister>
bool capture(uint32_t chip, ColdPage &page, ReadRegister read) {
    if (chip != 0x43051401u) return false;
    for (unsigned i=0;i<1024;++i) if(page.words[i]) return false;
    uint32_t observed[pairs];
    for (unsigned i=0;i<pairs;++i) {
        if (!read(offsets[i],observed[i])) return false;
    }
    for (unsigned i=0;i<pairs;++i) {
        page.words[4+2*i]=offsets[i];
        page.words[5+2*i]=observed[i];
    }
    // LE lock header: gpu_req, cpu_req, turn, u8 IFPC/u8 preempt/u16 dynamic.
    page.words[3]=57u|(17u<<8);
    return true;
}
}
