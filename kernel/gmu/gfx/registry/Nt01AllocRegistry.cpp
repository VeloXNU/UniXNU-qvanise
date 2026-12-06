#include "Nt01AllocRegistry.h"
namespace nt01alloc {
namespace {
bool sameShape(const Request&a,const Request&b){
    return a.version==b.version && a.bytes==b.bytes && a.align==b.align && a.flags==b.flags;
}
bool appropriate(const Request&r,const Addresses&a){
    // A firmware owner is allowed to expose only the requested address spaces.
    return a.hostHandle==r.firmwareHandle && bool(a.gpu)==bool((r.flags&1)||r.kind==23) &&
           bool(a.gmu)==bool(r.flags&8);
}
}
Status Registry::lookup(const Request&r,Addresses&out){
    if(quarantined_)return Status::quarantined;
    if(r.version!=1 || r.kind>=26)return Status::unsupported;
    for(size_t i=0;i<count_;i++){
        const Entry &e=entries_[i];
        if(e.request.kind!=r.kind || e.request.firmwareHandle!=r.firmwareHandle)continue;
        if(!sameShape(r,e.request))return Status::changed;
        Addresses a{};
        if(!e.lease.inspect(e.lease.owner,r,a) || a.gpu!=e.addresses.gpu ||
           a.gmu!=e.addresses.gmu || a.hostHandle!=e.addresses.hostHandle){
            quarantined_=true;return Status::quarantined;
        }
        out=a;return Status::ready;
    }
    return Status::unseen;
}
Status Registry::adopt(const Request&r,const Lease&l){
    Addresses a{};const auto found=lookup(r,a);
    if(found!=Status::unseen)return found==Status::ready?Status::busy:found;
    if(!entries_ || count_>=capacity_)return Status::full;
    if(!l.owner||!l.inspect||!l.releaseAfterDomainDrain)return Status::unsupported;
    for(size_t i=0;i<count_;i++)if(entries_[i].lease.owner==l.owner)return Status::busy;
    if(!l.inspect(l.owner,r,a)||!appropriate(r,a))return Status::unsupported;
    // These two ordinary resources have independent ownership even when their shapes match.
    if(r.kind==2 || r.kind==14){
        for(size_t i=0;i<count_;i++) {
            const Entry &e=entries_[i];
            if((e.request.kind==2 || e.request.kind==14) &&
               (a.gpu==e.addresses.gpu || a.gmu==e.addresses.gmu))return Status::busy;
        }
    }
    entries_[count_++]={r,a,l};return Status::ready;
}
Status Registry::resetAfterQuiescence(){
    if(quarantined_)return Status::quarantined;
    for(size_t i=0;i<count_;i++)if((entries_[i].request.flags&0x200)&&
        !entries_[i].lease.clearHostInitAfterQuiescence)return Status::unsupported;
    for(size_t i=0;i<count_;i++){
        auto &e=entries_[i];
        if((e.request.flags&0x200)&&!e.lease.clearHostInitAfterQuiescence(e.lease.owner)){
            quarantined_=true;return Status::quarantined;
        }
    }
    return Status::ready;
}
Status Registry::releaseAfterDomainDrain(){
    while(count_){
        auto &e=entries_[count_-1];
        if(!e.lease.releaseAfterDomainDrain(e.lease.owner)){
            quarantined_=true;return Status::quarantined;
        }
        e={};--count_;
    }
    quarantined_=false;
    return Status::ready;
}
}
