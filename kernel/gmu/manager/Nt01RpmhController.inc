#include "Nt01RpmhController.h"
OSDefineMetaClassAndStructors(Nt01RpmhController,IOService)
namespace {
uint32_t managerStage;
void managerMark(uint32_t value) {__atomic_store_n(&managerStage,value,__ATOMIC_RELEASE);}
bool managerTarget(IOService *nub) {
    return nub && OSDynamicCast(IOPlatformDevice,nub) && !strcmp(nub->getName(),"nt01-rsc-drv2") &&
        isString(nub,"compatible","nt01,rpmh-rsc-drv2") &&
        isString(nub,"nt01,source-path","/soc/rsc@17a00000/drv@2") &&
        isString(nub,"nt01,parent-compatible","qcom,rpmh-rsc");
}
}
IOService *Nt01RpmhController::probe(IOService *nub,SInt32 *score) {
    if (!managerTarget(nub)) return nullptr;
    managerMark(1);
    return IOService::probe(nub,score);
}
bool Nt01RpmhController::start(IOService *nub) {
    if (!managerTarget(nub) || !rscLegacyConsumersOff() || !IOService::start(nub)) return false;
    managerMark(2);
    if (nub->getResources()!=kIOReturnSuccess || nub->getDeviceMemoryCount()!=1) return false;
    IODeviceMemory *mem=nub->getDeviceMemoryWithIndex(0);
    IOByteCount n=0;
    if (!mem || mem->getLength()!=0x10000 ||
        mem->getPhysicalSegment(0,&n,kIOMemoryMapperNone)!=0x17a20000 || n!=0x10000) return false;
    OSIterator *clients=nub->getClientIterator();
    if (!clients) return false;
    bool other=false;
    while (OSObject *obj=clients->getNextObject()) {
        auto client=OSDynamicCast(IOService,obj);
        if (client && client!=this && !client->isInactive() && client->getProvider()==nub) other=true;
    }
    clients->release();
    managerMark(3);
    if (other) return false;
    lock=IOLockAlloc();
    if (!lock || !nub->open(this)) return false;
    opened=true; available=true;
    // No verified firmware handoff to a hardware transport in this build.
    // Taking the normal IOKit resource open grants no TCS or interrupt ownership.
    managerMark(4);
    registerService();
    return true;
}
void Nt01RpmhController::stop(IOService *nub) {
    if (lock) {IOLockLock(lock);available=false;IOLockUnlock(lock);}
    stopCompletionIRQ();
    if (opened) {nub->close(this);opened=false;}
    IOService::stop(nub);
}
void Nt01RpmhController::free() {
    if (lock) IOLockFree(lock);
    IOService::free();
}
Nt01Rpmh::Status Nt01RpmhController::submit(Nt01Rpmh::Client client,const Nt01Rpmh::Command *commands,size_t count,Nt01Rpmh::Ticket &ticket) {
    if (!lock) {ticket={};return Nt01Rpmh::Status::NotReady;}
    IOLockLock(lock);
    const auto ret=transactions.submit(available?transport:nullptr,client,commands,count,ticket);
    IOLockUnlock(lock);return ret;
}
Nt01Rpmh::Status Nt01RpmhController::timeout(Nt01Rpmh::Ticket ticket) {
    if (!lock) return Nt01Rpmh::Status::NotReady;
    IOLockLock(lock);const auto ret=transactions.timeout(ticket);IOLockUnlock(lock);return ret;
}
Nt01Rpmh::Status Nt01RpmhController::collect(Nt01Rpmh::Transport *source,unsigned slot,Nt01Rpmh::Completion &out) {
    if (!lock) return Nt01Rpmh::Status::NotReady;
    IOLockLock(lock);
    auto ret=Nt01Rpmh::Status::NotReady; Nt01Rpmh::Ticket previous{};
    if (available && source && source==transactions.ownerForIRQ(slot) && transactions.ticketForIRQ(slot,previous) && source->retirePending(slot))
        ret=transactions.completeAfterRetire(previous,out);
    IOLockUnlock(lock);return ret;
}
void Nt01RpmhController::snapshot(uint32_t *out) {
    if (!lock) return;
    IOLockLock(lock);
    out[5]=available;out[6]=transport!=nullptr;out[7]=transactions.busyMask();
    IOLockUnlock(lock);
}
extern "C" void nt01_rpmh_manager_status(uint32_t *out) {
    out[0]=__atomic_load_n(&managerStage,__ATOMIC_ACQUIRE);
    IORegistryEntry *entry=IORegistryEntry::fromPath("/arm-io/nt01-rsc-drv2",gIODTPlane);
    auto nub=OSDynamicCast(IOPlatformDevice,entry);
    OSIterator *it=nub?nub->getClientIterator():nullptr;
    if (it) {
        while (auto object=it->getNextObject()) {
            auto service=OSDynamicCast(Nt01RpmhController,object);
            if (!service || service->isInactive() || service->getProvider()!=nub) continue;
            ++out[1];out[2]=nub->isOpen(service);
            const uint64_t id=service->getRegistryEntryID();out[3]=static_cast<uint32_t>(id);out[4]=static_cast<uint32_t>(id>>32);
            service->snapshot(out);
        }
        it->release();
    }
    if (entry) entry->release();
    uint64_t seen=0;
    out[8]=armcpu_spi_observe(37,out+9,&seen);
    out[10]=static_cast<uint32_t>(seen);out[11]=static_cast<uint32_t>(seen>>32);
}
