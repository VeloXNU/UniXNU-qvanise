#include "RscCapabilities.inc"
// Inspect an already published platform nub. No RSC/GIC mapping, no IRQ request.
extern "C" bool armcpu_spi_observe(uint32_t, uint32_t *, uint64_t *);
extern "C" void nt01_rsc_resources(uint32_t *out,uint32_t *caps)
{
    IORegistryEntry *entry = IORegistryEntry::fromPath("/arm-io/nt01-rsc-drv2", gIODTPlane);
    if (!entry) return;
    auto nub = OSDynamicCast(IOPlatformDevice, entry);
    if (nub && isString(nub, "compatible", "nt01,rpmh-rsc-drv2") &&
        isString(nub, "nt01,source-path", "/soc/rsc@17a00000/drv@2")) {
        out[0] = 1;
        out[1] = nub->getResources();
        out[2] = nub->getDeviceMemoryCount();
        if (out[1]==kIOReturnSuccess && out[2]==1) {
            auto mem = nub->getDeviceMemoryWithIndex(0);
            IOByteCount len=0;
            if (mem && mem->getLength()==0x10000) {
                const auto address=mem->getPhysicalSegment(0,&len,kIOMemoryMapperNone);
                if (address==0x17a20000 && len==0x10000) {
                    out[3]=static_cast<uint32_t>(address);
                    out[4]=static_cast<uint32_t>(len);
                }
            }
        }
        OSData *irq=OSDynamicCast(OSData,nub->getProperty("interrupts"));
        static const uint32_t spec[3]={0,5,4};
        if (irq && irq->getLength()==sizeof(spec) && !memcmp(irq->getBytesNoCopy(),spec,sizeof(spec))) {
            out[5]=32+spec[1];
            uint64_t delivered=0;
            out[6]=armcpu_spi_observe(out[5],out+7,&delivered);
            out[8]=static_cast<uint32_t>(delivered);
            out[9]=static_cast<uint32_t>(delivered>>32);
        }
        OSIterator *it=nub->getClientIterator();
        if (it) {
            out[10]=1;
            while (auto obj=it->getNextObject()) {
                auto client=OSDynamicCast(IOService,obj);
                if (client && !client->isInactive() && client->getProvider()==nub) ++out[11];
            }
            it->release();
        }
        queryRscCapabilities(nub,out,caps);
    }
    entry->release();
}
