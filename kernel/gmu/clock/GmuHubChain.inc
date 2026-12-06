#include "GpuClockTrace.h"
namespace { volatile uint32_t *clockEvidence=nullptr; }
extern "C" void nt01_arm_gpu_trace(volatile uint32_t *record){
    __atomic_store_n(&clockEvidence,record,__ATOMIC_RELEASE);
}
extern "C" void nt01_gpu_trace(uint32_t *out){
    auto r=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!r)return;
    r[0]=0;__asm__ volatile("dsb sy" ::: "memory");
    for(unsigned i=0;i<64;i++)r[4+i]=out[i];
    __asm__ volatile("dsb sy" ::: "memory");r[0]=0x47534335;__asm__ volatile("dsb sy" ::: "memory");
}
extern "C" void nt01_gcc_smmu_dependencies(IOService*,IOService*,IOService*,uint32_t*);
namespace {
void runGmuDependencies(IOService *smmu,IOService *cc,uint32_t *out){
    IOService *gccNub=boardNub("/arm-io/nt01-gcc");
    IOService *gcc=copyChild(gccNub,"Nt01GccDisplayClock");
    if(gcc){
        nt01_gcc_smmu_dependencies(gcc,smmu,cc,out);
        gcc->release();
    }
    if(gccNub)gccNub->release();
}
uint32_t loadGpuClock(volatile uint32_t *p){auto v=*p;__asm__ volatile("dmb oshld" ::: "memory");return v;}
void updateGpuClock(volatile uint32_t *p,uint32_t mask,uint32_t bits){auto v=loadGpuClock(p);*p=(v&~mask)|(bits&mask);__asm__ volatile("dsb sy" ::: "memory");}
}
#include "GmuRouteView.h"
#include "GmuRouteView.inc"
#include "GmuOwnedMapping.inc"
#include "Nt01GmuPll.inc"
// Synchronous call from the typed GCC provider while both GCC votes and the
// GPUCC HLOS1 branch are held. There is no public physical address parameter.
extern "C" void nt01_gpu_hub_when_gcc_held(IOService *smmu,IOService *gpucc,uint32_t xo,const uint32_t *src,uint32_t *o){
    auto owner=OSDynamicCast(Nt01GpuClockResources,gpucc);
    auto driver=OSDynamicCast(NativeAdrenoSmmuService,smmu);
    if(owner&&driver)owner->hub(driver,xo,src,o);
}
void Nt01GpuClockResources::hub(NativeAdrenoSmmuService *smmu,uint32_t xo,const uint32_t *src,uint32_t *o){
    auto *nub=getProvider();
    IOService *rpmh=boardNub("/arm-io/nt01-rpmh-clock");
    bool good=rpmh && xo && xo==cell(rpmh,"phandle") && same(rpmh,"nt01,source-path","/soc/rsc@17a00000/drv@2/clock-controller");
    if(rpmh)rpmh->release();
    if(!good || !nub->isOpen(this) || !smmu || smmu->isInactive() ||
       smmu->windowCount()!=1 || smmu->windowBase(0)!=0x3da0000 || smmu->windowBytes(0)!=0x40000 || !smmu->windowAddress(0))return;
    auto *mem=nub->getDeviceMemoryWithIndex(0);
    GpuSubWindow root,div,ahb;
    if(!root.get(mem,0x93ec,8)||!div.get(mem,0x942c,4)||!ahb.get(mem,0x911c,4))return;
    auto cmd=root.address(),cfg=cmd+1,leaf=ahb.address();
    o[0]=6;o[11]=loadGpuClock(cmd);o[12]=loadGpuClock(cfg);o[13]=loadGpuClock(div.address());
    const uint32_t mux=(o[12]>>8)&7;
    if(o[11]&1)return; // Another RCG update is underway.
    if(mux==0)o[14]=1;
    else if(mux==5||mux==6){
        // Preserve the incoming GPLL0 route. The PLL has to be locked and
        // its pre-existing GCC GPU source branch requested by APPS.
        if(!(src[0]&(1U<<31)) || !(src[1]&1) || !(src[2]&(1U<<(mux==5?15:16))))return;
        o[14]=mux;
    }else if(mux==3){
        GpuSubWindow pll;
        if(!pll.get(mem,0x1000,4))return;
        o[26]=loadGpuClock(pll.address());
        if(!(o[26]&(1U<<31)))return;
        o[14]=3;
    }else return;
    o[0]=7;
    bool force=!(o[11]&2);
    nt01_gpu_trace(o);
    if(force)updateGpuClock(cmd,2,2);
    bool live=false;
    for(unsigned j=0;j<500;j++){
        o[15]=loadGpuClock(cmd);
        if((o[15]&0x80000003U)==2){live=true;break;}
        IODelay(1);
    }
    if(live && loadGpuClock(cfg)==o[12] && loadGpuClock(div.address())==o[13]){
        o[0]=8;o[16]=loadGpuClock(leaf);bool change=!(o[16]&1);
        o[28]=change?1:0;
        if(change)updateGpuClock(leaf,1,1);
        o[29]=loadGpuClock(leaf);
        IODelay(10);
        o[30]=10;o[17]=loadGpuClock(leaf);
        o[31]=loadGpuClock(cmd);o[32]=loadGpuClock(cfg);o[33]=loadGpuClock(div.address());
        nt01_gpu_trace(o);
        // The stock BRANCH_HALT_DELAY operation finishes after its write and
        // bounded delay. It does not poll its local enable bit. Record that
        // bit independently. The child's own ID registers establish whether
        // accesses really reach the device through this clock path.
        if((o[31]&0x80000003U)==2 && o[32]==o[12] && o[33]==o[13]){
            o[0]=9;nt01_gpu_trace(o);
            // Architected, read-only GR0 identifiers from the normal GPU
            // SMMU driver's own validated and powered device window.
            auto *regs=reinterpret_cast<volatile uint32_t*>(smmu->windowAddress(0));
            for(unsigned i=0;i<3;i++){o[20+i]=loadGpuClock(regs+8+i);nt01_gpu_trace(o);}
            for(unsigned i=0;i<3;i++)o[23+i]=loadGpuClock(regs+8+i);
            o[0]=10;nt01ObserveGmuRoute(smmu,regs,o);
            // Route phase 6 requires two identical board-qualified ID register samples.
            // The GMU virtual aperture stays 32-bit; ID2.OAS governs backing pages.
            if (o[36]==6 && ((o[22]>>4)&15)==1) {
                if (const auto *plan=Nt01GmuRelease::published())
                    Nt01GmuBacking::prepare(*plan,36);
            }
            Nt01GmuMapping::attach(regs,o,[&](){
                auto gccNub=boardNub("/arm-io/nt01-gcc");
                auto gcc=copyChild(gccNub,"Nt01GccDisplayClock");
                if(gcc && gccNub && !gccNub->isOpen() && gccNub->open(gcc)){
                    Nt01GmuPll::run(activeGmu,gcc,mem,clockSample);
                    gccNub->close(gcc);
                }
                if(gcc)gcc->release();if(gccNub)gccNub->release();
            });
        }
        if(change){updateGpuClock(leaf,1,0);IODelay(10);o[34]=1;}o[18]=loadGpuClock(leaf);
    }
    if(o[0]>=8 && ((o[16]^o[18])&1))return;
    if(force)updateGpuClock(cmd,2,0);
    o[19]=loadGpuClock(cmd);
    o[27]=((o[11]^o[19])&2)==0 && ((o[16]^o[18])&1)==0 && loadGpuClock(cfg)==o[12];
}
