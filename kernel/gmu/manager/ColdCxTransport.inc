#include "Nt01ColdCx.h"
#include <kern/clock.h>
namespace {
struct ColdBus {
    volatile uint32_t *base=nullptr;
    uint32_t read(Nt01Vrm::Reg key) {
        uint32_t value=base[key/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return value;
    }
    void write(Nt01Vrm::Reg key,uint32_t value) {
        base[key/4]=value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};
enum ColdStage : unsigned {
    CxStart=1, CxIdentity, CxOwner, CxArmedGate, CxMapped, CxRefusedBus, CxSent, CxUnknownIssue, CxExpired, CxDone, CxLate
};
class ColdCxVote final : public Nt01Rpmh::Transport {
public:
    ColdBus bus{};
    Nt01ColdCx::State hw{};
    volatile uint32_t *record=nullptr;
    IOMemoryMap *mapping=nullptr;
    thread_call_t alarm=nullptr;
    Nt01Rpmh::Ticket ticket{};
    Nt01Rpmh::Client requester=Nt01Rpmh::Client::Display;
    bool once=false;
    bool ready() const override { return mapping!=nullptr && !once; }
    unsigned activeMask() const override { return 1; }
    Nt01Rpmh::Issued issue(unsigned slot,const Nt01Rpmh::Command *cmd,size_t count) override {
        if (slot || count!=1 || !cmd || hw.index>=3 || cmd[0].address!=Nt01ColdCx::permitted[hw.index].address || cmd[0].value!=Nt01ColdCx::permitted[hw.index].selector || cmd[0].operation!=Nt01Rpmh::Operation::Write)
            return Nt01Rpmh::Issued::DefinitelyNotTriggered;
        once=true;
        record[6]=bus.read(Nt01Vrm::Control);
        const auto code=Nt01ColdCx::issue(bus,hw);
        return code==Nt01Vrm::Result::Triggered ? Nt01Rpmh::Issued::Yes :
               code==Nt01Vrm::Result::Quarantined ? Nt01Rpmh::Issued::Indeterminate :
               Nt01Rpmh::Issued::DefinitelyNotTriggered;
    }
    bool retirePending(unsigned slot) override { return !slot && Nt01ColdCx::retire(bus,hw); }
    void didComplete(const Nt01Rpmh::Completion &event) override {
        if (event.client!=requester || event.ticket.slot || event.ticket.serial!=ticket.serial) return;
        record[7]=hw.rawStatus;record[8]=hw.restored;record[9]=hw.retired;
        record[11]=static_cast<uint32_t>(event.ticket.serial);
        record[12]=static_cast<uint32_t>(event.ticket.serial>>32);
        barrierIRQ();
        __atomic_store_n(record+4,event.status==Nt01Rpmh::Status::Late?CxLate:CxDone,__ATOMIC_RELEASE);
        barrierIRQ();
    }
};
// The IRQ bridge and this diagnostic client live for this kernel boot. Only one
// submission is permitted; the mapping remains valid until the actual IRQ retires.
__attribute__((require_constant_initialization)) ColdCxVote coldProbes[3]{};
void deadlineCold(thread_call_param_t p,thread_call_param_t) {
    auto &coldProbe=*static_cast<ColdCxVote*>(p);
    if (!bridge.gate) return;
    IOLockLock(bridge.gate);
    if (bridge.manager && coldProbe.ticket.serial &&
        bridge.manager->timeout(coldProbe.ticket)==Nt01Rpmh::Status::TimedOut) {
        __atomic_store_n(coldProbe.record+4,CxExpired,__ATOMIC_RELEASE);barrierIRQ();
    }
    IOLockUnlock(bridge.gate);
}
}
void Nt01RpmhController::coldCxVote(unsigned i,const uint32_t *pre,volatile uint32_t *r,Nt01Rpmh::Client requester) {
    if(i>=3)return;
    auto &coldProbe=coldProbes[i];
    const auto &spec=Nt01ColdCx::permitted[i];
    r[4]=CxIdentity;
    auto db=copyCurrentService<Nt01DisplayCmdDb>("/arm-io/nt01-command-db");
    DisplayCmdDb::Resource row{};
    bool pass=db&&db->lookup((i==0?DisplayCmdDb::Rail::Cx:i==1?DisplayCmdDb::Rail::Mmcx:DisplayCmdDb::Rail::Mx),row)&&Nt01ColdCx::identity(i,row.address,row.words,row.wordCount);
    if(db)db->release();
    if(!pass||!bothIdle(pre)||!rscLegacyConsumersOff()||!bridge.gate||!lock)return;
    r[13]=row.address;r[14]=row.words[spec.selector];r[15]=spec.selector;
    auto nub=OSDynamicCast(IOPlatformDevice,getProvider());
    if (!nub || !nub->isOpen(this) || nub->getDeviceMemoryCount()!=1) return;
    auto memory=nub->getDeviceMemoryWithIndex(0);
    IOByteCount n=0;
    if (!memory || memory->getLength()!=0x10000 ||
        memory->getPhysicalSegment(0,&n,kIOMemoryMapperNone)!=0x17a20000 || n!=0x10000) return;
    r[4]=CxOwner;
    IOLockLock(bridge.gate);
    if (bridge.manager!=this || !bridge.attached || __atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE)!=Armed) {
        IOLockUnlock(bridge.gate);return;
    }
    r[4]=CxArmedGate;
    IOLockLock(lock);
    unsigned previous=(requester==Nt01Rpmh::Client::Gpu && i==2)?0:(i?i-1:0);
    bool expected=i==0 ? transport==nullptr :
        transport==&coldProbes[previous] && coldProbes[previous].hw.retired &&
        __atomic_load_n(coldProbes[previous].record+4,__ATOMIC_ACQUIRE)==CxDone;
    if (!available || !opened || !expected || transactions.busyMask() || coldProbe.mapping || coldProbe.once) {
        IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;
    }
    // Only the first ACTIVE TCS and the shared IRQ status/own-bit acknowledgement
    // are addressed. Other banks, independent resource registers and IRQ_ENABLE have
    // no write path. No sleep/wake TCS is borrowed.
    IOSubMemoryDescriptor *sub=IOSubMemoryDescriptor::withSubRange(memory,0xd00,0x48,
        static_cast<IOOptionBits>(kIODirectionInOut)|kIOMemoryThreadSafe);
    IOMemoryMap *map=sub?sub->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if (sub) sub->release();
    if (!map || map->getLength()!=0x48 || map->getPhysicalAddress()!=0x17a20d00 || !map->getVirtualAddress()) {
        if (map) map->release();
        IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;
    }
    if (!coldProbe.alarm) coldProbe.alarm=thread_call_allocate(deadlineCold,&coldProbe);
    if (!coldProbe.alarm) {map->release();IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;}
    r[4]=CxMapped;
    coldProbe.mapping=map;coldProbe.bus.base=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    coldProbe.record=r;coldProbe.hw.index=i;coldProbe.requester=requester;transport=&coldProbe;
    Nt01Rpmh::Command cmd{spec.address,spec.selector,Nt01Rpmh::Operation::Write};
    const auto out=transactions.submit(transport,requester,&cmd,1,coldProbe.ticket);
    r[5]=spec.address;r[10]=coldProbe.hw.triggered;
    r[4]=out==Nt01Rpmh::Status::Ok ? CxSent : out==Nt01Rpmh::Status::Uncertain ? CxUnknownIssue : CxRefusedBus;
    if (out==Nt01Rpmh::Status::Ok || out==Nt01Rpmh::Status::Uncertain) {
        uint64_t due=0;clock_interval_to_deadline(250,kMillisecondScale,&due);
        thread_call_enter_delayed(coldProbe.alarm,due);
    }
    barrierIRQ();
    IOLockUnlock(lock);IOLockUnlock(bridge.gate);
}
namespace {
struct ColdContext {volatile uint32_t *record=nullptr;uint32_t tag=0,active[21]{};};
__attribute__((require_constant_initialization)) ColdContext coldContext{};
}
extern "C" void nt01_arm_cold_cx(uint32_t tag,const uint32_t*active,volatile uint32_t*r){
    if(!tag||!r||!active||coldContext.record)return;
    coldContext.tag=tag;for(unsigned i=0;i<21;++i)coldContext.active[i]=active[i];
    __atomic_store_n(&coldContext.record,r,__ATOMIC_RELEASE);
}
extern "C" uint32_t nt01_prepare_active_rail(uint32_t tag,unsigned i,uint32_t selector,uint64_t client,bool gpu){
    auto base=__atomic_load_n(&coldContext.record,__ATOMIC_ACQUIRE);
    if(!base||i>=3||coldContext.tag!=tag||base[1]!=tag||base[2]!=~tag||(gpu ? !((i==0 && (selector==3 || selector==7)) || (i==2 && selector==4)) : selector!=(i==1?1U:2U))||!client)return 0;
    // One cacheline per transaction in an independent 256-byte RAMCON record.
    auto r=base+4+i*19;
    const unsigned previous=gpu && i==2?0:(i?i-1:0);
    if(i && __atomic_load_n(base+4+previous*19+4,__ATOMIC_ACQUIRE)!=CxDone)return 0;
    uint32_t expect=0;
    if(__atomic_compare_exchange_n(r+16,&expect,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)){
        r[17]=static_cast<uint32_t>(client);r[18]=static_cast<uint32_t>(client>>32);
        auto mgr=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
        if(mgr){mgr->coldCxVote(i,coldContext.active,r,gpu?Nt01Rpmh::Client::Gpu:Nt01Rpmh::Client::Display);mgr->release();}
    }
    uint32_t stage=__atomic_load_n(r+4,__ATOMIC_ACQUIRE);
    for(unsigned wait=0;wait<300 && stage==CxSent;++wait){
        IOSleep(1);stage=__atomic_load_n(r+4,__ATOMIC_ACQUIRE);
    }
    return stage;
}
