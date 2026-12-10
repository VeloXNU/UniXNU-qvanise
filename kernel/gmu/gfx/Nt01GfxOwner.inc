// Include after Nt01GfxRoute.inc in the powered GMU transaction's TU.
#include "Nt01Scratch.h"
namespace Nt01GfxOwner {
constexpr unsigned bank=0,asid=0,slot=1,lpacSlot=2,irq=709,budget=1000,cb=0x20000;
static nt01gfx::Store store;
struct Arena {
    NativeAdrenoTablePages pages;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visible{};
    NativeAdrenoVmRegion region{&pages,&arena,&state};
};
static Arena low,high;
static volatile uint32_t *irqRegs;
static const ArmSmmu4KStreamState *activeStreams=nullptr;
static uint32_t attempts,readers,faults,faultValue,trace[24];
static void publish(){
    auto ev=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!ev)return;
    auto out=ev-(0xe00-0x4e0)/4;out[0]=0;__asm__ volatile("dsb sy":::"memory");
    out[1]=ev[1];out[2]=~ev[1];out[3]=1;
    for(unsigned j=0;j<24;++j)out[4+j]=trace[j];
    for(unsigned j=0;j<6;++j){out[28+2*j]=startLeaves[j];out[29+2*j]=startLeaves[j]>>32;}
    __asm__ volatile("dsb sy":::"memory");out[0]=0x47584f31;__asm__ volatile("dsb sy":::"memory");
}
extern "C" IOReturn armcpu_spi_attach_owned(uint32_t,void(*)(void*),void*,uint32_t*);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t,void*,bool);
static void faultHandler(void *cookie){
    __atomic_add_fetch(&readers,1,__ATOMIC_ACQ_REL);
    armcpu_spi_mask_owned(irq,cookie,true);
    auto r=__atomic_load_n(&irqRegs,__ATOMIC_ACQUIRE);
    if(r){auto fsr=loadGpuClock(r+(cb+0x58)/4);
        __atomic_store_n(&faultValue,fsr,__ATOMIC_RELEASE);}
    __atomic_add_fetch(&faults,1,__ATOMIC_RELEASE);
    __atomic_sub_fetch(&readers,1,__ATOMIC_RELEASE);
}
[[noreturn]] static void retain(unsigned reason){
    trace[2]=reason;trace[1]=99;publish();
    for(;;) IOSleep(1000);
}
static bool healthy(volatile uint32_t *r){
    return !(loadGpuClock(r+(cb+0x58)/4)&~0x600u) &&
           !__atomic_load_n(&faults,__ATOMIC_ACQUIRE) && !loadGpuClock(r+0x48/4);
}
// Callback must finish with both masters demonstrably quiescent and its buffers unmapped.
// On uncertain DMA/ACK, callback retains power and both owners for cold recovery.
using Callback=bool(*)(void*,nt01gfx::Store&,const nt01gfx::Scratch::Walk&);
static bool withGfxOwner(volatile uint32_t *r,unsigned physicalBits,Callback next,void *arg){
    if(!r || !next || __atomic_exchange_n(&attempts,1,__ATOMIC_ACQ_REL))return false;
    trace[0]=0x47584f31;trace[1]=1;
    Nt01GfxRoute::observe(r);
    const auto *v=Nt01GfxRoute::observation;
    if(v[1]!=3 || !(v[9]&1) || !(v[10]&(1u<<slot)) || !(v[10]&(1u<<lpacSlot)) ||
       v[20]!=irq || v[21]!=1 || v[22] || physicalBits!=36)return false;
    uint32_t before[48];
    for(unsigned i=0;i<24;i++){before[2*i]=loadGpuClock(r+0x800/4+i);before[2*i+1]=loadGpuClock(r+0xc00/4+i);}
    if(before[2*slot] || before[2*slot+1]!=0x20000 || before[2*lpacSlot] || before[2*lpacSlot+1]!=0x20000)return false;
    ArmSmmu4KMmio mmio{reinterpret_cast<volatile unsigned char*>(r),0x40000};
    ArmSmmu4KIo io{};ArmSmmu4KStream sids[2]={{slot,0},{lpacSlot,1}};ArmSmmu4KStreamResult audit{};
    ArmSmmu4KProgramResult pr{};ArmSmmu4KStreamState st{};
    if(ArmSmmu4KBindMmio(&mmio,&io) ||
       ArmSmmu4KCheckFaultedStreams(&io,sids,2,bank,&audit) || !healthy(r))return false;
    // Each arena owns only the experiment's single page. Normal tables are allocated on demand.
    if(NativeAdrenoPrepareSmmuMemory(&low.pages,39,physicalBits,0x100000ull,16u*1024u*1024u,0,4096u,&low.arena,&low.state,&low.visible) ||
       NativeAdrenoPrepareSmmuMemory(&high.pages,39,physicalBits,0xffffff8000000000ull,256u*1024u*1024u,1,65536u,&high.arena,&high.state,&high.visible)){
        (void)high.pages.release();(void)low.pages.release();return false;
    }
    ArmSmmu4KContextConfig cfg{};cfg.lower=&low.arena.config;cfg.upper=&high.arena.config;
    cfg.lower_tables=&low.state.tables;cfg.upper_tables=&high.state.tables;cfg.asid=asid;
    cfg.id0=v[3];cfg.id2=v[5];cfg.coherent_walk=1;cfg.continue_after_fault=1;
    uint32_t prior=0;trace[1]=2;
    if(armcpu_spi_attach_owned(irq,faultHandler,&store,&prior)){
        (void)high.pages.release();(void)low.pages.release();return false;
    }
    if(armcpu_spi_mask_owned(irq,&store,true))retain(1);
    __atomic_store_n(&irqRegs,r,__ATOMIC_RELEASE);
    const auto savedAct=loadGpuClock(r+(cb+4)/4);
    r[(cb+4)/4]=0x32b;__asm__ volatile("dsb sy" ::: "memory");
    bool programmed=false,attached=false,used=false;
    trace[3]=savedAct;
    if(loadGpuClock(r+(cb+4)/4)==0x32b && healthy(r) &&
       !ArmSmmu4KSyncContextTlb(&io,cb,asid,1,budget,&pr)){
        trace[4]=ArmSmmu4KProgramDisabledContext(&io,bank,&cfg,budget,&pr);
        trace[5]=pr.phase;programmed=!trace[4];
        IOLog("NT01_GFX_SMMU bank=%u ok=%u mair0=0x%x actlr=0x%x tcr=0x%x\n",
              bank, unsigned(programmed), pr.readback.mair0, loadGpuClock(r+(cb+4)/4), pr.readback.tcr);
        if(!programmed && pr.writes && !pr.disabled_verified)retain(2);
    }
    if(programmed){
        if(!healthy(r) || armcpu_spi_mask_owned(irq,&store,false))retain(3);
        trace[6]=ArmSmmu4KAttachStreams(&io,&st,sids,2,bank,&cfg,&audit);
        attached=!trace[6];trace[7]=audit.streams_verified;
        if(!attached && audit.writes && !audit.streams_faulted)retain(4);
    }
    if(attached && healthy(r)){
        trace[8]=store.attach(0x43051401,io,st,cfg,low.region,high.region,budget);
        trace[9]=loadGpuClock(r+0x800/4+slot);trace[10]=loadGpuClock(r+0xc00/4+slot);
        if(!trace[8] && trace[9]==0x80000000 && trace[10]==bank && loadGpuClock(r+0x800/4+lpacSlot)==0x80000001 && loadGpuClock(r+0xc00/4+lpacSlot)==bank){
            trace[1]=3;publish();
            activeStreams=&st;
            used=next(arg,store,{&io,&high.arena,&cfg,bank});
            activeStreams=nullptr;
        }
        // Callback has drained its own BO. Partial or occupied VM prevents reclaim.
        if(store.releaseAfterDomainDrain())retain(5);
    }
    if(attached && ArmSmmu4KFaultStreams(&io,&st,&audit))retain(6);
    if(armcpu_spi_mask_owned(irq,&store,true))retain(7);
    __atomic_store_n(&irqRegs,static_cast<volatile uint32_t*>(nullptr),__ATOMIC_RELEASE);
    for(unsigned i=0;i<budget && __atomic_load_n(&readers,__ATOMIC_ACQUIRE);i++)IODelay(1);
    if(__atomic_load_n(&readers,__ATOMIC_ACQUIRE) || !healthy(r))retain(8);
    if(programmed && ArmSmmu4KDisableOwnedContext(&io,bank,&cfg,budget,&pr))retain(9);
    if(st.attempted){
        if(loadGpuClock(r+0xc00/4+slot)!=before[2*slot+1] || loadGpuClock(r+0xc00/4+lpacSlot)!=before[2*lpacSlot+1])retain(10);
        r[0x800/4+slot]=before[2*slot];r[0x800/4+lpacSlot]=before[2*lpacSlot];__asm__ volatile("dsb sy" ::: "memory");
    }
    r[(cb+4)/4]=savedAct;__asm__ volatile("dsb sy" ::: "memory");
    if(ArmSmmu4KSyncContextTlb(&io,cb,asid,1,budget,&pr))retain(11);
    for(unsigned i=0;i<24;i++)
        if(before[2*i]!=loadGpuClock(r+0x800/4+i) || before[2*i+1]!=loadGpuClock(r+0xc00/4+i))retain(12);
    trace[11]=loadGpuClock(r+cb/4);trace[12]=loadGpuClock(r+(cb+4)/4);trace[13]=loadGpuClock(r);
    if((trace[11]&1) || trace[12]!=savedAct || trace[13]!=v[2] ||
       low.state.tables.leaf_pages || high.state.tables.leaf_pages || !healthy(r))retain(13);
    if(low.pages.release() || high.pages.release())retain(14);
    trace[1]=4;trace[14]=unsigned(used);publish();return used;
}
}
extern "C" bool nt01_with_gfx_owner(volatile uint32_t *regs,unsigned physicalBits,Nt01GfxOwner::Callback next,void *arg){
    return Nt01GfxOwner::withGfxOwner(regs,physicalBits,next,arg);
}
extern "C" unsigned nt01_get_gfx_owner_evidence(uint32_t *out,unsigned capacity){
    if(!out || capacity<24 || !Nt01GfxOwner::trace[0])return 0;
    memcpy(out,Nt01GfxOwner::trace,sizeof(Nt01GfxOwner::trace));return 24;
}
