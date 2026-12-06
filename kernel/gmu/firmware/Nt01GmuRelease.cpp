#include "Nt01GmuRelease.h"
#include "NativeAdrenoFirmware.h"
#include "AdrenoFirmware.h"

namespace Nt01GmuRelease {
static const NativeAdrenoFirmwareRules rules[] = {
#include "ReleasePins.inc"
};
static const AdrenoFirmwareRegion memory[] = {
    {0,0x4000,0},{0x4000,0xffc000,1},{0x10004000,0x4000,2},{0x60000000,0x20000000,3}
};
static bool classify(uint32_t address,uint32_t size,Region &region) {
    if (!size) return false;
    for (const auto &r:memory) {
        if (address>=r.address && static_cast<uint64_t>(address)-r.address+size<=r.bytes) {
            region=static_cast<Region>(r.identifier);
            return true;
        }
    }
    return false;
}
Status prepare(uint32_t chip,const Images &images,Prepared &out) {
    if (chip!=0x43051401) return Status::WrongChip;
    const Blob blobs[]={images.gmu,images.sqe,images.aqe};
    for (unsigned i=0;i<3;++i) {
        if (!blobs[i].data || blobs[i].size!=rules[i].bytes) return Status::InvalidInput;
        NativeAdrenoFirmwareView view{};
        if (NativeAdrenoFirmware::validate(blobs[i].data,blobs[i].size,&rules[i],&view)!=kIOReturnSuccess)
            return Status::InvalidDigest;
    }
    AdrenoFirmwareBlock blocks[16]{};
    size_t count=0;
    if (AdrenoFirmwarePlanGmu(images.gmu.data,images.gmu.size,memory,4,blocks,16,&count)!=AdrenoFirmwareSuccess)
        return Status::InvalidLayout;
    Prepared plan{};
    plan.images=images;
    for (size_t i=0;i<count;++i) {
        const auto &b=blocks[i];
        Region region;
        if (b.bytes) {
            if (!classify(b.address,b.bytes,region)) return Status::InvalidLayout;
            plan.loads[plan.loadCount++]={region,b.address,{images.gmu.data+b.payload_offset,b.bytes}};
        } else {
            if (plan.loadCount || (b.type!=1 && b.type!=7) || !classify(b.address,b.value,region))
                return Status::InvalidLayout;
            plan.requirements[plan.requirementCount++]={region,b.address,b.value,b.type==7};
        }
    }
    if (!plan.loadCount || !plan.requirementCount) return Status::InvalidLayout;
    out=plan;
    return Status::Ok;
}
}
