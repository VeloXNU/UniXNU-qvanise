#pragma once
#include <stdint.h>
namespace GmuHandshake {
struct PollResult {uint32_t count,last;bool reached;};
struct Result {uint32_t stage;PollResult firmware,hfi;};
// IO owns the resource leases until reset and DMA-quiescence are confirmed.
template<class IO>
PollResult waitFor(IO& io,bool hfi){
    PollResult result{};
    const auto start=io.ticks();
    const auto limit=io.hundredMilliseconds();
    for(;;){
        result.last=hfi?io.hfiStatus():io.fwResult();
        ++result.count;
        if(io.fatal())return result;
        const unsigned mask=hfi?1u:511u;
        const unsigned expected=hfi?1u:256u;
        if((result.last&mask)==expected){result.reached=true;return result;}
        if(io.ticks()-start>=limit)return result;
        io.pause();
    }
}
template<class IO>
Result start(IO& io){
    Result r{};
    if(!io.ownsAll() || io.reset()!=1 || (io.fwResult()&511) || (io.hfiStatus()&1) || io.fatal())return r;
    r.stage=1;io.record(r);io.releaseCm3();io.barrier();
    r.firmware=waitFor(io,false);r.stage=2;io.record(r);
    if(!r.firmware.reached)return r;
    io.requestHfi();io.barrier();
    r.hfi=waitFor(io,true);r.stage=3;io.record(r);
    return r;
}
}
