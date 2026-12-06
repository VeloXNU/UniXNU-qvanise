#include <mach/mach_time.h>
namespace {
template<class T>
T *copyCurrentService(const char *path) {
    IORegistryEntry *entry=IORegistryEntry::fromPath(path,gIODTPlane);
    IOService *nub=OSDynamicCast(IOPlatformDevice,entry);
    OSIterator *it=nub?nub->getClientIterator():nullptr;
    T *found=nullptr;
    if (it) {
        while (auto obj=it->getNextObject()) {
            auto current=OSDynamicCast(T,obj);
            if (!current || current->isInactive() || current->getProvider()!=nub) continue;
            if (found) {found=nullptr;break;}
            found=current;
        }
        if (found) found->retain();
        it->release();
    }
    if (entry) entry->release();
    return found;
}
__attribute__((noinline))
void readActiveStatus(const volatile uint32_t *regs,uint32_t *out) {
    const uint64_t tick=mach_absolute_time();
    out[0]=static_cast<uint32_t>(tick);out[1]=static_cast<uint32_t>(tick>>32);
    out[2]=regs[0xd00/4];out[3]=regs[0xd04/4];
    out[4]=regs[0xd28/4];out[5]=regs[0xd2c/4];
    out[6]=regs[0xfc8/4];out[7]=regs[0xfcc/4];
    out[8]=regs[0x1268/4];out[9]=regs[0x126c/4];
    __asm__ volatile("dmb oshld" ::: "memory");
}
}
uint32_t Nt01RpmhController::readActive(uint32_t *out) {
    auto nub=OSDynamicCast(IOPlatformDevice,getProvider());
    if (!nub || !lock || !nub->isOpen(this) || !rscLegacyConsumersOff()) return 2;
    unsigned handlers=0; uint64_t count=0;
    if (!armcpu_spi_observe(37,&handlers,&count) || handlers) return 3;
    IOLockLock(lock);
    uint32_t stage=4;
    if (available && !transport && !transactions.busyMask() && nub->getDeviceMemoryCount()==1) {
        auto mem=nub->getDeviceMemoryWithIndex(0);IOByteCount length=0;
        if (mem && mem->getLength()==0x10000 && mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone)==0x17a20000 && length==0x10000) {
            constexpr unsigned span=0x1270;
            IOSubMemoryDescriptor *sub=IOSubMemoryDescriptor::withSubRange(mem,0,span,static_cast<IOOptionBits>(kIODirectionIn)|kIOMemoryThreadSafe);
            stage=5;
            IOMemoryMap *map=sub?sub->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapInhibitCache):nullptr;
            if (map && map->getLength()==span && map->getPhysicalAddress()==0x17a20000 && map->getVirtualAddress()) {
                auto regs=reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
                stage=6;
                if (regs[0]==0x00030200 && regs[3]==0x800c8104) {
                    readActiveStatus(regs,out);stage=7;
                }
            }
            if (map) map->release();
            if (sub) sub->release();
        }
    }
    IOLockUnlock(lock);return stage;
}
extern "C" void nt01_active_and_levels(uint32_t *status,uint32_t *levels) {
    auto mgr=copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    status[0]=mgr?mgr->readActive(status+1):1;
    auto db=copyCurrentService<Nt01DisplayCmdDb>("/arm-io/nt01-command-db");
    if (db) {
        for (unsigned i=0;i<4;++i) {
            DisplayCmdDb::Resource row{};
            if (!db->lookup(static_cast<DisplayCmdDb::Rail>(i),row) || row.wordCount>16 || !row.wordCount) continue;
            levels[i]=row.wordCount;
            for (unsigned j=0;j<row.wordCount;++j)
                levels[4+i*8+j/2]|=static_cast<uint32_t>(row.words[j])<<((j%2)*16);
        }
        db->release();
    }
    status[0]|=(mgr?mgr->readActive(status+11):1)<<8;
    if (mgr) mgr->release();
}
