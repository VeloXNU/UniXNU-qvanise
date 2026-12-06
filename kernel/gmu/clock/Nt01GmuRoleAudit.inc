static unsigned checkedGmuLeaves(uint32_t va,unsigned bytes,IOBufferMemoryDescriptor *md,unsigned flags){
    using namespace Nt01GmuBacking;
    if(!md || !bytes || (bytes&4095))return 0;
    auto provider=aperture.pages;constexpr uint64_t mask=0x0000fffffffff000ULL;
    uint64_t attrs=(1u<<11)|(1u<<10)|(2u<<8)|3u;
    if(!(flags&ArmSmmu4KWrite))attrs|=1u<<7;
    if(!(flags&ArmSmmu4KExecute))attrs|=3ULL<<53;
    unsigned nr=0;
    for(unsigned pos=0;pos<bytes;pos+=4096){
        uint64_t table=pageState.tables.root_physical,leaf=0;
        for(unsigned l=pageState.tables.start_level;l<=3;l++){
            auto v=provider->find(provider->cookie,table);if(!v)break;
            auto desc=v[((va+pos)>>(12u+9u*(3u-l)))&511u];
            if((desc&3)!=3)break;
            if(l==3){leaf=desc;break;}
            table=desc&mask;
        }
        IOByteCount span=0;auto pa=md->getPhysicalSegment(pos,&span,kIOMemoryMapperNone);
        if(!pa || span<4096 || leaf!=(pa|attrs))break;
        ++nr;
    }
    return nr;
}
template<class Ready> static void withScratch(volatile uint32_t *cm3,uint32_t *e,Ready ready){
    using namespace Nt01GmuBacking;
    uint32_t s[57]{};bzero(s,57*sizeof(*s));s[0]=1;s[25]=static_cast<uint32_t>(pageState.tables.leaf_pages);s[38]=loadGpuClock(cm3);
    const auto *back=get();
    if(s[25]!=143 || s[38]!=1 || !back || back->layout.count!=6)return;
    unsigned end=0;
    for(unsigned i=0;i<6;i++){
        const auto &r=back->layout.ranges[i];unsigned perm=0;
        if(!Nt01GmuMapping::firmwareRangeRole(r.address,r.requested,perm))return;
        s[1+i]=r.address;s[7+i]=perm;s[19+i]=r.length/4096;
        s[13+i]=checkedGmuLeaves(r.address,r.length,back->memory[i],perm);
        if(s[13+i]!=s[19+i])return;
        if(r.address<0x10000000 && r.address+r.length>end)end=r.address+r.length;
    }
    // Both 4K scratch objects are GMU_CACHE allocations for gen7_9_1 warmboot.
    // Keep them separate from the executable code area and existing log/HFI VA.
    if(!end || (end&4095) || end>=0x10000000u-8192)return;
    s[0]=2;NativeAdrenoMemory scratch[2];uint64_t handles[2]{};bool allocated[2]{};
    for(unsigned i=0;i<2;i++){
        const unsigned va=end+i*4096;unsigned flags=11;s[26+i]=va;
        s[34]=static_cast<uint32_t>(scratch[i].allocate(4096,Nt01GmuBacking::aperture.config.output_bits,false,4096));if(s[34])break;
        allocated[i]=true;auto md=scratch[i].descriptor();
        auto w=md?static_cast<uint32_t*>(md->getBytesNoCopy()):nullptr;
        if(!w || md->getLength()!=4096)break;
        bzero(w,4096);
        s[34]=static_cast<uint32_t>(Nt01GmuMapping::vm.map(&scratch[i],0,va,flags,0,2,&handles[i]));
        if(s[34] || !handles[i]){
            if(Nt01GmuMapping::vm.poisoned() || scratch[i].quarantined())keep(e,47);
            break;
        }
        s[28+i]=checkedGmuLeaves(va,4096,md,flags);
        if(s[28+i]!=1)break;
        bool clean=true;auto view=static_cast<volatile uint32_t*>(w);
        for(unsigned j=0;j<1024;j++)if(view[j]){clean=false;break;}
        if(!clean)break;s[30]|=1u<<i;
    }
    s[31]=static_cast<uint32_t>(pageState.tables.leaf_pages);
    handshakeObservation[7]=s[31];
    if(s[30]==3 && s[31]==145){activeWarmbootScratch=s[26];ready();activeWarmbootScratch=0;}
    for(unsigned n=2;n>0;n--){auto i=n-1;
        if(handles[i] && Nt01GmuMapping::vm.unmap(handles[i]))keep(e,48);
        if(allocated[i] && scratch[i].release())keep(e,49);
    }
    s[32]=static_cast<uint32_t>(pageState.tables.leaf_pages);s[33]=loadGpuClock(cm3);
    s[35]=loadGpuClock(cm3+0x1c);
    s[0]=s[30]==3 && s[31]==145 && s[32]==143 && s[33]==1 && !(s[35]&511)?4:3;
}
