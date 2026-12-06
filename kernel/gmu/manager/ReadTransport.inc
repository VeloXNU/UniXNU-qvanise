#include "Nt01VrmRead.h"
#include <kern/clock.h>
namespace {
struct RegBus {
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
enum TrialStage : unsigned {
    Start=1, Identity, Owner, ArmedGate, Mapped, RefusedBus, Sent, UnknownIssue, Expired, Done, Late
};
class DsiEnableRead final : public Nt01Rpmh::Transport {
public:
    RegBus bus{};
    Nt01Vrm::State hw{};
    volatile uint32_t *record=nullptr;
    IOMemoryMap *mapping=nullptr;
    thread_call_t alarm=nullptr;
    Nt01Rpmh::Ticket ticket{};
    bool once=false;
    bool ready() const override { return mapping!=nullptr && !once; }
    unsigned activeMask() const override { return 1; }
    Nt01Rpmh::Issued issue(unsigned slot,const Nt01Rpmh::Command *cmd,size_t count) override {
        if (slot || count!=1 || !cmd || cmd[0].address!=0x44404 || cmd[0].operation!=Nt01Rpmh::Operation::Read)
            return Nt01Rpmh::Issued::DefinitelyNotTriggered;
        once=true;
        record[6]=bus.read(Nt01Vrm::Control);
        const auto code=Nt01Vrm::issue(bus,hw,0x44400);
        return code==Nt01Vrm::Result::Triggered ? Nt01Rpmh::Issued::Yes :
               code==Nt01Vrm::Result::Quarantined ? Nt01Rpmh::Issued::Indeterminate :
               Nt01Rpmh::Issued::DefinitelyNotTriggered;
    }
    bool retirePending(unsigned slot) override { return !slot && Nt01Vrm::retire(bus,hw); }
    void didComplete(const Nt01Rpmh::Completion &event) override {
        if (event.client!=Nt01Rpmh::Client::Display || event.ticket.slot || event.ticket.serial!=ticket.serial) return;
        record[7]=hw.response;
        barrierIRQ();
        __atomic_store_n(record+4,event.status==Nt01Rpmh::Status::Late?Late:Done,__ATOMIC_RELEASE);
        barrierIRQ();
    }
};
// The IRQ bridge and this diagnostic client live for this kernel boot. Only one
// submission is permitted; the mapping remains valid until the actual IRQ retires.
__attribute__((require_constant_initialization)) DsiEnableRead enableProbe{};
void deadlineRead(thread_call_param_t,thread_call_param_t) {
    if (!bridge.gate) return;
    IOLockLock(bridge.gate);
    if (bridge.manager && enableProbe.ticket.serial &&
        bridge.manager->timeout(enableProbe.ticket)==Nt01Rpmh::Status::TimedOut) {
        __atomic_store_n(enableProbe.record+4,Expired,__ATOMIC_RELEASE);barrierIRQ();
    }
    IOLockUnlock(bridge.gate);
}
}
void Nt01RpmhController::readDsiEnable(const uint32_t *identity, const uint32_t *pre,volatile uint32_t *r) {
    r[4]=Identity;
    if (identity[0]!=1 || identity[1]!=0x44400 || identity[2]!=4 || identity[3]!=0x6701 ||
        !bothIdle(pre) || !rscLegacyConsumersOff() || !bridge.gate || !lock) return;
    auto nub=OSDynamicCast(IOPlatformDevice,getProvider());
    if (!nub || !nub->isOpen(this) || nub->getDeviceMemoryCount()!=1) return;
    auto memory=nub->getDeviceMemoryWithIndex(0);
    IOByteCount n=0;
    if (!memory || memory->getLength()!=0x10000 ||
        memory->getPhysicalSegment(0,&n,kIOMemoryMapperNone)!=0x17a20000 || n!=0x10000) return;
    r[4]=Owner;
    IOLockLock(bridge.gate);
    if (bridge.manager!=this || !bridge.attached || __atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE)!=Armed) {
        IOLockUnlock(bridge.gate);return;
    }
    r[4]=ArmedGate;
    IOLockLock(lock);
    if (!available || !opened || transport || transactions.busyMask() || enableProbe.mapping || enableProbe.once) {
        IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;
    }
    // Only the first ACTIVE TCS and the shared IRQ status/own-bit acknowledgement
    // are addressed. Other banks, resource registers, CMD_DATA and IRQ_ENABLE have
    // no write path. No sleep/wake TCS is borrowed.
    IOSubMemoryDescriptor *sub=IOSubMemoryDescriptor::withSubRange(memory,0xd00,0x48,
        static_cast<IOOptionBits>(kIODirectionInOut)|kIOMemoryThreadSafe);
    IOMemoryMap *map=sub?sub->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if (sub) sub->release();
    if (!map || map->getLength()!=0x48 || map->getPhysicalAddress()!=0x17a20d00 || !map->getVirtualAddress()) {
        if (map) map->release();
        IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;
    }
    if (!enableProbe.alarm) enableProbe.alarm=thread_call_allocate(deadlineRead,nullptr);
    if (!enableProbe.alarm) {map->release();IOLockUnlock(lock);IOLockUnlock(bridge.gate);return;}
    r[4]=Mapped;
    enableProbe.mapping=map;enableProbe.bus.base=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    enableProbe.record=r;transport=&enableProbe;
    Nt01Rpmh::Command cmd{0x44404,0,Nt01Rpmh::Operation::Read};
    const auto out=transactions.submit(transport,Nt01Rpmh::Client::Display,&cmd,1,enableProbe.ticket);
    r[5]=0x44404;
    r[4]=out==Nt01Rpmh::Status::Ok ? Sent : out==Nt01Rpmh::Status::Uncertain ? UnknownIssue : RefusedBus;
    if (out==Nt01Rpmh::Status::Ok || out==Nt01Rpmh::Status::Uncertain) {
        uint64_t due=0;clock_interval_to_deadline(250,kMillisecondScale,&due);
        thread_call_enter_delayed(enableProbe.alarm,due);
    }
    barrierIRQ();
    IOLockUnlock(lock);IOLockUnlock(bridge.gate);
}
extern "C" void nt01_dsi_enable_once(const uint32_t *identity,const uint32_t *active,volatile uint32_t *rec) {
    auto mgr=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    if(mgr){mgr->readDsiEnable(identity,active,rec);mgr->release();}
}
