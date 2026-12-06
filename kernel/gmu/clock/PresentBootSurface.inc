#include "../../package/Nt01PowerTrace.h"
#include "OwnedDisplayDma.inc"
// One reversible display-owner submission. All SMMU state is observation-only.
// The only buffer mapped here is the second surface ceded in the final EFI map.
extern "C" unsigned char iso_font[256*16];
namespace {
struct SurfaceMap {
    IOMemoryMap *map=nullptr;
    ~SurfaceMap(){if(map)map->release();}
    bool mapRange(IODeviceMemory *source,uint64_t phys,unsigned offset,unsigned size,unsigned cache){
        IOByteCount span=0;
        if(!source||source->getPhysicalSegment(0,&span,kIOMemoryMapperNone)!=phys||
           offset>span||size>span-offset)return false;
        IODeviceMemory *sub=IODeviceMemory::withSubRange(source,offset,size);
        if(!sub)return false;
        map=sub->map(kIOMapAnywhere|cache);sub->release();
        return map&&map->getLength()==size&&map->getPhysicalAddress()==phys+offset&&map->getVirtualAddress();
    }
    volatile uint32_t *words() const {return reinterpret_cast<volatile uint32_t*>(map->getVirtualAddress());}
    void write(uint32_t v)const {*words()=v;__asm__ volatile("dsb oshst":::"memory");}
    uint32_t read()const {uint32_t v=*words();__asm__ volatile("dmb oshld":::"memory");return v;}
};
void surfaceText(volatile uint32_t*p,const char* label,unsigned n,unsigned top,unsigned scale,unsigned stride=1800){
    unsigned left=(1800-8*scale*n)/2;
    for(unsigned i=0;i<n;++i)for(unsigned y=0;y<16;++y){
        unsigned mask=iso_font[static_cast<unsigned char>(label[i])*16+y];
        for(unsigned x=0;x<8;++x)if(mask&(1U<<x))
            for(unsigned a=0;a<scale;++a)for(unsigned b=0;b<scale;++b)
                p[(top+y*scale+a)*stride+left+(8*i+x)*scale+b]=0x00ffffff;
    }
}
bool uniquePanelClient(IOService *client){
    auto nub=client->getProvider();
    if(!nub||!nub->isOpen(client))return false;
    OSIterator *it=nub->getClientIterator();if(!it)return false;
    unsigned count=0;bool other=false;
    while(auto obj=it->getNextObject()){
        auto s=OSDynamicCast(IOService,obj);
        if(!s||s->isInactive()||s->getProvider()!=nub)continue;
        if(s!=client)other=true;else ++count;
    }
    it->release();return count==1&&!other;
}
}
namespace {
constexpr uint32_t BootA=0xe3940000,TestB=0xe4d08000,BackLength=0x15c8000;
constexpr unsigned Width=1800,Height=2880,Pitch=7200,Views=256,MaxY=Views-1;
constexpr uint32_t TracePhysical=0xd7fbc000,TraceBytes=16384;
constexpr unsigned HeaderWords=32,RowWords=14;
static_assert(HeaderWords*4+Views*RowWords*4<=TraceBytes);
static_assert((MaxY+Height)*Pitch<=BackLength);
struct HeldViewportPresenter {
    SurfaceMap adr[2],xy[2],flush;
    const ReadWindow *intf=nullptr;
    uint32_t ownedDma=0;
    bool acquire(IODeviceMemory*mdp,const ReadWindow *interfaces){
        intf=interfaces;
        for(unsigned i=0;i<2;++i){
            unsigned base=0x5000+0x2000*i;
            if(!adr[i].mapRange(mdp,0xae00000,base+0x14,4,kIOMapInhibitCache)||
               !xy[i].mapRange(mdp,0xae00000,base+0x08,4,kIOMapInhibitCache))return false;
        }
        return flush.mapRange(mdp,0xae00000,0x16018,4,kIOMapInhibitCache);
    }
    bool shows(uint32_t address)const {
        return !flush.read()&&adr[0].read()==address&&adr[1].read()==address&&xy[0].read()==0&&xy[1].read()==900;
    }
    bool original()const{return shows(BootA);}
    // Accept only an entire, horizontally aligned view of one of the two
    // retained display buffers. No arbitrary DMA addresses, pitches or scaling.
    bool submit(uint32_t surface,unsigned y,uint64_t origin,volatile uint32_t *out,bool recovery=false)const{
        if((surface==ownedDma&&y)||(surface!=TestB&&surface!=BootA&&(!ownedDma||surface!=ownedDma))||(surface==BootA&&y)||(surface==TestB&&
            (y>MaxY || uint64_t(y+Height)*Pitch>BackLength)))return false;
        uint32_t pending=flush.read();out[10]=pending;
        if(pending&&!recovery)return false;
        out[2]=intf[0].get(0xac);out[4]=static_cast<uint32_t>(scanTick()-origin);
        for(unsigned i=0;i<2;++i){
            uint32_t crop=(y<<16)|i*900;
            if(adr[i].read()!=surface)adr[i].write(surface);
            if(xy[i].read()!=crop)xy[i].write(crop);
        }
        flush.write(3);
        out[12]=intf[0].get(0xac);
        auto timeout=scanTick();
        do{
            out[3]=intf[0].get(0xac);
            out[11]=flush.read();
            if(out[3]!=out[2]&&!out[11])break;
            IODelay(35);
        }while(scanTick()-timeout<1920000);
        out[5]=static_cast<uint32_t>(scanTick()-origin);
        out[6]=xy[0].read();out[7]=xy[1].read();out[8]=adr[0].read();out[9]=adr[1].read();
        out[13]=intf[0].get(0xac);
        uint32_t advance=out[3]-out[2];
        return advance&&advance<0x80000000U&&!out[11]&&out[6]==(y<<16)&&out[7]==((y<<16)|900)&&
            out[8]==surface&&out[9]==surface&&out[13]==out[3];
    }
};
constexpr unsigned DynamicCount=24;
struct DeviceBuffer {
    IOService *sde=nullptr;
    IORegistryEntry *node=nullptr;
    Nt01OwnedDisplayDma *mapper=nullptr;
    IOBufferMemoryDescriptor *buffer=nullptr;
    IODMACommand *cmd=nullptr;
    bool linked=false,started=false,advertised=false,prepared=false;
    uint32_t bus=0,status=0,step=0,segments=0,segmentBytes=0;
    bool create(IOService *device){
        constexpr uint64_t length=0x13c8000;
        sde=device;step=1;uint32_t id=0;
        if(!sde||!copyValue(sde,"nt01,display-domain",id)||id!=0x6b5||sde->getProperty("iommu-parent"))return false;
        node=IORegistryEntry::fromPath("/arm-io/nt01-dpu-normal-domain",gIODTPlane);
        auto provider=OSDynamicCast(IOPlatformDevice,node);
        if(!provider)return false;
        step=2;mapper=new Nt01OwnedDisplayDma;
        if(!mapper||!mapper->init()||!(linked=mapper->attach(provider))||!(started=mapper->start(provider)))return false;
        mapper->registerService();
        if(!(advertised=sde->setProperty("iommu-parent",mapper)))return false;
        IOMapper *bound=IOMapper::copyMapperForDevice(sde);bool correct=bound==mapper;
        if(bound)bound->release();if(!correct)return false;
        step=3;buffer=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            IOOptionBits(kIODirectionOut)|IOOptionBits(kIOMemoryPhysicallyContiguous)|IOOptionBits(kIOMapWriteCombineCache),length,0xffffc000ULL);
        if(!buffer||!buffer->getBytesNoCopy())return false;
        step=4;cmd=IODMACommand::withSpecification(kIODMACommandOutputHost32,32,length,IODMACommand::kMapped,
                                                  length,16384,mapper);
        if(!cmd||!mapper->allow(buffer,cmd,length))return false;
        step=5;status=cmd->setMemoryDescriptor(buffer);if(status!=kIOReturnSuccess)return false;
        prepared=true;step=6;
        IODMACommand::Segment32 sg[2]{};UInt32 count=2;uint64_t offset=0;
        status=cmd->gen32IOVMSegments(&offset,sg,&count);segments=count;segmentBytes=sg[0].fLength;
        if(status||count!=1||sg[0].fLength!=length||offset!=length||!sg[0].fIOVMAddr||
           sg[0].fIOVMAddr!=mapper->base()||mapper->maps!=1)return false;
        bus=sg[0].fIOVMAddr;step=7;return true;
    }
    void close(volatile uint32_t *diag,bool safe){
        diag[10]=step;diag[11]=status;diag[12]=segments;diag[13]=segmentBytes;diag[14]=bus;
        if(mapper){diag[15]=mapper->maps;diag[16]=mapper->mapFlags;diag[17]=mapper->lastReject;diag[18]=mapper->physicalSegments;}
        if(!safe){diag[19]=1;return;} // still fetching: retain storage until boot reset
        if(prepared)diag[20]=cmd->clearMemoryDescriptor();
        if(mapper)diag[21]=mapper->unmaps;
        if(advertised&&sde->getProperty("iommu-parent")==mapper)sde->removeProperty("iommu-parent");
        if(cmd)cmd->release();if(buffer)buffer->release();
        if(started)mapper->stop(OSDynamicCast(IOService,node));if(linked)mapper->detach(OSDynamicCast(IOService,node));
        if(mapper)mapper->release();if(node)node->release();
    }
};
}

namespace {
constexpr unsigned FamilyTraceOffset=0x3800, FamilyTypes=Nt01PowerTraceEnd, FamilyWords=8;
static_assert(HeaderWords*4+DynamicCount*24*4<FamilyTraceOffset);
static_assert(FamilyTraceOffset+64+FamilyTypes*FamilyWords*4<=TraceBytes);
volatile uint32_t *familyTrace;
}
// Private fixed trace tail, only after the formal GCD/EFI handoff.
extern "C" void nt01_time_attach(volatile uint32_t *,uint32_t);
static_assert(HeaderWords*4+DynamicCount*24*4<0x2000 && 0x3000<=FamilyTraceOffset-0x400);
void nt01_family_attach(uint32_t tag){
    if(!tag || __atomic_load_n(&familyTrace,__ATOMIC_ACQUIRE))return;
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    uint64_t declared[4]{};
    bool ok=chosen&&copyValue(chosen,"nt01-display-present-trace",declared);
    if(chosen)chosen->release();
    if(!ok||declared[0]!=0x3154524e||declared[1]!=1||declared[2]!=TracePhysical||declared[3]!=TraceBytes)return;
    IODeviceMemory *mem=IODeviceMemory::withRange(TracePhysical,TraceBytes);
    SurfaceMap trace;
    bool mapped=mem&&trace.mapRange(mem,TracePhysical,0,TraceBytes,kIOMapWriteCombineCache);
    if(mem)mem->release();if(!mapped)return;
    auto h=trace.words()+FamilyTraceOffset/4;
    nt01_time_attach(trace.words()+0x2000/4,tag);
    for(unsigned i=0;i<16+FamilyTypes*FamilyWords;++i)h[i]=0;
    h[1]=tag;h[2]=~tag;h[3]=1;h[4]=FamilyTypes;h[5]=FamilyWords;
    __asm__ volatile("dsb sy":::"memory");h[0]=0x46424c31;
    trace.map=nullptr; // Retain the fixed driver-owned log mapping for the boot.
    __atomic_store_n(&familyTrace,h,__ATOMIC_RELEASE);
}
extern "C" __attribute__((noinline)) void nt01_family_event(unsigned type,unsigned a,unsigned b,unsigned c,unsigned d){
    auto h=__atomic_load_n(&familyTrace,__ATOMIC_ACQUIRE);
    if(!h||type>=FamilyTypes||!type)return;
    static uint32_t calls[FamilyTypes];
    unsigned call=__atomic_add_fetch(&calls[type],1,__ATOMIC_RELAXED);
    auto r=h+16+type*FamilyWords;
    if(call==1 || type>=Nt01AdspProgress){r[2]=a;r[3]=b;r[4]=c;r[5]=d;auto tick=scanTick();r[6]=tick;r[7]=tick>>32;
        __asm__ volatile("dsb sy":::"memory");r[0]=type;}
    r[1]=call;
}
#include "FamilySurface.inc"
#include "PanelTransfer.inc"
extern "C" __attribute__((noinline)) void nt01_present_boot_surface(IOService *client,IODeviceMemory*mdp,
        const ReadWindow *dsi,volatile uint32_t *scan,volatile uint32_t *domain,volatile uint32_t *pipes){
    auto invocation=currentPanelCall();
    auto s=scan+56;s[1]=scan[1];s[2]=~scan[1];s[3]=1;__asm__ volatile("dsb sy":::"memory");s[0]=0x44565031;
    scanPhase(s,1);
    if(scan[27]!=6||scan[28]!=6||domain[4]!=7||domain[5]!=255||domain[6]!=TestB||domain[7]!=BackLength||
       domain[12]!=1||domain[13]!=1||domain[14]!=3||domain[17]!=3||domain[15]!=0x80021c00||
       domain[15]!=domain[18]||domain[16]!=3||domain[19]!=3||((domain[20]>>16)&3)!=1||
       (domain[21]&1)||domain[22]!=1){s[23]=1;return;}
    if(!uniquePanelClient(client)||pipes[13]!=3||pipes[14]||pipes[15]!=3||pipes[11]||
       pipes[64]!=0x237ff||pipes[77]!=0x237ff){s[23]=2;return;}
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);uint64_t handoff[4]{};
    bool owned=chosen&&copyValue(chosen,"nt01-display-present-trace",handoff);
    if(chosen)chosen->release();
    if(!owned||handoff[0]!=0x3154524e||handoff[1]!=1||handoff[2]!=TracePhysical||
       handoff[3]!=TraceBytes){s[23]=3;return;}
    IODeviceMemory *mem=IODeviceMemory::withRange(TestB,BackLength);
    IODeviceMemory *traceMem=IODeviceMemory::withRange(TracePhysical,TraceBytes);
    SurfaceMap back,trace;HeldViewportPresenter presenter;
    bool mapped=mem&&traceMem&&back.mapRange(mem,TestB,0,Pitch*(Height+MaxY),kIOMapWriteCombineCache)&&
        trace.mapRange(traceMem,TracePhysical,0,TraceBytes,kIOMapWriteCombineCache);
    if(mem)mem->release();if(traceMem)traceMem->release();
    if(!mapped||!presenter.acquire(mdp,dsi)||!presenter.shows(invocation?invocation->expectedScan:BootA)){s[23]=4;return;}
    if(invocation){runPanelTransfer(*invocation,client,presenter,back);return;}
    // Wire acquisition only. The fixture and subsequent real submissions
    // reacquire power independently through the registered IOKit service.
    __atomic_store_n(&panelReadyTag,s[1],__ATOMIC_RELEASE);
    scanPhase(s,2);
}
