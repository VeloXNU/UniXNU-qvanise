#pragma once
#include <stdint.h>

namespace Nt01Ddr {
// Order by VCD. The two SH commands must stay in the same submission.
enum Resource : unsigned { MC0, SH1, SH0, ACV, Count };
struct Demand { uint16_t x, y; };
struct Aggregate { Demand row[Count]; };
struct Command { uint32_t address, data; bool wait; };
struct Batch { Command row[Count]; };
constexpr uint32_t peakKBps = 2136718;
constexpr uint16_t peakVote = (uint64_t(peakKBps) * 4 * 1000) / 4200000;
static_assert(peakVote == 2034, "stock peak-only GPU DDR request");
inline bool topology(const uint32_t *p) {
    // nt01_gmu_bcm_parameters returns SH1, SH0, ACV, MC0 in command-db order.
    constexpr uint32_t board[] = {0x50008,4200000,64,1, 0x50004,4200000,64,1,
                                  0x50068,1,0,12, 0x50000,4200000,16,0};
    if (!p) return false;
    for (unsigned i=0;i<16;++i) if(p[i]!=board[i]) return false;
    return true;
}
inline bool valid(const Aggregate &base) {
    for (unsigned i=0;i<Count;++i)
        if (base.row[i].x>0x3fff || base.row[i].y>0x3fff) return false;
    // MC0 and SH0 always carry the HLOS keepalive in the active set.
    if (!(base.row[MC0].x|base.row[MC0].y) || !(base.row[SH0].x|base.row[SH0].y)) return false;
    return base.row[SH1].x==0 && base.row[ACV].x==0;
}
inline Batch encode(const Aggregate &base, bool gpu) {
    constexpr uint32_t addr[]={0x50000,0x50008,0x50004,0x50068};
    Batch batch{};
    for (unsigned i=0;i<Count;++i) {
        uint32_t x=base.row[i].x, y=base.row[i].y;
        if (gpu) {
            if (i==SH1||i==ACV) y|=1;
            else if (y<peakVote) y=peakVote;
        }
        bool commit=i!=SH1;
        batch.row[i]={addr[i],(uint32_t(commit)<<30)|(uint32_t((x|y)!=0)<<29)|(x<<14)|y,commit};
    }
    return batch;
}
enum class Phase { Idle, Acquiring, Held, Releasing, Uncertain };
enum class Submit { NotSent, Queued, Uncertain };
enum class Decision { Refused, Busy, Queued, Uncertain };
class Lease {
    Phase phase_=Phase::Idle;
    uint64_t generation_=0;
public:
    Phase phase() const { return phase_; }
    // Calls run on the ICC owner's serialized loop. owner.snapshot() must
    // return this boot's authoritative aggregate EXCLUDING this client,
    // refreshed under the same controller serialization as owner.submit().
    // No implementation may substitute bootloader defaults or the TCS staging area.
    template<class Owner> Decision change(Owner &owner, const uint32_t *db, bool acquire) {
        const Phase initial=acquire ? Phase::Idle : Phase::Held;
        if (phase_!=initial || generation_==UINT64_MAX) return Decision::Busy;
        Aggregate base{};
        if (!topology(db) || !owner.snapshot(base) || !valid(base)) return Decision::Refused;
        const Batch batch=encode(base,acquire);
        phase_=acquire ? Phase::Acquiring : Phase::Releasing;
        Submit status=owner.submit(batch,++generation_);
        if(status==Submit::Queued) return Decision::Queued;
        if(status==Submit::NotSent){phase_=initial;return Decision::Refused;}
        phase_=Phase::Uncertain;return Decision::Uncertain;
    }
    bool complete(uint64_t serial,bool allCommitted) {
        if (serial!=generation_ || (phase_!=Phase::Acquiring && phase_!=Phase::Releasing)) return false;
        if(!allCommitted) {phase_=Phase::Uncertain;return false;}
        phase_=phase_==Phase::Acquiring ? Phase::Held : Phase::Idle;
        return true;
    }
    Lease()=default;
    Lease(const Lease&)=delete;
    Lease& operator=(const Lease&)=delete;
};
}
