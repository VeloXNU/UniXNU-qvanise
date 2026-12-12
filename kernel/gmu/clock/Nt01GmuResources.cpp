#include <pexpert/pexpert.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include "Nt01ArcClientApi.h"
#include "ArmSmmu4KMmio.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoTimer.h"
#include "Nt01HwschedOps.h"
#include "AdrenoPM4.h"
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>
#include <kern/task.h>
#include <kern/thread.h>

extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *,
    const NativeAdrenoRingClock *, const NativeAdrenoTimer *, const NativeAdrenoAbiDeviceInfo *,
    uint32_t, uint32_t);
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed);
extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
extern "C" void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp") __attribute__((weak));
extern "C" IOService *native_adreno_accelerator_allocate(void) __attribute__((weak));
extern "C" unsigned native_adreno_accelerator_instance_size(void) __attribute__((weak));
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" boolean_t PE_parse_boot_argn(const char *, void *, int);
extern "C" int desiredvnodes;
extern "C" void resize_namecache(int);
extern "C" volatile uint32_t native_adreno_wc_enabled;
extern "C" volatile uint32_t native_adreno_mount_fail[4];
extern "C" volatile uint32_t native_adreno_table_switches[8];
extern "C" volatile uint32_t native_adreno_vm_fail[4];
extern "C" volatile uint32_t native_legacy_swapstat[16];
extern "C" volatile uint32_t native_legacy_vsync_count;
extern "C" {
    struct Nt01ClientRecordView { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal; };
    extern struct Nt01ClientRecordView native_adreno_client_log[8];
    extern volatile int32_t native_adreno_client_pid[8];
    extern volatile uint32_t native_adreno_bo_memory[8];
    extern volatile uint32_t native_adreno_bo_owners[24][4];
    extern volatile uint32_t native_adreno_import_owners[24][4];
    struct proc;
    typedef struct proc *nt01_proc_t;
    nt01_proc_t proc_find(int);
    int proc_rele(nt01_proc_t);
    task_t proc_task(nt01_proc_t);
    uint64_t get_task_phys_footprint(task_t);
    struct Nt01MetalDiagView {
        uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads,
                 calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out,
                 tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16],
                 chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status,
                 inflight, inflight_since_calls, forced_unmaps;
        char opener[3][17];
        char reader[3][17];
        char name_reader[17];
        char starter[3][17];
        char report[64];
        char report2[64];
        uint32_t grants;
    };
    extern struct Nt01MetalDiagView native_adreno_metal_diag;
    struct Nt01ClientTextView { char name[20]; char text[64]; };
    extern struct Nt01ClientTextView native_adreno_client_text[8];
    struct Nt01OpenRecordView { char name[20]; uint32_t type, macf, res, attach, foreign; };
    extern struct Nt01OpenRecordView native_adreno_open_log[8];
    extern volatile uint32_t native_adreno_open_log_count;
    extern volatile uint32_t native_adreno_method_stats[20][4];
    extern volatile uint32_t native_adreno_io_coherent;
    extern volatile uint32_t native_adreno_owned_coherent;
    vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags);
    void ml_io_unmap(vm_offset_t addr, vm_size_t size);
    extern char native_adreno_metal_rows[48][96];
    extern volatile uint32_t native_adreno_metal_rows_seq;
    extern unsigned native_legacy_prepare_report(char *out, unsigned cap);
    extern volatile uint32_t native_legacy_swap_validation_calls;
    extern volatile uint32_t native_legacy_swap_accepted_count;
    extern volatile uint32_t native_legacy_swap_rejected_count;
    extern volatile uint32_t native_legacy_rej_reason;
    extern volatile uint32_t native_legacy_rej_size[2];
    extern volatile uint64_t native_legacy_rej_surface[7];
    extern volatile uint32_t native_legacy_client_calls;
    extern volatile uint32_t native_legacy_transfer_calls;
    extern volatile uint32_t native_legacy_retirement_calls;
    extern volatile int native_legacy_client_pid;
    extern volatile int native_legacy_client_status;
    extern volatile int native_legacy_transfer_status;
    extern volatile uint32_t native_legacy_gop_width;
    extern volatile uint32_t native_legacy_gop_height;
    extern volatile uint32_t native_legacy_gpu_fallbacks;
    extern volatile uint32_t native_legacy_gpu_last_status;
    extern volatile uint32_t native_gop_ready;
}
#include "../gfx/Nt01Scratch.h"
#include "../gfx/FourPagePool.h"
#include "../gfx/command-buffer/Nt01GmuCommandBuffer.h"
#include "../GmuStartReply.h"
#include "NativeAdrenoSmmuService.h"
#include "../firmware/Nt01GmuRelease.h"
#include "../gfx/Nt01CpStartup.h"
#include "../gfx/Nt01PowerList.h"
#include "GmuBoardFloor.h"
#include "GmuCorner.h"
#include <IOKit/IODeviceTreeSupport.h>
#include "../integration/Nt01DisplayCmdDb.h"
#include <IOKit/IOService.h>
#include <machine/machine_routines.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include "../firmware/GmuBacking.inc"
#include <libkern/c++/OSData.h>

extern "C" bool armcpu_spi_observe(uint32_t, uint32_t *, uint64_t *);

namespace {
constexpr uint32_t SpiIds[] = {300, 304, 305};
constexpr uint32_t Specs[] = {0,300,4,0,304,4,0,305,4};
constexpr uint32_t ClockIds[] = {4,6,14,37,0,21};
constexpr uint32_t Stream[] = {5,0};
constexpr uint32_t RegCells[] = {0x3d68000,0x37000,0xb280000,0x10000,0x3d40000,0x10000};
constexpr uint32_t TargetChip = 0x43051401;
constexpr char ClockSources[] = "/soc/clock-controller@3d90000\0/soc/clock-controller@3d90000\0/soc/clock-controller@100000\0/soc/clock-controller@100000\0/soc/clock-controller@3d90000\0/soc/clock-controller@3d90000";
constexpr char Supplies[] = "/soc/qcom,gdsc@3d99108\0/soc/qcom,gdsc@3d9905c";
constexpr uint8_t StockDigest[] = {
    0x27,0x94,0x81,0x6c,0x34,0xe0,0x11,0x67,0x3a,0xeb,0xea,0x1b,0x21,0x6a,0x03,0x2b,
    0x3f,0x5b,0xa3,0x00,0xa1,0x1e,0x21,0xc8,0xb4,0x77,0x33,0x70,0x80,0x5f,0x88,0x28
};
template<typename T>
bool same(IOService *provider, const char *name, const T &value)
{
    OSData *data = OSDynamicCast(OSData,provider->getProperty(name));
    return data && data->getLength()==sizeof(value) &&
        !memcmp(data->getBytesNoCopy(), &value, sizeof(value));
}
bool matches(IOService *provider)
{
    return provider && OSDynamicCast(IOPlatformDevice,provider) &&
        !strcmp(provider->getName(),"nt01-gmu-resources") &&
        same(provider,"compatible","nt01,gmu-resource-observer") &&
        same(provider,"nt01,source-path","/soc/qcom,gmu@3d69000") &&
        same(provider,"nt01,chip-id",TargetChip) && same(provider,"nt01,reg-cells",RegCells) &&
        same(provider,"nt01,reg-names","gmu\0gmu_pdc\0gmu_ao_blk_dec0") &&
        same(provider,"nt01,spi-specs",Specs) && same(provider,"nt01,clock-ids",ClockIds) &&
        same(provider,"nt01,clock-names","gmu_clk\0cxo_clk\0axi_clk\0memnoc_clk\0ahb_clk\0hub_clk") &&
        same(provider,"nt01,clock-sources",ClockSources) && same(provider,"nt01,supply-sources",Supplies) &&
        same(provider,"nt01,smmu-source","/soc/kgsl-smmu@3da0000") &&
        same(provider,"nt01,smmu-spec",Stream) && same(provider,"nt01,fdt-sha256",StockDigest);
}
uint32_t bound;
}
// Reports current ArmCpu software registration, not GIC hardware line state, source
// ownership, firmware acceptance, power, or command execution.
extern "C" unsigned nt01_gmu_route_snapshot(uint32_t *out, unsigned words)
{
    if (!out || words < 10 || !__atomic_load_n(&bound,__ATOMIC_ACQUIRE)) return 0;
    memset(out,0,10*sizeof(*out));
    for (unsigned i=0;i<3;i++) {
        uint32_t slots=0;
        uint64_t firstIrqCount=0;
        if (armcpu_spi_observe(32+SpiIds[i],&slots,&firstIrqCount)) {
            out[0]|=1u<<i;
            out[1+i*3]=slots;
            out[2+i*3]=static_cast<uint32_t>(firstIrqCount);
            out[3+i*3]=static_cast<uint32_t>(firstIrqCount>>32);
        }
    }
    return 10;
}

class Nt01GmuResources : public IOService {
    OSDeclareDefaultStructors(Nt01GmuResources)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(Nt01GmuResources,IOService)

IOService *Nt01GmuResources::probe(IOService *provider,SInt32 *score)
{
    return matches(provider) ? IOService::probe(provider,score) : nullptr;
}
bool Nt01GmuResources::start(IOService *provider)
{
    if (!matches(provider) || !IOService::start(provider)) return false;
    const unsigned firmwareState=Nt01GmuRelease::prepareBuiltin(TargetChip);
    setProperty("Nt01GmuFirmwareState",static_cast<uint64_t>(firmwareState),32);
    __atomic_store_n(&bound,1,__ATOMIC_RELEASE);
    uint32_t observed[10]={};
    nt01_gmu_route_snapshot(observed,10);
    setProperty("Nt01ChipId",static_cast<uint64_t>(TargetChip),32);
    setProperty("Nt01GmuIRQSnapshotAtStart",observed,sizeof(observed));
    registerService();
    IOLog("Nt01GmuResources: GMU descriptor matched chip=0x%x GIC ready=0x%x GPU/HFI/GMU slots=%u/%u/%u\n",
          TargetChip,observed[0],observed[1],observed[4],observed[7]);
    return true;
}


// The provider owns a verified, read-only snapshot. No RSC transactions or MMIO.
extern "C" volatile uint64_t nt01_gmu_segment_reject[4];
extern "C" volatile uint32_t native_adreno_kernel_alloc_fail[6];
extern "C" void nt01_gmu_arc_report(unsigned stage)
{
    if (const auto *backing=Nt01GmuBacking::get())
        IOLog("GMUBUF%u ranges=%u pages=%u payload=%u\n",stage,
              backing->layout.count,backing->pages,backing->copied);
    else {
        Nt01GmuBacking::report(stage);
        IOLog("GMUSEG%u where=%u size=%u bits=%u pa=%llx span=%llu off=%llu limit=%llx\n",
              stage,native_adreno_kernel_alloc_fail[0],native_adreno_kernel_alloc_fail[2],
              native_adreno_kernel_alloc_fail[3],nt01_gmu_segment_reject[0],nt01_gmu_segment_reject[1],
              nt01_gmu_segment_reject[2],nt01_gmu_segment_reject[3]);
    }
}

extern "C" void nt01_gmu_bcm_parameters(uint32_t*);
extern "C" void nt01_bcm_boot_votes(uint32_t*);
static uint32_t seqObservation[57]{};
static uint32_t bootConfigObservation[57]{};
static uint32_t boardClockObservation[57]{};
static uint32_t handshakeObservation[57]{};
static uint32_t tableTrace[20]{};
static uint32_t coreTrace[64]{};
extern "C" bool nt01_get_core_trace(uint32_t *out,unsigned count){
    if(count!=64 || !coreTrace[0])return false;
    memcpy(out,coreTrace,sizeof(coreTrace));return true;
}
static uint32_t restoreOriginal[11]{};
static uint32_t activeWarmbootScratch;
static NativeAdrenoMemory *activeHfiQueue=nullptr;
static uint64_t otherLeaves[3][6];
static nt01gfx::FourPagePool *startPool;
static nt01gfx::CommandBuffer *startCmdBuf=nullptr;
static uint32_t reservedStartGmuVa;
static uint64_t startLeaves[6];
extern "C" void nt01_gfx_walk_words(uint32_t *out){memcpy(out,startLeaves,sizeof(startLeaves));}
extern "C" unsigned nt01_seq_readback(uint32_t *out,unsigned count){
    if(count<57 || !seqObservation[0])return 0;
    bootConfigObservation[47]=seqObservation[0];bootConfigObservation[48]=seqObservation[24];
    bootConfigObservation[49]=seqObservation[38];bootConfigObservation[50]=seqObservation[46];
    boardClockObservation[47]=bootConfigObservation[2];boardClockObservation[48]=bootConfigObservation[3];
    boardClockObservation[49]=seqObservation[0];boardClockObservation[50]=seqObservation[46];
    if(handshakeObservation[55]!=0x434c3131){handshakeObservation[44]=bootConfigObservation[2];handshakeObservation[45]=bootConfigObservation[3];
    handshakeObservation[46]=seqObservation[0];handshakeObservation[47]=seqObservation[46];}
    uint32_t d[16]{};nt01_bcm_boot_votes(d);handshakeObservation[48]=d[1];handshakeObservation[49]=d[9];handshakeObservation[50]=d[10];
    memcpy(out,handshakeObservation,sizeof(handshakeObservation));return 57;
}
#include "GpuCxPower.inc"
