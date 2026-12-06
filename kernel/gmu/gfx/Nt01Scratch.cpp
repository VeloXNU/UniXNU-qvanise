#include "Nt01Scratch.h"
namespace nt01gfx {
namespace {
constexpr unsigned perms=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
unsigned gfxPermissions(uint32_t kind){return kind==15 ? unsigned(ArmSmmu4KRead) : perms;}
bool describes(NativeAdrenoVm &vm,uint64_t handle,uint64_t expectedVa,unsigned expectedAccess) {
    uint64_t va=0;size_t bytes=0;unsigned access=0;
    return handle && !vm.describe(handle,&va,&bytes,&access) &&
           va==expectedVa && bytes==4096 && access==expectedAccess;
}
}
IOReturn Scratch::prepareCold(Store &owner,NativeAdrenoVm &gmu,uint32_t va,unsigned bits) {
    auto *gfx=owner.globalVm();
    if((kind_!=2 && kind_!=14 && kind_!=15) || gfx_ || !gfx || gfx==&gmu || gfx->unusable() || gmu.unusable() ||
       va<0x60000000u || va>=0x80000000u || (va&4095) || bits<32 || bits>48)
        return kIOReturnBadArgument;
    gfx_=gfx;gmu_=&gmu;gmuVa_=va;
    auto r=gfx->findAddress(1,4096,4096,&gfxVa_);
    if(!r && (!gfxVa_ || (gfxVa_&4095)))r=kIOReturnBadArgument;
    if(!r)r=memory_.allocate(4096,bits,false,4096);
    if(!r)r=memory_.publishForDevice(0,4096,true);
    if(!r)r=gfx->map(&memory_,1,gfxVa_,gfxPermissions(kind_),0,2,&gfxHandle_);
    if(!r)r=gmu.map(&memory_,0,va,perms,0,2,&gmuHandle_);
    if(!r && (!describes(*gfx,gfxHandle_,gfxVa_,gfxPermissions(kind_)) || !describes(gmu,gmuHandle_,va,perms)))
        r=kIOReturnNotReady;
    if(r){
        const auto cleanup=releaseAfterDomainDrain();
        return cleanup ? cleanup : r;
    }
    ready_=true;
    return kIOReturnSuccess;
}
namespace {
bool walkScratch(const Scratch::Walk &w,bool upper,uint64_t va,uint64_t pa,unsigned permissions,uint64_t &root,uint64_t &leaf) {
    if(!w.io || !w.arena || !w.config || w.arena->upper_region!=unsigned(upper) ||
       !w.arena->pages || !w.arena->pages->find || !w.io->read64) return false;
    const auto *meta=upper?w.config->upper_tables:w.config->lower_tables;
    if(!meta || meta->start_level>3 || w.arena->config.table_physical!=meta->root_physical)return false;
    ArmSmmu4KProgramResult pre{},post{};
    if(ArmSmmu4KObserveOwnedContext(w.io,w.bank,w.config,&pre)!=ArmSmmu4KSuccess || !pre.enabled)return false;
    const size_t ttbr=pre.context_offset+(upper?0x28:0x20);
    const uint64_t mask=UINT64_C(0x0000fffffffff000);
    uint64_t entry=0;
    if(w.io->read64(w.io->cookie,ttbr,&entry))return false;
    root=entry&mask;
    if(root!=meta->root_physical)return false;
    uint64_t table=root;
    for(unsigned level=meta->start_level;level<=3;level++){
        auto page=w.arena->pages->find(w.arena->pages->cookie,table);
        if(!page)return false;
        const unsigned shift=12+9*(3-level);
        const uint64_t relative=va & ((UINT64_C(1)<<w.arena->config.input_bits)-1);
        entry=page[(relative>>shift)&511u];
        if(level==3){leaf=entry;break;}
        if((entry&~mask)!=3)return false;
        table=entry&mask;
    }
    const uint64_t accessBits=(permissions&ArmSmmu4KPrivileged?0u:0x40u) |
                              (permissions&ArmSmmu4KWrite?0u:0x80u);
    const uint64_t expected=pa|(UINT64_C(3)<<53)|0xe03u|accessBits;
    return leaf==expected && ArmSmmu4KObserveOwnedContext(w.io,w.bank,w.config,&post)==ArmSmmu4KSuccess &&
           post.enabled && pre.context_offset==post.context_offset;
}
}
bool Scratch::verifyLeaves(const Walk &gfx,const Walk &gmu,uint64_t e[6]){
    verified_=false;
    if(!ready_ || !e || gfx.bank>1 || gmu.bank!=2 || memory_.spanCount()!=1 || !memory_.spans())return false;
    const auto &s=memory_.spans()[0];if(s.offset || s.bytes!=4096 || (s.physical&4095))return false;
    e[0]=s.physical;e[1]=0;e[2]=0;e[3]=0;e[4]=0;e[5]=0;
    const bool gx=walkScratch(gfx,true,gfxVa_,s.physical,gfxPermissions(kind_),e[1],e[2]);
    const bool gu=walkScratch(gmu,false,gmuVa_,s.physical,perms,e[3],e[4]);
    e[5]=unsigned(gx)|(unsigned(gu)<<1);
    verified_=gx && gu && e[1]!=e[3];
    if(verified_)verifiedPa_=s.physical;
    return verified_;
}
bool Scratch::independentFrom(const Scratch& other) const {
    return this!=&other && ready_ && verified_ && other.ready_ && other.verified_ &&
           gfx_==other.gfx_ && gmu_==other.gmu_ &&
           verifiedPa_!=other.verifiedPa_ && gfxVa_!=other.gfxVa_ && gmuVa_!=other.gmuVa_;
}
bool Scratch::poolAddress(uint32_t flags,uint32_t handle,ScratchReply &out) const{
    if(!ready_ || !verified_ || !gfx_ || !gmu_ || gfx_->unusable() || gmu_->unusable() ||
       memory_.quarantined() || flags!=(kind_==15?0x339u:0x33fu))return false;
    out={gfxVa_ & ((UINT64_C(1)<<49)-1),gmuVa_,handle};return true;
}
bool Scratch::reply(const ScratchRequest &req,ScratchReply &out) const {
    if(!ready_ || !verified_ || gfx_->unusable() || gmu_->unusable() || memory_.quarantined() ||
       req.version!=1 || req.kind!=kind_ || req.firmwareHandle!=kind_ || req.bytes!=4096 ||
       req.align || req.flags!=(kind_==15?0x339u:0x33fu))return false;
    out={gfxVa_ & ((UINT64_C(1)<<49)-1),gmuVa_,req.firmwareHandle};
    return true;
}
IOReturn Scratch::releaseAfterDomainDrain() {
    ready_=false;verified_=false;
    if((gfx_ && gfx_->unusable()) || (gmu_ && gmu_->unusable()) || memory_.quarantined())
        return kIOReturnNotReady;
    if(gmuHandle_){auto r=gmu_->unmap(gmuHandle_);if(r)return r;gmuHandle_=0;}
    if(gfxHandle_){auto r=gfx_->unmap(gfxHandle_);if(r)return r;gfxHandle_=0;}
    if(memory_.backed()){auto r=memory_.release();if(r)return r;}
    gfx_=nullptr;gmu_=nullptr;gfxVa_=0;gmuVa_=0;return kIOReturnSuccess;
}
}
