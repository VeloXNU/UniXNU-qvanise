#pragma once
#include <stdint.h>
#include <stddef.h>

namespace Nt01GmuCorner {
struct Selection { unsigned primaryIndex, secondaryIndex; uint16_t primaryLevel; };

// The zero at index zero is the off state. Later zeros pad the ARC array.
inline unsigned validLength(const uint16_t *words, unsigned count)
{
    if (!words || count<2 || count>32 || words[0]!=0) return 0;
    unsigned used=1;
    while (used<count && words[used]) {
        if (words[used]<words[used-1]) return 0;
        ++used;
    }
    for (unsigned i=used;i<count;++i)
        if (words[i]) return 0;
    return used>1?used:0;
}

// Gen7 setup_volt_dependency_tbl picks the first primary corner at least as
// high as requested, then the first eligible secondary corner, capped at max.
inline bool select(uint16_t requested, const uint16_t *primary,unsigned primaryCount,
                   const uint16_t *secondary,unsigned secondaryCount,Selection &out)
{
    unsigned pcount=validLength(primary,primaryCount), scount=validLength(secondary,secondaryCount);
    if (!pcount || !scount) return false;
    unsigned p=0;
    while (p<pcount && primary[p]<requested) ++p;
    if (p==pcount) return false;
    unsigned s=0;
    while (s+1<scount && secondary[s]<primary[p]) ++s;
    out={p,s,primary[p]};
    return true;
}
}
