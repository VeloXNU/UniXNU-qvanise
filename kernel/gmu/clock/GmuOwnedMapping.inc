#include "../gfx-route-incoming.inc"
#include "../gfx/Nt01GfxOwner.inc"
// Fixed to the GMU service and the six board-owned BOs. The clock owner's lock
// serializes the entire cold-attach/release transaction, including error unwind.
namespace Nt01GmuMapping {
#include "Nt01GmuRoles.inc"
constexpr unsigned Bank=2, Slot=0, Sid=5, Intid=711, Budget=1000;
constexpr size_t Cb=0x20000+4096*Bank;
static bool cold;
struct FaultLine {
    volatile uint32_t *registers;
    uint32_t entries, readers, status;
};
static FaultLine fault{};
static unsigned attempted;
static NativeAdrenoVm vm;
static nt01gfx::Scratch::Walk activeWalk{};
extern "C" IOReturn armcpu_spi_attach_owned(uint32_t,void(*)(void*),void*,uint32_t*);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t,void*,bool);

static void contextFault(void *cookie) {
    auto &f=*static_cast<FaultLine*>(cookie);
    __atomic_add_fetch(&f.readers,1,__ATOMIC_ACQ_REL);
    armcpu_spi_mask_owned(Intid,&f,true);
    auto *regs=__atomic_load_n(&f.registers,__ATOMIC_ACQUIRE);
    if(regs){
        uint32_t fsr=loadGpuClock(regs+(Cb+0x58)/4);
        __atomic_store_n(&f.status,fsr,__ATOMIC_RELEASE);
        if(fsr&0xc00001feU){
            regs[(Cb+0x58)/4]=fsr&0xc00001feU;
            __asm__ volatile("dsb sy" ::: "memory");
        }
    }
    __atomic_add_fetch(&f.entries,1,__ATOMIC_RELEASE);
    __atomic_sub_fetch(&f.readers,1,__ATOMIC_RELEASE);
}
static bool closeLine(){
    auto rc=armcpu_spi_mask_owned(Intid,&fault,true);
    __atomic_store_n(&fault.registers,static_cast<volatile uint32_t*>(nullptr),__ATOMIC_RELEASE);
    for(unsigned i=0;i<1000 && __atomic_load_n(&fault.readers,__ATOMIC_ACQUIRE);++i)IODelay(1);
    return !rc && !__atomic_load_n(&fault.readers,__ATOMIC_ACQUIRE);
}
template<class Ready> static void attach(volatile uint32_t *regs,uint32_t *o,Ready ready) {
    using namespace Nt01GmuBacking;
    const auto *backing=get();
    if(!cold || !backing || backing->layout.count!=6 || backing->pages!=104 ||
       pageState.tables.leaf_pages || !pageState.prepared || !pageState.tables.root_physical ||
       o[36]!=6 || o[38] || o[41] || o[48]!=1 || o[49]!=3 || o[50]!=3 ||
       o[51]!=705 || o[52]!=Intid || !o[53] || !o[55] || o[54] || o[56] || (o[58]&~0x600U) ||
       o[57]!=o[59] || (o[57]&1) || __atomic_exchange_n(&attempted,1,__ATOMIC_ACQ_REL)) return;

    using namespace Nt01GmuRoute;
    Row original[24]{};
    for(unsigned i=0;i<24;++i)
        original[i]={loadGpuClock(regs+0x800/4+i),loadGpuClock(regs+0xc00/4+i)};
    const auto before=inspect(original);
    if(before.valid || before.candidate!=3 || original[Slot].match || original[Slot].config!=0x20000)return;
    const uint32_t control=loadGpuClock(regs);
    const uint32_t id0=o[20],id2=o[22];
    // SMMUv2 IHI 0062D.c FaultSetIn: FSR[10:9] reports translation
    // format. Every other nonzero bit, including unknown ones, is retained
    // as an error in this diagnostic. Capture raw register reads before and
    // after each step, without merging GFSR or writing the format bits.
    o[29]=0;o[30]=0;
    auto sample=[&](unsigned step){
        const unsigned field=step==7?28:20+step;
        const uint32_t raw=loadGpuClock(regs+(Cb+0x58)/4);
        o[field]=raw;o[29]|=1U<<step;o[30]|=raw&~0x600U;
    };
    sample(0);
    for(unsigned i=36;i<64;++i)o[i]=0;
    o[36]=10;o[58]=control;
    auto publish=[&](unsigned phase){o[36]=phase;o[57]=__atomic_load_n(&fault.entries,__ATOMIC_ACQUIRE);nt01_gpu_trace(o);};
    // On an indeterminate device state keep all resources and hardware masking
    // alive until the platform watchdog's tested cold recovery. Never drop the
    // power leases underneath an active route or reclaim reachable memory.
    auto retain=[&](unsigned reason){o[63]=reason;publish(30);for(;;)IOSleep(1000);};
    ArmSmmu4KMmio mmio{reinterpret_cast<volatile unsigned char*>(regs),0x40000};
    ArmSmmu4KIo io{};ArmSmmu4KStream route{Slot,Sid};
    ArmSmmu4KStreamResult audit{};ArmSmmu4KProgramResult program{};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KContextConfig config{};config.lower=&aperture.config;config.lower_tables=&pageState.tables;
    config.id0=id0;config.id2=id2;config.asid=Bank;config.coherent_walk=1;config.continue_after_fault=1;
    if(ArmSmmu4KBindMmio(&mmio,&io)!=ArmSmmu4KSuccess)return;
    o[37]=ArmSmmu4KCheckFaultedStreams(&io,&route,1,Bank,&audit);
    publish(11);if(o[37] || o[30])return;
    uint32_t prior=0;
    o[38]=armcpu_spi_attach_owned(Intid,contextFault,&fault,&prior);o[39]=prior;publish(12);
    if(o[38])return;
    if(armcpu_spi_mask_owned(Intid,&fault,true))retain(1);
    __atomic_store_n(&fault.registers,regs,__ATOMIC_RELEASE);
    const uint32_t actlr=loadGpuClock(regs+(Cb+4)/4);o[51]=actlr;
    // Stock qsmmuv500_init_cb: the original DT's SID/mask matches SID 5.
    regs[(Cb+4)/4]=0x32b;__asm__ volatile("dsb sy" ::: "memory");
    o[52]=loadGpuClock(regs+(Cb+4)/4);
    bool prepared=false,attached=false,vmStarted=false;
    uint64_t handles[6]={};unsigned mapped=0;
    sample(1);
    if(!o[30] && o[52]==0x32b && ArmSmmu4KSyncContextTlb(&io,Cb,Bank,1,Budget,&program)==ArmSmmu4KSuccess){
        o[40]=ArmSmmu4KProgramDisabledContext(&io,Bank,&config,Budget,&program);
        o[41]=program.phase;o[42]=program.writes;o[53]=program.enabled;
        sample(2);publish(13);
        prepared=!o[40];
        if(!prepared && program.writes && !program.disabled_verified)retain(2);
    }
    if(prepared && !o[30] && !armcpu_spi_mask_owned(Intid,&fault,false)){
        o[43]=ArmSmmu4KAttachStreams(&io,&streams,&route,1,Bank,&config,&audit);
        o[44]=audit.phase;o[45]=audit.writes;sample(3);publish(14);
        attached=!o[43];
        if(!attached && audit.writes && !audit.streams_faulted)retain(3);
    }
    if(attached && !o[30]){
        NativeAdrenoVmRegion region{&tables,&aperture,&pageState};
        o[46]=vm.attach(&io,&config,&streams,&region,nullptr,128,Budget);publish(15);
        vmStarted=!o[46];
    }
    if(vmStarted){
        for(unsigned i=0;i<6 && !__atomic_load_n(&fault.entries,__ATOMIC_ACQUIRE);++i){
            const auto &r=backing->layout.ranges[i];
            // Stage and validate permissions specific to the six identified buffers.
            unsigned role=0;if(!firmwareRangeRole(r.address,r.requested,role))break;
            o[47]=vm.map(&buffers[i],0,r.address,role,0,2,&handles[i]);
            if(o[47])break;
            ++mapped;
            uint64_t mappedAddress=0;size_t bytes=0;unsigned permissions=0;
            o[47]=vm.describe(handles[i],&mappedAddress,&bytes,&permissions);
            if(o[47] || mappedAddress!=r.address || bytes!=r.length || permissions!=role)break;
            ++o[48];o[49]+=bytes/4096;
        }
        o[50]=pageState.tables.leaf_pages;
        o[54]=ArmSmmu4KObserveOwnedContext(&io,Bank,&config,&program);
        sample(4);publish(16);
        if(mapped==6 && o[48]==6 && o[49]==104 && o[50]==104 &&
           o[53] && !o[54] && !o[30] && !__atomic_load_n(&fault.entries,__ATOMIC_ACQUIRE)){activeWalk={&io,&aperture,&config,Bank};ready();activeWalk={};}

        while(mapped){if(vm.unmap(handles[--mapped]))retain(4);}
        if(vm.detach())retain(5);
        sample(5);
    }
    if(attached && ArmSmmu4KFaultStreams(&io,&streams,&audit)!=ArmSmmu4KSuccess)retain(6);
    if(!closeLine())retain(7);
    if(prepared && ArmSmmu4KDisableOwnedContext(&io,Bank,&config,Budget,&program)!=ArmSmmu4KSuccess)retain(8);
    sample(6);
    // Restore only our own matching entry, still set to FAULT, after the
    // context is disabled and its ASID has synchronized.
    if(attached || streams.attempted){
        if(loadGpuClock(regs+0xc00/4+Slot)!=original[Slot].config)retain(9);
        regs[0x800/4+Slot]=original[Slot].match;__asm__ volatile("dsb sy" ::: "memory");
    }
    regs[(Cb+4)/4]=actlr;__asm__ volatile("dsb sy" ::: "memory");
    if(ArmSmmu4KSyncContextTlb(&io,Cb,Bank,1,Budget,&program)!=ArmSmmu4KSuccess)retain(10);
    o[55]=loadGpuClock(regs+Cb/4);o[56]=pageState.tables.leaf_pages;o[59]=loadGpuClock(regs);
    o[60]=loadGpuClock(regs+(Cb+4)/4);
    for(unsigned i=0;i<24;++i)if(original[i].match==loadGpuClock(regs+0x800/4+i) &&
            original[i].config==loadGpuClock(regs+0xc00/4+i))++o[61];
    sample(7);o[62]=o[28];
    if(o[61]!=24 || (o[55]&1) || o[56] || o[58]!=o[59] || o[60]!=actlr || o[30] || __atomic_load_n(&fault.entries,__ATOMIC_ACQUIRE))retain(11);
    publish(17);
}
}
