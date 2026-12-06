#pragma once
#include <stdint.h>
namespace nt01cp {
constexpr uint32_t chip = 0x43051401;
struct GpuBuffer { uint64_t va, bytes; };
inline bool aligned_buffer(GpuBuffer b, uint64_t min_bytes) {
    return b.va != 0 && !(b.va & 3) && b.bytes >= min_bytes && b.va <= UINT64_MAX - (b.bytes - 1);
}
// Caller holds the resolved, validated Gen7 register-list allocation and GPU mapping.
inline bool init(uint32_t id, bool dms, GpuBuffer powerup, uint32_t (&out)[10]) {
    if (id != chip || !aligned_buffer(powerup, 12)) return false;
    const uint32_t p[10] = {0x70970001,0x08000000,0x70c80007,dms?0x14bu:0x94bu,3,0x20000000,2,
        uint32_t(powerup.va),uint32_t(powerup.va>>32),0x80000000};
    for (unsigned i=0;i<10;++i) out[i]=p[i];
    return true;
}
// Integration supplies its own private, pinned test allocation, using offset zero only.
inline bool scratch(uint32_t id,GpuBuffer private_test,uint32_t prior,uint32_t cookie,uint32_t (&out)[4]) {
    if (id!=chip || !aligned_buffer(private_test,8) || cookie==0 || cookie==prior) return false;
    out[0]=0x703d8003;
    out[1]=uint32_t(private_test.va); out[2]=uint32_t(private_test.va>>32); out[3]=cookie;
    return true;
}
struct Submission {uint32_t context,timestamp,cookie;};
struct Retirement {uint32_t context,timestamp; bool retired;};
inline bool completed(Submission s,Retirement r,bool synchronized,uint32_t observed,uint32_t actual_canary,uint32_t expected_canary) {
    return s.timestamp!=0 && s.cookie!=0 && r.retired && s.context==r.context && s.timestamp==r.timestamp &&
        synchronized && observed==s.cookie && actual_canary==expected_canary;
}
}
