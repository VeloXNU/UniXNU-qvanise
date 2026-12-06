namespace {
struct GpuGateBus {
    volatile uint32_t *gate,*clk;
    uint32_t load(volatile uint32_t *address){
        uint32_t value=*address;__asm__ volatile("dmb oshld" ::: "memory");return value;
    }
    void modify(volatile uint32_t *p,uint32_t mask,uint32_t bits){
        uint32_t v=load(p);*p=(v&~mask)|(bits&mask);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    uint32_t control(){return load(gate);}
    uint32_t status(){return load(gate+1);}
    uint32_t branch(){return load(clk);}
    void branchVote(bool on){modify(clk,1,on?1:0);}
    void update(uint32_t mask,uint32_t bits){modify(gate,mask,bits);}
    void delay(unsigned us){IODelay(us);}
};
struct GpuSubWindow {
    IOMemoryMap *view=nullptr;
    bool get(IODeviceMemory *mem,unsigned offset,unsigned len){
        IOSubMemoryDescriptor *sub=IOSubMemoryDescriptor::withSubRange(mem,offset,len,kIODirectionInOut);
        if(!sub)return false;
        view=sub->map(kIOMapAnywhere|kIOMapInhibitCache);sub->release();
        return view && view->getPhysicalAddress()==0x3d90000+offset && view->getLength()==len && view->getVirtualAddress();
    }
    auto address() const {return reinterpret_cast<volatile uint32_t *>(view->getVirtualAddress());}
    ~GpuSubWindow(){if(view)view->release();}
};
}
#include "GmuHubChain.inc"
bool Nt01GpuClockResources::cycle(GpuPowerPath &p,uint32_t *out){
    if(p.cc!=this || getProvider()!=p.ccNub || !p.gpu || isInactive() || !gateLock)return true;
    IOLockLock(gateLock);
    struct Unlock { IOLock *lock; ~Unlock(){IOLockUnlock(lock);} } held{gateLock};
    IOService *smmu=boardNub("/arm-io/nt01-gpu-smmu");
    IOService *driver=copyChild(smmu,"NativeAdrenoSmmuService");
    uint32_t clocks[8]{};
    auto c=smmu?OSDynamicCast(OSData,smmu->getProperty("clocks")):nullptr;
    if(c && c->getLength()==sizeof(clocks))memcpy(clocks,c->getBytesNoCopy(),sizeof(clocks));
    auto flag=[&](const char *name){
        auto v=OSDynamicCast(OSData,p.cxNub->getProperty(name));return v && !v->getLength();
    };
    bool route=driver && link(smmu,"vdd-supply",p.cxNub) &&
        same(smmu,"clock-names","gpu_cc_hlos1_vote_gpu_smmu\0gcc_gpu_memnoc_gfx\0gcc_gpu_snoc_dvm_gfx\0gpu_cc_ahb") &&
        clocks[0]==cell(p.ccNub,"phandle") && clocks[1]==18 && cell(p.cxNub,"qcom,clk-dis-wait-val")==8 &&
        flag("qcom,retain-regs") && flag("qcom,support-cfg-gdscr") && flag("qcom,no-status-check-on-disable");
    struct HeldReferences {
        IOService *a,*b;
        ~HeldReferences(){if(a)a->release();if(b)b->release();}
    } references{driver,smmu};
    out[20]=1;
    if(!route||!p.ccNub->isOpen(p.cc))return true;
    out[20]=2;
    IODeviceMemory *mem=p.ccNub->getDeviceMemoryWithIndex(0);
    GpuSubWindow gdsc,cbcr;
    if(!mem||!gdsc.get(mem,0x9108,8)||!cbcr.get(mem,0x7000,4))return true;
    out[20]=3;
    GpuGateBus bus{gdsc.address(),cbcr.address()};
    Nt01GpuCx::Lease lease{};
    auto rc=Nt01GpuCx::acquire(bus,lease);
    out[21]=static_cast<uint32_t>(rc);out[22]=lease.original;out[23]=lease.cfg;out[24]=lease.applied;
    out[25]=lease.finalCfg;out[26]=lease.changes;
    if(rc!=Nt01GpuCx::Status::Ready)return lease.changes==0;
    out[20]=4;
    Nt01GpuCx::ClockLease clk{};
    bool ready=Nt01GpuCx::clockCycle(bus,clk,[&](){Nt01GmuMapping::cold=lease.requestedOn && (lease.cfg&Nt01GpuCx::down);activeGmu=p.gpu;runGmuDependencies(driver,this,out+36);activeGmu=nullptr;Nt01GmuMapping::cold=false;return out[36]<3 || out[37]!=0;});
    out[27]=clk.before;out[28]=clk.during;out[29]=clk.after;out[30]=clk.changed;out[31]=ready;
    // Keep the parent when our clock vote could not be restored.
    if((out[36]>=3 && !out[37]) || ((clk.before^clk.after)&1)!=0)return false;
    out[20]=5;
    auto rel=Nt01GpuCx::release(bus,lease);
    out[32]=static_cast<uint32_t>(rel);out[33]=bus.control();out[34]=lease.finalCfg;
    constexpr uint32_t cfgMask=Nt01GpuCx::collapse|Nt01GpuCx::hw|Nt01GpuCx::overrideState|Nt01GpuCx::retain|Nt01GpuCx::waitMask;
    out[35]=((out[33]^out[22])&cfgMask)==0 && rel==Nt01GpuCx::Status::Release;
    if(out[35])out[20]=6;
    return out[35]!=0;
}
