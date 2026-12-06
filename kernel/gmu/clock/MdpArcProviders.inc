extern "C" uint32_t nt01_prepare_active_rail(uint32_t,unsigned,uint32_t,uint64_t,bool);
extern "C" bool nt01_gpu_cx_client(IOService *);
extern "C" bool nt01_gpu_clock_client(IOService *);
#include "Nt01ArcClientApi.h"
namespace {
using ArcResult=Nt01Arc::Result;
struct MdpArcSpec {const char *name,*resource,*label;uint8_t set,min,high;};
constexpr MdpArcSpec arcSpecs[]={
 {"nt01-mmcx","mmcx.lvl","pm_v8_s1_level",3,56,6},{"nt01-mmcx-ao","mmcx.lvl","pm_v8_s1_level_ao",1,56,6},
 {"nt01-mmcx-so","mmcx.lvl","pm_v8_s1_level_so",2,56,6},{"nt01-mx","mx.lvl","pm_v8_s3_level",3,16,9},
 {"nt01-mx-ao","mx.lvl","pm_v8_s3_level_ao",1,16,9},{"nt01-cx","cx.lvl","pm_v8_s8_level",3,16,9},
 {"nt01-cx-ao","cx.lvl","pm_v8_s8_level_ao",1,16,9},{"nt01-cx-mmcx","cx.lvl","pm_v8_s8_mmcx_sup_level",3,48,9}
};
bool exactArcString(IORegistryEntry*e,const char*key,const char*val){
    auto d=OSDynamicCast(OSData,e->getProperty(key));return d&&d->getLength()==strlen(val)+1&&!memcmp(d->getBytesNoCopy(),val,d->getLength());
}
int arcSlot(IOService* nub){
    if(!OSDynamicCast(IOPlatformDevice,nub))return -1;
    for(unsigned i=0;i<8;++i){
        auto &s=arcSpecs[i];uint32_t sets=0,min=0,max=0,initial=0,h=0,alias=0;
        if(strcmp(nub->getName(),s.name))continue;
        if(!exactArcString(nub,"qcom,resource-name",s.resource)||!exactArcString(nub,"regulator-name",s.label)||
           !same(nub,"nt01,parent-compatible","qcom,rpmh-arc-regulator")||
           !copyValue(nub,"qcom,set",sets)||sets!=s.set||!copyValue(nub,"regulator-min-microvolt",min)||min!=s.min||
           !copyValue(nub,"regulator-max-microvolt",max)||max!=65535||
           !copyValue(nub,"qcom,init-voltage-level",initial)||!copyValue(nub,"phandle",h)||!h||
           !copyValue(nub,"AAPL,phandle",alias)||alias!=h)return -1;
        bool proxy=(i==0||i==3||i==5);
        if((nub->getProperty("qcom,proxy-consumer-enable")!=nullptr)!=proxy || initial!=(proxy?384:s.min))return -1;
        if(proxy){uint32_t range[2]{};if(!copyValue(nub,"qcom,proxy-consumer-voltage",range)||range[0]!=384||range[1]!=65535)return -1;}
        if(i==0){uint32_t cx=0;if(!copyValue(nub,"pm_v8_s1_level-parent-supply",cx) ||
           !boardInput("/arm-io/nt01-cx-mmcx","/soc/rsc@17a00000/drv@2/rpmh-regulator-cxlvl/regulator-pm-v8-s8-mmcx-sup-level",cx))return -1;}
        return static_cast<int>(i);
    }
    return -1;
}
struct ArcMutex {IOLock* value=nullptr;void lock(){IOLockLock(value);}void unlock(){IOLockUnlock(value);}};
struct RuntimeHandoff {uint32_t version,tag;Nt01Arc::Handoff h;uint32_t knownRails,knownCacheStates;};
struct RuntimeDemand {uint32_t version,rail;Nt01Arc::Sets previous,requested;uint32_t completed;};
struct ArcBackend {
    IOService* controller=nullptr;
    RuntimeHandoff hand{};
    uint32_t transportCalls=0,confirmedChanges=0;
    bool attest(const Nt01Arc::Handoff &h){
        return controller&&hand.version==1&&hand.tag&&hand.tag==h.tag&&hand.knownRails==7&&
            hand.knownCacheStates==7&&h.maxSelector[0]==6&&h.maxSelector[1]==9&&h.maxSelector[2]==9;
    }
    Nt01Arc::Outcome apply(Nt01Arc::Rail r,Nt01Arc::Sets before,Nt01Arc::Sets after){
        RuntimeDemand demand={1,static_cast<uint32_t>(r),before,after,0};
        ++transportCalls;
        const auto rc=controller->callPlatformFunction("NT01AggregateArcStates",false,&demand,nullptr,nullptr,nullptr);
        if(rc==kIOReturnSuccess && demand.completed==1){++confirmedChanges;return Nt01Arc::Outcome::Applied;}
        if(rc==kIOReturnUnsupported || (demand.completed==2 && rc!=kIOReturnSuccess))return Nt01Arc::Outcome::DefinitelyUnchanged;
        return Nt01Arc::Outcome::Unknown;
    }
};
}
class Nt01MdpArcSupply:public IOService {
    OSDeclareDefaultStructors(Nt01MdpArcSupply)
public:
    int slot=-1;
    bool start(IOService*n) override{
        slot=arcSlot(n);if(slot<0||!IOService::start(n))return false;
        setProperty("NT01ArcRegulatorLease",true);setProperty("NT01SupplySlot",static_cast<uint32_t>(slot),32);
        registerService();return true;
    }
};
OSDefineMetaClassAndStructors(Nt01MdpArcSupply,IOService)

class Nt01ArcClientOwner:public IOService {
    OSDeclareDefaultStructors(Nt01ArcClientOwner)
    using Ledger=Nt01Arc::Clients<ArcMutex,ArcBackend>;
    ArcMutex lock{};ArcBackend backend{};Ledger *claims=nullptr;IOLock *serial=nullptr;
    struct WorkReference {uint64_t who=0;unsigned rail=0;uint32_t serial=0;};
    WorkReference live[12]{};uint32_t generation=0;
    IOReturn activeRequest(IOService *client,Nt01ArcClientRequest &r,bool acquire){
        if(!acquire){
            if(r.lease.slot>=12)return kIOReturnBadArgument;
            auto &w=live[r.lease.slot];
            if(!r.lease.serial||w.serial!=r.lease.serial||w.who!=client->getRegistryEntryID())return kIOReturnBadArgument;
            w={};r.lease={};return kIOReturnSuccess; // always retain the pre-sync floor
        }
        const bool clockClient=client->metaCast("Nt01GpuClockResources")!=nullptr;
        const bool gmuClient=client->metaCast("Nt01GmuResources")!=nullptr;
        const bool gpu=clockClient||gmuClient;
        if(clockClient){
            if(!nt01_gpu_clock_client(client) || !((r.supply==Nt01Arc::Supply::CxBoth && r.selector==3) ||
                    (r.supply==Nt01Arc::Supply::MxBoth && r.selector==4)))return kIOReturnBadArgument;
        } else if(gmuClient || r.supply==Nt01Arc::Supply::CxBoth){
            if(!nt01_gpu_cx_client(client) || r.supply!=Nt01Arc::Supply::CxBoth || r.selector!=7)return kIOReturnBadArgument;
        }
        unsigned i=r.supply==Nt01Arc::Supply::CxBoth || r.supply==Nt01Arc::Supply::CxForMmcx?0:
            r.supply==Nt01Arc::Supply::MmcxBoth?1:r.supply==Nt01Arc::Supply::MxBoth?2:3;
        if(i>=3||r.lease.serial||generation==UINT32_MAX)return kIOReturnBadArgument;
        unsigned slot=0;while(slot<12 && live[slot].serial)++slot;
        if(slot==12)return kIOReturnNoResources;
        unsigned stage=nt01_prepare_active_rail(r.tag,i,r.selector,client->getRegistryEntryID(),gpu);r.result=stage;
        if(stage!=10)return kIOReturnNotReady;
        live[slot]={client->getRegistryEntryID(),i,++generation};r.lease.serial=generation;r.lease.slot=static_cast<uint8_t>(slot);
        return kIOReturnSuccess;
    }
public:
    bool start(IOService *provider) override {
        if(!provider || !provider->metaCast("Nt01RpmhController") || !provider->getProvider() ||
            strcmp(provider->getProvider()->getName(),"nt01-rsc-drv2") || !IOService::start(provider))return false;
        serial=IOLockAlloc();lock.value=IOLockAlloc();if(!serial||!lock.value)return false;
        claims=new Ledger(lock,backend);if(!claims)return false;
        backend.controller=provider;registerService();return true;
    }
    void free() override {
        if(claims)delete claims;
        if(lock.value)IOLockFree(lock.value);if(serial)IOLockFree(serial);
        IOService::free();
    }
    IOReturn callPlatformFunction(const OSSymbol *key,bool wait,void *p1,void *p2,void *p3,void *p4) override {
        bool read=key&&key->isEqualTo("NT01ArcReadiness"),get=key&&key->isEqualTo("NT01ArcAcquire"),put=key&&key->isEqualTo("NT01ArcRelease");
        bool activeGet=key&&key->isEqualTo("NT01ArcAcquireActive"),activePut=key&&key->isEqualTo("NT01ArcReleaseActive");
        if(!read&&!get&&!put&&!activeGet&&!activePut)return IOService::callPlatformFunction(key,wait,p1,p2,p3,p4);
        IOService *client=p1?OSDynamicCast(IOService,static_cast<OSObject*>(p1)):nullptr;
        auto *r=static_cast<Nt01ArcClientRequest*>(p2);
        if(!claims||!serial||!client||client->isInactive()||!r||r->abi!=1||!r->tag||!client->getRegistryEntryID())return kIOReturnBadArgument;
        IOLockLock(serial);
        if(activeGet||activePut){auto status=activeRequest(client,*r,activeGet);IOLockUnlock(serial);return status;}
        // Cold-start this controller using a monotonic ACTIVE hold. No client
        // is allowed to lower it before normal supplier/consumer sync. The
        // first test establishes CX only; it cannot satisfy both-set leases.
        r->handoffStatus=kIOReturnNotReady;
        ArcResult rc=claims->readiness();r->ready=(rc==ArcResult::Ok);
        if(get)rc=claims->acquire(client->getRegistryEntryID(),r->supply,r->selector,r->lease);
        if(put)rc=claims->release(client->getRegistryEntryID(),r->lease);
        r->result=static_cast<unsigned>(rc);r->transportCalls=backend.transportCalls;r->confirmedChanges=backend.confirmedChanges;
        IOLockUnlock(serial);
        if(rc==ArcResult::Ok)return kIOReturnSuccess;
        if(rc==ArcResult::UnknownOwner||rc==ArcResult::MustReconcile)return kIOReturnNotReady;
        return kIOReturnError;
    }
};
OSDefineMetaClassAndStructors(Nt01ArcClientOwner,IOService)

extern "C" IOReturn nt01_measure_powered_iface(IOService *,IOService *,uint32_t *);
class Nt01DispccRuntimePm:public IOService {
    OSDeclareDefaultStructors(Nt01DispccRuntimePm)
public:
    bool start(IOService *nub) override{
        if(!dispccInputs(nub,owner(0))||!IOService::start(nub))return false;
        setProperty("NT01DispccRuntimeClockOwner",true);registerService();return true;
    }
    IOReturn prepareInterface(Nt01SdeResourceProbe*client,uint32_t*e){
        if(!client || !target(client->getProvider()))return kIOReturnBadArgument;
        const uint32_t tag=e[34];uint32_t mask=0;
        IOService* regulators[8]{};
        static const char* paths[]={"/arm-io/nt01-mmcx","/arm-io/nt01-mmcx-ao","/arm-io/nt01-mmcx-so","/arm-io/nt01-mx","/arm-io/nt01-mx-ao","/arm-io/nt01-cx","/arm-io/nt01-cx-ao","/arm-io/nt01-cx-mmcx"};
        for(unsigned i=0;i<8;++i){
            auto supply=mdpClientAt<Nt01MdpArcSupply>(paths[i]);regulators[i]=supply;
            if(supply && supply->slot==static_cast<int>(i))mask|=1U<<i;
        }
        e[17]=mask;e[18]=1;
        IOReturn result=kIOReturnNotReady;
        if(mask==255 && tag){
            IORegistryEntry *entry=IORegistryEntry::fromPath("/arm-io/nt01-rsc-drv2",gIODTPlane);
            auto rsc=OSDynamicCast(IOPlatformDevice,entry);OSIterator *it=rsc?rsc->getClientIterator():nullptr;
            IOService *device=nullptr;
            if(it){while(auto next=it->getNextObject()){auto candidate=OSDynamicCast(IOService,next);
                if(!candidate || !candidate->metaCast("Nt01RpmhController") || candidate->isInactive() || candidate->getProvider()!=rsc)continue;
                if(device){device=nullptr;break;}device=candidate;
            }if(device)device->retain();it->release();}
            if(entry)entry->release();
            if(device){
                e[18]=2;auto id=device->getRegistryEntryID();e[19]=static_cast<uint32_t>(id);e[20]=static_cast<uint32_t>(id>>32);
                Nt01ArcClientOwner *ownerService=nullptr;OSIterator *peers=device->getClientIterator();
                if(peers){
                    while(auto o=peers->getNextObject()){
                        auto c=OSDynamicCast(Nt01ArcClientOwner,o);
                        if(!c||c->isInactive()||c->getProvider()!=device)continue;
                        if(ownerService){ownerService=nullptr;break;}ownerService=c;
                    }
                    if(ownerService)ownerService->retain();peers->release();
                }
                if(ownerService){
                    auto ownerId=ownerService->getRegistryEntryID();e[28]=static_cast<uint32_t>(ownerId);e[29]=static_cast<uint32_t>(ownerId>>32);
                    Nt01ArcClientRequest query{};query.tag=tag;
                    static_cast<IOService*>(ownerService)->callPlatformFunction("NT01ArcReadiness",false,client,&query,nullptr,nullptr);
                    e[21]=query.handoffStatus;e[30]=query.ready;e[18]=3;
                    Nt01ArcClientRequest reqs[3]{};
                    Nt01Arc::Supply demands[]={Nt01Arc::Supply::CxForMmcx,Nt01Arc::Supply::MmcxBoth,Nt01Arc::Supply::MxBoth};
                    const uint8_t selectors[]={2,1,2};
                    unsigned n=0;
                    for(;n<3;++n){
                        auto &r=reqs[n];r.tag=tag;r.supply=demands[n];r.selector=selectors[n];e[22]|=1U<<n;
                        const auto ret=static_cast<IOService*>(ownerService)->callPlatformFunction("NT01ArcAcquireActive",false,client,&r,nullptr,nullptr);
                        e[23+n]=r.result;e[33]=r.transportCalls;e[35]=r.confirmedChanges;
                        if(ret!=kIOReturnSuccess)break;
                        e[26]|=1U<<n;
                    }
                    if(n==3){e[18]=4;result=nt01_measure_powered_iface(getProvider(),client,e);}
                    while(n){--n;if(static_cast<IOService*>(ownerService)->callPlatformFunction("NT01ArcReleaseActive",false,client,&reqs[n],nullptr,nullptr)==kIOReturnSuccess)e[27]|=1U<<n;else result=kIOReturnError;}
                    query={};query.tag=tag;static_cast<IOService*>(ownerService)->callPlatformFunction("NT01ArcReadiness",false,client,&query,nullptr,nullptr);
                    e[33]=query.transportCalls;e[35]=query.confirmedChanges;ownerService->release();
                }
                device->release();
            }
        }
        for(auto reg:regulators)if(reg)reg->release();
        return result;
    }
};
OSDefineMetaClassAndStructors(Nt01DispccRuntimePm,IOService)
