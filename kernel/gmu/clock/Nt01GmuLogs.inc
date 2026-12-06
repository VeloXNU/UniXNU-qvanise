// Resources firmware needs to log and publish its own trace status (grouped).

#include "Nt01GmuBootConfig.inc"
static void inspectGmuLogResources(IOService *nub, uint32_t base, volatile uint32_t *cm3, uint32_t *e)
{
    using namespace Nt01GmuBacking;
    auto inside=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    constexpr unsigned page=4096, sizes[]={16*page,page,4*page}, flags=11;
    if(!inside || base>0x80000000u-21*page || loadGpuClock(cm3)!=1) return;
    auto out=inside+0x1c0/4;
    uint32_t f[12]={};
    const uint32_t address[]={base,base+16*page,base+17*page};
    for(unsigned i=0;i<3;i++)f[1+i]=address[i];
    auto publish=[&](unsigned stage){
        out[0]=0;__asm__ volatile("dsb sy" ::: "memory");
        out[1]=inside[1];out[2]=~inside[1];out[3]=1;f[0]=stage;
        for(unsigned i=0;i<12;i++)out[4+i]=f[i];
        __asm__ volatile("dsb sy" ::: "memory");out[0]=0x4c4f4731;__asm__ volatile("dsb sy" ::: "memory");
    };
    NativeAdrenoMemory storage[3]; uint64_t handles[3]={}; bool allocated[3]={};
    unsigned done=0;publish(1);
    for(unsigned i=0;i<3;i++){
        f[10]=static_cast<uint32_t>(storage[i].allocate(sizes[i],Nt01GmuBacking::aperture.config.output_bits,false,sizes[i]));
        if(f[10])break;
        allocated[i]=true;
        auto md=storage[i].descriptor();
        auto w=md?static_cast<uint32_t*>(md->getBytesNoCopy()):nullptr;
        if(!w || md->getLength()!=sizes[i])break;
        bzero(w,sizes[i]);
        if(i==1){w[0]=sizes[1]/4;w[2]=address[2];}
        if(i==2){w[1]=0x40000001;w[2]=80;w[3]=sizes[i];w[8]=address[2];w[10]=5;w[11]=1;}
        f[10]=static_cast<uint32_t>(Nt01GmuMapping::vm.map(&storage[i],0,address[i],flags,0,2,&handles[i]));
        if(f[10] || !handles[i]){
            if(Nt01GmuMapping::vm.poisoned() || storage[i].quarantined())keep(e,39);
            break;
        }
        uint64_t va=0;size_t bytes=0;unsigned perm=0;
        f[10]=static_cast<uint32_t>(Nt01GmuMapping::vm.describe(handles[i],&va,&bytes,&perm));
        if(f[10] || va!=address[i] || bytes!=sizes[i] || perm!=flags)break;
        auto provider=aperture.pages;constexpr uint64_t mask=0x0000fffffffff000ULL;
        constexpr uint64_t attrs=(3ULL<<53)|(1u<<11)|(1u<<10)|(2u<<8)|3u;
        for(unsigned pos=0;pos<sizes[i];pos+=page){
            uint64_t table=pageState.tables.root_physical,leaf=0;
            for(unsigned level=pageState.tables.start_level;level<=3;level++){
                auto v=provider->find(provider->cookie,table);if(!v)break;
                auto desc=v[((va+pos)>>(12u+9u*(3u-level)))&511u];
                if((desc&3)!=3)break;
                if(level==3){leaf=desc;break;}table=desc&mask;
            }
            IOByteCount span=0;auto pa=md->getPhysicalSegment(pos,&span,kIOMemoryMapperNone);
            if(!pa || span<page || leaf!=(pa|attrs))break;
            ++f[4+i];
        }
        if(f[4+i]!=sizes[i]/page)break;
        // Read every word including zeroed GMU-owned result fields.
        auto v=static_cast<volatile uint32_t*>(w);
        bool valid=true;
        for(unsigned j=0;j<sizes[i]/4;j++){
            unsigned expected=0;
            if(i==1 && j==0)expected=sizes[1]/4;
            if(i==1 && j==2)expected=address[2];
            if(i==2){if(j==1)expected=0x40000001;if(j==2)expected=80;if(j==3)expected=sizes[2];
                if(j==8)expected=address[2];if(j==10)expected=5;if(j==11)expected=1;}
            if(v[j]!=expected){valid=false;break;}
        }
        if(!valid)break;
        f[7]|=1u<<i;done++;
    }
    f[8]=static_cast<uint32_t>(pageState.tables.leaf_pages);publish(2);

    if(done==3 && f[7]==7 && f[8]==143 && loadGpuClock(cm3)==1){
        // GENERAL_8..11 belong to the same verified GMU register page.
        // Leave the firmware-owned wptr and the chip revision untouched.
        SeqLease regs;
        if(regs.open(nub,2,0x734,16,0x03d7e734)){
            auto logReg=regs.p,vrbReg=regs.p+3;
            auto s=seqObservation;
            s[46]=1;s[47]=loadGpuClock(logReg);s[48]=loadGpuClock(vrbReg);
            s[49]=address[0]|(sizes[0]/page-1);s[50]=address[1];
            if(!s[47] && !s[48]){
                write(vrbReg,s[50]);write(logReg,s[49]);
                s[51]=loadGpuClock(logReg);s[52]=loadGpuClock(vrbReg);
                s[53]=loadGpuClock(cm3);s[54]=loadGpuClock(cm3+0x1c);
                if(s[53]!=1 || (s[54]&511))keep(e,54);
                if(s[51]==s[49] && s[52]==s[50]){
                    if(base>0x80000000u-25*page)keep(e,92);
                    reservedStartGmuVa=base+21*page;
                    handshakePhase(1);
                    if(initNormalGpuService()){handshakePhase(2);inspectBootConfig(nub,cm3,e);}
                    else handshakePhase(3);
                    reservedStartGmuVa=0;
                }
                write(logReg,s[47]);write(vrbReg,s[48]);
                s[55]=loadGpuClock(logReg);s[56]=loadGpuClock(vrbReg);
                if(s[55]!=s[47] || s[56]!=s[48])keep(e,55);
                s[46]=2;
            }
        }
    }
    for(unsigned n=3;n>0;n--){unsigned i=n-1;
        if(handles[i] && Nt01GmuMapping::vm.unmap(handles[i]))keep(e,40);
        if(allocated[i] && storage[i].release())keep(e,41);
    }
    f[9]=static_cast<uint32_t>(pageState.tables.leaf_pages);f[11]=loadGpuClock(cm3);
    if(handshakeObservation[55]==0x434c3131)publishColdOriginal();else publish(done==3 && f[11]==1 && f[9]==122?4:3);
}
