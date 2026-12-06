#pragma once
#include <stdint.h>
namespace GmuStartReply {
struct DualScratch {
    uint64_t gpuVa;
    uint32_t gmuVa;
    // Owner sets these only after proving both PTEs describe the same retained page.
    bool gpuOwned, gmuOwned, sameBacking, deviceSyncDone;
};
inline bool encode(const uint32_t *packet,unsigned available,unsigned seq,
                   const DualScratch &lease,uint32_t (&out)[12]){
    if(!packet || available!=11 || !seq || seq>4095)return false;
    const uint32_t hdr=packet[0];
    if((hdr&0xfffff)!=0xb14 || packet[1]!=1 || packet[2] || packet[3] ||
       packet[6] || !packet[7] || packet[8] || !packet[9] || packet[9]>64u*1024u*1024u)return false;
    const uint32_t flags=packet[4];
    const bool wantGfx=(flags&1u)!=0, wantGmu=(flags&8u)!=0;
    if(!wantGfx && !wantGmu)return false;
    if(!lease.deviceSyncDone)return false;
    if(wantGmu){
        if(!lease.gmuOwned || !lease.gmuVa || (lease.gmuVa&4095))return false;
    }else{
        if(lease.gmuOwned || lease.gmuVa)return false;
    }
    if(wantGfx){
        if(!lease.gpuOwned || !lease.gpuVa || (lease.gpuVa&4095))return false;
    }else{
        if(lease.gpuOwned || lease.gpuVa)return false;
    }
    if(wantGfx && wantGmu && !lease.sameBacking)return false;
    uint32_t reply[12]={(seq<<20)|(1u<<19)|(1u<<16)|(11u<<8)|20u,hdr,
        uint32_t(lease.gpuVa),uint32_t(lease.gpuVa>>32),packet[4],packet[5],
        packet[7],packet[7],lease.gmuVa,packet[9],packet[10],0xfafafafau};
    for(unsigned i=0;i<12;i++)out[i]=reply[i];
    return true;
}
}
