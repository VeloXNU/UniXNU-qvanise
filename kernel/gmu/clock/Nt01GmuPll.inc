// Called under the GPUCC driver's own clock lock and both GPUCC power leases.
// Only the fixed cold PLL1 origin is supported in this first board driver path.
#include "Nt01GmuCounter.h"
namespace Nt01GmuPll {
struct MeasureBus {
    volatile uint32_t *p=nullptr;
    uint32_t read(unsigned reg){return loadGpuClock(p+reg/4);}
    void write(unsigned reg,uint32_t v){p[reg/4]=v;__asm__ volatile("dsb sy" ::: "memory");}
    uint64_t now(){uint64_t t;__asm__ volatile("isb\n\tmrs %0,cntpct_el0":"=r"(t)::"memory");return t;}
    void pause(){__asm__ volatile("yield");}
};
static bool update(volatile uint32_t *reg,uint32_t mask,uint32_t v){
    updateGpuClock(reg,mask,v);return (loadGpuClock(reg)&mask)==(v&mask);
}
static void write(volatile uint32_t *p,uint32_t v){*p=v;__asm__ volatile("dsb sy" ::: "memory");}
static bool until(volatile uint32_t *p,uint32_t mask,uint32_t v){
    for(unsigned i=0;i<500;++i){if((loadGpuClock(p)&mask)==v)return true;IODelay(1);}return false;
}
static bool source(volatile uint32_t *rcg,uint32_t bits){
    constexpr uint32_t mask=0x100000U|0x3000U|0x700U|0x1fU;
    if((loadGpuClock(rcg)&1) || !update(rcg+1,mask,bits))return false;
    updateGpuClock(rcg,1,1);
    return until(rcg,1,0) && ((loadGpuClock(rcg+1)^bits)&mask)==0;
}
static void commit(const uint32_t *e){
    auto r=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);if(!r)return;
    r[0]=0;__asm__ volatile("dsb sy" ::: "memory");
    for(unsigned i=0;i<32;++i)r[36+i]=e[64+i];
    r[4]=e[0];r[5]=e[17];
    __asm__ volatile("dsb sy" ::: "memory");r[0]=0x47535431;__asm__ volatile("dsb sy" ::: "memory");
}
static void keep(uint32_t *e,unsigned why){e[17]=why;e[0]=30;commit(e);for(;;)IOSleep(1000);}
static bool measure(IOService *gcc,IODeviceMemory *gpuMemory,uint32_t *e,uint32_t leaf){
    if(leaf!=0x1f && leaf!=0x21)return false;
    e[19]=1;
    if(!gcc || !gcc->getProvider() || !gcc->getProvider()->isOpen(gcc))return false;
    IOService *nub=gcc->getProvider();auto mem=nub->getDeviceMemoryWithIndex(0);
    GpuSubWindow mux,div,branch;
    e[19]=2;
    if(!mem || !mux.get(gpuMemory,0x9564,4)||!div.get(gpuMemory,0x9270,4)||!branch.get(gpuMemory,0x9274,4))return false;
    e[19]=3;
    IOSubMemoryDescriptor *part=IOSubMemoryDescriptor::withSubRange(mem,0x62000,0x50,kIODirectionInOut);
    IOMemoryMap *view=part?part->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if(part)part->release();
    if(!view || view->getLength()!=0x50 || view->getPhysicalAddress()!=0x162000 || !view->getVirtualAddress()){if(view)view->release();return false;}
    uint32_t a=loadGpuClock(mux.address()),b=loadGpuClock(div.address()),c=loadGpuClock(branch.address());
    e[19]=4;
    e[20]=(a&255)|((b&15)<<8)|((c&1)<<16);
    if((c&1)&&((a&255)!=leaf||(b&15)!=1)){view->release();return false;}
    uint32_t obs[40]{};
    e[19]=5;
    bool setup=update(mux.address(),255,leaf);
    if(setup){e[19]=6;setup=update(div.address(),15,1);}
    if(setup){e[19]=7;setup=update(branch.address(),1,1);}
    if(setup){
        MeasureBus bus{reinterpret_cast<volatile uint32_t*>(view->getVirtualAddress())};
        uint64_t hz;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(hz));
        e[18]=static_cast<uint32_t>(hz);e[19]=8;
        if(hz>0 && hz<=0xffffffffU){
            Nt01GmuCounter::run(bus,obs,static_cast<uint32_t>(hz),0x18d);
            e[19]=9;
            for(unsigned i=0;i<5;++i){
                e[22+i]=obs[7+i];
                e[27+i]=bus.read(Nt01GmuCounter::registers[i]);
            }
        }
        e[8]=obs[2];e[9]=obs[3];e[10]=obs[4];e[11]=obs[5];e[12]=obs[0];
    }
    view->release();
    bool child=update(branch.address(),1,c)&&update(div.address(),15,b)&&update(mux.address(),255,a);
    e[21]=(loadGpuClock(mux.address())&255)|((loadGpuClock(div.address())&15)<<8)|((loadGpuClock(branch.address())&1)<<16);
    if(child)e[13]|=1;
    if(obs[6]==31)e[13]|=2;
    if(!child || obs[0]==Nt01GmuCounter::RestorationFailed)keep(e,1);
    return obs[0]==Nt01GmuCounter::TwoWindows;
}
// GPUCC has two distinct parents: its private PLL1 runs the GMU RCG, and
// the shared fixed GCC GPLL0 output supplies the HUB RCG through GCC35.
struct GccGmuParentRegister {
    IOMemoryMap *mapping=nullptr;
    volatile uint32_t *reg=nullptr;
    bool open(IODeviceMemory *memory,uint32_t offset,bool writable) {
        IODeviceMemory *sub=memory?IODeviceMemory::withSubRange(memory,offset,4):nullptr;
        if(!sub)return false;
        mapping=sub->map(kIOMapAnywhere|kIOMapInhibitCache|(writable?0:kIOMapReadOnly));
        sub->release();
        if(!mapping||mapping->getLength()!=4||mapping->getPhysicalAddress()!=0x100000ULL+offset)return false;
        reg=reinterpret_cast<volatile uint32_t*>(mapping->getVirtualAddress());
        return reg!=nullptr;
    }
    ~GccGmuParentRegister(){if(mapping)mapping->release();}
};
#include "Nt01GmuTcm.inc"
static void dual(IOService *client,IOService *gcc,IODeviceMemory *gpu,volatile uint32_t *gmu,
                 volatile uint32_t *hub,uint32_t *e) {
    auto h=e+32;h[0]=1;
    auto nub=gcc?gcc->getProvider():nullptr;
    if(!nub||!nub->isOpen(gcc))return;
    auto mem=nub->getDeviceMemoryWithIndex(0);
    GccGmuParentRegister pll,pllVote,srcVote;
    GpuSubWindow leaf;
    if(!pll.open(mem,0,false)||!pllVote.open(mem,0x52020,false)||
       !srcVote.open(mem,0x52000,true)||!leaf.get(gpu,0x9148,4))return;
    auto branch=leaf.address();
    h[1]=loadGpuClock(pll.reg);h[2]=loadGpuClock(pllVote.reg);
    h[3]=loadGpuClock(srcVote.reg);h[5]=loadGpuClock(hub+1);
    h[7]=loadGpuClock(branch);
    h[0]=2;
    constexpr uint32_t parentMask=1U<<15;
    constexpr uint32_t runMask=0x80000003U;
    constexpr uint32_t targetHub=0x100505;
    constexpr uint32_t targetGmu=0x100303;
    // The fixed shared PLL itself must be locked/voted independently. Only
    // the documented GPU parent gate, HUB source and GMU client's HUB leaf
    // may be acquired here. Preserve votes present on entry.
    if(!(h[1]&(1U<<31))||!(h[2]&1)||h[5]||loadGpuClock(gmu+1)!=targetGmu||
       (loadGpuClock(hub)&runMask)!=2)return;
    h[0]=3;
    bool addParent=!(h[3]&parentMask),addLeaf=!(h[7]&1);
    if(addParent){updateGpuClock(srcVote.reg,parentMask,parentMask);IODelay(10);}
    h[4]=loadGpuClock(srcVote.reg);
    bool rootTouched=false,leafTouched=false;
    if(h[4]&parentMask){
        rootTouched=true;
        bool selected=source(hub,targetHub);
        h[6]=loadGpuClock(hub+1);h[0]=4;
        if(selected){
            if(addLeaf){leafTouched=true;updateGpuClock(branch,1,1);}
            bool gated=false;
            for(unsigned i=0;i<200;++i){
                h[8]=loadGpuClock(branch);
                if((h[8]&1)&&(!(h[8]&(1U<<31))||((h[8]>>28)&7)==2)){gated=true;break;}
                IODelay(1);
            }
            h[0]=5;h[9]=loadGpuClock(gmu+1);h[10]=loadGpuClock(hub+1);
            if(gated&&h[9]==targetGmu&&h[10]==targetHub&&(loadGpuClock(hub)&runMask)==2){
                h[0]=6;
                e[7]=measure(gcc,gpu,e,0x1f);
                uint32_t second[96]{};
                bool completed=measure(gcc,gpu,second,0x21);
                h[13]=second[12];h[14]=second[8];h[15]=second[9];
                h[16]=second[10];h[17]=second[11];h[18]=second[18];h[19]=second[13];
                h[11]=loadGpuClock(gmu+1);h[12]=loadGpuClock(hub+1);
                if(e[7]&&completed&&h[11]==targetGmu&&h[12]==targetHub){h[0]=7;withTcm(client,gcc,gpu,e);}
            }
        }
    }
    if(leafTouched){updateGpuClock(branch,1,0);IODelay(10);}
    h[22]=loadGpuClock(branch);
    if((h[22]^h[7])&1)keep(e,21);
    h[20]|=1;
    if(rootTouched&&!source(hub,h[5]))keep(e,22);
    h[23]=loadGpuClock(hub+1);
    if(h[23]!=h[5]||(loadGpuClock(hub)&runMask)!=2)keep(e,23);
    h[20]|=2;
    if(addParent){updateGpuClock(srcVote.reg,parentMask,0);IODelay(10);}
    h[21]=loadGpuClock(srcVote.reg);
    if((h[21]^h[3])&parentMask)keep(e,24);
    h[20]|=4;
}

static void run(IOService *client,IOService *gcc,IODeviceMemory *mem,uint32_t *e){
    GpuSubWindow pll,gmu,hub,gx,cx;
    e[0]=1;commit(e);
    if(!mem||!pll.get(mem,0x1000,0x3c)||!gmu.get(mem,0x9318,8)||!hub.get(mem,0x93ec,8)||
        !gx.get(mem,0x90bc,4)||!cx.get(mem,0x913c,4))return;
    auto *p=pll.address(),*rcg=gmu.address();
    auto step=[&](unsigned n){e[0]=n;commit(e);};
    e[1]=loadGpuClock(p);e[15]=loadGpuClock(cx.address());e[16]=loadGpuClock(gx.address());
    // No existing PLL run vote or consumer of this PLL, and the GPU/GFX
    // sibling is inactive. Keep the inherited CX_GMU branch's own vote.
    if(e[1]!=0x100 || loadGpuClock(p+1) || loadGpuClock(p+4) || loadGpuClock(p+5) ||
       (loadGpuClock(p+6)&(1U<<25)) || loadGpuClock(rcg+1) || (loadGpuClock(rcg)&1) ||
       (loadGpuClock(hub.address()+1)&0x700) || !(e[15]&1) || (e[16]&1))return;
    constexpr unsigned indexes[]={4,5,6,7,8,9,10,12,13,14};
    constexpr uint32_t config[]={0x4444001b,0x1555,0,5,0x20485699,0x182261,0x82aa299c,3,0x9000,0x34};
    uint32_t orig[10]{};for(unsigned i=0;i<10;++i)orig[i]=loadGpuClock(p+indexes[i]);
    step(2);
    // clk_lucid_evo_pll_configure's nonzero fields for this exact PLL.
    bool ok=update(p+6,7,7);
    for(unsigned i=0;ok&&i<10;++i)if(i!=2){write(p+indexes[i],config[i]);ok=loadGpuClock(p+indexes[i])==config[i];}
    if(ok)ok=update(p,1,0);
    if(ok){write(p+1,0);ok=update(p,4,4);}
    step(3);
    if(ok){
        write(p+1,1);ok=until(p,1U<<31,1U<<31);
        if(ok)ok=update(p,1,1);
        if(ok)ok=until(p,1U<<8,0);
        e[2]=loadGpuClock(p);
        if(ok)step(4);
        if(!update(p,1,0))keep(e,2);
        write(p+1,0);if(loadGpuClock(p+1)!=0)keep(e,3);
    }
    // 19.2 MHz * (65 + ceil((0.10416...)*65536)/65536), then HID /2.
    if(ok){
        ok=update(p+4,0xffff,65);write(p+5,0x1aab);ok=ok&&loadGpuClock(p+5)==0x1aab;
        if(ok && (loadGpuClock(p)&4)){
            ok=update(p,1U<<14,1U<<14);IODelay(1);
            ok=ok&&((loadGpuClock(p)&(1U<<13))!=0);ok=update(p,1U<<14,0)&&ok;
        }
        e[4]=loadGpuClock(p+4);e[5]=loadGpuClock(p+5);if(ok)step(5);
    }
    if(ok){
        write(p+1,1);ok=until(p,1U<<31,1U<<31)&&update(p,1,1);
        e[3]=loadGpuClock(p);if(ok)step(6);
    }
    bool touchedRoot=false;
    if(ok){
        touchedRoot=true;ok=source(rcg,0x100303);e[6]=loadGpuClock(rcg+1);
        if(ok){step(7);dual(client,gcc,mem,rcg,hub.address(),e);}
    }
    if(touchedRoot && !source(rcg,0))keep(e,4);
    if((loadGpuClock(rcg+1)&0x700) || (loadGpuClock(hub.address()+1)&0x700))keep(e,5);
    e[13]|=4;
    if(!update(p,1,0))keep(e,6);
    write(p+1,0);if(loadGpuClock(p+1)!=0||!update(p,4,0))keep(e,7);
    for(unsigned i=10;i--;){write(p+indexes[i],orig[i]);}
    for(unsigned i=0;i<10;++i)if(loadGpuClock(p+indexes[i])!=orig[i])keep(e,8);
    e[14]=loadGpuClock(p);
    if((e[14]&(1U|4U|(1U<<14)|(1U<<31))) || loadGpuClock(rcg+1) ||
       loadGpuClock(cx.address())!=e[15] || loadGpuClock(gx.address())!=e[16])keep(e,9);
    e[13]|=8;step(8);
}
}
