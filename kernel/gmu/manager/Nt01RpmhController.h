#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include "Nt01RpmhCompletion.h"

// A kernel client holds a normal IOService reference while calling these methods.
// Completion collection runs in deferred context, never in a primary IRQ handler.
class Nt01RpmhController : public IOService {
    OSDeclareDefaultStructors(Nt01RpmhController)
    IOLock *lock;
    Nt01Rpmh::Transactions transactions;
    Nt01Rpmh::Transport *transport;
    bool opened;
    bool available;
public:
    IOService *probe(IOService *,SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    virtual Nt01Rpmh::Status submit(Nt01Rpmh::Client,const Nt01Rpmh::Command *,size_t,Nt01Rpmh::Ticket &);
    virtual Nt01Rpmh::Status timeout(Nt01Rpmh::Ticket);
    virtual Nt01Rpmh::Status collect(Nt01Rpmh::Transport *,unsigned,Nt01Rpmh::Completion &);
    int qualifyWifiRails(const uint32_t *, int (*)());
    int camRpmhXfer(uint32_t, bool, uint32_t &);
    void snapshot(uint32_t *);
    uint32_t readActive(uint32_t *);
    void installCompletion(const uint32_t *,volatile uint32_t *);
    virtual bool resumeCompletionIRQ();
    void stopCompletionIRQ();
    bool bcmStep(uint32_t,bool,uint32_t &);
    int adspProxyVote(unsigned,unsigned,unsigned,unsigned);
    bool enterBcmLease();
    bool leaveBcmLease();
    void coldCxVote(unsigned,const uint32_t *,volatile uint32_t *,Nt01Rpmh::Client);
    void readDsiEnable(const uint32_t *,const uint32_t *,volatile uint32_t *);
    Nt01Rpmh::IRQOutcome inspectPending(const volatile uint32_t *,uint32_t &,uint32_t &);
};
