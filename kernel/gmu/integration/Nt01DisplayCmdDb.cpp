#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include "Nt01DisplayCmdDb.h"
#include "Nt01WifiRails.h"
#include <pexpert/pexpert.h>

static uint32_t wifiRailBases[Nt01Wifi::railCount];
static bool wifiRailBasesReady;

static const char *const kCamRailNames[8] = {"ldom5", "ldom1", "ldom2", "ldom6", "bobb1", "ldoi2", "ldoi3", "mmcx.lvl"};
static QcomRpmhResource *camRailRes = nullptr;
static bool camRailResReady = false;
extern "C" int nt01_cam_cmd_db_info(unsigned idx, uint32_t *address, uint16_t *levels, unsigned *levelCount) {
    if (idx >= 8 || !__atomic_load_n(&camRailResReady, __ATOMIC_ACQUIRE) || !camRailRes) return -11;
    if (address) *address = camRailRes[idx].address;
    if (levelCount) *levelCount = camRailRes[idx].level_count;
    if (levels && camRailRes[idx].level_count)
        memcpy(levels, camRailRes[idx].levels, camRailRes[idx].level_count * sizeof(uint16_t));
    return 0;
}

static uint32_t cnoc[5]{};
extern "C" void nt01_hfi_cnoc(uint32_t *out){memcpy(out,cnoc,sizeof(cnoc));}
static uint32_t bcmResources[16]{};
extern "C" void nt01_gmu_bcm_parameters(uint32_t *out) {
    memcpy(out,bcmResources,sizeof(bcmResources));
}
extern "C" { extern unsigned long gPhysBase, gPhysSize; }
namespace {
enum State : uint32_t { NotProbed, TargetMatched, RefusedWindow, RefusedStart,
    RefusedDescriptor, RefusedOwnership, RefusedMap, RejectedFormat, Ready };
uint32_t state=NotProbed;
void mark(State value) { __atomic_store_n(&state,static_cast<uint32_t>(value),__ATOMIC_RELEASE); }
bool stopAt(State value) { mark(value); return false; }

template<size_t N>
bool isString(IORegistryEntry *node, const char *key, const char (&expected)[N]) {
    OSData *value=OSDynamicCast(OSData,node->getProperty(key));
    return value && value->getLength()==N && !memcmp(value->getBytesNoCopy(),expected,N);
}
bool matches(IOService *nub) {
    if (!nub || !OSDynamicCast(IOPlatformDevice,nub) || strcmp(nub->getName(),"nt01-command-db"))
        return false;
    OSData *flag=OSDynamicCast(OSData,nub->getProperty("no-map"));
    return flag && !flag->getLength() && !nub->getProperty("reusable") &&
        isString(nub,"compatible","qcom,cmd-db") &&
        isString(nub,"nt01,source-path","/reserved-memory/aop_cmd_db_region@81c60000");
}
}
IOService *Nt01DisplayCmdDb::probe(IOService *nub,SInt32 *score) {
        if (!matches(nub)) return nullptr;
        mark(TargetMatched);
        return IOService::probe(nub,score);
    }
    bool Nt01DisplayCmdDb::start(IOService *nub) {
        if (!matches(nub)) return false;
        if (!DisplayCmdDb::disjointFromManaged(gPhysBase,gPhysSize)) return stopAt(RefusedWindow);
        if (!IOService::start(nub)) return stopAt(RefusedStart);
        if (nub->getDeviceMemoryCount()!=1) return stopAt(RefusedDescriptor);
        IODeviceMemory *mem=nub->getDeviceMemoryWithIndex(0);
        IOByteCount length=0;
        if (!mem || mem->getLength()!=DisplayCmdDb::aperture ||
            mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone)!=DisplayCmdDb::physicalBase ||
            length!=DisplayCmdDb::aperture) return stopAt(RefusedDescriptor);
        if (!nub->open(this)) return stopAt(RefusedOwnership);
        IOMemoryMap *map=mem->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapWriteCombineCache);
        State finalState=RefusedMap;
        DisplayCmdDb::Failure why=DisplayCmdDb::Failure::None;
        if (map && map->getLength()==DisplayCmdDb::aperture && map->getVirtualAddress()) {
            const volatile uint8_t *bytes=reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
            finalState=DisplayCmdDb::read(bytes,DisplayCmdDb::aperture,snapshot,false,&why)==DisplayCmdDb::Status::Ok ? Ready : RejectedFormat;
            if (finalState==Ready) {
                unsigned camVal = 0;
                const bool needCam = PE_parse_boot_argn("cam", &camVal, sizeof(camVal)) && camVal > 0;
                const bool needWifi = Nt01Wifi::flagEnabled("nt01-wifi-rails");
                if (needWifi || needCam) {
                    auto *copy = static_cast<uint8_t *>(IOMallocData(DisplayCmdDb::aperture));
                    if (copy) {
                        for (size_t i = 0; i < DisplayCmdDb::aperture; ++i)
                            copy[i] = bytes[i];
                        if (needWifi) {
                            bool complete = true;
                            for (unsigned i = 0; i < Nt01Wifi::railCount && complete; ++i) {
                                QcomRpmhResource resource{};
                                complete = qcom_cmd_db_find(copy, DisplayCmdDb::aperture,
                                    Nt01Wifi::rails[i].name, &resource) == QcomRpmhOk;
                                wifiRailBases[i] = resource.address;
                            }
                            __atomic_store_n(&wifiRailBasesReady,
                                complete && Nt01Wifi::validAddresses(wifiRailBases), __ATOMIC_RELEASE);
                        }
                        if (needCam) {
                            if (!camRailRes) {
                                camRailRes = static_cast<QcomRpmhResource *>(IOMallocData(8 * sizeof(QcomRpmhResource)));
                                if (camRailRes) memset(camRailRes, 0, 8 * sizeof(QcomRpmhResource));
                            }
                            bool ok = (camRailRes != nullptr);
                            for (unsigned i = 0; i < 8 && ok; ++i) {
                                QcomRpmhResource resource{};
                                if (qcom_cmd_db_find(copy, DisplayCmdDb::aperture, kCamRailNames[i], &resource) == QcomRpmhOk)
                                    camRailRes[i] = resource;
                                else
                                    ok = false;
                            }
                            __atomic_store_n(&camRailResReady, ok, __ATOMIC_RELEASE);
                        }
                        IOFreeData(copy, DisplayCmdDb::aperture);
                    }
                }
                gpuValid=DisplayCmdDb::read(bytes,DisplayCmdDb::aperture,gpu,true,nullptr,false,true)==DisplayCmdDb::Status::Ok &&
                    gpu.rows[0].wordCount && gpu.rows[1].wordCount;
                DisplayCmdDb::Table icc{};
                if(DisplayCmdDb::read(bytes,DisplayCmdDb::aperture,icc,true,nullptr,false,false,true)==DisplayCmdDb::Status::Ok) {
                    for(unsigned i=0;i<4;i++){const auto &row=icc.rows[i];
                        if(row.byteCount!=8)continue;
                        bcmResources[i*4]=row.address;
                        bcmResources[i*4+1]=row.words[0]|(static_cast<uint32_t>(row.words[1])<<16);
                        bcmResources[i*4+2]=row.words[2];
                        bcmResources[i*4+3]=row.words[3];
                    }
                }
                if(DisplayCmdDb::read(bytes,DisplayCmdDb::aperture,icc,true,nullptr,false,false,true,true)==DisplayCmdDb::Status::Ok){
                    const auto &r=icc.rows[0];
                    if(r.byteCount==8){cnoc[0]=r.address;cnoc[1]=r.words[0]|(uint32_t(r.words[1])<<16);cnoc[2]=r.words[2];cnoc[3]=r.words[3]&255;cnoc[4]=r.words[3]>>8;}
                }
                DisplayCmdDb::Table vrm{};
                DisplayCmdDb::Failure reason{};
                const auto status=DisplayCmdDb::read(bytes,DisplayCmdDb::aperture,vrm,true,&reason,true);
                phyRow[0]=1+static_cast<uint32_t>(status)+(static_cast<uint32_t>(reason)<<8);
                if (status==DisplayCmdDb::Status::Ok) {
                    const auto &v=vrm.rows[0];phyRow[1]=v.address;phyRow[2]=v.byteCount;
                    phyRow[3]=v.words[0]|(static_cast<uint32_t>(v.words[1])<<16);
                }
            }
        }
        if (map) map->release();
        nub->close(this);
        if (finalState!=Ready) {
            __atomic_store_n(&state,static_cast<uint32_t>(finalState)|(static_cast<uint32_t>(why)<<8),__ATOMIC_RELEASE);
            return false;
        }
        mark(Ready);
        registerService();
        return true;
    }
    // The public query has no physical address, offset, length, or arbitrary-name input.
    bool Nt01DisplayCmdDb::lookup(DisplayCmdDb::Rail rail, DisplayCmdDb::Resource &result) const {
        const size_t i=static_cast<size_t>(rail);
        if (isInactive() || i>=DisplayCmdDb::count || !snapshot.rows[i].address) return false;
        result=snapshot.rows[i];
        return true;
    }
bool Nt01DisplayCmdDb::lookupGpu(unsigned index,DisplayCmdDb::Resource &row) const {
    if (isInactive() || !gpuValid || index>=2) return false;
    row=gpu.rows[index];return true;
}
void Nt01DisplayCmdDb::copyDsiVrm(uint32_t *out) const {
    if (!isInactive()) memcpy(out,phyRow,sizeof(phyRow));
}
OSDefineMetaClassAndStructors(Nt01DisplayCmdDb,IOService)

// Phase-four recorder. Each result is (IOReturn, number of non-padding levels,
// public ARC command address). The output contains no mapping or source pointer.
extern "C" void nt01_query_cmd_db(uint32_t *out)
{
    const uint32_t observed=__atomic_load_n(&state,__ATOMIC_ACQUIRE);
    out[0]=observed;
    for (size_t i=0;i<DisplayCmdDb::count;++i)
        out[1+3*i]=static_cast<uint32_t>(kIOReturnNotReady);
    if (observed!=Ready) return;
    IORegistryEntry *entry=IORegistryEntry::fromPath("/arm-io/nt01-command-db",gIODTPlane);
    IOService *nub=OSDynamicCast(IOPlatformDevice,entry);
    OSIterator *it=nub?nub->getClientIterator():nullptr;
    Nt01DisplayCmdDb *service=nullptr;
    if (it) {
        while (auto candidate=it->getNextObject()) {
            auto current=OSDynamicCast(Nt01DisplayCmdDb,candidate);
            if (!current || current->isInactive() || current->getProvider()!=nub) continue;
            if (service) {service=nullptr;break;}
            service=current;
        }
        if (service) {
            out[0]=9; // ready with unique bound provider found in the service plane
            for (unsigned i=0;i<DisplayCmdDb::count;++i) {
                DisplayCmdDb::Resource row{};
                const bool ok=service->lookup(static_cast<DisplayCmdDb::Rail>(i),row);
                out[1+3*i]=static_cast<uint32_t>(ok?kIOReturnSuccess:kIOReturnNotFound);
                if (ok) {
                    unsigned used=row.wordCount;
                    if (i!=static_cast<unsigned>(DisplayCmdDb::Rail::Xo)) {
                        while (used>1 && row.words[used-1]==0) --used;
                    }
                    // Retain both raw AUX size and number of non-padding level words.
                    // XO has no voltage-level interpretation; count only raw AUX words.
                    out[2+3*i]=(row.wordCount<<16)|(i==static_cast<unsigned>(DisplayCmdDb::Rail::Xo)?0:used);
                    out[3+3*i]=row.address;
                }
            }
        }
        it->release();
    }
    if (entry) entry->release();
}
#include "RscResources.inc"

#include "../manager/Nt01RpmhController.inc"

#include "../manager/ActiveSnapshot.inc"

#include "../manager/CompletionIRQ.inc"

extern "C" void nt01_dsi_vrm_identity(uint32_t *out) {
    auto db=copyCurrentService<Nt01DisplayCmdDb>("/arm-io/nt01-command-db");
    if (db) {db->copyDsiVrm(out);db->release();}
}

#include "../manager/ReadTransport.inc"

#include "../manager/ColdCxTransport.inc"

#include "../manager/Nt01DdrLease.h"
#include "../manager/BcmReadTransport.inc"
#include "../manager/AdspTransport.inc"
#include "Nt01WifiPower.inc"
#include "../manager/CamTransport.inc"

