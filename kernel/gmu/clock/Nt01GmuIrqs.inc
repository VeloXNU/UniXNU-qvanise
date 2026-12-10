struct GmuInterrupt {
    unsigned id,mask;
    volatile uint32_t *source;
    uint32_t readers,entries,seen;
};
static GmuInterrupt gmuInterrupts[]={{336,0x8006,nullptr,0,0,0},{337,0x29,nullptr,0,0,0}};
static void (*volatile gGmuMsgqIrqHook)(void) = nullptr;
static volatile uint32_t gGmuMsgqIrqCount = 0;
static volatile uint32_t gGmuMsgqIrqEmpty = 0;
static volatile uint32_t gGmuMsgqIrqStormMasked = 0;
static void handleGmuInterrupt(void *cookie){
    auto &line=*static_cast<GmuInterrupt*>(cookie);
    __atomic_add_fetch(&line.readers,1,__ATOMIC_ACQ_REL);
    auto src=__atomic_load_n(&line.source,__ATOMIC_ACQUIRE);
    if(src){
        const uint32_t mask=__atomic_load_n(&line.mask,__ATOMIC_ACQUIRE);
        uint32_t raw=loadGpuClock(src+1);
        uint32_t ack=line.id==336?(raw&mask):raw;
        if(ack)write(src,ack);
        __atomic_fetch_or(&line.seen,raw,__ATOMIC_RELAXED);
        if(line.id==336 && (mask&1u)){
            if(raw&1u){
                __atomic_store_n(&gGmuMsgqIrqEmpty,0u,__ATOMIC_RELAXED);
                __atomic_add_fetch(&gGmuMsgqIrqCount,1u,__ATOMIC_RELAXED);
                void (*hook)(void)=__atomic_load_n(&gGmuMsgqIrqHook,__ATOMIC_ACQUIRE);
                if(hook)hook();
            }else if(!ack){
                if(__atomic_add_fetch(&gGmuMsgqIrqEmpty,1u,__ATOMIC_RELAXED)>100000u){
                    __atomic_store_n(&line.mask,0x8006u,__ATOMIC_RELEASE);
                    write(src+2,~0x8006u);
                    __atomic_store_n(&gGmuMsgqIrqStormMasked,1u,__ATOMIC_RELEASE);
                }
            }
        }
        // CM3 remains in reset for this bounded exercise. Preserve unexpected
        // input for diagnosis and mask the line until the owner closes it.
        if((line.id==336 && (raw&0x8000)) || (line.id==337 && (raw&mask)))
            Nt01GmuMapping::armcpu_spi_mask_owned(line.id,&line,true);
    }
    __atomic_add_fetch(&line.entries,1,__ATOMIC_RELEASE);
    __atomic_sub_fetch(&line.readers,1,__ATOMIC_RELEASE);
}
static IOMemoryMap *mapGmuIrqTriplet(IOService *nub,unsigned idx,unsigned offset,uint64_t pa){
    auto mem=nub->getDeviceMemoryWithIndex(idx);
    if(!mem || mem->getLength()!=4096)return nullptr;
    IOSubMemoryDescriptor *part=IOSubMemoryDescriptor::withSubRange(mem,offset,12,kIODirectionInOut);
    IOMemoryMap *v=part?part->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if(part)part->release();
    if(v && (v->getLength()!=12 || v->getPhysicalAddress()!=pa || !v->getVirtualAddress())){v->release();return nullptr;}
    return v;
}
template<class Ready> static void withActiveIrqs(IOService *nub,volatile uint32_t *cm3,uint32_t *e,Ready ready){
    uint32_t s[57]{};
    bzero(s,57*sizeof(*s));
    s[0]=1;s[1]=loadGpuClock(cm3);s[2]=loadGpuClock(cm3+0x1c);
    if(s[1]!=1 || (s[2]&511))return;
    IOMemoryMap *v[]={mapGmuIrqTriplet(nub,2,0x644,0x3d7e644),mapGmuIrqTriplet(nub,5,0xc10,0x3d8ec10)};
    s[3]=nt01_gmu_route_snapshot(s+4,10);
    if(v[0] && v[1] && s[3]==10 && s[4]==7 && !s[8] && !s[11]){
        volatile uint32_t *src[]={reinterpret_cast<volatile uint32_t*>(v[0]->getVirtualAddress()),reinterpret_cast<volatile uint32_t*>(v[1]->getVirtualAddress())};
        s[0]=2;bool eligible=true;
        for(unsigned i=0;i<2;++i){
            unsigned b=14+12*i;s[b]=loadGpuClock(src[i]+1);s[b+1]=loadGpuClock(src[i]+2);
            if(s[b])eligible=false;
        }
        bool attached[]={false,false},wrote[]={false,false};
        if(eligible){
            for(unsigned i=0;i<2;++i){
                auto &line=gmuInterrupts[i];unsigned b=14+12*i;
                if(loadGpuClock(src[i]+1))break;
                write(src[i]+2,~0u);wrote[i]=true;s[b+2]=loadGpuClock(src[i]+2);
                // Only implemented source bits need read back masked.
                if((s[b+2]&line.mask)!=line.mask || loadGpuClock(src[i]+1))break;
                __atomic_store_n(&line.source,src[i],__ATOMIC_RELEASE);
                s[b+3]=static_cast<uint32_t>(Nt01GmuMapping::armcpu_spi_attach_owned(line.id,handleGmuInterrupt,&line,s+b+4));
                if(s[b+3])break;
                attached[i]=true;s[38]|=1u<<i;
            }
            if(attached[0] && attached[1]){
                s[0]=3;
                for(unsigned i=0;i<2;++i){
                    unsigned b=14+12*i;auto &line=gmuInterrupts[i];
                    write(src[i]+2,~line.mask);
                    s[b+5]=loadGpuClock(src[i]+2);
                    if(!(s[b+5]&line.mask))s[39]|=1u<<i;
                }
                IODelay(10);
                s[40]=nt01_gmu_route_snapshot(s+41,10);
                handshakeObservation[8]=s[39];
                if(s[39]==3)ready();
            }
            for(unsigned n=2;n>0;--n){
                unsigned i=n-1,b=14+12*i;auto &line=gmuInterrupts[i];
                if(attached[i]){
                    s[b+6]=static_cast<uint32_t>(Nt01GmuMapping::armcpu_spi_mask_owned(line.id,&line,true));
                    if(s[b+6])keep(e,44);
                }
                if(wrote[i]){
                    write(src[i]+2,s[b+1]);s[b+7]=loadGpuClock(src[i]+2);
                    if(s[b+7]!=s[b+1])keep(e,45);
                }
                __atomic_store_n(&line.source,static_cast<volatile uint32_t*>(nullptr),__ATOMIC_RELEASE);
                for(unsigned j=0;j<1000 && __atomic_load_n(&line.readers,__ATOMIC_ACQUIRE);j++)IODelay(1);
                if(__atomic_load_n(&line.readers,__ATOMIC_ACQUIRE))keep(e,46);
                s[b+8]=__atomic_load_n(&line.entries,__ATOMIC_ACQUIRE);
                s[b+9]=__atomic_load_n(&line.seen,__ATOMIC_ACQUIRE);
                s[b+10]=loadGpuClock(src[i]+1);s[b+11]=attached[i]?1:0;
            }
        }
        s[51]=loadGpuClock(cm3);s[52]=loadGpuClock(cm3+0x1c);
        if(s[38]==3 && s[39]==3 && s[51]==1 && !(s[52]&511))s[0]=4;
    }
    if(v[1])v[1]->release();if(v[0])v[0]->release();
}
static bool enableGmuMsgqIrq(void (*hook)(void)){
    auto src=__atomic_load_n(&gmuInterrupts[0].source,__ATOMIC_ACQUIRE);
    if(!src || !hook)return false;
    __atomic_store_n(&gGmuMsgqIrqHook,hook,__ATOMIC_RELEASE);
    __atomic_store_n(&gmuInterrupts[0].mask,0x8007u,__ATOMIC_RELEASE);
    write(src,1u);
    write(src+2,~0x8007u);
    return (loadGpuClock(src+2)&1u)==0u;
}
