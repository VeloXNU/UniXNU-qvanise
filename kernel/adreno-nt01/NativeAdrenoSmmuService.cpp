/* SPDX-License-Identifier: MIT */
/* GPU SMMU platform node: maps the SMMU register window and publishes its base
 * so the GPU service does not resolve the DT phandle itself. No register is
 * read or written, no context is allocated and no stream is attached; those
 * steps remain with the GPU bring-up and its stream table. */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include "NativeAdrenoSmmuService.h"

OSDefineMetaClassAndStructors(NativeAdrenoSmmuService,IOService)



static bool advertisesSmmu(IOService *provider)
{
    OSObject *property=provider?provider->getProperty("compatible"):nullptr;
    OSData *data=OSDynamicCast(OSData,property);
    if(!data || !data->getBytesNoCopy() || !data->getLength())return false;
    const char *text=static_cast<const char *>(data->getBytesNoCopy());
    const size_t length=data->getLength();
    static const char needle[]="qcom,adreno-smmu";
    for(size_t at=0;at+sizeof(needle)-1<=length;++at) {
        size_t index=0;
        while(index<sizeof(needle)-1 && text[at+index]==needle[index])++index;
        if(index==sizeof(needle)-1)return true;
    }
    return false;
}
IOService *NativeAdrenoSmmuService::probe(IOService *provider,SInt32 *score)
{
    if(!advertisesSmmu(provider))return nullptr;
    if(score)*score=1000;
    return this;
}
bool NativeAdrenoSmmuService::start(IOService *provider)
{
    if(!IOService::start(provider))return false;
    OSData *reg=OSDynamicCast(OSData,provider->getProperty("reg"));
    OSData *address=OSDynamicCast(OSData,provider->getProperty("#address-cells"));
    OSData *size=OSDynamicCast(OSData,provider->getProperty("#size-cells"));
    uint32_t address_cells=2,size_cells=2;
    if(address && address->getLength()>=4)
        address_cells=*static_cast<const uint32_t *>(address->getBytesNoCopy());
    if(size && size->getLength()>=4)
        size_cells=*static_cast<const uint32_t *>(size->getBytesNoCopy());
    bool nt01=!strcmp(provider->getName(),"nt01-gpu-smmu");
    if(nt01) {
        static const char path[]="/soc/kgsl-smmu@3da0000";
        OSData *source=OSDynamicCast(OSData,provider->getProperty("nt01,source-path"));
        if(!source || source->getLength()!=sizeof(path) ||
           memcmp(source->getBytesNoCopy(),path,sizeof(path))) {IOService::stop(provider);return false;}
        // The existing parser consumes original FDT cells, while IOPlatformDevice
        // resolves its native little-endian ADT resource through arm-io/ranges.
        address_cells=size_cells=1;
        reg=OSDynamicCast(OSData,provider->getProperty("nt01,stock-reg"));
    }
    if(!reg || NativeAdrenoBoard::parseReg(
        static_cast<const uint8_t *>(reg->getBytesNoCopy()),reg->getLength(),
        address_cells,size_cells,windows_,NativeAdrenoMaxWindows,&count_)!=kIOReturnSuccess) {
        IOLog("NativeAdrenoSmmu: reg windows are not usable\n");
        count_=0;IOService::stop(provider);
        return false;
    }
    for(size_t index=0;index<count_;++index) {
        IODeviceMemory *memory=nt01?provider->getDeviceMemoryWithIndex(static_cast<unsigned>(index)):getDeviceMemoryWithIndex(static_cast<unsigned>(index));
        if(nt01) {
            IOByteCount length=0;
            if(count_!=1 || windows_[index].base!=0x3da0000 || windows_[index].bytes!=0x40000 ||
               !memory || memory->getLength()!=windows_[index].bytes ||
               memory->getPhysicalSegment(0,&length,kIOMemoryMapperNone)!=windows_[index].base || length!=windows_[index].bytes) {
                stop(provider);return false;
            }
        }
        if(!memory) {
            IOLog("NativeAdrenoSmmu: window %lu has no device memory\n",
                static_cast<unsigned long>(index));
            stop(provider);
            return false;
        }
        maps_[index]=OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere|kIOMapInhibitCache),
            OSNoRetain);
        if(!maps_[index]) {
            IOLog("NativeAdrenoSmmu: window %lu did not map\n",
                static_cast<unsigned long>(index));
            stop(provider);
            return false;
        }
    }
    OSData *bases=OSData::withCapacity(static_cast<UInt32>(count_*sizeof(uint64_t)));
    if(!bases) {stop(provider);return false;}
    for(size_t index=0;index<count_;++index) {
        const uint64_t base=windows_[index].base;
        bases->appendBytes(&base,sizeof(base));
    }
    setProperty("smmu-window-bases",bases);
    bases->release();
    OSData *cells=OSDynamicCast(OSData,provider->getProperty("#iommu-cells"));
    if(cells && cells->getLength()>=4) {
        const uint32_t value=*static_cast<const uint32_t *>(cells->getBytesNoCopy());
        setProperty("iommu-cells",value,32);
    }
    IOLog("NativeAdrenoSmmu: %lu window mapped, no register access\n",
        static_cast<unsigned long>(count_));
    if(nt01 && !provider->open(this)){stop(provider);return false;}
    registerService();
    return true;
}
void NativeAdrenoSmmuService::stop(IOService *provider)
{
    for(auto &map:maps_)map.reset();
    count_=0;
    if(provider && provider->isOpen(this))provider->close(this);
    IOService::stop(provider);
}
