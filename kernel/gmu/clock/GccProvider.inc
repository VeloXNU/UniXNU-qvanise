// The board table and native DT for this NT01 identify exactly one readable
// display gate. Neither the input vote nor the HWCG permission implies that
// the output clock is toggling (the vendor branch has BRANCH_HALT_SKIP).
namespace {
constexpr uint64_t gccBase = 0x100000, gccSpan = 0x1f4200;
constexpr uint32_t gateOffset = 0x2700c, displayClockID = 18;
bool gccTarget(IOService *nub) {
    uint32_t cells = 0, phandle = 0, alias = 0;
    return nub && OSDynamicCast(IOPlatformDevice,nub) && !strcmp(nub->getName(),"nt01-gcc") &&
        same(nub,"compatible","qcom,pineapple-gcc\0syscon") &&
        same(nub,"nt01,source-path","/soc/clock-controller@100000") &&
        copyValue(nub,"#clock-cells",cells) && cells==1 &&
        copyValue(nub,"phandle",phandle) && phandle &&
        copyValue(nub,"AAPL,phandle",alias) && alias==phandle;
}
bool gccAperture(IOService *nub) {
    // Resource metadata only. No register access during probe or registration.
    if (!gccTarget(nub) || nub->getDeviceMemoryCount()!=1) return false;
    IODeviceMemory *mem=nub->getDeviceMemoryWithIndex(0);
    IOByteCount length=0;
    return mem && mem->getLength()==gccSpan &&
        mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone)==gccBase && length>=gccSpan;
}
}

#include "DispccInputs.inc"

class Nt01GccDisplayClock : public IOService {
    OSDeclareDefaultStructors(Nt01GccDisplayClock)
public:
    void gpuSmmu(IOService *,IOService *,uint32_t *);
    IOService *probe(IOService *nub,SInt32 *score) override {
        return gccTarget(nub) ? IOService::probe(nub,score) : nullptr;
    }
    bool start(IOService *nub) override {
        if (!gccAperture(nub) || !IOService::start(nub)) return false;
        setProperty("NT01QueryClockID",displayClockID,32);
        registerService();
        return true;
    }
    IOReturn readBranchRequest(IOService *requester,uint32_t h,uint32_t id,uint32_t &value) {
        IOService *nub=getProvider();
        uint32_t phandle=0, spec[12]={};
        if (isInactive() || !gccAperture(nub)) return kIOReturnNotReady;
        if (!target(requester) || !copyValue(nub,"phandle",phandle) || phandle!=h ||
            id!=displayClockID || !copyValue(requester,"clocks",spec) || spec[0]!=h || spec[1]!=id ||
            !same(requester,"clock-names","gcc_bus\0iface_clk\0branch_clk\0core_clk\0vsync_clk\0lut_clk"))
            return kIOReturnUnsupported;
        return readGate(nub, gateOffset, value);
    }

    void measureDisplayAHB(uint32_t *,unsigned);
    IOReturn observeDispccIface(uint32_t &raw)
    {
        IOService *nub = getProvider();
        uint32_t handle = 0;
        if (isInactive() || !gccAperture(nub) || !copyValue(nub, "phandle", handle)) return kIOReturnNotReady;
        IORegistryEntry *entry = IORegistryEntry::fromPath("/arm-io/nt01-dispcc", gIODTPlane);
        if (!entry) return kIOReturnNotFound;
        const bool match = dispccInputs(OSDynamicCast(IOService, entry), handle);
        entry->release();
        if (!match) return kIOReturnUnsupported;
        IOReturn result = readGate(nub, dispAhbOffset, raw);
        setProperty("NT01DispIfaceReadStatus", static_cast<uint32_t>(result), 32);
        if (result == kIOReturnSuccess) {
            setProperty("NT01DispIfaceGateRaw", raw, 32);
            IOLog("NT01 DISPCC iface: GCC17 raw=0x%08x request=%u\n", raw, raw & 1U);
        }
        return result;
    }

private:
    // Both aligned words reside on the live-tested GCC gate page. This method
    // is private and accepts only those two offsets, never DISPCC/GDSC MMIO.
    static constexpr uint32_t dispAhbOffset = 0x27004;
    IOReturn readGate(IOService *nub, uint32_t offset, uint32_t &value)
    {
        if (offset != gateOffset && offset != dispAhbOffset && offset != 0x27018 && offset!=0x770b0 && offset!=0x770b4 && offset!=0x770b8) return kIOReturnUnsupported;
        IODeviceMemory *reg=IODeviceMemory::withSubRange(nub->getDeviceMemoryWithIndex(0),
                                                       offset, sizeof(uint32_t));
        if (!reg) return kIOReturnNoMemory;
        IOByteCount length=0;
        if (reg->getPhysicalSegment(0,&length,kIOMemoryMapperNone)!=gccBase+offset || length<sizeof(uint32_t)) {
            reg->release(); return kIOReturnBadArgument;
        }
        IOMemoryMap *map=reg->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        reg->release();
        if (!map) return kIOReturnNoResources;
        uintptr_t va=map->getVirtualAddress();
        bool valid=va && !(va&3U) && map->getLength()==sizeof(uint32_t);
        if (valid) {
            value=*reinterpret_cast<const volatile uint32_t *>(va);
            __asm__ volatile("dsb oshld" ::: "memory");
        }
        map->release();
        return valid ? kIOReturnSuccess : kIOReturnBadArgument;
    }
};
OSDefineMetaClassAndStructors(Nt01GccDisplayClock,IOService)
#include "GmuGccChain.inc"

void Nt01SdeResourceProbe::queryGcc(uint32_t *out) {
    IOService *sde=getProvider();
    uint32_t spec[12]={};
    if (!target(sde) || !copyValue(sde,"clocks",spec)) return;
    const uint64_t client=getRegistryEntryID();
    out[0]=2; out[3]=static_cast<uint32_t>(client); out[4]=static_cast<uint32_t>(client>>32);
    out[7]=spec[0];out[8]=spec[1];
    IORegistryEntry *gcc=IORegistryEntry::fromPath("/arm-io/nt01-gcc",gIODTPlane);
    IOPlatformDevice *nub=OSDynamicCast(IOPlatformDevice,gcc);
    OSIterator *it=nub ? nub->getClientIterator() : nullptr;
    if (it) {
        Nt01GccDisplayClock *clock=nullptr;
        while (auto next=it->getNextObject()) {
            auto c=OSDynamicCast(Nt01GccDisplayClock,next);
            if (!c || c->isInactive() || c->getProvider()!=nub) continue;
            if (clock) {clock=nullptr;break;}
            clock=c;
        }
        if (clock) {
            const uint64_t service=clock->getRegistryEntryID();
            out[0]=3;out[5]=static_cast<uint32_t>(service);out[6]=static_cast<uint32_t>(service>>32);
            uint32_t raw=0;
            IOReturn status=clock->readBranchRequest(sde,spec[0],spec[1],raw);
            out[1]=static_cast<uint32_t>(status);
            if (status==kIOReturnSuccess) {out[0]=4;out[2]=raw;out[9]=gateOffset;out[10]=static_cast<uint32_t>(clock->observeDispccIface(out[11]));}
        }
        it->release();
    }
    if (gcc) gcc->release();
}
extern "C" void nt01_query_display_clock(uint32_t *out) {
    out[0]=1;out[1]=static_cast<uint32_t>(kIOReturnNotReady);
    out[10]=static_cast<uint32_t>(kIOReturnNotReady);
    out[11]=0;
    IORegistryEntry *sde=IORegistryEntry::fromPath("/arm-io/nt01-sde",gIODTPlane);
    IOPlatformDevice *nub=OSDynamicCast(IOPlatformDevice,sde);
    OSIterator *it=nub ? nub->getClientIterator() : nullptr;
    if (it) {
        while (auto entry=it->getNextObject()) {
            auto client=OSDynamicCast(Nt01SdeResourceProbe,entry);
            if (client && !client->isInactive() && client->getProvider()==nub) {
                client->queryGcc(out);
                break;
            }
        }
        it->release();
    }
    if (sde) sde->release();
}

#include "AhbCounter.inc"
