#pragma once
#include <stdint.h>

namespace Nt01Arc {
enum class Rail : uint8_t { Mmcx, Mx, Cx };
enum class Supply : uint8_t {
    MmcxBoth, MmcxActive, MmcxSleep, MxBoth, MxActive, CxBoth, CxActive, CxForMmcx
};
struct Binding { Rail rail; uint8_t mask; };
constexpr Binding bindings[] = {{Rail::Mmcx,3},{Rail::Mmcx,1},{Rail::Mmcx,2},
    {Rail::Mx,3},{Rail::Mx,1},{Rail::Cx,3},{Rail::Cx,1},{Rail::Cx,3}};
struct Sets { uint8_t active, sleep; };
inline bool equal(Sets a, Sets b) { return a.active==b.active && a.sleep==b.sleep; }
enum class Result { Ok, UnknownOwner, BadInput, Busy, StaleLease, NoSlots, Rejected, MustReconcile };
enum class Outcome { Applied, DefinitelyUnchanged, Unknown };
struct Lease { uint32_t serial=0; uint8_t slot=0; };
struct Entry { uint64_t owner=0; uint32_t serial=0; Supply supply{}; uint8_t selector=0; };
struct Handoff { uint32_t tag; Sets inherited[3]; uint8_t maxSelector[3]; };

// One serialized owner for all active / sleep votes of a physical rail. The
// backend is the platform RPMh regulator, not a direct TCS writer. Its apply()
// returns DefinitelyUnchanged only after no submission or confirmed rollback.
// Apply() must not synchronously call back into Clients while lock is held.
template<class Lock, class Backend, unsigned Capacity=16>
class Clients {
    static_assert(Capacity>0 && Capacity<=255,"lease slot is uint8_t");
    struct Guard {
        Lock &l; explicit Guard(Lock &l): l(l) {l.lock();} ~Guard(){l.unlock();}
    };
    Lock &lock; Backend &backend;
    Handoff initial{};
    Entry entries[Capacity]{};
    Sets applied[3]{};
    uint32_t next=1;
    bool ready=false, uncertain=false;
    static unsigned ri(Rail rail) {return static_cast<unsigned>(rail);}
    Sets aggregate(Rail rail,unsigned skip,const Entry &replacement) const {
        Sets sum=initial.inherited[ri(rail)];
        for(unsigned i=0;i<Capacity;++i){
            const Entry &e=i==skip?replacement:entries[i];
            if(!e.serial)continue;
            Binding spec=bindings[static_cast<unsigned>(e.supply)];
            if(spec.rail!=rail)continue;
            if((spec.mask&1) && e.selector>sum.active)sum.active=e.selector;
            if((spec.mask&2) && e.selector>sum.sleep)sum.sleep=e.selector;
        }
        return sum;
    }
    Result change(unsigned slot,const Entry &replacement,Rail rail) {
        const unsigned r=ri(rail);
        Sets demand=aggregate(rail,slot,replacement);
        if(!equal(demand,applied[r])){
            Outcome rc=backend.apply(rail,applied[r],demand);
            if(rc==Outcome::Unknown){uncertain=true;return Result::MustReconcile;}
            if(rc==Outcome::DefinitelyUnchanged)return Result::Rejected;
            applied[r]=demand;
        }
        entries[slot]=replacement;
        return Result::Ok;
    }
public:
    Clients(Lock &l,Backend &b):lock(l),backend(b){}
    // The caller is the exclusive inherited RPMh owner. Its attest() must
    // verify both per-set inherited values and cached sleep/wake ownership.
    // A DT proxy request or successful CMD-DB lookup is not this handoff.
    Result readiness() {
        Guard guard(lock);
        if(uncertain)return Result::MustReconcile;
        return ready?Result::Ok:Result::UnknownOwner;
    }
    Result adopt(const Handoff &h) {
        Guard guard(lock);
        if(uncertain)return Result::MustReconcile;
        if(ready)return Result::Busy;
        if(!h.tag || !backend.attest(h))return Result::UnknownOwner;
        for(unsigned r=0;r<3;++r)
            if(!h.maxSelector[r]||h.inherited[r].active>h.maxSelector[r] ||
                h.inherited[r].sleep>h.maxSelector[r])return Result::BadInput;
        initial=h;
        for(unsigned r=0;r<3;++r)applied[r]=h.inherited[r];
        ready=true;return Result::Ok;
    }
    Result acquire(uint64_t owner,Supply supply,uint8_t selector,Lease &out) {
        Guard guard(lock);
        if(uncertain)return Result::MustReconcile;
        if(!ready)return Result::UnknownOwner;
        const unsigned n=static_cast<unsigned>(supply);
        if(out.serial || !next || !owner || n>=sizeof(bindings)/sizeof(*bindings))return Result::BadInput;
        Rail rail=bindings[n].rail;
        if(!selector || selector>initial.maxSelector[ri(rail)])return Result::BadInput;
        unsigned slot=0;while(slot<Capacity && entries[slot].serial)++slot;
        if(slot==Capacity)return Result::NoSlots;
        const Entry e={owner,next,supply,selector};
        Result res=change(slot,e,rail);
        if(res==Result::Ok){out.serial=next++;out.slot=static_cast<uint8_t>(slot);}
        return res;
    }
    Result release(uint64_t owner,Lease &token) {
        Guard guard(lock);
        if(uncertain)return Result::MustReconcile;
        if(!ready)return Result::UnknownOwner;
        if(!token.serial || token.slot>=Capacity)return Result::StaleLease;
        Entry current=entries[token.slot];
        if(current.serial!=token.serial || current.owner!=owner)return Result::StaleLease;
        Result res=change(token.slot,Entry{},bindings[static_cast<unsigned>(current.supply)].rail);
        if(res==Result::Ok)token={};
        return res;
    }
};
}
