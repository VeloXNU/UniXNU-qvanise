#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include "Nt01SdeChecks.h"
#include "PanelCall.h"
#include <kern/thread.h>
#include <machine/machine_routines.h>

namespace {
template <size_t N>
bool same(IORegistryEntry *entry, const char *key, const char (&expected)[N])
{
    OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
    return data && data->getLength() == N && !memcmp(data->getBytesNoCopy(), expected, N);
}
template <typename T>
bool copyValue(IORegistryEntry *entry, const char *key, T &out)
{
    OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
    if (!data || data->getLength() != sizeof(out)) return false;
    memcpy(&out, data->getBytesNoCopy(), sizeof(out));
    return true;
}

uint32_t owner(unsigned i)
{
    static const char *paths[] = {"/arm-io/nt01-gcc", "/arm-io/nt01-dispcc",
                                  "/arm-io/nt01-mmcx", "/arm-io/intc"};
    IORegistryEntry *entry = IORegistryEntry::fromPath(paths[i], gIODTPlane);
    if (!entry) return 0;
    uint32_t h = 0, alias = 0, cells = 0;
    bool ok = copyValue(entry,"phandle",h) && copyValue(entry,"AAPL,phandle",alias) && h == alias;
    if (i == 0) ok = ok && same(entry, "nt01,source-path", "/soc/clock-controller@100000") &&
        copyValue(entry, "#clock-cells", cells) && cells == 1;
    if (i == 1) ok = ok && same(entry, "nt01,source-path", "/soc/clock-controller@af00000") &&
        copyValue(entry, "#clock-cells", cells) && cells == 1;
    if (i == 2) ok = ok && same(entry, "nt01,source-path", "/soc/rsc@17a00000/drv@2/rpmh-regulator-mmcxlvl/regulator-pm-v8-s1-level") &&
        same(entry, "regulator-name", "pm_v8_s1_level") && same(entry, "qcom,resource-name", "mmcx.lvl");
    if (i == 3) ok = ok && same(entry, "compatible", "arm,gic-v3") &&
        copyValue(entry, "#interrupt-cells", cells) && cells == 3;
    entry->release();
    return ok ? h : 0;
}

bool target(IOService *nub)
{
    return nub && OSDynamicCast(IOPlatformDevice,nub) && !strcmp(nub->getName(),"nt01-sde") &&
        same(nub,"compatible","qcom,sde-kms") &&
        same(nub,"nt01,source-path","/soc/qcom,mdss_mdp@ae00000");
}

bool inspect(IOService *nub, Nt01SdeFacts &f)
{
    if (!same(nub,"reg-names","mdp_phys\0vbif_phys\0regdma_phys\0ipcc_reg") ||
        !same(nub,"clock-names","gcc_bus\0iface_clk\0branch_clk\0core_clk\0vsync_clk\0lut_clk") ||
        !copyValue(nub,"clocks",f.clocks) || !copyValue(nub,"mmcx-supply",f.supply) ||
        !copyValue(nub,"interrupt-parent",f.irqOwner) || !copyValue(nub,"interrupts",f.irq) ||
        nub->getDeviceMemoryCount() != 4) return false;
    for (unsigned i = 0; i < 4; i++) {
        f.owners[i] = owner(i);
        IODeviceMemory *mem = nub->getDeviceMemoryWithIndex(i);
        if (!mem) return false;
        IOByteCount span = 0;
        f.length[i] = mem->getLength();
        f.address[i] = mem->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
        f.segmentLength[i] = span;
    }
    return nt01SdeResourcesMatch(f);
}

// Written once after the service has registered. Readers acquire the commit word first.
uint32_t accepted;
uint32_t writing;
uint32_t binding[12];
}

extern "C" int nt01_sde_resource_snapshot(uint32_t *dst, unsigned words)
{
    if (!dst || words < 12 || !__atomic_load_n(&accepted,__ATOMIC_ACQUIRE)) return 0;
    memcpy(dst,binding,sizeof(binding));
    return 12;
}

class Nt01SdeResourceProbe : public IOService {
    OSDeclareDefaultStructors(Nt01SdeResourceProbe)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol*,bool,void*,void*,void*,void*) override;
    void queryGcc(uint32_t *out);
    void checkMdpClocks(uint32_t*,uint32_t*);
};
OSDefineMetaClassAndStructors(Nt01SdeResourceProbe,IOService)

IOService *Nt01SdeResourceProbe::probe(IOService *provider,SInt32 *score)
{
    return target(provider) ? IOService::probe(provider,score) : nullptr;
}

bool Nt01SdeResourceProbe::start(IOService *provider)
{
    Nt01SdeFacts f = {};
    if (getProvider() != provider || !target(provider) || !inspect(provider,f)) {
        IOLog("Nt01SdeResourceProbe: rejected published resources\n");
        return false;
    }
    if (!IOService::start(provider)) return false;
    const uint64_t pid = provider->getRegistryEntryID(), did = getRegistryEntryID();
    if (!pid || !did || pid == did) return false;
    setProperty("NT01SDEProviderID",pid,64);
    setProperty("NT01SDEObservedResources",true);
    setProperty("NT01IOSurfacePresenterVersion",1,32);
    registerService();
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&writing,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
        binding[0] = 0x53444531; // SDE1
        binding[1] = 1; // accepted version 1
        binding[2] = (uint32_t)pid; binding[3] = (uint32_t)(pid >> 32);
        binding[4] = (uint32_t)did; binding[5] = (uint32_t)(did >> 32);
        memcpy(binding+6,f.owners,sizeof(f.owners));
        binding[10] = f.irq[1]; binding[11] = provider->getDeviceMemoryCount();
        __atomic_store_n(&accepted,1,__ATOMIC_RELEASE);
    }
    IOLog("Nt01SdeResourceProbe: BOUND SDE1 nub=0x%llx driver=0x%llx regs=4 clocks=6 irq=83\n",
          (unsigned long long)pid,(unsigned long long)did);
    return true;
}

#include "GccProvider.inc"

#include "MdpIface.inc"

#include "PanelInvocation.inc"
#include "PoweredInterface.inc"
#include "PanelInterface.inc"
