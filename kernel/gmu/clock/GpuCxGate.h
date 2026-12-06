#pragma once
#include <stdint.h>

// The caller holds the shared CX ACTIVE lease and the GPUCC resource owner's
// serialization. Bus addresses are limited to the control and cfg-status pair.
namespace Nt01GpuCx {
enum class Status : uint32_t { Ready, BadMode, WrongWait, Busy, TimedOut, InvalidLease, Release };
struct Lease {
    uint32_t original=0, cfg=0, applied=0, finalCfg=0, changes=0;
    bool acquired=false, requestedOn=false;
};
constexpr uint32_t collapse=1, hw=2, overrideState=4, retain=1u<<11;
constexpr uint32_t waitMask=15u<<12, expectedWait=8u<<12;
constexpr uint32_t up=1u<<16, down=1u<<15;

template<class Bus>
Status acquire(Bus &bus,Lease &lease) {
    if(lease.acquired || lease.requestedOn)return Status::InvalidLease;
    lease.original=bus.control();
    lease.cfg=bus.status();
    if(lease.original&(hw|overrideState))return Status::BadMode;
    const bool initialOn=(lease.original&collapse)==0;
    if((lease.cfg&(up|down))!=(initialOn?up:down))return Status::Busy;
    if ((lease.original&waitMask)!=expectedWait) {
        bus.update(waitMask,expectedWait);lease.changes|=4;
    }
    if(!initialOn){
        bus.update(collapse,0);lease.requestedOn=true;lease.changes|=1;
        bus.delay(1);
    }
    for(unsigned i=0;i<1500;i++){
        lease.finalCfg=bus.status();
        if((lease.finalCfg&(up|down))==up){
            if(!(bus.control()&retain)){bus.update(retain,retain);lease.changes|=2;}
            bus.delay(2);
            lease.applied=bus.control();
            if((lease.applied&(collapse|hw|overrideState|retain))!=retain)return Status::Busy;
            lease.acquired=true;
            return Status::Ready;
        }
        bus.delay(1);
    }
    return Status::TimedOut;
}

template<class Bus>
Status release(Bus &bus,Lease &lease) {
    if(!lease.acquired)return Status::InvalidLease;
    const uint32_t observed=bus.control();
    if((observed&(hw|overrideState|collapse|waitMask))!=expectedWait)return Status::BadMode;
    // Only undo the software power-on request if we issued it. Stock keeps
    // retention configured and delays 100us with no status-check-on-disable.
    if(lease.requestedOn){bus.update(collapse,collapse);bus.delay(100);}
    // This bounded handoff returns the two mutable configuration fields
    // we acquired to their incoming values, preserving other control bits.
    uint32_t restore=((lease.changes&4)?waitMask:0)|((lease.changes&2)?retain:0);
    if(restore)bus.update(restore,lease.original&restore);
    lease.finalCfg=bus.status();
    lease.acquired=false;lease.requestedOn=false;
    return Status::Release;
}
}

namespace Nt01GpuCx {
struct ClockLease { uint32_t before=0, during=0, after=0; bool changed=false; };
template<class Bus,class WhileOn>
bool clockCycle(Bus &b,ClockLease &c,WhileOn whileOn) {
    c.before=b.branch();
    if(!(c.before&1)){b.branchVote(true);c.changed=true;}
    bool running=false;
    for(unsigned i=0;i<200;i++){
        c.during=b.branch();
        if((c.during&1) && (!(c.during&(1u<<31)) || ((c.during>>28)&7)==2)){running=true;break;}
        b.delay(1);
    }
    if(running && !whileOn()){c.after=b.branch();return false;}
    if(c.changed){b.branchVote(false);b.delay(10);}
    c.after=b.branch();
    return running && ((c.after^c.before)&1)==0;
}
}
