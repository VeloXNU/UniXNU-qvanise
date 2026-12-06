extern "C" void nt01_bcm_boot_votes(uint32_t*);
static void handshakePhase(unsigned phase){
    auto s=handshakeObservation;s[0]=0x47485331;s[1]=phase;
    auto b=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!b)return;
    auto out=b-64;out[0]=0;__asm__ volatile("dsb sy":::"memory");
    out[1]=b[1];out[2]=~b[1];out[3]=1;
    for(unsigned i=0;i<57;++i)out[4+i]=s[i];
    __asm__ volatile("dsb sy":::"memory");out[0]=0x47485331;__asm__ volatile("dsb sy":::"memory");
}
template<class Ready> static void withScratch(volatile uint32_t *cm3,uint32_t *e,Ready ready);
template<class Ready> static void withActiveIrqs(IOService *n,volatile uint32_t *cm3,uint32_t *e,Ready ready);
#include "../GmuHandshake.h"
struct HandshakeIO {
    volatile uint32_t *core,*fuse;
    uint32_t *s;
    bool ownsAll(){return s[2] && s[6] && s[7]==149 && startPool && s[8]==3 && s[9]==0x20000009u;}
    unsigned reset(){return loadGpuClock(core);}
    unsigned fwResult(){return loadGpuClock(core+0x1c);}
    unsigned hfiStatus(){return loadGpuClock(core+0x180);}
    bool fatal(){
        s[16]=__atomic_load_n(&Nt01GmuMapping::fault.status,__ATOMIC_ACQUIRE);
        s[17]=__atomic_load_n(&gmuInterrupts[0].seen,__ATOMIC_ACQUIRE);
        s[18]=__atomic_load_n(&gmuInterrupts[1].seen,__ATOMIC_ACQUIRE);
        return (s[16]&~0x600u) || (s[17]&0x8000) || (s[18]&0x29);
    }
    uint64_t ticks(){return boardTicks();}
    uint64_t hundredMilliseconds(){return 1920000;}
    void pause(){IODelay(5);}
    void barrier(){__asm__ volatile("dsb sy":::"memory");}
    void releaseCm3(){write(core,0);}
    void requestHfi(){coreTrace[17]=1;coreTrace[18]=loadGpuClock(fuse);write(core+0x186,1);}
    void record(GmuHandshake::Result r){
        s[10]=r.firmware.count;s[11]=r.firmware.last;s[12]=r.firmware.reached;
        s[13]=r.hfi.count;s[14]=r.hfi.last;s[15]=r.hfi.reached;
        handshakePhase(10+r.stage);
    }
};

struct DynStartAlloc {
    uint32_t kind=0, handle=0, flags=0, bytes=0, gmuVa=0;
    uint64_t gpuVa=0, gfxHandle=0, gmuHandle=0;
    NativeAdrenoMemory mem{};
    bool used=false, mappedGfx=false, mappedGmu=false;
    void resetScalars() {
        kind=0; handle=0; flags=0; bytes=0; gmuVa=0;
        gpuVa=0; gfxHandle=0; gmuHandle=0;
        used=false; mappedGfx=false; mappedGmu=false;
    }
};
struct DynStartPool {
    static constexpr unsigned kMaxSlots=32;
    DynStartAlloc *slots=nullptr;
    nt01gfx::Store *store=nullptr;
    unsigned bits=0, count=0;
    uint32_t nextGmuVa=0;
    bool init(nt01gfx::Store *s, unsigned b, uint32_t gmuVaStart) {
        store=s; bits=b; count=0; nextGmuVa=gmuVaStart;
        slots=static_cast<DynStartAlloc*>(IOMallocZero(sizeof(DynStartAlloc)*kMaxSlots));
        if(!slots)return false;
        for(unsigned i=0;i<kMaxSlots;++i)new(&slots[i]) DynStartAlloc();
        return true;
    }
    bool grant(uint32_t kind, uint32_t handle, uint32_t flags, uint32_t bytes, uint32_t reqAlign, GmuStartReply::DualScratch &lease) {
        if(!slots || !store || !store->globalVm())return false;
        for(unsigned i=0;i<count;++i){
            if(slots[i].used && slots[i].kind==kind && slots[i].handle==handle){
                if(slots[i].flags!=flags || slots[i].bytes!=bytes)return false;
                lease={slots[i].gpuVa, slots[i].gmuVa, slots[i].mappedGfx, slots[i].mappedGmu,
                       slots[i].mappedGfx && slots[i].mappedGmu, true};
                return true;
            }
        }
        if(count>=kMaxSlots || !bytes || bytes>64u*1024u*1024u)return false;
        const uint32_t allocBytes=(bytes+4095u)&~4095u;
        const bool wantGfx=(flags&1u)!=0, wantGmu=(flags&8u)!=0;
        if(!wantGfx && !wantGmu)return false;
        uint32_t align=4096u;
        if(reqAlign>=1u && reqAlign<=20u){
            const uint32_t a=1u<<reqAlign;
            if(a>align)align=a;
        }else if(reqAlign>=4096u && (reqAlign&(reqAlign-1u))==0u && reqAlign<=262144u){
            align=reqAlign;
        }
        const unsigned gfxPerms=ArmSmmu4KRead | ((flags&2u)?ArmSmmu4KWrite:0u) | ((flags&4u)?ArmSmmu4KPrivileged:0u) | ((kind==1u)?ArmSmmu4KExecute:0u);
        const unsigned gmuPerms=ArmSmmu4KRead | ((flags&0x10u)?ArmSmmu4KWrite:0u) | ((flags&0x20u)?ArmSmmu4KPrivileged:0u);
        auto &slot=slots[count];
        slot.resetScalars();
        slot.kind=kind; slot.handle=handle; slot.flags=flags; slot.bytes=bytes;
        IOReturn rc=slot.mem.allocate(allocBytes, bits, false, allocBytes);
        if(rc!=kIOReturnSuccess){
            IOLog("NT01_HFI_ALLOC FAIL alloc k=%u h=%u fl=0x%x sz=%u(%u) rc=0x%x\n", kind, handle, flags, bytes, allocBytes, rc);
            slot.resetScalars();
            return false;
        }
        auto *md=slot.mem.descriptor();
        if(md && md->getBytesNoCopy())bzero(md->getBytesNoCopy(), allocBytes);
        rc=slot.mem.publishForDevice(0, allocBytes, true);
        if(rc!=kIOReturnSuccess){
            IOLog("NT01_HFI_ALLOC FAIL pub k=%u h=%u rc=0x%x\n", kind, handle, rc);
            (void)slot.mem.release();
            slot.resetScalars();
            return false;
        }
        if(wantGfx){
            uint64_t rawGfxVa=0;
            rc=store->globalVm()->findAddress(1, allocBytes, align, &rawGfxVa);
            if(!rc)rc=store->globalVm()->map(&slot.mem, 1, rawGfxVa, gfxPerms, 0, 2, &slot.gfxHandle);
            if(rc!=kIOReturnSuccess || !slot.gfxHandle){
                IOLog("NT01_HFI_ALLOC FAIL gfx k=%u h=%u sz=%u(%u) rc=0x%x\n", kind, handle, bytes, allocBytes, rc);
                if(slot.gfxHandle)(void)store->globalVm()->unmap(slot.gfxHandle);
                (void)slot.mem.release();
                slot.resetScalars();
                return false;
            }
            slot.gpuVa=rawGfxVa & ((UINT64_C(1)<<49)-1u);
            slot.mappedGfx=true;
        }
        if(wantGmu){
            const uint32_t gva=(nextGmuVa+align-1u)&~(align-1u);
            if(gva<0x60000000u || gva>0x7ff00000u-allocBytes){
                IOLog("NT01_HFI_ALLOC FAIL gmuva k=%u h=%u gva=0x%x sz=%u(%u)\n", kind, handle, gva, bytes, allocBytes);
                if(slot.mappedGfx)(void)store->globalVm()->unmap(slot.gfxHandle);
                (void)slot.mem.release();
                slot.resetScalars();
                return false;
            }
            rc=Nt01GmuMapping::vm.map(&slot.mem, 0, gva, gmuPerms, 0, 2, &slot.gmuHandle);
            if(rc!=kIOReturnSuccess || !slot.gmuHandle){
                IOLog("NT01_HFI_ALLOC FAIL gmumap k=%u h=%u gva=0x%x rc=0x%x\n", kind, handle, gva, rc);
                if(slot.gmuHandle)(void)Nt01GmuMapping::vm.unmap(slot.gmuHandle);
                if(slot.mappedGfx)(void)store->globalVm()->unmap(slot.gfxHandle);
                (void)slot.mem.release();
                slot.resetScalars();
                return false;
            }
            slot.gmuVa=gva;
            slot.mappedGmu=true;
            nextGmuVa=gva+allocBytes;
        }
        slot.used=true;
        ++count;
        lease={slot.gpuVa, slot.gmuVa, slot.mappedGfx, slot.mappedGmu, slot.mappedGfx && slot.mappedGmu, true};
        IOLog("NT01_HFI_ALLOC #%u k=%u h=%u fl=0x%x sz=%u(%u) al=%u gpu=0x%llx gmu=0x%x\n",
              count, kind, handle, flags, bytes, allocBytes, align,
              static_cast<unsigned long long>(slot.gpuVa), slot.gmuVa);
        return true;
    }
    unsigned releaseAll() {
        unsigned errs=0;
        if(!slots)return 0;
        for(unsigned idx=count; idx>0; --idx){
            auto &slot=slots[idx-1];
            if(slot.mappedGmu && slot.gmuHandle){
                if(Nt01GmuMapping::vm.unmap(slot.gmuHandle)!=kIOReturnSuccess)++errs;
                slot.gmuHandle=0; slot.mappedGmu=false;
            }
            if(slot.mappedGfx && slot.gfxHandle && store && store->globalVm()){
                if(store->globalVm()->unmap(slot.gfxHandle)!=kIOReturnSuccess)++errs;
                slot.gfxHandle=0; slot.mappedGfx=false;
            }
            if(slot.mem.backed()){
                if(slot.mem.release()!=kIOReturnSuccess)++errs;
            }
            slot.used=false;
        }
        for(unsigned i=0;i<kMaxSlots;++i)slots[i].~DynStartAlloc();
        IOFree(slots, sizeof(DynStartAlloc)*kMaxSlots);
        slots=nullptr; count=0; store=nullptr;
        return errs;
    }
};
static DynStartPool *startDynPool=nullptr;
static nt01gfx::Store *startStore=nullptr;
static uint64_t startGfxTtbr0=0;
static const nt01gfx::Scratch::Walk *startGfxWalk=nullptr;
#include "Nt01GmuGetValue.inc"
static void runOwnedHandshake(IOService *n,volatile uint32_t *core,uint32_t *e){
    auto s=handshakeObservation;
    uint32_t d[16]{};nt01_bcm_boot_votes(d);s[9]=d[8];s[32]=d[1];
    if(d[1]!=4 || d[8]!=0x20000009u || !Nt01GmuMapping::fault.registers)return;
    SeqLease ao,gbif,rs0,rs1,rs2,fuse;
    if(!fuse.open(n,11,0,4,0x3d9f000) || !ao.open(n,5,0xc40,20,0x3d8ec40) || !gbif.open(n,7,0x114,8,0x3d0f114) ||
       !rs0.open(n,3,0,4096,0x3d50000) || !rs1.open(n,9,0,4096,0x3d51000) ||
       !rs2.open(n,10,0,4096,0x3d52000))return;
    if(loadGpuClock(core)!=1 || loadGpuClock(core+0x186) || (loadGpuClock(core+0x180)&1))return;
    uint64_t hz;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(hz));if(hz!=19200000)return;
    constexpr unsigned tcs[]={0x34a,0x3f2,0x49a,0x542,0x5ea,0x692,0x73a,0x7e2,0x88a,0x932};
    volatile uint32_t *rs[]={rs0.p,rs1.p,rs2.p};
    auto votesIdle=[&](){unsigned mask=0;for(unsigned i=0;i<10;++i)if(loadGpuClock(rs[tcs[i]/1024]+(tcs[i]%1024))&1)mask|=1u<<i;return mask;};
    s[36]=votesIdle();
    s[37]=loadGpuClock(ao.p);s[38]=loadGpuClock(gbif.p);
    HandshakeIO io{core,fuse.p,s};
    auto result=GmuHandshake::start(io);
    if(!result.stage)return;
    if(result.hfi.reached){requestWarmboot(io);handshakePhase(16);}
    // Keep every mapping and vote live if GX came on or ongoing RPMh commands
    // can't be quiesced. The proven platform watchdog still cold-resets NT01.
    s[19]=loadGpuClock(core+0xd0);
    uint64_t start=boardTicks();
    do{s[20]=votesIdle();if(s[20]==1023)break;IODelay(5);}while(boardTicks()-start<192000);
    if(!(s[19]&3) || s[20]!=1023){handshakePhase(20);keep(e,58);}
    write(ao.p+4,7);write(ao.p,0);write(core,1);s[21]=loadGpuClock(core);
    write(gbif.p,2);start=boardTicks();
    do{s[22]=loadGpuClock(gbif.p+1);if(s[22]&2)break;IODelay(5);}while(boardTicks()-start<1920000);
    if(s[21]!=1 || !(s[22]&2)){handshakePhase(21);keep(e,59);}
    IODelay(100);s[23]=loadGpuClock(core+0xd0);
    if(!(s[23]&3)){handshakePhase(22);keep(e,60);}
    // No queue commands have been sent. Read back the cold state before freeing
    // queue/TCM pages; a sticky HFI state keeps the whole owner until cold reset.
    write(core+0x186,0);write(core+0x1c,0);
    s[24]=loadGpuClock(core+0x186);s[25]=loadGpuClock(core+0x180);s[26]=loadGpuClock(core+0x1c);
    if(s[24] || (s[26]&511) || loadGpuClock(core)!=1 || !(loadGpuClock(gbif.p+1)&2) ||
       !(loadGpuClock(core+0xd0)&3) || votesIdle()!=1023 || io.fatal()){
        handshakePhase(23);keep(e,61);
    }
    write(ao.p,s[37]);write(gbif.p,s[38]);s[27]=loadGpuClock(ao.p);s[28]=loadGpuClock(gbif.p);
    if(s[27]!=s[37] || s[28]!=s[38]){handshakePhase(24);keep(e,62);}
    handshakePhase(25);
}

struct StartContext {IOService *nub;volatile uint32_t *core;uint32_t *e;};
static bool startWithScratch(void *cookie,nt01gfx::Store &store,const nt01gfx::Scratch::Walk &gfx){
    auto &c=*static_cast<StartContext*>(cookie);
    auto &count=Nt01GmuBacking::pageState.tables.leaf_pages;
    if(count!=145 || loadGpuClock(c.core)!=1 || !reservedStartGmuVa)return false;
    alignas(nt01gfx::Scratch) static unsigned char backing[4][sizeof(nt01gfx::Scratch)];
    unsigned bits=Nt01GmuMapping::activeWalk.arena->config.output_bits;
    if(gfx.arena->config.output_bits<bits)bits=gfx.arena->config.output_bits;
    if(!bits)return false;
    {
        NativeAdrenoMemory lowPrime;
        uint64_t primeVa=0, primeH=0;
        if(store.globalVm() &&
           !lowPrime.allocate(4096u, bits, false, 4096u) &&
           !lowPrime.publishForDevice(0, 4096u, true) &&
           !store.globalVm()->findAddress(0u, 4096u, 4096u, &primeVa) &&
           !store.globalVm()->map(&lowPrime, 0u, primeVa, ArmSmmu4KRead|ArmSmmu4KWrite, 0, 2, &primeH)){
            (void)store.globalVm()->unmap(primeH);
            (void)lowPrime.release();
        }
    }
    const unsigned kind[]={2,14,15,2};
    nt01gfx::Scratch *pages[4]{};
    unsigned allocated=0;
    for(unsigned i=0;i<4;i++){
        pages[i]=new(backing[i]) nt01gfx::Scratch(kind[i]);
        auto rc=pages[i]->prepareCold(store,Nt01GmuMapping::vm,reservedStartGmuVa+4096*i,bits);
        Nt01GfxOwner::trace[15]=rc;Nt01GfxOwner::trace[16]=count;Nt01GfxOwner::trace[18]=i;
        if(rc){if(count!=145+i || Nt01GmuMapping::vm.poisoned())keep(c.e,93);break;}
        ++allocated;
        auto proof=i?otherLeaves[i-1]:startLeaves;
        if(count!=145+allocated || !pages[i]->verifyLeaves(gfx,Nt01GmuMapping::activeWalk,proof))break;
        Nt01GfxOwner::trace[19]|=1u<<i;
    }
    nt01gfx::FourPagePool pool;
    bool ok=allocated==4 && Nt01GfxOwner::trace[19]==15 && pool.take(pages[0],pages[1],pages[2],pages[3])==nt01gfx::PoolResult::ready;
    nt01gfx::CommandBuffer cmdBuf;
    bool cmdOk=false;
    if(ok && cmdBuf.prepareCold(Nt01GmuMapping::vm,reservedStartGmuVa+4096u*4u,bits)==kIOReturnSuccess){
        uint64_t cmdLeaves[18]{};
        cmdOk=cmdBuf.verifyPages(Nt01GmuMapping::activeWalk,cmdLeaves);
    }
    Nt01GfxOwner::trace[17]=ok;Nt01GfxOwner::publish();
    DynStartPool dynPool{};
    const bool dynOk=ok && dynPool.init(&store,bits,reservedStartGmuVa+4096u*12u);
    if(ok){
        (void)store.create();
        startPool=&pool;startCmdBuf=cmdOk?&cmdBuf:nullptr;startDynPool=dynOk?&dynPool:nullptr;
        startStore=&store;
        startGfxTtbr0=(gfx.config && gfx.config->lower_tables)?gfx.config->lower_tables->root_physical:0;
        startGfxWalk=&gfx;
        handshakeObservation[7]=149;runOwnedHandshake(c.nub,c.core,c.e);
        startGfxWalk=nullptr;startGfxTtbr0=0;startStore=nullptr;
        startDynPool=nullptr;startCmdBuf=nullptr;startPool=nullptr;
    }
    if(loadGpuClock(c.core)!=1)keep(c.e,94);
    if(dynPool.releaseAll())keep(c.e,99);
    if(cmdBuf.releaseAfterDomainDrain())keep(c.e,98);
    if(ok){if(pool.releaseAfterDomainDrain()!=nt01gfx::PoolResult::ready)keep(c.e,95);}
    else while(allocated){if(pages[--allocated]->releaseAfterDomainDrain())keep(c.e,96);}
    if(count!=145)keep(c.e,97);
    return ok;
}
static void tryHandshake(IOService *n,volatile uint32_t *core,uint32_t *e){
    if(loadGpuClock(core)!=1 || !Nt01GmuMapping::activeWalk.io)return;
    StartContext c{n,core,e};
    Nt01GfxOwner::withGfxOwner(Nt01GmuMapping::fault.registers,36,startWithScratch,&c);
}
