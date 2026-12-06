#include "Nt01AhbCounter.h"
namespace {
struct Nt01DebugBus {
    volatile uint32_t *words;
    uint32_t read(unsigned reg) {
        uint32_t value=words[reg/4];__asm__ volatile("dmb oshld" ::: "memory");return value;
    }
    void write(unsigned reg,uint32_t value) {
        words[reg/4]=value;__asm__ volatile("dsb sy" ::: "memory");
    }
    uint64_t now() {
        uint64_t tick;
        __asm__ volatile("isb" ::: "memory");
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(tick) : : "memory");
        return tick;
    }
    void pause() {__asm__ volatile("yield");}
};
}
void Nt01GccDisplayClock::measureDisplayAHB(uint32_t *out,unsigned selector) {
    IOService *nub=getProvider();
    out[0]=Nt01Ahb::Owner;
    if(isInactive() || !gccAperture(nub))return;
    if((selector!=0x6d && selector!=0x6f) || readGate(nub,gateOffset,out[17])!=kIOReturnSuccess || !(out[17]&1))return;
    if(!nub->open(this))return;
    IODeviceMemory *sub=IODeviceMemory::withSubRange(nub->getDeviceMemoryWithIndex(0),0x62000,0x50);
    IOByteCount len=0;
    IOMemoryMap *m=nullptr;
    if(sub && sub->getPhysicalSegment(0,&len,kIOMemoryMapperNone)==0x162000 && len>=0x50)
        m=sub->map(kIOMapAnywhere|kIOMapInhibitCache);
    if(m && m->getLength()==0x50 && m->getPhysicalAddress()==0x162000 && m->getVirtualAddress()){
        Nt01DebugBus bus{reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress())};
        uint64_t rate=0;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(rate));
        if(rate<=UINT32_MAX)Nt01Ahb::run(bus,out,static_cast<uint32_t>(rate),selector);

    }
    if(m)m->release();if(sub)sub->release();nub->close(this);
}
extern "C" void nt01_measure_display_ahb(uint32_t *out,unsigned selector) {
    out[0]=Nt01Ahb::Initial;
    IORegistryEntry *entry=IORegistryEntry::fromPath("/arm-io/nt01-gcc",gIODTPlane);
    auto nub=OSDynamicCast(IOPlatformDevice,entry);OSIterator *it=nub?nub->getClientIterator():nullptr;
    Nt01GccDisplayClock *candidate=nullptr;
    if(it){
        while (auto obj=it->getNextObject()){
            auto val=OSDynamicCast(Nt01GccDisplayClock,obj);
            if (val && !val->isInactive() && val->getProvider()==nub){
                if(candidate){candidate=nullptr;break;}
                candidate=val;
            }
        }
        if(candidate)candidate->measureDisplayAHB(out,selector);it->release();
    }
    if(entry)entry->release();
}
