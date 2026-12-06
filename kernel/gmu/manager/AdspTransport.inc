// Managed ADSP proxy rail votes use the already armed ACTIVE0 completion route.
// Both commands trigger together and release the slot only after restoring its image.
namespace {
struct AdspProxyVote final : Nt01Rpmh::Transport {
    ColdBus bus{};
    Nt01Rpmh::Command rails[2]{};
    Nt01Rpmh::Ticket ticket{};
    uint32_t saved[7]{}, status[2]{}, done=0;
    bool triggered=false;
    static constexpr unsigned offsets[7]={0x34,0x38,0x3c,0x4c,0x50,0x54,0x20};
    uint32_t read(unsigned offset) { return bus.read(static_cast<Nt01Vrm::Reg>(offset)); }
    bool set(unsigned offset,uint32_t value) { return Nt01Vrm::set(bus,static_cast<Nt01Vrm::Reg>(offset),value); }
    bool ready() const override { return bus.base && !triggered; }
    unsigned activeMask() const override { return 1; }
    bool restore() {
        if (!set(Nt01Vrm::Control,0) || !set(Nt01Vrm::CmdEnable,0)) return false;
        for (unsigned i=0;i<7;++i) if (!set(offsets[i],saved[i])) return false;
        return true;
    }
    Nt01Rpmh::Issued issue(unsigned slot,const Nt01Rpmh::Command *cmd,size_t n) override {
        using namespace Nt01Vrm;
        using Nt01Rpmh::Issued;
        if (slot || n!=2 || !cmd || read(IrqEnable)!=1 || read(IrqStatus) ||
            read(Status)!=1 || read(CmdEnable) || read(Control)) return Issued::DefinitelyNotTriggered;
        for (unsigned i=0;i<2;++i)
            if (cmd[i].operation!=Nt01Rpmh::Operation::Write || cmd[i].address!=rails[i].address ||
                cmd[i].value!=rails[i].value) return Issued::DefinitelyNotTriggered;
        for (unsigned i=0;i<7;++i) saved[i]=read(offsets[i]);
        uint32_t image[]={0x10108,cmd[0].address,cmd[0].value,0x10108,cmd[1].address,cmd[1].value,saved[6]|3};
        for (unsigned i=0;i<7;++i) if (!set(offsets[i],image[i]))
            return restore()?Issued::DefinitelyNotTriggered:Issued::Indeterminate;
        if (!set(CmdEnable,3) || !set(Control,Amc))
            return restore()?Issued::DefinitelyNotTriggered:Issued::Indeterminate;
        triggered=true;
        bus.write(Control,Amc|Trigger);
        return Issued::Yes;
    }
    bool retirePending(unsigned slot) override {
        using namespace Nt01Vrm;
        if (slot || !triggered || !(read(IrqStatus)&1) || read(Status)!=1 || read(CmdEnable)!=3 ||
            read(0x20)!=(saved[6]|3)) return false;
        for (unsigned i=0;i<2;++i) {
            unsigned base=0x34+i*24;
            if (read(base)!=0x10108 || read(base+4)!=rails[i].address || read(base+8)!=rails[i].value) return false;
            status[i]=read(base+12);
        }
        if (!set(Control,read(Control)&~Trigger) || !restore()) return false;
        bus.write(IrqClear,1);
        return !(read(IrqStatus)&1);
    }
    void didComplete(const Nt01Rpmh::Completion &e) override {
        if (e.client!=Nt01Rpmh::Client::Adsp || e.ticket.serial!=ticket.serial || e.ticket.slot!=0) return;
        bool ok=e.status==Nt01Rpmh::Status::Ok && (status[0]&0x10100)==0x10100 && (status[1]&0x10100)==0x10100;
        __atomic_store_n(&done,ok?1U:2U,__ATOMIC_RELEASE);
    }
};
// Startup and release have separate lifetime-stable callback contexts.
AdspProxyVote adspVotes[2];
}
int Nt01RpmhController::adspProxyVote(unsigned a,unsigned x,unsigned b,unsigned y) {
    if ((a>>16)!=3 || (b>>16)!=3 || a==b || ((a|b)&3) || x>=32 || y>=32 || ((!x)!=(!y))) return -22;
    if (!bridge.gate || !lock) return -11;
    auto &op=adspVotes[x?0:1];
    IOLockLock(bridge.gate);
    IOLockLock(lock);
    int rc=-11;
    // The last cold GPU rail must already have retired. Never change the GPU's
    // selected backend. Transactions keeps the ADSP ticket's owner separately.
    if (available && opened && bridge.manager==this && bridge.attached &&
        __atomic_load_n(&bridge.mode,__ATOMIC_ACQUIRE)==Armed && transport==&coldProbes[2] &&
        __atomic_load_n(coldProbes[2].record+4,__ATOMIC_ACQUIRE)==CxDone && !transactions.busyMask()) {
        auto nub=getProvider();
        auto mem=nub && nub->isOpen(this)?nub->getDeviceMemoryWithIndex(0):nullptr;
        auto sub=mem?IOSubMemoryDescriptor::withSubRange(mem,0xd00,0x60,static_cast<IOOptionBits>(kIODirectionInOut)|kIOMemoryThreadSafe):nullptr;
        auto map=sub?sub->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if (sub) sub->release();
        rc=-5;
        if (map && map->getPhysicalAddress()==0x17a20d00 && map->getLength()==0x60 && map->getVirtualAddress() && !op.bus.base) {
            op.bus.base=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
            op.rails[0]={a,x}; op.rails[1]={b,y};
            auto issued=transactions.submit(&op,Nt01Rpmh::Client::Adsp,op.rails,2,op.ticket);
            if (issued==Nt01Rpmh::Status::Ok || issued==Nt01Rpmh::Status::Uncertain) {
                // Keep the mapping through any late completion for this boot.
                map=nullptr;
                rc=issued==Nt01Rpmh::Status::Ok?0:-5;
            } else op.bus.base=nullptr;
        }
        if (map) map->release();
    }
    IOLockUnlock(lock);
    IOLockUnlock(bridge.gate);
    if (rc) return rc;
    for (unsigned i=0;i<250;++i) {
        unsigned done=__atomic_load_n(&op.done,__ATOMIC_ACQUIRE);
        if (done) return done==1?0:-5;
        IOSleep(1);
    }
    timeout(op.ticket);
    return -60;
}
extern "C" int nt01_adsp_proxy_vote(unsigned a,unsigned x,unsigned b,unsigned y) {
    auto mgr=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    if (!mgr) return -11;
    int rc=mgr->adspProxyVote(a,x,b,y);
    mgr->release();
    return rc;
}
