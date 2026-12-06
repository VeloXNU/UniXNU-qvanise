#include "Nt01AcvVote.h"
namespace {
constexpr uint32_t bcmAddr[]={0x50000,0x50008,0x50004,0x50068};
struct ScopeOp final : public Nt01Rpmh::Transport {
    ColdBus bus{};
    Nt01Vrm::State read{};
    Nt01Acv::Tx write{};
    Nt01Rpmh::Ticket ticket{};
    uint32_t address=0,word=0,rawStatus=0;
    volatile uint32_t done=0;
    bool writing=false;
    bool ready() const override{return bus.base&&!read.touched&&!write.touched;}
    unsigned activeMask() const override{return 1;}
    Nt01Rpmh::Issued issue(unsigned slot,const Nt01Rpmh::Command *cmd,size_t n) override{
        if(slot||n!=1||!cmd||cmd->address!=address||cmd->value!=word)return Nt01Rpmh::Issued::DefinitelyNotTriggered;
        Nt01Vrm::Result result=Nt01Vrm::Result::Refused;
        if(writing && address==Nt01Acv::addr && cmd->operation==Nt01Rpmh::Operation::Write)
            result=Nt01Acv::issue(bus,write,word);
        else if(!writing && !word && cmd->operation==Nt01Rpmh::Operation::Read &&
                (address==bcmAddr[0]||address==bcmAddr[1]||address==bcmAddr[2]||address==bcmAddr[3]))
            result=Nt01Vrm::issueRead(bus,read,address);
        if(result==Nt01Vrm::Result::Triggered)return Nt01Rpmh::Issued::Yes;
        if(result==Nt01Vrm::Result::Quarantined)return Nt01Rpmh::Issued::Indeterminate;
        return Nt01Rpmh::Issued::DefinitelyNotTriggered;
    }
    bool retirePending(unsigned slot) override{
        if(slot)return false;rawStatus=bus.read(Nt01Acv::CmdStatus);
        return writing?Nt01Acv::retire(bus,write):Nt01Vrm::retire(bus,read);
    }
    void didComplete(const Nt01Rpmh::Completion &e) override{
        if(e.client==Nt01Rpmh::Client::Gpu && e.ticket.serial==ticket.serial && e.ticket.slot==ticket.slot)
            __atomic_store_n(&done,e.status==Nt01Rpmh::Status::Ok?1u:2u,__ATOMIC_RELEASE);
    }
};
__attribute__((require_constant_initialization)) ScopeOp ops[14]{};
static uint32_t diag[16]{};
static unsigned opCount=0;static Nt01RpmhController *scopeOwner=nullptr;
static bool held=false,changed=false;
enum ScopeArbitration : unsigned { ScopeBusy, ScopeParked, ScopeBorrowed };
static unsigned scopeArbitration=ScopeBusy,scopeFailedExit=0;
}
bool Nt01RpmhController::bcmStep(uint32_t addr,bool writing,uint32_t &value){
    if(opCount>=14||!bridge.gate||!lock)return false;
    const unsigned i=opCount++;auto &op=ops[i];diag[3]=i;
    IOLockLock(bridge.gate);IOLockLock(lock);
    auto &previous=coldProbes[2];
    auto *expected=i?static_cast<Nt01Rpmh::Transport*>(&ops[i-1]):static_cast<Nt01Rpmh::Transport*>(&previous);
    bool ok=available&&opened&&bridge.manager==this&&bridge.attached&&
        __atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE)==Armed&&transport==expected&&previous.hw.retired&&
        (previous.requester==Nt01Rpmh::Client::Gpu||previous.requester==Nt01Rpmh::Client::Display)&&previous.mapping&&previous.bus.base&&!transactions.busyMask()&&!op.bus.base;
    if(!ok){IOLockUnlock(lock);IOLockUnlock(bridge.gate);diag[14]=1;return false;}
    op.bus.base=previous.bus.base;op.address=addr;op.word=writing?value:0;op.writing=writing;
    transport=&op;Nt01Rpmh::Command cmd{addr,op.word,writing?Nt01Rpmh::Operation::Write:Nt01Rpmh::Operation::Read};
    auto rc=transactions.submit(transport,Nt01Rpmh::Client::Gpu,&cmd,1,op.ticket);
    IOLockUnlock(lock);IOLockUnlock(bridge.gate);
    if(writing&&op.write.triggered)++diag[11];
    if(rc!=Nt01Rpmh::Status::Ok){diag[14]=2;diag[15]=static_cast<uint32_t>(rc);return false;}
    for(unsigned t=0;t<250&&!__atomic_load_n(&op.done,__ATOMIC_ACQUIRE);++t)IOSleep(1);
    IOLockLock(bridge.gate);IOLockLock(lock);
    ok=__atomic_load_n(&op.done,__ATOMIC_ACQUIRE)==1&&transport==&op&&!transactions.busyMask()&&
         (writing?op.write.retired:op.read.consumed)&&(op.rawStatus&0x10100)==0x10100;
    if(!ok&&transport==&op&&!op.done)transactions.timeout(op.ticket);
    IOLockUnlock(lock);IOLockUnlock(bridge.gate);
    diag[12]=op.rawStatus;if(!ok){diag[14]=3;return false;}
    if(!writing)value=op.read.response;
    diag[2]|=1u<<i;return true;
}
bool Nt01RpmhController::enterBcmLease(){
    if(diag[0])return false;
    diag[0]=0x41435631;diag[1]=1;uint32_t rows[16]{};
    nt01_gmu_bcm_parameters(rows);
    if(!Nt01Ddr::topology(rows)||!rscLegacyConsumersOff())return false;
    for(unsigned n=0;n<8;++n){uint32_t v=0;
        if(!bcmStep(bcmAddr[n%4],false,v))return false;
        if(n<4)diag[4+n]=v;else if(v!=diag[n])return false;
    }
    diag[1]=2;
    if((diag[4]&0x3fff)<Nt01Ddr::peakVote || !(diag[5]&1) ||
       (diag[6]&0x3fff)<Nt01Ddr::peakVote || !(diag[4]&(1u<<29)) ||
       !(diag[5]&(1u<<29)) || !(diag[6]&(1u<<29)) ||
       (diag[7]!=Nt01Acv::inherited && diag[7]!=Nt01Acv::covered))return false;
    changed=diag[7]==Nt01Acv::inherited;uint32_t v=Nt01Acv::covered|0x40000000u;
    if(changed&&!bcmStep(Nt01Acv::addr,true,v))return false;
    diag[1]=3;v=0;if(!bcmStep(Nt01Acv::addr,false,v))return false;diag[8]=v;
    if(v!=Nt01Acv::covered)return false;
    held=true;diag[1]=4;return true;
}
bool Nt01RpmhController::leaveBcmLease(){
    if(!held)return false;held=false;diag[13]=1;uint32_t v=0;diag[1]=5;
    if(!bcmStep(Nt01Acv::addr,false,v))return false;diag[9]=v;
    if(v!=Nt01Acv::covered)return false;
    v=Nt01Acv::inherited|0x40000000u;
    if(changed&&!bcmStep(Nt01Acv::addr,true,v))return false;
    diag[1]=6;v=0;if(!bcmStep(Nt01Acv::addr,false,v))return false;diag[10]=v;
    if(v!=diag[7])return false;
    IOLockLock(bridge.gate);IOLockLock(lock);
    bool ok=transport==&ops[opCount-1]&&!transactions.busyMask();
    if(ok)transport=&coldProbes[2];
    IOLockUnlock(lock);IOLockUnlock(bridge.gate);
    if(ok)diag[1]=7;
    return ok;
}
extern "C" bool nt01_enter_gpu_ddr(){
    auto mgr=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    if(!mgr)return false;
    // Keep an ordinary reference across the callback or until this boot's
    // quarantined transport can no longer receive a completion.
    Nt01RpmhController *expected=nullptr;
    if(!__atomic_compare_exchange_n(&scopeOwner,&expected,mgr,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){mgr->release();return false;}
    const bool success=mgr->enterBcmLease();
    if(success)__atomic_store_n(&scopeArbitration,ScopeParked,__ATOMIC_RELEASE);
    else __atomic_store_n(&scopeFailedExit,1u,__ATOMIC_RELEASE);
    return success;
}
extern "C" bool nt01_leave_gpu_ddr(){
    auto mgr=__atomic_load_n(&scopeOwner,__ATOMIC_ACQUIRE);
    if(!mgr)return false;
    // The Wi-Fi client can use the completed ACTIVE0 transaction between
    // enter and leave. Retake the slot before beginning GPU rollback.
    for(unsigned attempt=0;;++attempt){
        unsigned parked=ScopeParked;
        if(__atomic_compare_exchange_n(&scopeArbitration,&parked,ScopeBusy,
                false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))break;
        if(parked!=ScopeBorrowed || attempt==1500)return false;
        IOSleep(1);
    }
    if(!mgr->leaveBcmLease()){
        __atomic_store_n(&scopeFailedExit,2u,__ATOMIC_RELEASE);
        return false;
    }
    __atomic_store_n(&scopeOwner,static_cast<Nt01RpmhController*>(nullptr),__ATOMIC_RELEASE);mgr->release();return true;
}
extern "C" void nt01_bcm_boot_votes(uint32_t *out){memcpy(out,diag,sizeof(diag));}
