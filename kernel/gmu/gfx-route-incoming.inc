// Include at file scope, before namespace Nt01GmuMapping, under its serialized clock lease.
namespace Nt01GfxRoute {
static uint32_t observation[40];
template<class Read,class Irq>
static void capture(Read read,Irq irq,uint32_t (&w)[40]) {
    for(auto &v:w)v=0;
    w[0]=0x47465831;w[1]=1;
    auto reg=[&](unsigned off){return read(off);};
    w[2]=reg(0);w[3]=reg(0x20);w[4]=reg(0x24);w[5]=reg(0x28);w[6]=reg(0x48);
    if(w[2]!=0x2f0406 || w[3]!=0x4c017e18 || w[4]!=0x40000016 || w[5]!=0x5511 || w[6])return;
    uint32_t match[24],config[24];
    for(unsigned i=0;i<24;i++){match[i]=reg(0x800+4*i);config[i]=reg(0xc00+4*i);}
    for(unsigned i=0;i<24;i++){
        if(match[i]!=reg(0x800+4*i)||config[i]!=reg(0xc00+4*i))return;
        if(!(match[i]>>31)){
            if(!match[i]&&config[i]==0x20000)w[10]|=1u<<i;
            continue;
        }
        w[7]|=1u<<i;
        const unsigned id=match[i]&0x7fff,mask=(match[i]>>16)&0x7fff;
        const unsigned bank=config[i]&255,type=(config[i]>>16)&3;
        if(!type && bank<22)w[8]|=1u<<bank;
        if(!(id&~mask))w[11]|=1u<<i;
        if(!((id^1u)&~mask))w[12]|=1u<<i;
        if(!((id^5u)&~mask))w[13]|=1u<<i;
    }
    w[1]=2;
    // The verified parent is SID5, slot 0, CB2. Extra live routes invalidate this baseline.
    if(w[7]!=1 || w[8]!=4 || w[11] || w[12] || w[13]!=1 ||
       match[0]!=0x80000005 || (config[0]&0x300ff)!=2 || !w[10])return;
    for(unsigned bank=0;bank<2;bank++){
        const unsigned pos=16+8*bank,base=0x20000+bank*4096;
        w[pos]=reg(base);w[pos+1]=reg(base);
        if(w[pos]!=w[pos+1] || (w[pos]&1))continue;
        w[pos+2]=reg(base+0x58);
        w[pos+3]=reg(base+0x58);
        if(w[pos+2]!=w[pos+3] || (w[pos+2]&~0x600u))continue;
        // DT SPI 0x2a5,0x2a6, GIC interrupt IDs 709,710.
        w[pos+4]=709+bank;
        w[pos+5]=irq(w[pos+4],&w[pos+6]);
        if(w[pos+5] && !w[pos+6])w[9]|=1u<<bank;
    }
    w[32]=reg(0);w[33]=reg(0x48);
    if(w[2]!=w[32]||w[33]){w[9]=0;return;}
    w[1]=3;
}
static void observe(volatile uint32_t *regs) {
    capture([&](unsigned off){return loadGpuClock(regs+off/4);},
            [](unsigned id,uint32_t *slots){uint64_t count=0;return armcpu_spi_observe(id,slots,&count);},observation);
}
}
extern "C" unsigned nt01_get_gfx_cb_evidence(uint32_t *out,unsigned capacity) {
    if(!out || capacity<40 || !Nt01GfxRoute::observation[0])return 0;
    memcpy(out,Nt01GfxRoute::observation,sizeof(Nt01GfxRoute::observation));
    return 40;
}
