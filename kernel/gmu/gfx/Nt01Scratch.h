#pragma once
#include "Nt01GfxStore.h"
namespace nt01gfx {
class FourPagePool;
struct ScratchRequest { uint32_t version,kind,firmwareHandle,bytes,align,flags; };
struct ScratchReply { uint64_t gpuVa; uint32_t gmuVa,hostHandle; };
// The caller retains both domains, the GMU's normal VA reservation and a serialized gate.
class Scratch {
public:
    explicit Scratch(uint32_t kind=2):kind_(kind) {}
    Scratch(const Scratch&)=delete;
    Scratch& operator=(const Scratch&)=delete;
    // Call before release of GMU reset, with both masters quiesced. The GFX Store need only
    // be attached; creating the distinct 32KiB memstore is not a prerequisite.
    IOReturn prepareCold(Store &gfx,NativeAdrenoVm &gmu,uint32_t reservedGmuVa,
                         unsigned physicalBits);
    struct Walk { const ArmSmmu4KIo *io; const ArmSmmu4KLiveArena *arena;
                  const ArmSmmu4KContextConfig *config; unsigned bank; };
    // Two hardware-rooted walks while both masters are quiescent; evidence holds PA and descriptors.
    bool verifyLeaves(const Walk &gfx,const Walk &gmu,uint64_t evidence[6]);
    bool independentFrom(const Scratch& other) const;
    bool reply(const ScratchRequest&,ScratchReply&) const;
    // Call only after both domains are drained and firmware cannot still reference the buffer.
    IOReturn releaseAfterDomainDrain();
private:
    friend class FourPagePool;
    bool poolAddress(uint32_t flags,uint32_t firmwareHandle,ScratchReply&) const;
    const uint32_t kind_;
    NativeAdrenoMemory memory_;
    NativeAdrenoVm *gfx_=nullptr,*gmu_=nullptr;
    uint64_t verifiedPa_=0,gfxVa_=0,gfxHandle_=0,gmuHandle_=0;
    uint32_t gmuVa_=0;
    bool ready_=false,verified_=false;
};
}
