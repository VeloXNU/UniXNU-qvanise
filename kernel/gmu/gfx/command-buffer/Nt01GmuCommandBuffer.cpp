#include "Nt01GmuCommandBuffer.h"
namespace nt01gfx {
namespace {
constexpr unsigned access=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
constexpr unsigned pageCount=8;
constexpr size_t byteCount=pageCount*4096;
#include "VerifyOwnedPage.inc"
}
IOReturn CommandBuffer::prepareCold(NativeAdrenoVm &vm,uint32_t va,unsigned bits){
    if(vm_ || vm.unusable() || (va&4095) || va<0x60000000u || va>0x80000000u-byteCount ||
       (bits!=32 && bits!=36))return kIOReturnBadArgument;
    vm_=&vm;va_=va;bits_=bits;
    auto r=pages_.allocate(byteCount,bits,false,byteCount);
    if(!r)r=pages_.publishForDevice(0,byteCount,true);
    if(!r)r=vm.map(&pages_,0,va,access,0,2,&handle_);
    uint64_t seenVa=0;size_t bytes=0;unsigned observedAccess=0;
    if(!r && (!handle_ || vm.describe(handle_,&seenVa,&bytes,&observedAccess) ||
              seenVa!=va || bytes!=byteCount || observedAccess!=access))r=kIOReturnNotReady;
    if(r){const auto cleanup=releaseAfterDomainDrain();return cleanup?cleanup:r;}
    return kIOReturnSuccess;
}
bool CommandBuffer::physicalPage(unsigned i,uint64_t &pa) const {
    const uint64_t offset=uint64_t(i)*4096;
    if(!pages_.spans())return false;
    for(size_t n=0;n<pages_.spanCount();n++){
        const auto &s=pages_.spans()[n];
        if((s.offset|s.physical|s.bytes)&4095u || s.offset>byteCount || s.bytes>byteCount-s.offset)return false;
        if(offset<s.offset || offset-s.offset>=s.bytes)continue;
        const uint64_t lim=(bits_>=32&&bits_<=48)?(UINT64_C(1)<<bits_):UINT64_C(0x100000000);
        if(s.physical>=lim || s.bytes>lim-s.physical)return false;
        pa=s.physical+(offset-s.offset);return true;
    }
    return false;
}
bool CommandBuffer::verifyPages(const Scratch::Walk &gmu,uint64_t out[18]){
    verified_=false;
    if(!out)return false;
    for(unsigned i=0;i<18;i++)out[i]=0;
    if(!vm_ || !handle_ || vm_->unusable() || pages_.quarantined() || gmu.bank!=2)return false;
    for(unsigned i=0;i<pageCount;i++){
        uint64_t root=0,leaf=0,pa=0;
        if(!physicalPage(i,pa))return false;
        for(unsigned j=0;j<i;j++)if(out[2+2*j]==pa)return false;
        const bool ok=verifyOwnedPage(gmu,false,uint64_t(va_)+i*4096u,pa,access,root,leaf);
        out[2+2*i]=pa;out[3+2*i]=leaf;
        if(!ok || (i && root!=out[1]))return false;
        out[1]=root;out[0]|=1u<<i;
    }
    verified_=true;return true;
}
bool CommandBuffer::reply(const ScratchRequest &r,ScratchReply &out)const{
    if(!verified_ || !vm_ || vm_->unusable() || pages_.quarantined() || r.version!=1 ||
       r.kind!=16 || r.firmwareHandle!=16 || r.bytes!=byteCount || r.align || r.flags!=0x178)
        return false;
    out={0,va_,r.firmwareHandle};return true;
}
IOReturn CommandBuffer::releaseAfterDomainDrain(){
    verified_=false;
    if((vm_ && vm_->unusable()) || pages_.quarantined())return kIOReturnNotReady;
    if(handle_){const auto r=vm_->unmap(handle_);if(r)return r;handle_=0;}
    if(pages_.backed()){const auto r=pages_.release();if(r)return r;}
    vm_=nullptr;va_=0;return kIOReturnSuccess;
}
}
