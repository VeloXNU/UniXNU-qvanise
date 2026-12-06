#pragma once
#include <stdint.h>
namespace Nt01Ahb {
enum Reg:unsigned { Div=0, Branch=4, XoDiv4=8, Mux=0x24, Control=0x48, Status=0x4c };
constexpr unsigned registers[5]={Mux,Div,Branch,XoDiv4,Control};
constexpr uint32_t masks[5]={0x3ff,0xf,1,1,0x3fffff};
enum Stage:unsigned { Initial=1,Owner,Reference,Busy,SetupFailed,ShortTimeout,FullTimeout,RestorationFailed,ReferenceMismatch,TwoWindows };
template<class Bus> bool change(Bus &b,unsigned reg,uint32_t mask,uint32_t next){
    const uint32_t original=b.read(reg),value=(original&~mask)|(next&mask);
    if (value!=original) b.write(reg,value);
    return (b.read(reg)&mask)==(next&mask);
}
// The shipped NT01 run_measurement ELF uses regmap_update_bits for the reset
// pulse, starts the counter, and only then waits for DONE. Pulse/control bits
// may self-clear; capture actual words without treating the pulse as storage.
template<class Bus> void updateNative(Bus &b,unsigned key,uint32_t mask,uint32_t value){
    uint32_t old=b.read(key),next=(old&~mask)|(value&mask);
    if(next!=old)b.write(key,next);
}
template<class Bus> bool window(Bus &b,uint32_t ticks,uint32_t &count,uint32_t &elapsed,uint32_t hz,uint32_t *e) {
    e[0]=1; e[1]=b.read(Status);
    updateNative(b,Control,1U<<20,0);updateNative(b,Control,1U<<21,1U<<21);
    e[2]=b.read(Control);
    auto begin=b.now();while(b.now()-begin<hz/1000000+1)b.pause();
    updateNative(b,Control,1U<<21,0);updateNative(b,Control,0xfffff,ticks);
    e[3]=b.read(Control);e[4]=b.read(Status);e[0]=2;
    if((e[3]&0xfffff)!=ticks)return false;
    begin=b.now();
    updateNative(b,Control,1U<<20,1U<<20);
    e[5]=b.read(Control);e[6]=b.read(Status);e[0]=3;
    auto current=e[6];
    while(!(current&(1U<<25))) {
        if(b.now()-begin>hz/8){e[7]=current;elapsed=static_cast<uint32_t>(b.now()-begin);return false;}
        b.pause();current=b.read(Status);
    }
    elapsed=static_cast<uint32_t>(b.now()-begin);e[7]=current;e[0]=4;
    updateNative(b,Control,1U<<20,0);
    count=b.read(Status)&0x1ffffff;
    return true;
}
inline bool durationMatches(unsigned cnt,uint32_t ticks,uint32_t rate) {
    const uint64_t expected=(static_cast<uint64_t>(ticks)*rate+2400000)/4800000;
    return expected && cnt>=expected*9/10 && cnt<=expected*6/5;
}
// out[0..19] are published with a separate tag/commit. All writable controls
// return to their snapshots in success and timeout cases. Status is read-only.
template<class Bus> void run(Bus &b,uint32_t *out,uint32_t rate,uint32_t selector) {
    out[0]=Reference;out[1]=rate;
    if(selector!=0x6b && selector!=0x164 && selector!=0x6d && selector!=0x6f)return;if(rate<1000000 || rate>200000000)return;
    for (unsigned i=0;i<5;++i) out[7+i]=b.read(registers[i]);
    const uint32_t selection=out[7]&0x3ff;
    if ((out[11]&0x300000) || ((out[9]&1) && (selection!=selector || (out[8]&0xf)!=1))) {out[0]=Busy;return;}
    out[0]=SetupFailed;
    if(change(b,Mux,0x3ff,selector)&&change(b,Div,0xf,1)&&change(b,Branch,1,1)&&change(b,XoDiv4,1,1)) {
        out[18]=b.read(Branch);out[19]=b.read(XoDiv4);
        out[0]=ShortTimeout;
        if(window(b,0x1000,out[2],out[4],rate,out+20)) {
            out[0]=FullTimeout;
            if(window(b,0x20000,out[3],out[5],rate,out+28)) {
                out[0]=durationMatches(out[4],0x1000,rate)&&durationMatches(out[5],0x20000,rate)
                    ? TwoWindows : ReferenceMismatch;
            }
        }
    }
    constexpr unsigned order[5]={4,3,2,1,0};
    for (unsigned i:order) (void)change(b,registers[i],masks[i],out[7+i]);
    for (unsigned i=0;i<5;++i) {
        out[12+i]=b.read(registers[i]);
        if ((out[12+i]&masks[i])==(out[7+i]&masks[i])) out[6]|=1U<<i;
    }
    if (out[6]!=31) out[0]=RestorationFailed;
}
}
