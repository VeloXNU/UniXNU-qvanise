// GPU clients acquire their own lease on the shared ARC supply. The CX GDSC
// and GPUCC remain under their board services throughout the request.
namespace {
constexpr char RailPath[]="/soc/rsc@17a00000/drv@2/rpmh-regulator-cxlvl/regulator-pm-v8-s8-level";
constexpr char DomainPath[]="/soc/qcom,gdsc@3d99108";
constexpr char ClockPath[]="/soc/clock-controller@3d90000";
IOService *boardNub(const char *path) {
    IORegistryEntry *entry=IORegistryEntry::fromPath(path,gIODTPlane);
    auto nub=OSDynamicCast(IOPlatformDevice,entry);
    if(entry&&!nub)entry->release();
    return nub;
}
uint32_t cell(IOService *e,const char *key) {
    auto d=e?OSDynamicCast(OSData,e->getProperty(key)):nullptr;
    uint32_t n=0;if(d && d->getLength()==sizeof(n))memcpy(&n,d->getBytesNoCopy(),sizeof(n));
    return n;
}
bool link(IOService *from,const char *key,IOService *target) {
    uint32_t h=cell(from,key);
    return h && h==cell(target,"phandle") && h==cell(target,"AAPL,phandle");
}
IOService *copyChild(IOService *parent,const char *cls) {
    if(!parent)return nullptr;
    OSIterator *it=parent->getClientIterator();
    IOService *found=nullptr;
    if(it){
        while(auto next=it->getNextObject()){
            auto s=OSDynamicCast(IOService,next);
            if(!s||s->isInactive()||!s->metaCast(cls)||s->getProvider()!=parent)continue;
            if(found){found=nullptr;break;} found=s;
        }
        if(found)found->retain();it->release();
    }
    return found;
}
}
namespace { struct GpuPowerPath; }
class Nt01GpuClockResources : public IOService {
    OSDeclareDefaultStructors(Nt01GpuClockResources)
    IOLock *gateLock=nullptr;
public:
    bool cycle(GpuPowerPath &,uint32_t *);
    IOService *activeGmu=nullptr;
    uint32_t clockSample[96]{};
    void hub(NativeAdrenoSmmuService *,uint32_t,const uint32_t*,uint32_t*);
    void free() override { if(gateLock)IOLockFree(gateLock); IOService::free(); }
    bool start(IOService *nub) override {
        if(!nub||!OSDynamicCast(IOPlatformDevice,nub)||strcmp(nub->getName(),"nt01-gpucc")||
           !same(nub,"nt01,source-path",ClockPath)||nub->getDeviceMemoryCount()!=1)return false;
        IODeviceMemory *ram=nub->getDeviceMemoryWithIndex(0);IOByteCount span=0;
        if(!ram || ram->getLength()!=0x9800 || ram->getPhysicalSegment(0,&span,kIOMemoryMapperNone)!=0x3d90000 ||
           span!=0x9800 || !IOService::start(nub))return false;
        gateLock=IOLockAlloc();
        if(!gateLock||!nub->open(this)){IOService::stop(nub);return false;}
        registerService();return true;
    }
    void stop(IOService *nub) override {
        if(nub && nub->isOpen(this))nub->close(this);
        IOService::stop(nub);
    }
};
OSDefineMetaClassAndStructors(Nt01GpuClockResources,IOService)

class Nt01GpuCxSupply : public IOService {
    OSDeclareDefaultStructors(Nt01GpuCxSupply)
public:
    bool start(IOService *nub) override {
        if(!nub||!OSDynamicCast(IOPlatformDevice,nub)||strcmp(nub->getName(),"nt01-gpu-cx-gdsc")||
           !same(nub,"nt01,source-path",DomainPath)||!same(nub,"regulator-name","gpu_cc_cx_gdsc")||
           cell(nub,"nt01,control-offset")!=0x9108||cell(nub,"nt01,control-size")!=4||
           !IOService::start(nub))return false;
        registerService();return true;
    }
};
OSDefineMetaClassAndStructors(Nt01GpuCxSupply,IOService)

namespace {
struct GpuPowerPath {
    IOService *gpuNub=boardNub("/arm-io/nt01-gmu-resources");
    IOService *cxNub=boardNub("/arm-io/nt01-gpu-cx-gdsc");
    IOService *ccNub=boardNub("/arm-io/nt01-gpucc");
    IOService *railNub=boardNub("/arm-io/nt01-cx");
    IOService *rscNub=boardNub("/arm-io/nt01-rsc-drv2");
    IOService *gpu=copyChild(gpuNub,"Nt01GmuResources");
    IOService *cx=copyChild(cxNub,"Nt01GpuCxSupply");
    IOService *cc=copyChild(ccNub,"Nt01GpuClockResources");
    IOService *rail=copyChild(railNub,"Nt01MdpArcSupply");
    IOService *rsc=copyChild(rscNub,"Nt01RpmhController");
    IOService *owner=copyChild(rsc,"Nt01ArcClientOwner");
    ~GpuPowerPath(){
        IOService *refs[]={owner,rsc,rail,cc,cx,gpu,rscNub,railNub,ccNub,cxNub,gpuNub};
        for(auto e:refs)if(e)e->release();
    }
    uint32_t flags(){
        uint32_t f=0;
        if(gpu && matches(gpuNub))f|=1;
        if(cx && link(gpuNub,"vddcx-supply",cxNub))f|=2;
        if(cc && ccNub->isOpen(cc) && link(cxNub,"nt01,controller",ccNub))f|=4;
        if(rail && link(cxNub,"parent-supply",railNub) && link(ccNub,"vdd_cx-supply",railNub) &&
           same(railNub,"nt01,source-path",RailPath) && same(railNub,"regulator-name","pm_v8_s8_level") &&
           cell(railNub,"qcom,set")==3 && cell(railNub,"qcom,init-voltage-level")==384)f|=8;
        if(owner && rsc)f|=16;
        return f;
    }
};
}
#include "GpuCxGate.h"
#include "GpuCxClockCycle.inc"
extern "C" bool nt01_gpu_cx_client(IOService *client) {
    if(!client||!client->metaCast("Nt01GmuResources"))return false;
    GpuPowerPath p;return p.gpu==client && p.flags()==31;
}
extern "C" bool nt01_gpu_clock_client(IOService *client) {
    if(!client || !client->metaCast("Nt01GpuClockResources"))return false;
    GpuPowerPath p;
    IOService *mx=boardNub("/arm-io/nt01-mx");
    IOService *supply=copyChild(mx,"Nt01MdpArcSupply");
    bool matched=client==p.cc && p.flags()==31 && p.ccNub->isOpen(client) && mx && supply &&
        link(p.ccNub,"vdd_mx-supply",mx) && link(p.ccNub,"vdd_cx-supply",p.railNub) &&
        same(mx,"nt01,source-path","/soc/rsc@17a00000/drv@2/rpmh-regulator-mxlvl/regulator-pm-v8-s3-level") &&
        same(mx,"regulator-name","pm_v8_s3_level") && cell(mx,"qcom,set")==3;
    if(supply)supply->release();if(mx)mx->release();
    return matched;
}
extern "C" volatile int32_t native_adsp_stats[16] __attribute__((weak_import));
extern "C" volatile int sheng_watchdog_policy_status __attribute__((weak_import));
static void nt01_wait_gmu_prereqs() {
    static bool done = false;
    if (done) return;
    done = true;
    unsigned adspMode = 0;
    PE_parse_boot_argn("adsp", &adspMode, sizeof(adspMode));
    const bool waitAdsp = (adspMode >= 2 && static_cast<const volatile void *>(native_adsp_stats) != nullptr);
    const bool waitLaunchd = (static_cast<const volatile void *>(&sheng_watchdog_policy_status) != nullptr);
    unsigned waitedMs = 0;
    constexpr unsigned kStepMs = 20;
    constexpr unsigned kTimeoutMs = 15000;
    while (waitedMs < kTimeoutMs) {
        const int32_t adspSt = waitAdsp ? __atomic_load_n(&native_adsp_stats[0], __ATOMIC_ACQUIRE) : 13;
        const bool adspDone = (!waitAdsp || adspSt >= 13 || adspSt < 0);
        const int wdpSt = waitLaunchd ? __atomic_load_n(&sheng_watchdog_policy_status, __ATOMIC_ACQUIRE) : 0;
        const bool launchdDone = (!waitLaunchd || wdpSt >= 0);
        if (adspDone && launchdDone) break;
        IOSleep(kStepMs);
        waitedMs += kStepMs;
    }
    IOSleep(1500);
    const int32_t adspFinal = waitAdsp ? __atomic_load_n(&native_adsp_stats[0], __ATOMIC_ACQUIRE) : 0;
    const int wdpFinal = waitLaunchd ? __atomic_load_n(&sheng_watchdog_policy_status, __ATOMIC_ACQUIRE) : 0;
    IOLog("NT01_GMU_GATE waited=%ums+1500ms adsp=%d wdp=%d\n", waitedMs, adspFinal, wdpFinal);
}
extern "C" void nt01_gpu_cx_test(uint32_t tag,uint32_t *out) {
    nt01_wait_gmu_prereqs();
    GpuPowerPath p;
    out[0]=p.flags();
    IOService *services[]={p.gpu,p.cx,p.cc,p.rail,p.rsc,p.owner};
    for(unsigned i=0;i<6;i++)if(services[i]){
        uint64_t id=services[i]->getRegistryEntryID();
        out[1+2*i]=uint32_t(id);out[2+2*i]=uint32_t(id>>32);
    }
    out[13]=out[17]=kIOReturnNotReady;
    if(out[0]!=31||!tag)return;
    Nt01ArcClientRequest req{};
    req.tag=tag;req.supply=Nt01Arc::Supply::CxBoth;
    // Board proxy minimum is corner 384, index 7 in the live CX table. The
    // shared owner's pre-sync floor issues the highest validated selector.
    req.selector=7;
    out[18]=req.selector;
    out[13]=p.owner->callPlatformFunction("NT01ArcAcquireActive",false,p.gpu,&req,nullptr,nullptr);
    out[14]=req.result;out[15]=req.lease.serial;out[16]=req.lease.slot;
    auto controller=OSDynamicCast(Nt01GpuClockResources,p.cc);
    uint32_t *mxInfo=out+100;
    mxInfo[0]=1;
    mxInfo[3]=mxInfo[4]=mxInfo[7]=mxInfo[8]=kIOReturnNotReady;
    if(out[13]==kIOReturnSuccess && req.lease.serial && controller){
        const uint64_t id=controller->getRegistryEntryID();mxInfo[1]=id;mxInfo[2]=id>>32;
        bool safeRelease=true;
        if(nt01_gpu_clock_client(controller)){
            Nt01ArcClientRequest parentCx{},parentMx{};
            parentCx.tag=parentMx.tag=tag;
            // 625 MHz RCG => SVS on CX/MX. PLL1 runs at 1.25 GHz =>
            // SVS_L1 on MX. Indices 3/4 are for these actual NT01 ARC tables.
            parentCx.supply=Nt01Arc::Supply::CxBoth;parentCx.selector=3;
            parentMx.supply=Nt01Arc::Supply::MxBoth;parentMx.selector=4;
            auto ask=[&](bool up,Nt01ArcClientRequest &q){
                return p.owner->callPlatformFunction(up?"NT01ArcAcquireActive":"NT01ArcReleaseActive",false,controller,&q,nullptr,nullptr);
            };
            mxInfo[0]=2;mxInfo[3]=ask(true,parentCx);mxInfo[5]=parentCx.lease.serial;
            if(!mxInfo[3] && parentCx.lease.serial){
                mxInfo[0]=3;mxInfo[4]=ask(true,parentMx);mxInfo[6]=parentMx.lease.serial;
                if(!mxInfo[4] && parentMx.lease.serial){
                    mxInfo[0]=4;safeRelease=controller->cycle(p,out);
                    // Copy the complete PLL evidence after releasing both clock-parent claims.
                    if(safeRelease){mxInfo[7]=ask(false,parentMx);safeRelease=!mxInfo[7];}
                }
                if(safeRelease){mxInfo[8]=ask(false,parentCx);safeRelease=!mxInfo[8];}
            }
        }
        if(safeRelease)out[17]=p.owner->callPlatformFunction("NT01ArcReleaseActive",false,p.gpu,&req,nullptr,nullptr);
        if(mxInfo[0]==4 && !mxInfo[7] && !mxInfo[8])memcpy(mxInfo,controller->clockSample,sizeof(controller->clockSample));
    }
    out[19]=req.lease.serial;
}
