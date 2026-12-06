#include "FourPagePool.h"
namespace nt01gfx {
namespace {
bool admitted(const ScratchRequest&r){
    if(r.version!=1||r.bytes!=4096||r.align||!r.firmwareHandle)return false;
    switch(r.kind){
        case 0: // ordinary GENERIC; same original global-allocation branch
        case 2: // SCRATCH
        case 14: // PROFILE
            return r.flags==0x33f;
        case 15: // USER_PROFILE_IBS
            return r.flags==0x339;
        default:return false;
    }
}
}
PoolResult FourPagePool::take(Scratch *a,Scratch *b,Scratch *c,Scratch *d){
    if(count_ || quarantined_)return PoolResult::unavailable;
    Scratch *pages[]={a,b,c,d};
    for(unsigned i=0;i<4;i++){
        if(!pages[i])return PoolResult::unavailable;
        for(unsigned j=0;j<i;j++)
            if(!pages[i]->independentFrom(*pages[j]))return PoolResult::unavailable;
    }
    for(unsigned i=0;i<4;i++)slots_[i].page=pages[i];
    count_=4;return PoolResult::ready;
}
PoolResult FourPagePool::respond(const ScratchRequest &r,ScratchReply &out){
    if(quarantined_)return PoolResult::quarantined;
    if(count_!=4)return PoolResult::unavailable;
    for(unsigned i=0;i<count_;i++){
        const auto &s=slots_[i];
        if(!s.claimed || s.request.kind!=r.kind || s.request.firmwareHandle!=r.firmwareHandle)continue;
        if(!admitted(r))return PoolResult::changed;
        if(s.page->poolAddress(r.flags,r.firmwareHandle,out))return PoolResult::ready;
        quarantined_=true;return PoolResult::quarantined;
    }
    if(!admitted(r))return PoolResult::unsupported;
    for(unsigned i=0;i<count_;i++){
        auto &s=slots_[i];
        if(s.claimed)continue;
        const auto flags=s.page->kind_==15?0x339u:0x33fu;
        if(r.flags!=flags)continue;
        if(!s.page->poolAddress(r.flags,r.firmwareHandle,out)){
            quarantined_=true;return PoolResult::quarantined;
        }
        s.request=r;s.claimed=true;return PoolResult::ready;
    }
    return PoolResult::exhausted;
}
PoolResult FourPagePool::releaseAfterDomainDrain(){
    while(count_){
        auto &s=slots_[count_-1];
        if(s.page->releaseAfterDomainDrain()){quarantined_=true;return PoolResult::quarantined;}
        s={};--count_;
    }
    quarantined_=false;return PoolResult::ready;
}
}
