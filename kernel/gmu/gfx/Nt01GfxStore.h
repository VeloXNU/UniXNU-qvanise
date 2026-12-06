#pragma once
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoVm.h"
#include <stddef.h>
#include <stdint.h>
namespace nt01gfx {
constexpr uint64_t storeBytes=32768, stride=40;
constexpr uint32_t firstReservedId=uint32_t(storeBytes/stride)-2-4-1;
inline bool timestampOffsets(uint32_t id,uint32_t &s,uint32_t &e){
    if(!id || id>=firstReservedId) return false;
    s=id*uint32_t(stride);e=s+8; return true;
}
class Store {
public:
    // The board retains the controller/power/stream lease, all tables and a serialized owner gate.
    IOReturn attach(uint32_t chip,ArmSmmu4KIo&,ArmSmmu4KStreamState&,ArmSmmu4KContextConfig&,
                    NativeAdrenoVmRegion &lower,NativeAdrenoVmRegion &sharedUpper,unsigned budget);
    IOReturn create();
    bool slots(uint32_t id,uint64_t &sop,uint64_t &eop) const;
    bool retired(uint32_t id,uint32_t &ts);
    // F2H MEMSTORE references this same descriptor. The GMU owner separately maps its spans if requested.
    NativeAdrenoMemory *descriptor() {return ready_?&mem_:nullptr;}
    uint64_t gpuVa() const {return ready_?gpuVa_:0;}
    unsigned bank() const {return bank_;}
    // Sole global address allocator for these arenas. All other owners share this instance.
    NativeAdrenoVm *globalVm(){return attached_ ? &vm_ : nullptr;}
    // Only after both GPU/GMU users are quiesced, mappings in peer domains have been removed and events drained.
    IOReturn releaseAfterDomainDrain();
private:
    NativeAdrenoVm vm_; NativeAdrenoMemory mem_;
    unsigned bits_=0,bank_=~0u; bool attached_=false,ready_=false;
    uint64_t gpuVa_=0,handle_=0;
};
// Kernel registry adapter. The caller holds its command gate through lookup and read;
// lookup must resolve a live generation with a retained SID0 domain and client ownership.
struct ContextStores {
    void *registry;
    bool (*lookup)(void *registry,uint64_t handle,Store **store,uint32_t *id);
    static bool readRetired(void *adapter,uint64_t handle,uint32_t *value);
    static bool getSlots(void *adapter,uint64_t handle,uint32_t *id,uint32_t *bank,
                         uint64_t *sop,uint64_t *eop);
};
}
