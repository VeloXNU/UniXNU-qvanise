// Gen7 HW-scheduler HFI ABI. Use a separate owned buffer while CM3 remains in reset.
#include "Nt01GmuQreg.inc"
#include "Nt01GmuLogs.inc"
static void inspectHfiQueues(uint32_t *t, volatile uint32_t *cm3, IOService *nub, volatile uint32_t *dtcm)
{
    using namespace Nt01GmuBacking;
    constexpr unsigned queues=17, headerWords=6, queueWords=12;
    constexpr unsigned tableWords=headerWords+queues*queueWords;
    constexpr unsigned queueOffset=(tableWords*4+15)&~15u;
    constexpr unsigned bytes=(tableWords*4+16+4096*queues+4095)&~4095u;
    static_assert(bytes==18*4096 && queueOffset==848,"HFI ABI");
    t[22]=1;
    const auto *backing=get();
    if (!backing || loadGpuClock(cm3)!=1 || pageState.tables.leaf_pages!=104) return;
    uint64_t va=0x60000000;
    for(unsigned i=0;i<backing->layout.count;++i){
        const auto &r=backing->layout.ranges[i];
        if(r.address>=0x60000000 && r.address<0x80000000 && va<(uint64_t)r.address+r.length)
            va=(uint64_t)r.address+r.length;
    }
    if ((va&4095) || va+bytes>0x80000000) return;
    t[23]=va;
    NativeAdrenoMemory queue;
    t[24]=queue.allocate(bytes,Nt01GmuBacking::aperture.config.output_bits,false,bytes);
    if(t[24])return;
    uint64_t handle=0;
    auto *md=queue.descriptor();
    auto *w=md?static_cast<uint32_t*>(md->getBytesNoCopy()):nullptr;
    if(w && md->getLength()==bytes){
        bzero(w,bytes);
        w[1]=tableWords;w[2]=headerWords;w[3]=queueWords;w[4]=queues;w[5]=queues;
        for(unsigned id=0;id<queues;++id){
            uint32_t *q=w+headerWords+id*queueWords;
            unsigned priority=id<7?0:id<11?1:id<14?2:id<16?3:4;
            q[0]=1;q[1]=va+queueOffset+4096*id;q[2]=id|(priority<<8);q[3]=1024;
        }
        (void)queue.makeWriteCombined();
        __asm__ volatile("dsb sy":::"memory");
        t[22]=2;
        constexpr unsigned perm=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
        t[24]=Nt01GmuMapping::vm.map(&queue,0,va,perm,0,2,&handle);
        if(!t[24] && handle){
            t[22]=3;
            uint64_t mapped=0;size_t n=0;unsigned flags=0;
            t[24]=Nt01GmuMapping::vm.describe(handle,&mapped,&n,&flags);
            if(!t[24] && mapped==va && n==bytes && flags==perm){
                t[25]=flags;t[26]=pageState.tables.leaf_pages;
                const auto *provider=aperture.pages;
                constexpr uint64_t addressMask=0x0000fffffffff000ULL;
                constexpr uint64_t attributes=(3ULL<<53)|(1u<<11)|(1u<<10)|(2u<<8)|3u;
                for(unsigned pos=0;pos<bytes;pos+=4096){
                    uint64_t table=pageState.tables.root_physical;uint64_t leaf=0;
                    for(unsigned level=pageState.tables.start_level;level<=3;++level){
                        const auto *v=provider->find(provider->cookie,table);
                        if(!v)break;
                        const unsigned shift=12u+9u*(3u-level);
                        const uint64_t desc=v[((va+pos)>>shift)&511u];
                        if((desc&3)!=3)break;
                        if(level==3){leaf=desc;break;}
                        table=desc&addressMask;
                    }
                    IOByteCount span=0;
                    uint64_t pa=md->getPhysicalSegment(pos,&span,kIOMemoryMapperNone);
                    if(!pa || span<4096 || leaf!=(pa|attributes))break;
                    ++t[27];
                }
                constexpr unsigned priorities[]={0,0,0,0,0,0,0,1,1,1,1,2,2,2,3,3,4};
                const volatile uint32_t *view=w;
                if(view[0]==0 && view[1]==210 && view[2]==6 && view[3]==12 && view[4]==17 && view[5]==17){
                    for(unsigned i=0;i<queues;++i){
                        const volatile uint32_t *q=view+6+i*12;
                        bool valid=q[0]==1 && q[1]==va+848+4096*i && q[2]==i+256*priorities[i] && q[3]==1024;
                        for(unsigned j=4;j<12;++j)valid=valid && !q[j];
                        if(!valid)break;
                        ++t[28];
                    }
                }
            }
            if(t[25]==11 && t[26]==122 && t[27]==18 && t[28]==17)
            {
                activeHfiQueue=&queue;
                inspectHfiRegisters(nub,cm3,dtcm,static_cast<uint32_t>(va),t-64,[&]{
                    inspectGmuLogResources(nub,static_cast<uint32_t>(va+bytes),cm3,t-64);
                });
                activeHfiQueue=nullptr;
            }
            t[29]=Nt01GmuMapping::vm.unmap(handle);
            if(t[29])keep(t-64,34);
        } else if(Nt01GmuMapping::vm.poisoned() || queue.quarantined())keep(t-64,35);
    }
    t[30]=pageState.tables.leaf_pages;
    t[31]=queue.release();
    if(t[31])keep(t-64,36);
    if(t[25]==11 && t[26]==122 && t[27]==18 && t[28]==17 && !t[29] &&
       t[30]==104 && !t[31] && loadGpuClock(cm3)==1)t[22]=4;
}
