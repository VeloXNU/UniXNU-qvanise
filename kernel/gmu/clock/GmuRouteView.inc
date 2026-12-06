static void nt01ObserveGmuRoute(NativeAdrenoSmmuService *driver,volatile uint32_t *regs,uint32_t *o){
    using namespace Nt01GmuRoute;
    IOService *n=driver->getProvider();
    if(!n||!n->isOpen(driver)||!same(n,"nt01,source-path","/soc/kgsl-smmu@3da0000"))return;
    o[36]=1;
    if(o[20]!=0x4c017e18||o[21]!=0x40000016||o[22]!=0x5511 ||
        memcmp(o+20,o+23,3*sizeof(*o)))return;
    o[37]=loadGpuClock(regs);
    if(o[37]&8)return; // Extended ID layout requires a different decoder.
    o[36]=2;nt01_gpu_trace(o);
    Row rows[24]{};
    auto sample=[&](unsigned i){
        return Row{loadGpuClock(regs+(0x800/4)+i),loadGpuClock(regs+(0xc00/4)+i)};
    };
    for(unsigned i=0;i<24;i++)rows[i]=sample(i);
    for(unsigned i=0;i<24;i++){auto b=sample(i);if(b.match!=rows[i].match || b.config!=rows[i].config)return;}
    auto d=inspect(rows);
    o[38]=d.valid;o[39]=d.fold;o[40]=d.referenced;o[41]=d.hits;o[42]=d.slot;o[43]=d.exact;
    o[44]=d.type;o[45]=d.bank;o[46]=d.bankAliases;o[47]=d.unusedSlot;o[48]=d.unusedFaultSlot;o[49]=d.candidate;
    o[36]=3;nt01_gpu_trace(o);
    uint32_t selected=(d.hits==1 && d.exact && !d.bankAliases)?d.bank:d.candidate;
    if(!selected || selected<3 || selected>22 || (d.hits && selected==d.candidate))return;
    uint32_t idx=selected-1;
    uint32_t g=cell(n,"#global-interrupts");
    auto irqs=OSDynamicCast(OSData,n->getProperty("interrupts"));
    auto gic=boardNub("/arm-io/intc");
    bool linked=gic && link(n,"interrupt-parent",gic);if(gic)gic->release();
    if(!linked || g!=1 || !irqs || irqs->getLength()!=26*3*4)return;
    auto descriptors=static_cast<const uint32_t*>(irqs->getBytesNoCopy());
    if(descriptors[0] || descriptors[2]!=4 || descriptors[(g+idx)*3] || descriptors[(g+idx)*3+2]!=4)return;
    uint32_t slots=0;uint64_t count=0;
    o[50]=selected;o[51]=32+descriptors[1];o[52]=32+descriptors[(g+idx)*3+1];
    if(armcpu_spi_observe(o[51],&slots,&count)){o[53]=1;o[54]=slots;}
    slots=0;count=0;
    if(armcpu_spi_observe(o[52],&slots,&count)){o[55]=1;o[56]=slots;}
    o[36]=4;nt01_gpu_trace(o);
    // Limit reads to the single preselected bank. Never inspect page-table
    // pointers or ASIDs of preexisting users; preserve all register state.
    const unsigned offset=(0x20000+4096*idx)/4;
    o[57]=loadGpuClock(regs+offset);
    // A bank merely suggested by the bitmap may still be enabled. Do not
    // touch its fault state or treat it as free when this is the case.
    if(!d.hits && (o[57]&1)){o[36]=5;return;}
    o[58]=loadGpuClock(regs+offset+0x58/4);
    o[59]=loadGpuClock(regs+offset);
    o[60]=d.hits?1:2;o[36]=6;
}
