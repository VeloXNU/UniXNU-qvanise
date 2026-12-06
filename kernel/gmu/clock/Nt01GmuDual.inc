// GPUCC has two distinct parents: its private PLL1 runs the GMU RCG, and
// the shared fixed GCC GPLL0 output supplies the HUB RCG through GCC35.
struct GccGmuParentRegister {
    IOMemoryMap *mapping=nullptr;
    volatile uint32_t *reg=nullptr;
    bool open(IODeviceMemory *memory,uint32_t offset,bool writable) {
        IODeviceMemory *sub=memory?IODeviceMemory::withSubRange(memory,offset,4):nullptr;
        if(!sub)return false;
        mapping=sub->map(kIOMapAnywhere|kIOMapInhibitCache|(writable?0:kIOMapReadOnly));
        sub->release();
        if(!mapping||mapping->getLength()!=4||mapping->getPhysicalAddress()!=0x100000ULL+offset)return false;
        reg=reinterpret_cast<volatile uint32_t*>(mapping->getVirtualAddress());
        return reg!=nullptr;
    }
    ~GccGmuParentRegister(){if(mapping)mapping->release();}
};
static void dual(IOService *gcc,IODeviceMemory *gpu,volatile uint32_t *gmu,
                 volatile uint32_t *hub,uint32_t *e) {
    auto h=e+32;h[0]=1;
    auto nub=gcc?gcc->getProvider():nullptr;
    if(!nub||!nub->isOpen(gcc))return;
    auto mem=nub->getDeviceMemoryWithIndex(0);
    GccGmuParentRegister pll,pllVote,srcVote;
    GpuSubWindow leaf;
    if(!pll.open(mem,0,false)||!pllVote.open(mem,0x52020,false)||
       !srcVote.open(mem,0x52000,true)||!leaf.get(gpu,0x9148,4))return;
    auto branch=leaf.address();
    h[1]=loadGpuClock(pll.reg);h[2]=loadGpuClock(pllVote.reg);
    h[3]=loadGpuClock(srcVote.reg);h[5]=loadGpuClock(hub+1);
    h[7]=loadGpuClock(branch);
    h[0]=2;
    constexpr uint32_t parentMask=1U<<15;
    constexpr uint32_t runMask=0x80000003U;
    constexpr uint32_t targetHub=0x100505;
    constexpr uint32_t targetGmu=0x100303;
    // The fixed shared PLL itself must be locked/voted independently. Only
    // the documented GPU parent gate, HUB source and GMU client's HUB leaf
    // may be acquired here. Preserve votes present on entry.
    if(!(h[1]&(1U<<31))||!(h[2]&1)||h[5]||loadGpuClock(gmu+1)!=targetGmu||
       (loadGpuClock(hub)&runMask)!=2)return;
    h[0]=3;
    bool addParent=!(h[3]&parentMask),addLeaf=!(h[7]&1);
    if(addParent){updateGpuClock(srcVote.reg,parentMask,parentMask);IODelay(10);}
    h[4]=loadGpuClock(srcVote.reg);
    bool rootTouched=false,leafTouched=false;
    if(h[4]&parentMask){
        rootTouched=true;
        bool selected=source(hub,targetHub);
        h[6]=loadGpuClock(hub+1);h[0]=4;
        if(selected){
            if(addLeaf){leafTouched=true;updateGpuClock(branch,1,1);}
            bool gated=false;
            for(unsigned i=0;i<200;++i){
                h[8]=loadGpuClock(branch);
                if((h[8]&1)&&(!(h[8]&(1U<<31))||((h[8]>>28)&7)==2)){gated=true;break;}
                IODelay(1);
            }
            h[0]=5;h[9]=loadGpuClock(gmu+1);h[10]=loadGpuClock(hub+1);
            if(gated&&h[9]==targetGmu&&h[10]==targetHub&&(loadGpuClock(hub)&runMask)==2){
                h[0]=6;
                e[7]=measure(gcc,gpu,e,0x1f);
                uint32_t second[64]{};
                bool completed=measure(gcc,gpu,second,0x21);
                h[13]=second[12];h[14]=second[8];h[15]=second[9];
                h[16]=second[10];h[17]=second[11];h[18]=second[18];h[19]=second[13];
                h[11]=loadGpuClock(gmu+1);h[12]=loadGpuClock(hub+1);
                if(e[7]&&completed&&h[11]==targetGmu&&h[12]==targetHub)h[0]=7;
            }
        }
    }
    if(leafTouched){updateGpuClock(branch,1,0);IODelay(10);}
    h[22]=loadGpuClock(branch);
    if((h[22]^h[7])&1)keep(e,21);
    h[20]|=1;
    if(rootTouched&&!source(hub,h[5]))keep(e,22);
    h[23]=loadGpuClock(hub+1);
    if(h[23]!=h[5]||(loadGpuClock(hub)&runMask)!=2)keep(e,23);
    h[20]|=2;
    if(addParent){updateGpuClock(srcVote.reg,parentMask,0);IODelay(10);}
    h[21]=loadGpuClock(srcVote.reg);
    if((h[21]^h[3])&parentMask)keep(e,24);
    h[20]|=4;
}
