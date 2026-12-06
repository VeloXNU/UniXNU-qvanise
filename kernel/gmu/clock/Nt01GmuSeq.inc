static void inspectGmuSequencers(IOService *nub,volatile uint32_t *cm3,uint32_t *e){
    seqObservation[0]=1;seqObservation[1]=loadGpuClock(cm3);seqObservation[54]=loadGpuClock(cm3+0x1c);
    if(seqObservation[1]!=1 || (seqObservation[54]&511u))return;
    IOMemoryMap *r=nullptr,*p=nullptr;
    auto readOnlyPage=[&](unsigned idx,uint64_t pa)->IOMemoryMap*{
        auto md=nub->getDeviceMemoryWithIndex(idx);
        if(!md || md->getLength()!=4096)return nullptr;
        IOMemoryMap *m=md->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        if(!m)return nullptr;
        if(m->getLength()!=4096 || m->getPhysicalAddress()!=pa || !m->getVirtualAddress()){m->release();return nullptr;}
        return m;
    };
    r=readOnlyPage(3,0x3d50000);p=readOnlyPage(4,0xb284000);
    if(r && p){
        constexpr uint16_t indices[]={4,11,14,13,16,15,18,17,256,8,9,10,340,341,342,343,344,257};
        auto rs=reinterpret_cast<volatile uint32_t*>(r->getVirtualAddress());
        auto pd=reinterpret_cast<volatile uint32_t*>(p->getVirtualAddress());
        for(unsigned n=0;n<2;n++){
            unsigned base=4+20*n;
            for(unsigned k=0;k<18;k++)seqObservation[base+k]=loadGpuClock(rs+indices[k]);
            seqObservation[base+18]=loadGpuClock(pd+(0x1148-0x1000)); // seq start
            seqObservation[base+19]=loadGpuClock(pd+(0x1140-0x1000)); // PDC enable
            if(!n)IODelay(5);
        }
        seqObservation[56]=nt01_gmu_route_snapshot(seqObservation+44,10);
        seqObservation[2]=loadGpuClock(cm3);seqObservation[55]=loadGpuClock(cm3+0x1c);
        seqObservation[3]=memcmp(seqObservation+4,seqObservation+24,20*sizeof(uint32_t))==0;
constexpr uint32_t initWords[]={0xeaaae5a0,0xe1a1ebab,0xa2e0a581,0xecac82e2,0x0020edad};
        const bool quiet=seqObservation[3] && !seqObservation[21] && loadGpuClock(cm3)==1 && !(loadGpuClock(cm3+0x1c)&511u);
        bool originalEmpty=true,already=true;
        for(unsigned j=0;j<5;j++){originalEmpty=originalEmpty && !seqObservation[16+j];already=already && seqObservation[16+j]==initWords[j];}
        unsigned action=0,active=0,restored=0;
        if(quiet && already){action=1;active=31;restored=31;}
        else if(quiet && originalEmpty){
            auto md=nub->getDeviceMemoryWithIndex(3);
            IOSubMemoryDescriptor *part=md?IOSubMemoryDescriptor::withSubRange(md,0x550,20,kIODirectionInOut):nullptr;
            IOMemoryMap *v=part?part->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(part)part->release();
            if(v && v->getPhysicalAddress()==0x3d50550 && v->getLength()==20 && v->getVirtualAddress()){
                auto ram=reinterpret_cast<volatile uint32_t*>(v->getVirtualAddress());
                bool stillCold=!loadGpuClock(rs+257) && loadGpuClock(cm3)==1;
                for(unsigned j=0;j<5;j++)stillCold=stillCold && !loadGpuClock(ram+j);
                if(stillCold){
                    for(unsigned j=0;j<5;j++)write(ram+j,initWords[j]);
                    for(unsigned j=0;j<5;j++)if(loadGpuClock(ram+j)==initWords[j])active|=1u<<j;
                    if(loadGpuClock(rs+257) || loadGpuClock(cm3)!=1)keep(e,42);
                    for(unsigned j=0;j<5;j++)write(ram+j,seqObservation[16+j]);
                    for(unsigned j=0;j<5;j++)if(loadGpuClock(ram+j)==seqObservation[16+j])restored|=1u<<j;
                    if(restored!=31 || loadGpuClock(rs+257) || loadGpuClock(cm3)!=1)keep(e,43);
                    action=2;
                }
            }
            if(v)v->release();
        }else if(quiet){action=3;}
        seqObservation[40]=action;seqObservation[41]=active;seqObservation[42]=restored;
        seqObservation[43]=loadGpuClock(rs+257);
        nt01_gmu_bcm_parameters(seqObservation+24);
        seqObservation[0]=2;
    }
    if(r)r->release();
    if(p)p->release();
}
