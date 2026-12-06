// Evaluate the vendor's gen7_9_1 cold boot configuration while CM3 is held.
#include "Nt01GmuTimebase.inc"
static void inspectBootConfig(IOService *nub,volatile uint32_t *cm3,uint32_t *e){
    auto s=bootConfigObservation;s[0]=0x42434631;s[1]=1;
    SeqLease core,ao,cache,gbif,misc;
    if(!core.open(nub,2,0,4096,0x3d7e000) || !ao.open(nub,5,0xc44,4,0x3d8ec44) ||
       !cache.open(nub,6,0,64,0x3d7d000) || !gbif.open(nub,7,0x114,4,0x3d0f114) ||
       !misc.open(nub,8,0x200,8,0x3d9e200))return;
    if(loadGpuClock(cm3)!=1 || (loadGpuClock(cm3+0x1c)&511))return;
    // The timer is sampled only. A later normal CX timer owner must sync it
    // using the vendor 16-sample calibration before releasing CM3.
    s[42]=loadGpuClock(misc.p);s[43]=loadGpuClock(misc.p+1);
    volatile uint32_t *reg[]={core.p+0xf1,core.p+0xf0,core.p+1,ao.p,core.p+0x2d,
                              gbif.p,core.p+0x1ce,core.p+0x1cf,cache.p+15,cache.p,cache.p+1};
    constexpr uint32_t chipRev=(7u<<24)|(9u<<16)|(1u<<8);
    constexpr uint32_t want[]={1,1,2,0x80000000u|(0x32u<<18)|0x8a0,0x4052,0,0,chipRev,1,1,1};
    constexpr unsigned count=sizeof(want)/sizeof(want[0]);
    unsigned applied=0;s[1]=2;
    for(unsigned i=0;i<count;++i)s[4+i]=loadGpuClock(reg[i]);
    for(unsigned i=0;i<count;++i){
        if(loadGpuClock(cm3)!=1)keep(e,56);
        if(s[4+i]!=want[i])write(reg[i],want[i]);
        ++applied;
        s[15+i]=loadGpuClock(reg[i]);
        if(s[15+i]!=want[i])break;
        s[2]|=1u<<i;
    }
    if(s[2]==2047){
        withTimebase(misc.p,core.p+0x80,[&]{
            withScratch(cm3,e,[&]{withActiveIrqs(nub,cm3,e,[&]{tryHandshake(nub,core.p,e);});});
        });
    }
    auto o=handshakeObservation;
    const bool stopped=o[1]==25;
    uint32_t before[11]{};
    for(unsigned i=0;i<count;i++){restoreOriginal[i]=s[4+i];before[i]=loadGpuClock(reg[i]);}
    if(stopped)o[56]=before[6];
    for(unsigned n=applied;n>0;--n){
        unsigned i=n-1;
        // Every entry is a documented boot configuration register. Only the
        // log write pointer and exact known cold CM3_CFG are also owned when
        // firmware changes a value which our pre-start configuration did not write.
        const bool changedByOwner=s[4+i]!=want[i];
        const bool logPointer=stopped && i==6;
        const bool cm3Config=stopped && i==4 && s[4+i]==0x4052 && before[i]==0x4012;
        if(before[i]!=s[4+i] && (changedByOwner||logPointer||cm3Config))write(reg[i],s[4+i]);
    }
    for(unsigned i=0;i<count;i++){
        s[26+i]=loadGpuClock(reg[i]);
        if(s[26+i]==s[4+i])s[3]|=1u<<i;
        o[29+i]=before[i];o[i<8?40+i:51+i-8]=s[26+i];
    }
    o[54]=s[3];o[55]=0x434c3131;publishColdOriginal();
    if(s[3]!=2047){handshakePhase(57);keep(e,57);}
    handshakePhase(26);
    s[37]=loadGpuClock(cm3);s[38]=loadGpuClock(cm3+0x1c);
    s[39]=seqObservation[51];s[40]=seqObservation[52];
    s[1]=3;
}
