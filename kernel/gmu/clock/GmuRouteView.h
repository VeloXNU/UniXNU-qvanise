#pragma once
#include <stdint.h>
namespace Nt01GmuRoute {
struct Row {uint32_t match,config;};
struct Summary {
    uint32_t valid=0,fold=0,referenced=0,hits=0,slot=0,exact=0,type=0xffffffffU,bank=0,
        bankAliases=0,unusedSlot=0,unusedFaultSlot=0,candidate=0;
};
inline Summary inspect(const Row (&rows)[24]) {
    Summary s{};
    for(unsigned i=0;i<24;i++){
        const uint32_t raw=rows[i].match, c=rows[i].config, type=(c>>16)&3, bank=c&255;
        if(!(raw>>31)){
            if(!s.unusedSlot)s.unusedSlot=i+1;
            if(type==2&&!s.unusedFaultSlot)s.unusedFaultSlot=i+1;
            continue;
        }
        s.valid++;s.fold|=1U<<i;
        if(type==0 && bank<22)s.referenced|=1U<<bank;
        const uint32_t id=raw&0x7fff,mask=(raw>>16)&0x7fff;
        if(((id^5)&(~mask)&0x7fff)==0){
            s.hits++;s.slot=i+1;s.exact=(mask==0&&id==5);s.type=type;
            s.bank=type==0&&bank<22?bank+1:0;
        }
    }
    if(s.hits==1 && s.bank){
        for(unsigned i=0;i<24;i++) {
            const uint32_t c=rows[i].config;
            if(i+1!=s.slot && rows[i].match>>31 && !(c&0x30000) && (c&255)+1==s.bank)s.bankAliases++;
        }
    }
    // The platform allocator permanently reserves bank 0 and 1 for GPU/LPAC.
    // Only a candidate in the HLOS-visible, unreferenced pool is returned.
    if(!s.hits)for(unsigned b=2;b<22;b++)if(!(s.referenced&(1U<<b))){s.candidate=b+1;break;}
    return s;
}
}
