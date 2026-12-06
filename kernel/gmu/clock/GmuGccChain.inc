#include "GpuClockTrace.h"
namespace {
struct GccSmmuWord {
    IOMemoryMap *mapping=nullptr;
    volatile uint32_t *p=nullptr;
    bool bind(IOService *nub,unsigned offset,bool write) {
        auto descriptor=nub->getDeviceMemoryWithIndex(0);
        IODeviceMemory *sub=descriptor?IODeviceMemory::withSubRange(descriptor,offset,4):nullptr;
        if(!sub)return false;
        mapping=sub->map(kIOMapAnywhere|kIOMapInhibitCache|(write?0:kIOMapReadOnly));sub->release();
        if(!mapping || mapping->getLength()!=4 || mapping->getPhysicalAddress()!=gccBase+offset)return false;
        p=reinterpret_cast<volatile uint32_t*>(mapping->getVirtualAddress());return p!=nullptr;
    }
    uint32_t read(){uint32_t value=*p;__asm__ volatile("dmb oshld" ::: "memory");return value;}
    void vote(bool on){uint32_t value=read();*p=(value&~1U)|(on?1U:0U);__asm__ volatile("dsb sy" ::: "memory");}
    ~GccSmmuWord(){if(mapping)mapping->release();}
};
}
extern "C" void nt01_gpu_hub_when_gcc_held(IOService*,IOService*,uint32_t,const uint32_t*,uint32_t*);
void Nt01GccDisplayClock::gpuSmmu(IOService *smmu,IOService *gpucc,uint32_t *o){
    IOService *nub=getProvider();IOService *s=smmu?smmu->getProvider():nullptr; IOService *cc=gpucc?gpucc->getProvider():nullptr;
    o[0]=1;
    uint32_t id=0,spec[8]{},source[6]{};
    if(isInactive()||!gccAperture(nub)||!smmu||!smmu->metaCast("NativeAdrenoSmmuService")||smmu->isInactive()||
       !s||strcmp(s->getName(),"nt01-gpu-smmu")||!same(s,"nt01,source-path","/soc/kgsl-smmu@3da0000")||
       !cc||!gpucc->metaCast("Nt01GpuClockResources")||!cc->isOpen(gpucc)||
       !copyValue(nub,"phandle",id)||!id||!copyValue(s,"clocks",spec)||!copyValue(cc,"clocks",source)||
       spec[2]!=id||spec[3]!=37||spec[4]!=id||spec[5]!=38||
       source[2]!=id||source[3]!=35||source[4]!=id||source[5]!=36)return;
    o[0]=2;
    GccSmmuWord memnoc,dvm,pllVote,pllMode,outVote;
    if(!memnoc.bind(nub,0x71010,true)||!dvm.bind(nub,0x71018,true)||
       !pllMode.bind(nub,0,false)||!pllVote.bind(nub,0x52020,false)||!outVote.bind(nub,0x52000,false))return;
    o[0]=3;nt01_gpu_trace(o);
    o[2]=memnoc.read();bool addMem=!(o[2]&1);
    if(addMem)memnoc.vote(true);
    bool ack=false;
    for(unsigned i=0;i<200;i++){
        o[3]=memnoc.read();
        if((o[3]&1) && ((o[3]&2)||!(o[3]&(1U<<31))||((o[3]>>28)&7)==2)){ack=true;break;}
        IODelay(1);
    }
    bool restore=true;
    if(ack){
        o[0]=4;o[5]=dvm.read();bool addDvm=!(o[5]&1);
        if(addDvm)dvm.vote(true);IODelay(10);o[6]=dvm.read();
        if(o[6]&1){
            o[0]=5;nt01_gpu_trace(o);
            uint32_t src[]={pllMode.read(),pllVote.read(),outVote.read()};o[8]=src[0];o[9]=src[1];o[10]=src[2];
            nt01_gpu_hub_when_gcc_held(smmu,gpucc,source[0],src,o);
        }
        if(o[0]>=7 && !o[27])return;
        if(addDvm){dvm.vote(false);IODelay(10);}o[7]=dvm.read();restore=((o[7]^o[5])&1)==0;
    }
    if(!restore)return;
    if(addMem){memnoc.vote(false);IODelay(10);}o[4]=memnoc.read();
    o[1]=restore && ((o[4]^o[2])&1)==0;
}
extern "C" void nt01_gcc_smmu_dependencies(IOService *service,IOService *smmu,IOService *gpucc,uint32_t *o){
    auto gcc=OSDynamicCast(Nt01GccDisplayClock,service);
    if(gcc)gcc->gpuSmmu(smmu,gpucc,o);
}
