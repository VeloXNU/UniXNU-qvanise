#include "Nt01RpmhCompletion.h"
#include <kern/thread_call.h>
extern "C" IOReturn armcpu_spi_attach_owned(uint32_t,void (*)(void *),void *,uint32_t *);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t,void *,bool);
namespace {
// ArmCpu routes persist until boot shutdown. Only this small trampoline is permanent.
// A stopped platform service releases its own reference and MMIO mapping normally.
enum RouteMode : uint32_t { Off, Installing, Armed, Deferred, UnknownPending, EmptyIRQ, RouteError, Stopped };
struct CompletionBridge {
    IOLock *gate;
    thread_call_t worker;
    Nt01RpmhController *manager;
    IOMemoryMap *map;
    volatile uint32_t *record;
    uint32_t mode, arrivals;
    bool attached;
};
CompletionBridge bridge{};
void barrierIRQ() {__asm__ volatile("dsb sy" ::: "memory");}
IOLock *bridgeGate() {
    IOLock *v=__atomic_load_n(&bridge.gate,__ATOMIC_ACQUIRE);
    if (v) return v;
    IOLock *next=IOLockAlloc();if (!next) return nullptr;
    if (!__atomic_compare_exchange_n(&bridge.gate,&v,next,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOLockFree(next);return v;
    }
    return next;
}
void modeIRQ(uint32_t value) {
    __atomic_store_n(&bridge.mode,value,__ATOMIC_RELEASE);
    auto *rec=__atomic_load_n(&bridge.record,__ATOMIC_ACQUIRE);
    if (rec) {rec[8]=value;barrierIRQ();}
}
void primaryCompletion(void *opaque) {
    if (opaque!=&bridge) return;
    // No peripheral acknowledgement in primary context. Mask this exclusive GIC
    // route to meet the level IRQ EOI contract; queue all device work on a thread.
    IOReturn rc=armcpu_spi_mask_owned(37,&bridge,true);
    uint32_t n=__atomic_add_fetch(&bridge.arrivals,1U,__ATOMIC_RELAXED);
    auto *r=__atomic_load_n(&bridge.record,__ATOMIC_ACQUIRE);
    if (r) {r[10]=n;r[15]=static_cast<uint32_t>(rc);}
    modeIRQ(rc==kIOReturnSuccess?Deferred:RouteError);
    thread_call_enter(bridge.worker);
}
}
Nt01Rpmh::IRQOutcome Nt01RpmhController::inspectPending(const volatile uint32_t *regs,uint32_t &pending,
                                                        uint32_t &remaining) {
    Nt01Rpmh::IRQOutcome result{};
    IOLockLock(lock);
    pending=regs[1]; // IRQ_STATUS only, covered by stock v3 table and bounded mapping.
    if (available && opened) {
        result=Nt01Rpmh::serviceStatus(pending,transactions);
    } else {result.unowned=pending;}
    remaining=regs[1];
    IOLockUnlock(lock);return result;
}
namespace {
void processCompletion(thread_call_param_t,thread_call_param_t) {
    if (!bridge.gate) return;
    IOLockLock(bridge.gate);
    auto *service=bridge.manager;
    auto *record=bridge.record;
    if (!service || !bridge.map || !record || __atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE)!=Deferred) {
        IOLockUnlock(bridge.gate);return;
    }
    uint32_t raw=0,remaining=0;
    auto regs=reinterpret_cast<const volatile uint32_t *>(bridge.map->getVirtualAddress());
    auto result=service->inspectPending(regs,raw,remaining);
    record[9]=raw;record[11]=result.unretired;record[14]=result.unowned;
    record[12]+=result.normal;record[13]+=result.late;
    const auto action=Nt01Rpmh::nextDispatch(raw,remaining,result);
    if (action!=Nt01Rpmh::AfterIRQ::Rearm) {
        modeIRQ(action==Nt01Rpmh::AfterIRQ::HoldPending?UnknownPending:EmptyIRQ);
    } else {
        modeIRQ(Armed);
        const auto rc=armcpu_spi_mask_owned(37,&bridge,false);
        record[15]=static_cast<uint32_t>(rc);
        if (rc!=kIOReturnSuccess) modeIRQ(RouteError);
    }
    barrierIRQ();
    IOLockUnlock(bridge.gate);
    // A hardware transport, when installed, must outlive its posted IRQ completions.
    // Timed-out callers get a Late disposition for cleanup, never a second success.
    for (unsigned i=0;i<result.eventsCount;++i) {
        const auto &completion=result.events[i];
        completion.owner->didComplete(completion.event);
    }
}
bool bothIdle(const uint32_t *status) {
    if (status[0]!=0x707) return false;
    for (unsigned i=0;i<2;++i) {
        const uint32_t *p=status+1+i*10;
        if (p[2]!=1 || p[3] || p[4]!=1 || p[5] || p[6]!=1 || p[7] || p[8]!=1 || p[9]) return false;
    }
    return true;
}
}
void Nt01RpmhController::installCompletion(const uint32_t *status,volatile uint32_t *r) {
    r[4]=2;
    if (!bothIdle(status) || !rscLegacyConsumersOff() || !lock) return;
    auto nub=OSDynamicCast(IOPlatformDevice,getProvider());
    if (!nub || !nub->isOpen(this) || nub->getDeviceMemoryCount()!=1) return;
    IODeviceMemory *mem=nub->getDeviceMemoryWithIndex(0);IOByteCount n=0;
    if (!mem || mem->getLength()!=0x10000 || mem->getPhysicalSegment(0,&n,kIOMemoryMapperNone)!=0x17a20000 || n!=0x10000) return;
    auto gate=bridgeGate();if (!gate) return;
    IOLockLock(gate);
    r[4]=3;
    if (bridge.manager || bridge.attached) {IOLockUnlock(gate);return;}
    IOLockLock(lock);const bool safe=available && !transport && !transactions.busyMask();IOLockUnlock(lock);
    if (!safe) {IOLockUnlock(gate);return;}
    uint32_t before=0;uint64_t count=0;
    if (!armcpu_spi_observe(37,&before,&count) || before) {r[7]=before;IOLockUnlock(gate);return;}
    IOSubMemoryDescriptor *sub=IOSubMemoryDescriptor::withSubRange(mem,0xd00,8,static_cast<IOOptionBits>(kIODirectionIn)|kIOMemoryThreadSafe);
    IOMemoryMap *map=sub?sub->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapInhibitCache):nullptr;
    if (sub) sub->release();
    r[4]=4;
    if (!map || map->getLength()!=8 || map->getPhysicalAddress()!=0x17a20d00 || !map->getVirtualAddress()) {
        if (map) map->release();
        IOLockUnlock(gate);return;
    }
    auto regs=reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
    r[4]=5;r[9]=regs[1];
    if (r[9] || regs[0]!=1) {map->release();IOLockUnlock(gate);return;}
    if (!bridge.worker) bridge.worker=thread_call_allocate(processCompletion,&bridge);
    if (!bridge.worker) {map->release();IOLockUnlock(gate);return;}
    bridge.map=map;bridge.manager=this;retain();
    __atomic_store_n(&bridge.record,r,__ATOMIC_RELEASE);modeIRQ(Installing);
    uint32_t readback=0;
    auto rc=armcpu_spi_attach_owned(37,primaryCompletion,&bridge,&readback);
    r[5]=static_cast<uint32_t>(rc);r[6]=readback;
    if (rc==kIOReturnSuccess) {
        bridge.attached=true;
        uint32_t after=0;
        if (armcpu_spi_observe(37,&after,&count)) r[7]=before|(after<<16);
        uint32_t expected=Installing;
        (void)__atomic_compare_exchange_n(&bridge.mode,&expected,Armed,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        r[8]=__atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE);
        r[4]=6;
    } else {
        modeIRQ(RouteError);
        __atomic_store_n(&bridge.record,static_cast<volatile uint32_t *>(nullptr),__ATOMIC_RELEASE);
        bridge.manager=nullptr;bridge.map=nullptr;map->release();release();
    }
    barrierIRQ();IOLockUnlock(gate);
}
// Resume only after the real peripheral status becomes clear, or after a
// legitimate owner has drained the unresolved condition. Never acknowledges it.
bool Nt01RpmhController::resumeCompletionIRQ() {
    if (!bridge.gate) return false;
    IOLockLock(bridge.gate);
    bool ok=false;
    uint32_t mode=__atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE);
    if (bridge.manager==this && bridge.map && (mode==UnknownPending || mode==EmptyIRQ) && rscLegacyConsumersOff()) {
        auto regs=reinterpret_cast<const volatile uint32_t *>(bridge.map->getVirtualAddress());
        IOLockLock(lock);ok=Nt01Rpmh::canResume(available && opened,transactions.busyMask(),regs[1]);IOLockUnlock(lock);
        if (ok) {
            modeIRQ(Armed);ok=armcpu_spi_mask_owned(37,&bridge,false)==kIOReturnSuccess;
            if (!ok) modeIRQ(RouteError);
        }
    }
    IOLockUnlock(bridge.gate);return ok;
}
void Nt01RpmhController::stopCompletionIRQ() {
    if (!bridge.gate) return;
    IOLockLock(bridge.gate);
    if (bridge.manager==this) {
        armcpu_spi_mask_owned(37,&bridge,true);modeIRQ(Stopped);
        bridge.manager=nullptr;
        __atomic_store_n(&bridge.record,static_cast<volatile uint32_t *>(nullptr),__ATOMIC_RELEASE);
        OSSafeReleaseNULL(bridge.map);release();
    }
    IOLockUnlock(bridge.gate);
}
extern "C" void nt01_rpmh_attach_irq(const uint32_t *status,volatile uint32_t *r) {
    auto service=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    if (service) {service->installCompletion(status,r);service->release();}
}
