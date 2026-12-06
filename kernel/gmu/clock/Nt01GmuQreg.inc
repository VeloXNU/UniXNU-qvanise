template<class Ready> static void inspectHfiRegisters(IOService *nub, volatile uint32_t *cm3,
                                volatile uint32_t *dtcm, uint32_t address, uint32_t *e, Ready ready)
{
    auto inside = __atomic_load_n(&clockEvidence, __ATOMIC_ACQUIRE);
    if (!inside || !nub || !address) return;
    volatile uint32_t *out = inside + 0x160 / 4;
    uint32_t fields[20]{};
    auto publish = [&](uint32_t stage) {
        fields[0] = stage;
        out[0] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        out[1] = inside[1]; out[2] = ~inside[1]; out[3] = 1;
        for (unsigned j = 0; j < 20; ++j) out[4+j] = fields[j];
        __asm__ volatile("dsb sy" ::: "memory");
        out[0] = 0x51524731;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    fields[1] = address;
    fields[2] = loadGpuClock(cm3); fields[3] = loadGpuClock(cm3+0x1c);
    publish(1);
    if (fields[2] != 1 || (fields[3] & 0x1ff)) return;
    constexpr uint32_t expected[] = {0x40020014,0xffffffff,0x40020010,0,0x20060001};
    bool match = true;
    for (unsigned i=0; i<5; ++i) {
        fields[4+i] = loadGpuClock(dtcm+0xfe0/4+i);
        match = match && fields[4+i]==expected[i];
    }
    publish(2);
    if (!match) return;
    auto parent = nub->getDeviceMemoryWithIndex(2);
    IOSubMemoryDescriptor *part = parent ? IOSubMemoryDescriptor::withSubRange(parent,0x610,8,kIODirectionInOut) : nullptr;
    IOMemoryMap *view = part ? part->map(kIOMapAnywhere|kIOMapInhibitCache) : nullptr;
    if (part) part->release();
    if (!view) return;
    struct Release { IOMemoryMap *v; ~Release(){ v->release(); } } lease{view};
    if (view->getLength()!=8 || view->getPhysicalAddress()!=0x03d7e610 || !view->getVirtualAddress()) return;
    auto q = reinterpret_cast<volatile uint32_t *>(view->getVirtualAddress());
    fields[9] = loadGpuClock(q); fields[10] = loadGpuClock(q+1);
    publish(3);
    if (fields[9] || fields[10] || loadGpuClock(cm3)!=1) return;
    write(q+1,address); fields[11]=loadGpuClock(q+1);
    if (fields[11]==address) write(q,1);
    fields[12]=loadGpuClock(q); fields[13]=loadGpuClock(q+1);
    fields[14]=loadGpuClock(cm3); fields[15]=loadGpuClock(cm3+0x1c);
    publish(4);
    if (fields[14]!=1 || (fields[15]&0x1ff)) keep(e,37);
    if (fields[11]==address && fields[12]==1 && fields[13]==address) ready();
    write(q,0); write(q+1,0);
    fields[16]=loadGpuClock(q); fields[17]=loadGpuClock(q+1);
    fields[18]=loadGpuClock(cm3); fields[19]=loadGpuClock(cm3+0x1c);
    if(!tableTrace[0])publish(5);
    if (fields[16] || fields[17] || fields[18]!=1 || (fields[19]&0x1ff)) keep(e,38);
} 
