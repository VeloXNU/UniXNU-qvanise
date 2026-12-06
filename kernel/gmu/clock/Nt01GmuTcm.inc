#include "Nt01GmuPowerSeq.inc"
#include "Nt01HfiQueues.inc"


struct LocalPage {
    IOMemoryMap *v=nullptr;
    volatile uint32_t *p=nullptr;
    bool open(IOService *nub,unsigned idx,uint32_t phys) {
        auto m=nub->getDeviceMemoryWithIndex(idx);if(!m||m->getLength()!=4096)return false;
        v=m->map(kIOMapAnywhere|kIOMapInhibitCache|(idx==2?kIOMapReadOnly:0));
        if(!v||v->getLength()!=4096||v->getPhysicalAddress()!=phys)return false;
        p=reinterpret_cast<volatile uint32_t*>(v->getVirtualAddress());return p!=nullptr;
    }
    ~LocalPage(){if(v)v->release();}
};
static bool tcmLoad(IOService *client,uint32_t *t){
    using namespace Nt01GmuRelease;
    auto g=OSDynamicCast(Nt01GmuResources,client);
    auto n=g?g->getProvider():nullptr;
    if(!n || !matches(n)||n->getDeviceMemoryCount()!=12||!n->open(g))return false;
    struct Close { IOService *n,*g; ~Close(){n->close(g);} } closer{n,g};
    t[0]=4;t[1]=static_cast<uint32_t>(client->getRegistryEntryID());
    LocalPage i,d,c;
    if(!i.open(n,0,0x3d6d000)||!d.open(n,1,0x3d74000)||!c.open(n,2,0x3d7e000))return false;
    t[0]=5;
    t[2]=loadGpuClock(c.p);t[3]=loadGpuClock(c.p+0x1c);
    // Cold GDSC, known client and exclusively opened resource, with the CM3
    // observed in hardware reset. Neither its reset nor boot-result is written.
    if(t[2]!=1 || (t[3]&0x1ff)!=0)return false;
    const auto *fw=published();const auto *b=Nt01GmuBacking::get();
    if(!fw||!b||fw->loadCount!=4||b->pages!=104||b->layout.count!=6)return false;
    struct Section {volatile uint32_t *to;const uint8_t *from;unsigned words;};Section load[3]{};
    unsigned sections=0;
    for(unsigned idx=0;idx<fw->loadCount;++idx){
        auto &l=fw->loads[idx];if(!l.payload.data||!l.payload.size)return false;
        if(l.region==Region::Cache){
            int k=Nt01GmuBacking::destination(b->layout,l);
            if(k<0||l.gmuAddress!=0x4000||l.payload.size!=77808||t[5])return false;
            const auto &r=b->layout.ranges[k];auto *md=b->memory[k];
            if(!md || r.address!=l.gmuAddress || r.length<l.payload.size)return false;
            const void *bytes=md->getBytesNoCopy();if(!bytes||memcmp(bytes,l.payload.data,l.payload.size))return false;
            t[5]=l.payload.size;continue;
        }
        volatile uint32_t *dst=nullptr;
        if(l.region==Region::Itcm&&l.gmuAddress==0&&l.payload.size==476&&sections==0)dst=i.p;
        else if(l.region==Region::Dtcm&&sections==1&&l.gmuAddress==0x10007f98&&l.payload.size==40)dst=d.p+0xf98/4;
        else if(l.region==Region::Dtcm&&sections==2&&l.gmuAddress==0x10007fdc&&l.payload.size==24)dst=d.p+0xfdc/4;
        if(!dst||sections>=3)return false;
        load[sections++]={dst,l.payload.data,static_cast<unsigned>(l.payload.size/4)};
    }
    if(sections!=3||t[5]!=77808)return false;
    t[0]=6;t[4]=sections;
    uint32_t original[135];unsigned nr=0;
    for(auto &l:load)for(unsigned j=0;j<l.words;++j)original[nr++]=loadGpuClock(l.to+j);
    if(nr!=135 || loadGpuClock(c.p)!=1)return false;
    // Whole-stream integrity was verified when publishing the immutable plan.
    // Store only its three exact local spans, then compare every dword.
    unsigned index=0,good=0;
    for(auto &l:load){
        for(unsigned j=0;j<l.words;++j){uint32_t val;memcpy(&val,l.from+j*4,4);write(l.to+j,val);}
        t[index==0?6:7]+=l.words*4;
        for(unsigned j=0;j<l.words;++j){uint32_t val;memcpy(&val,l.from+j*4,4);if(loadGpuClock(l.to+j)==val){t[index==0?8:9]+=4;good++;}}
        ++index;
    }
    t[0]=7;t[10]=loadGpuClock(c.p);t[11]=loadGpuClock(c.p+0x1c);
    if(t[10]!=1)return false;
    if(good==135 && !(t[11]&0x1ff)){


        withPowerSequencers(n,c.p,t-64,[&]{inspectHfiQueues(t,c.p,n,d.p);});
    }
    nr=0;
    for(auto &l:load)for(unsigned j=0;j<l.words;++j)write(l.to+j,original[nr++]);
    nr=0;
    for(auto &l:load)for(unsigned j=0;j<l.words;++j){if(loadGpuClock(l.to+j)==original[nr++])t[12]+=4;}
    t[13]=loadGpuClock(c.p);t[14]=loadGpuClock(c.p+0x1c);
    if(t[12]==540&&t[13]==1){t[0]=good==135?9:8;return true;}
    return false;
}
static void withTcm(IOService *client,IOService *gcc,IODeviceMemory *gpu,uint32_t *e){
    auto t=e+64;t[0]=1;
    auto gn=gcc?gcc->getProvider():nullptr;auto mem=gn?gn->getDeviceMemoryWithIndex(0):nullptr;
    GccGmuParentRegister axi;GpuSubWindow cxo;
    if(!client||!gn||!gn->isOpen(gcc)||!axi.open(mem,0x71154,true)||!cxo.get(gpu,0x9144,4))return;
    t[15]=loadGpuClock(axi.reg);t[18]=loadGpuClock(cxo.address());
    const bool addX=!(t[18]&1),addA=!(t[15]&1);
    t[0]=2;
    if(addX)updateGpuClock(cxo.address(),1,1);
    bool xo=false;
    for(unsigned j=0;j<200;++j){t[19]=loadGpuClock(cxo.address());if((t[19]&1)&&!(t[19]&(1U<<31))){xo=true;break;}IODelay(1);}
    if(xo){
        if(addA)updateGpuClock(axi.reg,1,1);
        t[16]=loadGpuClock(axi.reg);t[0]=3;
        // GCC14 is BRANCH_HALT_SKIP; preserve HWCG independently of its bit0.
        if(t[16]&1){bool ok=tcmLoad(client,t);if(!ok&&t[6])keep(e,31);}
        if(addA)updateGpuClock(axi.reg,1,0);
    }
    t[17]=loadGpuClock(axi.reg);
    if((t[17]^t[15])&1)keep(e,32);
    if(addX){updateGpuClock(cxo.address(),1,0);IODelay(10);}
    t[20]=loadGpuClock(cxo.address());
    if((t[20]^t[18])&1)keep(e,33);
    t[21]=3;
}
