#pragma once
#include "Nt01GmuRelease.h"

namespace Nt01GmuBacking {
using Nt01GmuRelease::Region;
struct Range { uint32_t address, requested, length; Region region; bool persistent; };
struct Layout { Range ranges[16]; unsigned count; uint32_t bytes; };
inline bool external(Region r) { return r==Region::Cache || r==Region::NoncachedKernel; }

inline bool layout(const Nt01GmuRelease::Prepared &fw,uint32_t pageSize,Layout &out) {
    if (pageSize!=4096 || fw.requirementCount>16 || fw.loadCount>16) return false;
    Layout plan{};
    for (unsigned i=0;i<fw.requirementCount;i++) {
        const auto &r=fw.requirements[i];
        if (!external(r.region)) continue;
        if (!r.bytes || (r.gmuAddress&(pageSize-1)) || r.bytes>UINT32_MAX-(pageSize-1)) return false;
        uint32_t n=(r.bytes+pageSize-1)&~(pageSize-1);
        if (r.gmuAddress>UINT32_MAX-n || plan.bytes>UINT32_MAX-n) return false;
        for (unsigned j=0;j<plan.count;++j) {
            auto &old=plan.ranges[j];
            if (old.address<r.gmuAddress+n && r.gmuAddress<old.address+old.length) return false;
        }
        plan.ranges[plan.count++]={r.gmuAddress,r.bytes,n,r.region,r.persistent};
        plan.bytes+=n;
    }
    if (!plan.count) return false;
    out=plan;
    return true;
}
inline int destination(const Layout &layout,const Nt01GmuRelease::Load &load) {
    if (!external(load.region) || !load.payload.size || !load.payload.data) return -1;
    for(unsigned i=0;i<layout.count;++i) {
        const auto &r=layout.ranges[i];
        if(r.region==load.region && load.gmuAddress>=r.address) {
            uint32_t offset=load.gmuAddress-r.address;
            if(offset<=r.requested && load.payload.size<=r.requested-offset) return static_cast<int>(i);
        }
    }
    return -1;
}
}
