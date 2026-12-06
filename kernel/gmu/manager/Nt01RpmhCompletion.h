#pragma once
#include "Nt01RpmhTransactions.h"
namespace Nt01Rpmh {
struct RoutedCompletion { Completion event; Transport *owner; };
struct IRQOutcome {uint32_t unowned,unretired,normal,late;RoutedCompletion events[kActive];unsigned eventsCount;};
enum class AfterIRQ { HoldEmpty, HoldPending, Rearm };
inline AfterIRQ nextDispatch(uint32_t raw,uint32_t remaining,const IRQOutcome &outcome) {
    if (!raw) return AfterIRQ::HoldEmpty;
    if (remaining || outcome.unowned || outcome.unretired) return AfterIRQ::HoldPending;
    return AfterIRQ::Rearm;
}
inline bool canResume(bool serviceReady,unsigned softwareBusy,uint32_t hardwarePending) {
    return serviceReady && !softwareBusy && !hardwarePending;
}
// Invoke on the same serialization domain as submit and timeout. Pending is read
// inside that serialization, never queued as an old hardware slot bitmap.
inline IRQOutcome serviceStatus(uint32_t pending,Transactions &queue) {
    IRQOutcome r{};r.unowned=pending&~((1U<<kActive)-1U);
    for (unsigned i=0;i<kActive;++i) {
        const unsigned bit=1U<<i;
        if (!(pending&bit)) continue;
        Ticket t{};
        if (!queue.ticketForIRQ(i,t)) {r.unowned|=bit;continue;}
        Transport *transport=queue.ownerForIRQ(i);
        if (!transport || !transport->retirePending(i)) {r.unretired|=bit;continue;}
        Completion event{};
        const auto code=queue.completeAfterRetire(t,event);
        if (code==Status::Ok || code==Status::Late) {
            r.events[r.eventsCount++]={event,transport};
            if (code==Status::Late) ++r.late; else ++r.normal;
        } else {r.unretired|=bit;}
    }
    return r;
}
}
