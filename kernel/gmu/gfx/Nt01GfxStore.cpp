#include "Nt01GfxStore.h"
namespace nt01gfx {
IOReturn Store::attach(uint32_t chip,ArmSmmu4KIo& io,ArmSmmu4KStreamState& stream,
                       ArmSmmu4KContextConfig& cfg,NativeAdrenoVmRegion &lower,
                       NativeAdrenoVmRegion& upper,unsigned budget) {
    if(attached_ || chip!=0x43051401u || !stream.attached || stream.poisoned || stream.count<1 || stream.count>2 || (stream.count==2 && stream.streams[1].sid!=1) ||
       stream.streams[0].sid!=0 || stream.bank>1 || !cfg.lower || !cfg.upper ||
       !cfg.lower_tables || !cfg.upper_tables || !lower.state || !upper.state ||
       cfg.lower_tables->leaf_pages || cfg.upper_tables->leaf_pages ||
       cfg.lower_tables!=&lower.state->tables || cfg.upper_tables!=&upper.state->tables)
        return kIOReturnBadArgument;
    ArmSmmu4KStreamResult observed{};
    if(ArmSmmu4KObserveOwnedStreams(&io,&stream,&cfg,&observed)!=ArmSmmu4KSuccess ||
       observed.streams_verified!=stream.count || observed.global_fault)
        return kIOReturnNotReady;
    auto r=vm_.attach(&io,&cfg,&stream,&lower,&upper,128,budget);
    if(!r){bits_=cfg.upper->output_bits;bank_=stream.bank;attached_=true;}
    return r;
}
IOReturn Store::create(){
    if(!attached_ || ready_ || handle_ || mem_.backed() || vm_.unusable()) return kIOReturnNotReady;
    auto r=vm_.findAddress(1,storeBytes,4096,&gpuVa_); if(r)return r;
    if(!gpuVa_ || (gpuVa_&4095) || gpuVa_>UINT64_MAX-(storeBytes-1))return kIOReturnBadArgument;
    r=mem_.allocate(storeBytes,bits_,false,storeBytes); if(r)return r;
    r=mem_.makeWriteCombined();
    if(r) r=mem_.publishForDevice(0,storeBytes,true);
    else __asm__ volatile("dsb sy" ::: "memory");
    if(!r)r=vm_.map(&mem_,1,gpuVa_,ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged,0,2,&handle_);
    if(r){
        // Keep ambiguous or quarantined pages with their owner, even when map failed before returning a handle.
        if(!handle_ && !vm_.unusable() && !mem_.quarantined()) (void)mem_.release();
        return r;
    }
    ready_=true;return kIOReturnSuccess;
}
bool Store::slots(uint32_t id,uint64_t &s,uint64_t &e) const{
    uint32_t x,y;if(!ready_ || vm_.unusable() || !timestampOffsets(id,x,y))return false;
    s=gpuVa_+x;e=gpuVa_+y;return true;
}
bool Store::retired(uint32_t id,uint32_t& ts){
    uint32_t s,e; if(!ready_ || vm_.unusable() || !timestampOffsets(id,s,e) || !mem_.mapping() ||
        mem_.acquireDeviceWrites(e & ~size_t(4095),4096))return false;
    __asm__ volatile("dmb ishld" ::: "memory");
    const auto *v=static_cast<const volatile uint32_t*>(mem_.mapping());
    ts=v[e/4]; return true;
}
IOReturn Store::releaseAfterDomainDrain(){
    ready_=false;
    if(handle_){const auto r=vm_.unmap(handle_);if(r)return r;handle_=0;}
    if(vm_.unusable() || mem_.quarantined())return kIOReturnNotReady;
    if(mem_.backed()){const auto r=mem_.release();if(r)return r;}
    if(attached_){const auto r=vm_.detach();if(r)return r;attached_=false;}
    bits_=0;bank_=~0u;gpuVa_=0;return kIOReturnSuccess;
}
static bool lookupStore(void *adapter,uint64_t handle,Store **store,uint32_t *id) {
    auto *owners=static_cast<ContextStores*>(adapter);
    return handle && owners && owners->registry && owners->lookup &&
           owners->lookup(owners->registry,handle,store,id) && *store;
}
bool ContextStores::readRetired(void *adapter,uint64_t handle,uint32_t *value) {
    Store *store=nullptr;
    uint32_t id=0;
    return value && lookupStore(adapter,handle,&store,&id) && store->retired(id,*value);
}
bool ContextStores::getSlots(void *adapter,uint64_t handle,uint32_t *id,uint32_t *bank,
                            uint64_t *sop,uint64_t *eop) {
    Store *store=nullptr;
    uint32_t resolvedId=0;
    if(!id || !bank || !sop || !eop || !lookupStore(adapter,handle,&store,&resolvedId) ||
       !store->slots(resolvedId,*sop,*eop)) return false;
    *id=resolvedId;
    *bank=store->bank();
    return true;
}
}
