// This platform driver owns the binding of the board's second MDP clock. Its
// controller runtime supply comes from an attached PM driver. DT presence or
// the local XO reference never establishes a live controller power lease.
namespace {
template<class T>T* mdpClientAt(const char *path) {
    IORegistryEntry *e=IORegistryEntry::fromPath(path,gIODTPlane);
    auto nub=OSDynamicCast(IOPlatformDevice,e);OSIterator *it=nub?nub->getClientIterator():nullptr;
    T* result=nullptr;
    if(it){
        while(auto obj=it->getNextObject()){
            T* s=OSDynamicCast(T,obj);
            if(!s||s->isInactive()||s->getProvider()!=nub)continue;
            if(result){result=nullptr;break;}result=s;
        }
        if(result)result->retain();it->release();
    }
    if(e)e->release();return result;
}
// Return the active service that implements the board's regulator lease API.
// Only visit direct clients of the specified actual DT supply. Multiple
// registered suppliers do not establish a unique ownership chain.
IOService* mdpRegulatorAt(const char *path) {
    IORegistryEntry *e=IORegistryEntry::fromPath(path,gIODTPlane);
    auto nub=OSDynamicCast(IOPlatformDevice,e);OSIterator *it=nub?nub->getClientIterator():nullptr;
    IOService *result=nullptr;
    if(it){
        while(auto obj=it->getNextObject()){
            auto s=OSDynamicCast(IOService,obj);
            if(!s||s->isInactive()||s->getProvider()!=nub||s->getProperty("NT01ArcRegulatorLease")!=kOSBooleanTrue)continue;
            if(result){result=nullptr;break;}result=s;
        }
        if(result)result->retain();it->release();
    }
    if(e)e->release();return result;
}
}
#include "MdpArcProviders.inc"
class Nt01DispccMdpClock:public IOService {
    OSDeclareDefaultStructors(Nt01DispccMdpClock)
public:
    bool start(IOService *nub) override {
        if(!dispccInputs(nub,owner(0))||nub->getDeviceMemoryCount()!=1)return false;
        auto mem=nub->getDeviceMemoryWithIndex(0);IOByteCount span=0;
        if(!mem||mem->getLength()!=0x20000||mem->getPhysicalSegment(0,&span,kIOMemoryMapperNone)!=0xaf00000||span<0x20000)return false;
        if(!IOService::start(nub))return false;
        setProperty("NT01MdpInterfaceClockID",2,32);registerService();return true;
    }
    IOReturn prepare(Nt01SdeResourceProbe *client,uint32_t *e) {
        IOService *mdp=client->getProvider();uint32_t spec[12]{};
        if(!target(mdp)||!copyValue(mdp,"clocks",spec)||spec[2]!=owner(1)||spec[3]!=2)return kIOReturnBadArgument;
        // This hook only requests interface clock 2 through a full DISPCC
        // runtime provider, after its two regulator owners can be resolved.
        // The real provider owns parent clocks, power domains, and put().
        auto mm=mdpRegulatorAt("/arm-io/nt01-mmcx");
        auto mx=mdpRegulatorAt("/arm-io/nt01-mx");
        e[8]=(mm?1:0)|(mx?2:0);
        if(mm)mm->release();if(mx)mx->release();
        if(e[8]!=3)return kIOReturnNotReady;
        IOService *runtime=nullptr;OSIterator *it=getProvider()->getClientIterator();
        if(it){
            while(auto obj=it->getNextObject()){
                auto c=OSDynamicCast(IOService,obj);
                if(!c||c->isInactive()||c->getProvider()!=getProvider()||c->getProperty("NT01DispccRuntimeClockOwner")!=kOSBooleanTrue)continue;
                if(runtime){runtime=nullptr;break;}runtime=c;
            }
            if(runtime)runtime->retain();it->release();
        }
        if(!runtime)return kIOReturnNotReady;
        e[8]|=4;
        auto pm=OSDynamicCast(Nt01DispccRuntimePm,runtime);
        auto rid=runtime->getRegistryEntryID();e[31]=static_cast<uint32_t>(rid);e[32]=static_cast<uint32_t>(rid>>32);
        IOReturn rc=pm?pm->prepareInterface(client,e):kIOReturnUnsupported;
        e[9]=static_cast<uint32_t>(rc);
        runtime->release();return rc;
    }
};
OSDefineMetaClassAndStructors(Nt01DispccMdpClock,IOService)
void Nt01SdeResourceProbe::checkMdpClocks(uint32_t* evidence,uint32_t* count) {
    uint32_t spec[12]{}; IOService *mdp=getProvider();
    if(!target(mdp)||!copyValue(mdp,"clocks",spec)||spec[0]!=owner(0)||spec[1]!=18||spec[2]!=owner(1)||spec[3]!=2)return;
    evidence[0]=2;const uint64_t id=getRegistryEntryID();evidence[1]=id;evidence[2]=id>>32;
    auto gcc=mdpClientAt<Nt01GccDisplayClock>("/arm-io/nt01-gcc");
    auto iface=mdpClientAt<Nt01DispccMdpClock>("/arm-io/nt01-dispcc");
    if(gcc){
        evidence[0]=3;
        const auto handle=gcc->getRegistryEntryID();evidence[3]=handle;evidence[4]=handle>>32;
        uint32_t raw=0;
        if(gcc->open(this)) {
            evidence[11]=gcc->isOpen(this);
            evidence[5]=gcc->readBranchRequest(mdp,spec[0],spec[1],raw);
            evidence[12]=raw;
            // The provider owns the reference for the measurement lifetime.
            // An unset inherited request requires the complete regulator/ICC
            // resume path; do not bring it up out of dependency order.
            if(!evidence[5]&&(raw&1)) {
                evidence[0]=4;
                (void)count; // Previous round measured the same held reference.
                if(iface){
                    const auto h=iface->getRegistryEntryID();
                    evidence[6]=h;evidence[7]=h>>32;
                    evidence[15]=iface->prepare(this,evidence);
                    evidence[0]=5;
                }
                evidence[13]=gcc->readBranchRequest(mdp,spec[0],spec[1],raw);
                evidence[14]=raw;
            }
            gcc->close(this);evidence[16]=!gcc->isOpen(this);
        }
        gcc->release();
    }
    if(iface)iface->release();
}
extern "C" void nt01_mdp_clock_test(uint32_t *e,uint32_t *counts){
    e[0]=1;e[5]=e[9]=e[10]=e[13]=e[15]=kIOReturnNotReady;
    auto mdp=mdpClientAt<Nt01SdeResourceProbe>("/arm-io/nt01-sde");
    if(mdp){mdp->checkMdpClocks(e,counts);mdp->release();}
}
