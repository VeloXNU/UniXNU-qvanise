#pragma once
#include "../Nt01Scratch.h"
namespace nt01gfx {
class CommandBuffer {
public:
    CommandBuffer()=default;
    CommandBuffer(const CommandBuffer&)=delete;
    CommandBuffer& operator=(const CommandBuffer&)=delete;
    IOReturn prepareCold(NativeAdrenoVm&,uint32_t reservedGmuVa,unsigned physicalBits);
    bool verifyPages(const Scratch::Walk&,uint64_t proof[18]);
    bool reply(const ScratchRequest&,ScratchReply&) const;
    IOReturn releaseAfterDomainDrain();
private:
    bool physicalPage(unsigned page,uint64_t &pa) const;
    NativeAdrenoMemory pages_;
    NativeAdrenoVm *vm_=nullptr;
    uint64_t handle_=0;
    uint32_t va_=0;
    unsigned bits_=0;
    bool verified_=false;
};
}
