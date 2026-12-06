#include <IOKit/IOSubMemoryDescriptor.h>
#include <pexpert/pexpert.h>

namespace {
bool rscLegacyConsumersOff()
{
    const char * const optIn[]={"wifi","usb","keyboard"};
    for (const char *name : optIn) {
        uint32_t mode=0;
        if (PE_parse_boot_argn(name,&mode,sizeof(mode)) && mode) return false;
    }
    uint32_t adsp=0;
    if (PE_parse_boot_argn("adsp",&adsp,sizeof(adsp)) && adsp && adsp!=3) return false;
    uint32_t video=1;
    return PE_parse_boot_argn("sheng-video",&video,sizeof(video)) && !video;
}

__attribute__((noinline))
void sampleRscCapabilities(const volatile uint32_t *registers, uint32_t *raw)
{
    raw[0]=registers[0];  // Original rpmh_rsc_probe reads DRV_ID from resource base.
    raw[1]=registers[3];  // All three stock layouts use +0xc for the parent/child config.
    __asm__ volatile("dmb oshld" ::: "memory");
}

void queryRscCapabilities(IOPlatformDevice *nub, const uint32_t *observation, uint32_t *result)
{
    result[0]=1;
    if (observation[1] || observation[2]!=1 || observation[3]!=0x17a20000 ||
        observation[4]!=0x10000 || observation[5]!=37 || observation[6]!=1 ||
        observation[7] || observation[10]!=1 || observation[11] || !rscLegacyConsumersOff() ||
        !isString(nub,"nt01,power-domain-source","/soc/psci/cluster-pd")) return;
    result[0]=2;
    IODeviceMemory *device=nub->getDeviceMemoryWithIndex(0);
    if (!device) return;
    IOSubMemoryDescriptor *regs=IOSubMemoryDescriptor::withSubRange(device,0,16,static_cast<IOOptionBits>(kIODirectionIn)|kIOMemoryThreadSafe);
    if (!regs) return;
    result[0]=3;
    IOMemoryMap *map=regs->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapInhibitCache);
    if (map && map->getLength()==16 && map->getPhysicalAddress()==0x17a20000 && map->getVirtualAddress()) {
        sampleRscCapabilities(reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress()),result+1);
        result[0]=4;
    }
    if (map) map->release();
    regs->release();
}
}
