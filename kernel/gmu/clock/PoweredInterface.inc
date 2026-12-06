#include "Scanout.inc"
namespace {
volatile uint32_t *ifaceObservation=nullptr;
struct ClockWord {
    IOMemoryMap* map=nullptr;
    bool open(IODeviceMemory* memory, uint32_t offset, uint32_t bytes, bool writable) {
        IODeviceMemory* sub=IODeviceMemory::withSubRange(memory,offset,bytes);
        IOByteCount len=0;
        if(sub && sub->getPhysicalSegment(0,&len,kIOMemoryMapperNone)==0xaf00000+offset && len>=bytes)
            map=sub->map(kIOMapAnywhere|kIOMapInhibitCache|(writable?kIOMapDefaultCache:kIOMapReadOnly));
        if(sub)sub->release();
        return map&&map->getLength()==bytes&&map->getPhysicalAddress()==0xaf00000+offset&&map->getVirtualAddress();
    }
    uintptr_t addr(unsigned i=0)const{return map->getVirtualAddress()+i*4;}
    uint32_t read(unsigned i=0)const{uint32_t v=*reinterpret_cast<volatile uint32_t*>(addr(i));__asm__ volatile("dmb oshld" ::: "memory");return v;}
    bool set(unsigned i,uint32_t mask,uint32_t val)const{
        uint32_t old=read(i),next=(old&~mask)|(val&mask);
        if(old!=next){*reinterpret_cast<volatile uint32_t*>(addr(i))=next;__asm__ volatile("dsb sy" ::: "memory");}
        return (read(i)&mask)==(val&mask);
    }
    ~ClockWord(){if(map)map->release();}
};
void markIface(volatile uint32_t*r,unsigned stage){r[4]=stage;__asm__ volatile("dsb sy" ::: "memory");}
}
extern "C" void nt01_arm_iface(volatile uint32_t *r){__atomic_store_n(&ifaceObservation,r,__ATOMIC_RELEASE);}
extern "C" IOReturn nt01_measure_powered_iface(IOService *provider,IOService* client,uint32_t* evidence){
    auto invocation=currentPanelCall();
    auto r=invocation?invocation->iface:__atomic_load_n(&ifaceObservation,__ATOMIC_ACQUIRE);
    if(!r||r[1]!=evidence[34]||r[2]!=~evidence[34])return kIOReturnNotReady;
    markIface(r,1);
    if(!provider || !dispccInputs(provider,owner(0)) || provider->getDeviceMemoryCount()!=1 || evidence[26]!=7)return kIOReturnNotReady;
    auto gcc=mdpClientAt<Nt01GccDisplayClock>("/arm-io/nt01-gcc");
    if(!gcc)return kIOReturnNotReady;
    uint32_t gate=0;
    auto gr=gcc->observeDispccIface(gate);
    r[5]=gate;
    if(gr || !gcc->isOpen(client)||!(gate&1)||!provider->open(client)){gcc->release();return kIOReturnNotReady;}
    auto mem=provider->getDeviceMemoryWithIndex(0);
    ClockWord leaf,rcg,mux,dbg;
    IOReturn ret=kIOReturnNotReady;
    do {
        markIface(r,2);
        if(!mem || mem->getLength()!=0x20000 || !leaf.open(mem,0x80a4,4,true) ||
           !rcg.open(mem,0x82e8,8,false)||!mux.open(mem,0x11000,4,true)||!dbg.open(mem,0xd000,8,true))break;
        markIface(r,3);r[6]=rcg.read();r[7]=rcg.read(1);r[8]=leaf.read();
        unsigned source=(r[7]>>8)&7,divider=r[7]&31;
        // Initial rate is unspecified on this board. Do not reprogram the RCG
        // or PLL to invent a rate. An inherited live, stable parent may be
        // reused. With a gated RCG, only the verified always-running primary
        // oscillator route can be resumed here. A parked PLL needs its owner.
        bool known=(source==0 && divider==1)||(source==4 && (divider==31||divider==15));
        if((r[6]&1)||!known||((r[6]&(1U<<31))&&source!=0))break;
        markIface(r,4);
        r[12]=mux.read();r[13]=dbg.read();r[14]=dbg.read(1);
        if((r[14]&1) && ((r[12]&0x1ff)!=0x33 || (r[13]&0xf)!=3))break;
        bool was=(r[8]&1)!=0;
        bool request=was||leaf.set(0,1,1);
        r[11]=was?1:2;
        if(request){
            for(unsigned n=0;n<200;++n){
                r[9]=leaf.read();
                if(!(r[9]&(1U<<31)))break;
                IODelay(1);
            }
            if((r[9]&1)&&!(r[9]&(1U<<31))){
                markIface(r,5);
                bool routed=mux.set(0,0x1ff,0x33)&&dbg.set(0,0xf,3)&&dbg.set(1,1,1);
                if(routed){
                    uint32_t out[40]{};
                    gcc->measureDisplayAHB(out,0x6f);
                    for(unsigned i=0;i<40;++i)r[20+i]=out[i];
                }
                bool ok=dbg.set(1,1,r[14]);
                ok=dbg.set(0,0xf,r[13])&&ok;
                ok=mux.set(0,0x1ff,r[12])&&ok;
                r[15]=mux.read();r[16]=dbg.read();r[17]=dbg.read(1);
                if(ok)r[11]|=4;
                if(ok && routed && r[20]==Nt01Ahb::TwoWindows && (r[9]&1) && !(r[9]>>31))nt01_scanout_held(client,mem,r);
                ret=ok&&routed&&r[20]==Nt01Ahb::TwoWindows?kIOReturnSuccess:kIOReturnError;
            }
        }
        markIface(r,6);
        bool ok=was||leaf.set(0,1,r[8]);
        r[10]=leaf.read();r[18]=rcg.read();r[19]=rcg.read(1);
        if(ok && !((r[10]^r[8])&1))r[11]|=8;else ret=kIOReturnError;
        if((r[11]&12)==12 && r[19]==r[7] && !(r[18]&1))markIface(r,7);
        else if(ret==kIOReturnSuccess)ret=kIOReturnError;
    }while(false);
    provider->close(client);gcc->release();return ret;
}
