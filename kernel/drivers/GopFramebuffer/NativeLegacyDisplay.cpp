#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include "NativeGOPWire.h"
#include "NativeHalfCodes.h"
#include "Nt01PanelCall.h"
#include "Nt01UsbSnap.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/zlib.h>
#include <pexpert/pexpert.h>
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#endif
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
// format: NGP_BGRX8888, or for a half-float surface NGP_RGBA16F_LINEAR / NGP_RGBA16F_ENCODED (the client converts it on the GPU).
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
// The compositor's swapped surfaces, for a display that fetches them itself: [0] distinct surfaces seen, [1] swaps checked; for the first four, at
// [2 + 3 * k]: allocation bytes, physical segments, largest segment (KiB). The pages are wired for the count and released.
extern "C" {volatile uint32_t native_legacy_surfaces[14];}
// Direct scanout (dpu-scanout=2): the display's two pipes fetch the compositor's surface through the display bank's window
// (NativeUfs native_ufs_dpu_map). [0] flips, [1] surfaces mapped, [2] map failures, [3] latches that took over 50 ms, [4] longest latch (us),
// [5] latch total (us, for the mean), [6] surfaces let go, [7] swaps that fell back to the copy, [8] flips back to the boot memory,
// [9] swaps held back until the GPU had written the frame (the compositor submits the swap when the command buffer is scheduled), [10] total
// and [11] longest wait (us), [12] waits that reached 250 ms, [13] waits of 8 ms or more (longer than a refresh at 120 Hz: the frame missed a flip).
extern "C" {volatile uint32_t native_legacy_direct[14];}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) __attribute__((weak_import));
extern "C" uint32_t nt01_adreno_bb_committed_seq(void) __attribute__((weak_import));
extern "C" bool nt01_adreno_bb_encode_done(uint32_t targetSeq) __attribute__((weak_import));
extern "C" bool nt01_adreno_bb_fence_for_seq(uint32_t targetSeq,uint32_t *fenceOut) __attribute__((weak_import));
extern "C" bool nt01_hwsched_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool nt01_hwsched_fences_poll(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));
extern "C" bool nt01_hwsched_fence_pending(uint32_t fence) __attribute__((weak_import));
extern "C" bool nt01_hwsched_irq_active(void) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_attach_owned(uint32_t,void(*)(void*),void*,uint32_t*) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t,void*,bool) __attribute__((weak_import));
extern "C" {volatile uint32_t native_legacy_fence_exact[2];} // [0] exact seq->fence hits, [1] fallback submitted
static inline bool nt01FenceDone(uint32_t target,uint32_t submitted,uint32_t retired) {
    if(int32_t(retired-target)>=0)return true;
    if(&nt01_hwsched_fence_pending && target && int32_t(target-submitted)<=0)
        return !nt01_hwsched_fence_pending(target);
    return false;
}
static uint32_t gValidatedEncSeq[8]={};
static uint64_t gValidatedFence[8]={};
extern "C" {volatile uint32_t native_legacy_vsync_pll[4];} // [0] samples, [1] period_us, [2] last_abs_err_us, [3] corrections
static bool gVsyncPllEnabled=false;
static uint64_t gVsyncPllLastVblankAbs=0;
static uint64_t gVsyncPllPeriodAbs=0;
static uint64_t gVsyncPllMinPeriodAbs=0;
static uint64_t gVsyncPllMaxPeriodAbs=0;
static uint64_t gVsyncPllTargetPhaseAbs=0;
static uint64_t gVsyncPllMaxStepAbs=0;
static uint64_t gVsyncPllHalfPollAbs=0;
static uint32_t gVsyncPllSamples=0;
// The swap lifecycle: native_legacy_ring holds the newest native_legacy_ring_cap events (allocated at start: a static array of this size no longer fits the kernel's data segment), {[0] microseconds since boot (64 bit), [1] event << 56 | slot + 1 << 48 |
// swaps validated and not retired << 40 | GPU fences outstanding << 24 | the request's tag (24 bits)}. Events: 1 swap validated, 2 fence wait
// begun, 3 fence passed, 4 flipped to a slot, 5 latched, 6 retired, 7 offered to the GPU copy, 8 blank frame. native_legacy_snap is the 64
// events before the first swap whose validation to flip took over 100 ms (native_legacy_snap_count 1 once taken). native_legacy_swapstat:
// [0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no
// validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames,
// [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps
// validated and not yet retired.
extern "C" {volatile uint64_t native_legacy_center_half[2];}
extern "C" {volatile uint64_t (*native_legacy_ring)[2]=nullptr;volatile uint32_t native_legacy_ring_cap=0;volatile uint32_t native_legacy_ring_count;volatile uint64_t native_legacy_snap[64][2];volatile uint32_t native_legacy_snap_count;volatile uint32_t native_legacy_swapstat[16];}
// What the compositor presents and where each frame goes: swaps accepted with [0] plain 'BGRA', [1] one-plane compressed '&BGA', [2] half-float
// 'RGhA'; [3] swaps refused for the surface's format and [4] that format (the last one); frames [5] the display pipes fetch themselves (8-bit
// only), handed to the GPU client as [6] 8-bit and [7] half float, converted by the CPU as [8] 8-bit and [9] half float. A render server
// that takes the device for a virtual machine draws half float (QuartzCore's IOMFBDisplay::framebuffer_pixel_format), which the display pipes
// cannot fetch: every such frame costs one more full-screen pass.
extern "C" {volatile uint32_t native_legacy_formats[10];}
static inline void countFormat(unsigned index) {native_legacy_formats[index]=native_legacy_formats[index]+1;}
extern "C" uint32_t native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count) __attribute__((weak_import));
extern "C" volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
extern "C" uint32_t nt01_adreno_ubwc_gen(uint64_t linear_pa0) __attribute__((weak_import));
extern "C" bool nt01_adreno_ubwc_request_snap(uint32_t timeoutMs) __attribute__((weak_import));
extern "C" bool nt01_adreno_ubwc_acquire(uint64_t linear_pa0,uint64_t *pages_out,unsigned max_pages,
    unsigned *page_count_out,uint32_t *data_off_out,uint32_t *data_pitch_out,
    uint32_t *meta_off_out,uint32_t *meta_pitch_out,uint32_t *gen_out,void **hold_out) __attribute__((weak_import));
extern "C" void nt01_adreno_ubwc_release(void *hold) __attribute__((weak_import));
static void noteSurface(OSObject *surface,IOMemoryDescriptor *memory)
{
    static OSObject *seen[4];
    native_legacy_surfaces[1]=native_legacy_surfaces[1]+1;
    for(OSObject *known:seen)if(known==surface)return;
    const unsigned k=native_legacy_surfaces[0];
    native_legacy_surfaces[0]=k+1;
    if(k>=4)return;
    seen[k]=surface;
    if(memory->prepare()!=kIOReturnSuccess)return;
    uint32_t segments=0;uint64_t largest=0;
    for(IOByteCount offset=0,length=0;offset<memory->getLength() && segments<100000;offset+=length,++segments) {
        if(!memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone) || !length)break;
        if(length>largest)largest=length;
    }
    memory->complete();
    native_legacy_surfaces[2+3*k]=uint32_t(memory->getLength());native_legacy_surfaces[3+3*k]=segments;native_legacy_surfaces[4+3*k]=uint32_t(largest>>10);
}
extern "C" void native_legacy_gpu_fallback_observed(int status);
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Swaps the family gave up on after waiting 5 s for them (cancelSwapsAfterTimeout).
extern "C" {volatile uint64_t native_legacy_swap_timeouts;}
// Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The panel's refresh rate in Hz for the tick and the refresh properties below (0: none, the render server's own 1/60 s). By default
// boot-arg vsync; a platform may answer otherwise (its display device's mode).
extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz(void) {
    unsigned hz=0;PE_parse_boot_argn("vsync",&hz,sizeof(hz));return hz;
}
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void flush_dcache64(addr64_t addr,unsigned count,int phys);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// 64-bit RGBA half float ('RGhA', one plane): iPadOS 27's render server picks it for this panel's framebuffer once a Metal device renders
// (every Metal frame was refused while only BGRA was taken). The copy converts it to the scanout's BGRA (convertHalfRows below).
static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}
static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}
// One byte per positive half bit pattern (32768); negative values and NaNs give 0, values of 1.0 and above 255.
static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(32768));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,32768);
    return table;
}
// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque). Returns false when the table cannot be made or a row runs past either end.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint8_t *table=halfTable();
    if(!table || dstStride<uint64_t(width)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(height-1)+uint64_t(width)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    for(uint32_t y=0;y<height;++y) {
        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
        for(uint32_t x=0;x<width;++x) {
            const uint64_t p=in[x];
            const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
            const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
            out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
        }
    }
    return true;
}
IOReturn nativeSendAsyncResult(io_user_reference_t *reference,IOReturn result,io_user_reference_t *args,UInt32 count,IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
// macOS: the family's swap-info sender (swap_info_notify_dispatch_gated, bound by the build).
extern "C" void native_legacy_swap_info_dispatch(void *display,void *blob);
// macOS reads the display's modes from its timing and color elements (CoreDisplay, WindowServer): IOAVFamily's constructors, bound
// by the build (IOAVVideoTimingElement::withData, ::setColorElements, IOAVVideoColorElement::withCapabilities). The enumerations
// are passed as their integer values.
extern "C" OSObject *native_legacy_ioav_timing(const void *data,uint32_t standardType,uint32_t timingStandard);
extern "C" void native_legacy_ioav_timing_colors(OSObject *timing,OSArray *colors);
// IOMobileFramebufferLegacy::hotPlug_notify(unsigned long long) (macOS): the digital out state IOMobileFramebufferGetDigitalOutState answers.
extern "C" void native_legacy_hotplug_notify(void *display,uint64_t state);
// The request fields validateSwap reads (rectangles, layer masks, options, dimensions, surfaces), for the rejection report of the board probe.
extern "C" const unsigned native_legacy_request_layout[6]={kRequestRect0,kRequestRect1,kRequestMasks,kRequestOptions,kRequestDims,kRequestSurfaces};
extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType,uint32_t depth,uint32_t encoding,uint32_t range,uint32_t eotf,
    uint32_t colorimetry,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);
// IOAVElement: its ID (u64) and score (u32); the byte after the score marks an invalid score (IOAVElement::init clears the ID,
// copyProperties reads all three, hasValidScore tests the byte, 26C5035r).
static constexpr unsigned kIOAVElementID=16,kIOAVElementScore=24;
static constexpr uint64_t kDisplayColorID=100,kDisplayTimingID=1000;
#endif
extern "C" void nt01_retain_default_for_present(OSObject*);
extern "C" void nt01_family_event(unsigned, unsigned, unsigned, unsigned, unsigned);
class NativeLegacyDisplay;
static NativeLegacyDisplay *gDirectDisplay=nullptr;
static IOInterruptEventSource *volatile gGpuWakeSource=nullptr;
static volatile uint32_t gGpuFenceWaiting=0;
static IOInterruptEventSource *volatile gVsyncWakeSource=nullptr;
static volatile uint32_t gLatchWaiting=0;
static volatile uint32_t gLatchWakeKind=0;
static volatile uint32_t *volatile gDpuMdss=nullptr;
static volatile uint32_t *volatile gDpuMdp=nullptr;
static volatile uint32_t gDpuIrqEnabled=0;
static volatile uint32_t gDpuIrqCount=0;
static volatile uint32_t gDpuIrqEmpty=0;
static volatile uint32_t gDpuIrqStorm=0;
static volatile uint32_t gDpuIrqDirectHits=0;
static volatile uint32_t gDpuIrqEarlyHits=0;
static volatile uint32_t gDpuIrqWatchdogHits=0;
static volatile uint32_t gDpuIrqLastHw=0;
static volatile uint32_t gDpuIrqLastSt=0;
static volatile uint64_t gDpuVsyncLastAbs=0;
static uint32_t gDpuIrqCookie=0;
static constexpr uint32_t kDpuMdssSpiIntid=115u;       // SPI 0x53 + 32
static constexpr uint32_t kDpuMdssHwIntrStatus=0x10u;  // 0xae00010
static constexpr uint32_t kDpuTopIntrEn=0x010u;        // 0xae01010 MDP INTR_EN
static constexpr uint32_t kDpuTopIntrSt=0x014u;        // 0xae01014 MDP INTR_STATUS
static constexpr uint32_t kDpuTopIntrClr=0x018u;       // 0xae01018 MDP INTR_CLEAR
static constexpr uint32_t kDpuIntf1LineCnt=0x350b0u;   // 0xae360b0
static constexpr uint32_t kDpuIntfVsyncBit=(1u<<27);   // MDP_SSPP_TOP0_INTR bit 27 (INTF_1 VSYNC)

static inline bool dpuVsyncIrqActive() {
    return __atomic_load_n(&gDpuIrqEnabled,__ATOMIC_ACQUIRE)!=0u &&
           __atomic_load_n(&gDpuIrqCount,__ATOMIC_ACQUIRE)>=2u &&
           __atomic_load_n(&gDpuIrqStorm,__ATOMIC_ACQUIRE)==0u;
}

static void dpuVsyncIrqHandler(void *cookie) {
    volatile uint32_t *mdp=__atomic_load_n(&gDpuMdp,__ATOMIC_ACQUIRE);
    volatile uint32_t *mdss=__atomic_load_n(&gDpuMdss,__ATOMIC_ACQUIRE);
    if(!mdp)return;
    const uint32_t st=mdp[kDpuTopIntrSt/4];
    const uint32_t hw=mdss?mdss[kDpuMdssHwIntrStatus/4]:0u;
    if(st&kDpuIntfVsyncBit) {
        mdp[kDpuTopIntrClr/4]=st&kDpuIntfVsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&gDpuIrqEmpty,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&gDpuVsyncLastAbs,mach_absolute_time(),__ATOMIC_RELEASE);
        __atomic_add_fetch(&gDpuIrqCount,1u,__ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&gLatchWaiting,__ATOMIC_SEQ_CST)) {
            __atomic_fetch_or(&gLatchWakeKind,1u,__ATOMIC_RELEASE);
            IOInterruptEventSource *src=__atomic_load_n(&gVsyncWakeSource,__ATOMIC_ACQUIRE);
            if(src)src->interruptOccurred(nullptr,nullptr,0);
        }
        return;
    }
    __atomic_store_n(&gDpuIrqLastHw,hw,__ATOMIC_RELAXED);
    __atomic_store_n(&gDpuIrqLastSt,st,__ATOMIC_RELAXED);
    if(__atomic_add_fetch(&gDpuIrqEmpty,1u,__ATOMIC_RELAXED)>=32u) {
        mdp[kDpuTopIntrEn/4]=mdp[kDpuTopIntrEn/4]&~kDpuIntfVsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        if(&armcpu_spi_mask_owned)armcpu_spi_mask_owned(kDpuMdssSpiIntid,cookie,true);
        __atomic_store_n(&gDpuIrqStorm,1u,__ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&gLatchWaiting,__ATOMIC_SEQ_CST)) {
            IOInterruptEventSource *src=__atomic_load_n(&gVsyncWakeSource,__ATOMIC_ACQUIRE);
            if(src)src->interruptOccurred(nullptr,nullptr,0);
        }
    }
}

static void latchExactFired(thread_call_param_t, thread_call_param_t) {
    if(!__atomic_load_n(&gLatchWaiting,__ATOMIC_ACQUIRE))return;
    __atomic_fetch_or(&gLatchWakeKind,2u,__ATOMIC_RELEASE);
    IOInterruptEventSource *src=__atomic_load_n(&gVsyncWakeSource,__ATOMIC_ACQUIRE);
    if(src)src->interruptOccurred(nullptr,nullptr,0);
}
static IOLock *gSnapLock=nullptr;
static NativeLegacyDisplay *gSnapDisplay=nullptr;
static uint8_t *gSnapBuf=nullptr;
static size_t gSnapBufBytes=0;
static bool gSnapBusy=false;
static IOLock *ensureSnapLock() {
    IOLock *cur=__atomic_load_n(&gSnapLock,__ATOMIC_ACQUIRE);
    if(cur)return cur;
    IOLock *made=IOLockAlloc();
    if(!made)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&gSnapLock,&expected,made,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){
        IOLockFree(made);return expected;
    }
    return made;
}
static void *snapZAlloc(void *,uInt items,uInt size) {
    const size_t body=size_t(items)*size_t(size);
    if(!body || body>(16u<<20))return nullptr;
    const size_t total=body+16u;
    uint8_t *raw=static_cast<uint8_t *>(IOMallocData(total));
    if(!raw)return nullptr;
    memcpy(raw,&total,sizeof(total));
    return raw+16u;
}
static void snapZFree(void *,void *addr) {
    if(!addr)return;
    uint8_t *raw=static_cast<uint8_t *>(addr)-16u;
    size_t total=0;
    memcpy(&total,raw,sizeof(total));
    if(total)IOFreeData(raw,total);
}
static void snapExtractRow(const uint8_t *srcBase,uint64_t srcStride,uint32_t scale,
                           uint32_t outW,uint32_t oy,uint8_t *dst) {
    if(scale==1u) {
        const uint8_t *row=srcBase+uint64_t(oy)*srcStride;
        if((reinterpret_cast<uintptr_t>(row)&3u)==0u) {
            const uint32_t *px=reinterpret_cast<const uint32_t *>(row);
            for(uint32_t ox=0;ox<outW;++ox) {
                const uint32_t v=px[ox];
                dst[3u*ox]=uint8_t((v>>16)&0xffu);
                dst[3u*ox+1u]=uint8_t((v>>8)&0xffu);
                dst[3u*ox+2u]=uint8_t(v&0xffu);
            }
        } else {
            for(uint32_t ox=0;ox<outW;++ox) {
                dst[3u*ox]=row[4u*ox+2u];
                dst[3u*ox+1u]=row[4u*ox+1u];
                dst[3u*ox+2u]=row[4u*ox];
            }
        }
        return;
    }
    const uint8_t *r0b=srcBase+uint64_t(oy*2u)*srcStride;
    const uint8_t *r1b=srcBase+uint64_t(oy*2u+1u)*srcStride;
    if(((reinterpret_cast<uintptr_t>(r0b)|reinterpret_cast<uintptr_t>(r1b))&3u)==0u) {
        const uint32_t *r0=reinterpret_cast<const uint32_t *>(r0b);
        const uint32_t *r1=reinterpret_cast<const uint32_t *>(r1b);
        for(uint32_t ox=0;ox<outW;++ox) {
            const uint32_t p00=r0[ox*2u],p01=r0[ox*2u+1u],p10=r1[ox*2u],p11=r1[ox*2u+1u];
            dst[3u*ox]=uint8_t((((p00>>16)&0xffu)+((p01>>16)&0xffu)+((p10>>16)&0xffu)+((p11>>16)&0xffu)+2u)>>2);
            dst[3u*ox+1u]=uint8_t((((p00>>8)&0xffu)+((p01>>8)&0xffu)+((p10>>8)&0xffu)+((p11>>8)&0xffu)+2u)>>2);
            dst[3u*ox+2u]=uint8_t(((p00&0xffu)+(p01&0xffu)+(p10&0xffu)+(p11&0xffu)+2u)>>2);
        }
    } else {
        for(uint32_t ox=0;ox<outW;++ox) {
            const uint32_t x0=ox*8u,x1=x0+4u;
            dst[3u*ox]=uint8_t((uint32_t(r0b[x0+2u])+r0b[x1+2u]+r1b[x0+2u]+r1b[x1+2u]+2u)>>2);
            dst[3u*ox+1u]=uint8_t((uint32_t(r0b[x0+1u])+r0b[x1+1u]+r1b[x0+1u]+r1b[x1+1u]+2u)>>2);
            dst[3u*ox+2u]=uint8_t((uint32_t(r0b[x0])+r0b[x1]+r1b[x0]+r1b[x1]+2u)>>2);
        }
    }
}
extern "C" void native_legacy_direct_snapshot(void);
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;traceRequestIds[i]=0;gValidatedEncSeq[i]=0;gValidatedFence[i]=0;}}
    uint64_t traceRequestIds[8];
    uint64_t traceNextRequest=0;
    uint64_t traceId(const OriginalLegacySwapRequest *r) {for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}return 0;}
    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor's call to the original C2 out of the binding check's window
    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
    unsigned validatedCount() const {unsigned n=0;for(auto entry: validated)if(entry)++n;return n;}
    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}
    void note(unsigned event,int slot,const OriginalLegacySwapRequest *request) {
        if(&native_gpu_trace_enabled && native_gpu_trace_enabled()) {
            OSObject *surface=nullptr;
            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
            IOMemoryDescriptor *memory=surface?native_legacy_surface_descriptor(surface):nullptr;
            uint64_t physical=0;
            // Validation precedes prepare(). Only a retained direct slot owns wired pages.
            for(const auto &wired:directSlots)if(wired.surface==surface && wired.memory==memory){physical=wired.physical;break;}
            gpuTraceEvent(GpuTraceDisplay,0,traceId(request),event,uint64_t(uintptr_t(request)),uint64_t(uintptr_t(surface)),physical,
                          slot,shownSlot,pendingSlot,validatedCount());
            if(surface && (event==1 || event==4))gpuTraceEvent(GpuTraceDisplaySurface,0,traceId(request),physical,native_legacy_surface_width(surface),
                native_legacy_surface_height(surface),native_legacy_surface_stride(surface),native_legacy_surface_format(surface),
                native_legacy_surface_allocation(surface),memory?memory->getLength():0);
        }
        uint32_t submitted=0,retired=0;uint32_t outstanding=0;
        if(&native_adreno_fences && native_adreno_fences(&submitted,&retired)){const int32_t d=int32_t(submitted-retired);outstanding=d>0?(d>255?255:uint32_t(d)):0;}
        if(!native_legacy_ring_cap)return;
        const uint32_t n=native_legacy_ring_count;volatile uint64_t *at=native_legacy_ring[n&(native_legacy_ring_cap-1)];
        at[0]=nowUs();
        at[1]=uint64_t(event)<<56|uint64_t(slot+1)<<48|uint64_t(validatedCount()&255)<<40|uint64_t(outstanding)<<24|((uintptr_t(request)>>4)&0xffffff);
        native_legacy_ring_count=n+1;
    }
    // Microseconds since this request was validated, 0 when it is not tracked.
    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {
        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];
        return 0;
    }
    void noteFlipDelay(const OriginalLegacySwapRequest *request) {
        const uint64_t us=sinceValidated(request);
        if(!us)return;
        native_legacy_swapstat[14]=native_legacy_swapstat[14]+uint32_t(us);
        if(us>native_legacy_swapstat[13])native_legacy_swapstat[13]=uint32_t(us>0xffffffffull?0xffffffffull:us);
        if(us>100000) {
            stat(12);
            if(!native_legacy_snap_count && native_legacy_ring_cap) {
                const uint32_t n=native_legacy_ring_count;
                for(unsigned i=0;i<64;++i) {
                    const uint32_t from=n>=64?n-64+i:i;
                    const uint32_t mask=native_legacy_ring_cap-1;native_legacy_snap[i][0]=from<n?native_legacy_ring[from&mask][0]:0;native_legacy_snap[i][1]=from<n?native_legacy_ring[from&mask][1]:0;
                }
                native_legacy_snap_count=1;
            }
        }
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        const uint32_t encSeq=(&nt01_adreno_bb_committed_seq)?nt01_adreno_bb_committed_seq():0;
        const bool encDone=!encSeq || !&nt01_adreno_bb_encode_done || nt01_adreno_bb_encode_done(encSeq);
        uint64_t capFence=0;
        if(encDone) {
            uint32_t sub=0,ret=0;
            if(&nt01_hwsched_fences && nt01_hwsched_fences(&sub,&ret)) capFence=(1ULL<<32)|uint64_t(sub);
            else if(&native_adreno_fences && native_adreno_fences(&sub,&ret)) capFence=(1ULL<<32)|uint64_t(sub);
        }
        for(unsigned i=0;i<8;++i)if(validated[i]==request){gValidatedEncSeq[i]=encSeq;gValidatedFence[i]=capFence;return;}
        for(unsigned i=0;i<8;++i)if(!validated[i]){validated[i]=request;validatedAt[i]=nowUs();gValidatedEncSeq[i]=encSeq;gValidatedFence[i]=capFence;return;}
        validated[0]=request;validatedAt[0]=nowUs();gValidatedEncSeq[0]=encSeq;gValidatedFence[0]=capFence;
    }
    uint32_t validatedEncSeq(const OriginalLegacySwapRequest *request) const {
        if(!request)return 0;
        for(unsigned i=0;i<8;++i)if(validated[i]==request)return gValidatedEncSeq[i];
        return 0;
    }
    uint64_t validatedFence(const OriginalLegacySwapRequest *request) const {
        if(!request)return 0;
        for(unsigned i=0;i<8;++i)if(validated[i]==request)return gValidatedFence[i];
        return 0;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuTraceRequest=0;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg early-retire, default 1). Retiring the offered
    // swap releases the frame shown before it, whose copy has finished (transferred held this one back); the offered frame itself stays
    // in use until the next swap retires, so the compositor never writes a frame the GPU is still reading.
    bool gpuRetired=false;
    // How a half-float surface is encoded (boot-arg fb-half=2: values already sRGB-encoded), as the GPU client converts it.
    static uint32_t halfOfferFormat() {
        unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
        return mode==2?NGP_RGBA16F_ENCODED:NGP_RGBA16F_LINEAR;
    }
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue (kLegacyVsyncClients) never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
    // Direct scanout state, used on the work loop only. DPU 9.2 inside the MDP block (0xae01000): VIG 0 and 1 at 0x4000 and 0x6000 (source
    // address 0 at +0x14, stride 0 at +0x24; VIG 1 takes the right half through its own source x), CTL 0 at 0x15000 (flush at +0x18, VIG 0
    // and 1 are bits 0 and 1). i562: a flush of the two pipes latched within 5.4 ms with no start (the panel refreshes by itself).
    struct DirectSlot {
        OSObject *surface;
        IOMemoryDescriptor *memory;
        uint32_t iova;
        uint32_t stride;
        uint64_t used,physical;
        bool isUbwc,stale;
        uint32_t ubwcGen,dataOff,dataPitch,metaOff,metaPitch;
        void *ubwcHold;
    };
    static constexpr unsigned kDirectSlots=4;
    DirectSlot directSlots[kDirectSlots]={};
    IOMemoryMap *mdpMap=nullptr;
    volatile uint32_t *mdp=nullptr;
    uint64_t *directPages=nullptr;
    IOTimerEventSource *latchTimer=nullptr;
    const OriginalLegacySwapRequest *latchRequest=nullptr;
    uint64_t latchStart=0,latchStartCont=0,directClock=0;
    uint32_t latchSwapId=0,fiReg=0,fiTx=0,fiDrop=0,fiActive=0,fiLastMask=0,fiLastSentSwapId=0;
    bool fiLoggedSup=false,fiLoggedMask=false;
    struct FrameInfoBlob {uint32_t swapID,pad;uint64_t words[3];};
    static bool nt01FrameInfoEnabled() {
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        return false;
#else
        unsigned enabled=1;PE_parse_boot_argn("nt01-frameinfo",&enabled,sizeof(enabled));return enabled!=0;
#endif
    }
    static uint32_t readSwapID(const OriginalLegacySwapRequest *request) {
        uint32_t swapID=0;
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(request)memcpy(&swapID,reinterpret_cast<const unsigned char *>(request)+kRequestSwapId,sizeof(swapID));
#else
        (void)request;
#endif
        return swapID;
    }
    static uint64_t absToContClamped(uint64_t targetAbs,uint64_t nowAbs,uint64_t nowCont) {
        if(targetAbs<=nowAbs) {
            const uint64_t delta=nowAbs-targetAbs;
            return (nowCont>delta)?(nowCont-delta):0;
        }
        return nowCont;
    }
    void dispatchFrameInfo(uint32_t swapID,uint64_t presCont,uint64_t reqCont,uint64_t fenceCont) {
#if !(defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS)
        if(!swapID || !nt01FrameInfoEnabled())return;
        if(swapID==fiLastSentSwapId)return;
        fiLastSentSwapId=swapID;
        void *entry=nullptr;
        memcpy(&entry,reinterpret_cast<const unsigned char *>(this)+kLegacyFrameInfoClients,sizeof(entry));
        if(!entry)return;
        const FrameInfoBlob blob{swapID,0,{presCont,(reqCont<=presCont)?reqCont:presCont,(fenceCont<=presCont)?fenceCont:presCont}};
        while(entry) {
            void *next=nullptr;
            memcpy(&next,entry,sizeof(next));
            (void)doFrameInfoNotify(entry,&blob);
            entry=next;
        }
#else
        (void)swapID;(void)presCont;(void)reqCont;(void)fenceCont;
#endif
    }
    int shownSlot=-1,pendingSlot=-1;
    uint32_t shownStride=0;
    uint64_t snapPinStart;
    int snapPinSlot;
    bool snapPinActive;
    // Keep the first successful fence snapshot for this request across pending and busy polls.
    const OriginalLegacySwapRequest *fenceFor=nullptr;
    uint32_t fenceTarget=0;
    uint64_t fenceSince=0;
    bool fenceCaptured=false,fenceSlow=false;
    IOTimerEventSource *fenceTimer=nullptr;
    IOInterruptEventSource *gpuWakeSource=nullptr;
    IOMemoryMap *mdssMap=nullptr;
    volatile uint32_t *mdss=nullptr;
    IOInterruptEventSource *vsyncWakeSource=nullptr;
    thread_call_t latchExactCall=nullptr;
    bool directOn=false,directBoot=true,directRetired=false,latchPllEnabled=true;
    bool dpuUbwcEnabled=false,dpuUbwcSwap=true,shownUbwc=false;
    uint32_t vigBaseFmt[2]={},vigBaseUnpack[2]={},vigUbwcUnpack[2]={},vigBaseOp[2]={},vigBaseUbwcCtrl[2]={},vigBaseFetchCfg[2]={};
    uint32_t ubwcFlips=0,ubwcErrs=0;
    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;
    void startDirect() {
        unsigned mode=0;PE_parse_boot_argn("dpu-scanout",&mode,sizeof(mode));
        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31) || !primary)return;
        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);
        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(memory)memory->release();
        IODeviceMemory *mdssMem=IODeviceMemory::withRange(0xae00000,0x1000);
        mdssMap=mdssMem?mdssMem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(mdssMem)mdssMem->release();
        directPages=static_cast<uint64_t *>(IOMallocData(8192*sizeof(uint64_t)));
        IOWorkLoop *loop=getWorkLoop();
        latchTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::latchFired):nullptr;
        fenceTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        gpuWakeSource=loop?IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::gpuWakeFired):nullptr;
        vsyncWakeSource=loop?IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::vsyncWakeFired):nullptr;
        latchExactCall=thread_call_allocate_with_options(latchExactFired,this,THREAD_CALL_PRIORITY_HIGH,THREAD_CALL_OPTIONS_ONCE);
        bool addedFence=false,addedLatch=false,addedWake=false,addedVsync=false;
        if(mdpMap && directPages && latchTimer && fenceTimer && gpuWakeSource && vsyncWakeSource) {
            addedFence=(loop->addEventSource(fenceTimer)==kIOReturnSuccess);
            addedLatch=addedFence && (loop->addEventSource(latchTimer)==kIOReturnSuccess);
            addedWake=addedLatch && (loop->addEventSource(gpuWakeSource)==kIOReturnSuccess);
            addedVsync=addedWake && (loop->addEventSource(vsyncWakeSource)==kIOReturnSuccess);
        }
        if(!addedVsync) {
            if(loop) {
                if(addedWake)loop->removeEventSource(gpuWakeSource);
                if(addedLatch)loop->removeEventSource(latchTimer);
                if(addedFence)loop->removeEventSource(fenceTimer);
            }
            if(latchExactCall){thread_call_free(latchExactCall);latchExactCall=nullptr;}
            OSSafeReleaseNULL(mdssMap);OSSafeReleaseNULL(mdpMap);OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);OSSafeReleaseNULL(gpuWakeSource);OSSafeReleaseNULL(vsyncWakeSource);
            if(directPages){IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;}
            return;
        }
        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());
        mdss=mdssMap?reinterpret_cast<volatile uint32_t *>(mdssMap->getVirtualAddress()):nullptr;
        unsigned latchPll=1;PE_parse_boot_argn("nt01-latch-pll",&latchPll,sizeof(latchPll));
        latchPllEnabled=(latchPll!=0);
        directOn=true;gDirectDisplay=this;
        __atomic_store_n(&gGpuWakeSource,gpuWakeSource,__ATOMIC_RELEASE);
        __atomic_store_n(&gVsyncWakeSource,vsyncWakeSource,__ATOMIC_RELEASE);
        __atomic_store_n(&gDpuMdp,mdp,__ATOMIC_RELEASE);
        __atomic_store_n(&gDpuMdss,mdss,__ATOMIC_RELEASE);
        unsigned dpuIrq=1u;
        PE_parse_boot_argn("nt01-dpu-irq",&dpuIrq,sizeof(dpuIrq));
        const uint32_t hw0=mdss?mdss[kDpuMdssHwIntrStatus/4]:0xffffffffu;
        const uint32_t topen0=mdp[kDpuTopIntrEn/4];
        const uint32_t topst0=mdp[kDpuTopIntrSt/4];
        const uint32_t line0=mdp[kDpuIntf1LineCnt/4]&0xffffu;
        uint32_t prior=0u;
        IOReturn attachRc=kIOReturnUnsupported;
        if(dpuIrq!=0u && mdss && hw0==0u && &armcpu_spi_attach_owned) {
            mdp[kDpuTopIntrClr/4]=kDpuIntfVsyncBit;
            __asm__ volatile("dsb sy" ::: "memory");
            attachRc=armcpu_spi_attach_owned(kDpuMdssSpiIntid,dpuVsyncIrqHandler,&gDpuIrqCookie,&prior);
            if(attachRc==kIOReturnSuccess) {
                mdp[kDpuTopIntrEn/4]=topen0|kDpuIntfVsyncBit;
                __asm__ volatile("dsb sy" ::: "memory");
                __atomic_store_n(&gDpuIrqEnabled,1u,__ATOMIC_RELEASE);
            }
        }
        IOLog("NT01_DPU_IRQ_INIT en=%u hw0=0x%x rc=0x%x prior=0x%x topen=0x%x->0x%x topst=0x%x line=%u\n",
              dpuIrq,hw0,unsigned(attachRc),prior,topen0,mdp[kDpuTopIntrEn/4],topst0,line0);
        unsigned ubwcArg=1u,ubwcSwapArg=1u;
        PE_parse_boot_argn("dpu-ubwc",&ubwcArg,sizeof(ubwcArg));
        PE_parse_boot_argn("dpu-ubwc-swap",&ubwcSwapArg,sizeof(ubwcSwapArg));
        dpuUbwcEnabled=(ubwcArg!=0u);
        dpuUbwcSwap=(ubwcSwapArg!=0u);
        auto swapRb=[](uint32_t pat)->uint32_t {
            uint32_t out=0u;
            for(unsigned s=0u;s<32u;s+=8u) {
                uint32_t c=(pat>>s)&0xffu;
                if(c==1u)c=2u;else if(c==2u)c=1u;
                out|=(c<<s);
            }
            return out;
        };
        for(unsigned i=0;i<2;++i) {
            const uint32_t vig=kVig[i];
            vigBaseFmt[i]=mdp[(vig+0x30)/4];
            vigBaseUnpack[i]=mdp[(vig+0x34)/4];
            vigUbwcUnpack[i]=dpuUbwcSwap?swapRb(vigBaseUnpack[i]):vigBaseUnpack[i];
            vigBaseOp[i]=mdp[(vig+0x38)/4];
            vigBaseUbwcCtrl[i]=mdp[(vig+0x44)/4];
            vigBaseFetchCfg[i]=mdp[(vig+0x48)/4];
            IOLog("NT01_DPU_VIG_INIT p=%u en=%u swap=%u sz=0x%x xy=0x%x out=0x%x fmt=0x%x unp=0x%x->0x%x op=0x%x uctrl=0x%x fcfg=0x%x uerr=0x%x\n",
                  i,dpuUbwcEnabled?1u:0u,dpuUbwcSwap?1u:0u,
                  mdp[(vig+0x00)/4],mdp[(vig+0x04)/4],mdp[(vig+0x08)/4],
                  vigBaseFmt[i],vigBaseUnpack[i],vigUbwcUnpack[i],vigBaseOp[i],
                  vigBaseUbwcCtrl[i],vigBaseFetchCfg[i],mdp[(vig+0x138)/4]);
        }
        if(mdss) {
            const uint32_t decVer=mdss[0x58/4],mStat0=mdss[0x144/4],mCtrl20=mdss[0x150/4],mPred0=mdss[0x154/4];
            if(dpuUbwcEnabled) {
                mdss[0x144/4]=0x103eu;
                mdss[0x150/4]=3u;
                mdss[0x154/4]=1u;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            IOLog("NT01_DPU_MDSS_UBWC dec=0x%x stat=0x%x->0x%x ctrl2=0x%x->0x%x pred=0x%x->0x%x\n",
                  decVer,mStat0,mdss[0x144/4],mCtrl20,mdss[0x150/4],mPred0,mdss[0x154/4]);
        }
    }
    // The diagnostic screenshot reads the boot memory, which the display no longer scans: draw the surface on screen into it (rows of the
    // visible width) so the picture shows what the panel shows.
    friend void native_legacy_direct_snapshot(void);
    void snapshot() {
        if(!directOn || directBoot || shownSlot<0 || !bootMapping || !shownStride)return;
        IOMemoryDescriptor *source=directSlots[shownSlot].memory;
        PE_Video video={};uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        if(!source || PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() || video.v_width!=width || video.v_height!=height)return;
        uint8_t *out=reinterpret_cast<uint8_t *>(bootMapping->getVirtualAddress());
        for(uint32_t y=0;y<height && uint64_t(y+1)*video.v_rowBytes<=bootMapping->getLength();++y)
            if(source->readBytes(uint64_t(y)*shownStride,out+uint64_t(y)*video.v_rowBytes,uint64_t(width)*4)!=uint64_t(width)*4)return;
    }
    void flip(uint32_t iova,uint32_t stride,const DirectSlot *ubwcSlot=nullptr) {
        const bool wantUbwc=(ubwcSlot && ubwcSlot->isUbwc);
        if(directBoot || stride!=shownStride || wantUbwc!=shownUbwc) {
            for(unsigned waited=0;waited<16000 && (mdp[kCtlFlush/4]&0x3);waited+=50)IODelay(50);
        }
        shownStride=stride;
        shownUbwc=wantUbwc;
        for(unsigned i=0;i<2;++i) {
            const uint32_t vig=kVig[i];
            if(wantUbwc) {
                mdp[(vig+0x14)/4]=iova+ubwcSlot->dataOff;
                mdp[(vig+0x18)/4]=0u;
                mdp[(vig+0x1c)/4]=iova+ubwcSlot->metaOff;
                mdp[(vig+0x20)/4]=0u;
                mdp[(vig+0x24)/4]=ubwcSlot->dataPitch&0xffffu;
                mdp[(vig+0x28)/4]=ubwcSlot->metaPitch&0xffffu;
                mdp[(vig+0x30)/4]=(vigBaseFmt[i]&~(3u<<30))|(2u<<30);
                mdp[(vig+0x34)/4]=vigUbwcUnpack[i];
                mdp[(vig+0x38)/4]=vigBaseOp[i]|1u;
                mdp[(vig+0x44)/4]=0x40000000u;
                mdp[(vig+0x48)/4]=0x000c0087u;
            } else {
                mdp[(vig+0x14)/4]=iova;
                mdp[(vig+0x18)/4]=0u;
                mdp[(vig+0x1c)/4]=0u;
                mdp[(vig+0x20)/4]=0u;
                mdp[(vig+0x24)/4]=stride&0xffffu;
                mdp[(vig+0x28)/4]=0u;
                mdp[(vig+0x30)/4]=vigBaseFmt[i];
                mdp[(vig+0x34)/4]=vigBaseUnpack[i];
                mdp[(vig+0x38)/4]=vigBaseOp[i];
                mdp[(vig+0x44)/4]=vigBaseUbwcCtrl[i];
                mdp[(vig+0x48)/4]=vigBaseFetchCfg[i];
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
        mdp[kCtlFlush/4]=0x3;
        __asm__ volatile("dsb sy" ::: "memory");
        if(wantUbwc) {
            ++ubwcFlips;
            const uint32_t err0=mdp[(kVig[0]+0x138)/4];
            const uint32_t err1=mdp[(kVig[1]+0x138)/4];
            const bool hasErr=(err0|err1)!=0u;
            if(hasErr)++ubwcErrs;
            if(ubwcFlips<=3u || ubwcFlips==60u || ubwcFlips==300u || (hasErr && ubwcErrs<=8u)) {
                IOLog("NT01_DPU_UBWC_FLIP n=%u iova=0x%x data=%u/%u meta=%u/%u gen=%u err=0x%x/0x%x tot_err=%u\n",
                      ubwcFlips,iova,ubwcSlot->dataOff,ubwcSlot->dataPitch,
                      ubwcSlot->metaOff,ubwcSlot->metaPitch,ubwcSlot->ubwcGen,err0,err1,ubwcErrs);
            }
        }
    }
    // The slot that holds this surface, mapping it into a free one (never the one on screen or the one waiting to latch) the first time.
    int directSlot(OSObject *surface,IOMemoryDescriptor *memory) {
        ++directClock;
        int pick=-1;
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(!directSlots[k].stale && directSlots[k].surface==surface && directSlots[k].memory==memory) {
                const uint32_t curGen=(dpuUbwcEnabled && &nt01_adreno_ubwc_gen)
                    ?nt01_adreno_ubwc_gen(directSlots[k].physical):0u;
                if(curGen==directSlots[k].ubwcGen) {
                    directSlots[k].used=directClock;
                    return int(k);
                }
                if(int(k)==shownSlot || int(k)==pendingSlot) {
                    directSlots[k].stale=true;
                } else {
                    pick=int(k);
                }
                break;
            }
        }
        if(pick<0) {
            for(unsigned k=0;k<kDirectSlots;++k) {
                if(int(k)==shownSlot || int(k)==pendingSlot)continue;
                if(pick<0 || !directSlots[k].surface || (directSlots[pick].surface && directSlots[k].used<directSlots[pick].used))pick=int(k);
            }
        }
        if(pick<0)return -1;
        DirectSlot &slot=directSlots[pick];
        if(slot.ubwcHold) {
            if(&nt01_adreno_ubwc_release)nt01_adreno_ubwc_release(slot.ubwcHold);
            slot.ubwcHold=nullptr;
        }
        if(slot.surface) {
            slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            native_legacy_direct[6]=native_legacy_direct[6]+1;
        }
        slot.isUbwc=false;slot.stale=false;slot.ubwcGen=0u;
        if(memory->getLength()>8192ull*4096 || memory->prepare()!=kIOReturnSuccess){native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        IOByteCount seg0Len=0;
        const addr64_t linearPa0=memory->getPhysicalSegment(0,&seg0Len,kIOMemoryMapperNone);
        if(dpuUbwcEnabled && &nt01_adreno_ubwc_acquire && linearPa0 && !(linearPa0&0xfffULL)) {
            unsigned ubwcCount=0;
            uint32_t dOff=0,dPitch=0,mOff=0,mPitch=0,uGen=0;
            void *uHold=nullptr;
            if(nt01_adreno_ubwc_acquire(linearPa0,directPages,8192u,&ubwcCount,&dOff,&dPitch,&mOff,&mPitch,&uGen,&uHold)) {
                const uint32_t uIova=native_ufs_dpu_map(unsigned(pick),directPages,ubwcCount);
                if(uIova) {
                    surface->retain();memory->retain();
                    slot={surface,memory,uIova,0u,directClock,linearPa0,true,false,uGen,dOff,dPitch,mOff,mPitch,uHold};
                    native_legacy_direct[1]=native_legacy_direct[1]+1;
                    return pick;
                }
                if(&nt01_adreno_ubwc_release)nt01_adreno_ubwc_release(uHold);
            }
        }
        unsigned count=0;bool ok=true;
        for(IOByteCount offset=0;offset<memory->getLength() && ok;) {
            IOByteCount length=0;
            const addr64_t pa=memory->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!pa || (pa&0xfff) || !length){ok=false;break;}
            for(IOByteCount at=0;at<length && offset+at<memory->getLength();at+=4096)directPages[count++]=pa+at;
            offset+=length;
        }
        const uint32_t iova=ok?native_ufs_dpu_map(unsigned(pick),directPages,count):0;
        if(!iova){memory->complete();native_legacy_direct[2]=native_legacy_direct[2]+1;return -1;}
        surface->retain();memory->retain();
        slot={surface,memory,iova,0u,directClock,directPages[0],false,false,0u,0u,0u,0u,0u,nullptr};
        native_legacy_direct[1]=native_legacy_direct[1]+1;
        return pick;
    }
    // A provider's failed query is not completion. Poll without blocking the display work loop;
    // a slow GPU leaves the previous frame on screen until completion or family cancellation.
    bool nt01GpuProvider(const OriginalLegacySwapRequest *request) {
        uint32_t submitted=0,retired=0,detail[3]{};
        if(fenceFor==request && fenceCaptured)return true;
        if(!&native_adreno_fences_detail)return false;
        // The linked publisher reports detail=0 only before publication with
        // valid output pointers. 1 is lock busy and 3 is unknown progress.
        return native_adreno_fences_detail(&submitted,&retired,detail)||detail[2]!=0;
    }
    bool currentPanelFenceTimer(){
        if(fenceTimer)return true;
        auto loop=getWorkLoop();
        auto timer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;
        if(!timer)return false;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return false;}
        fenceTimer=timer;return true;
    }
    static uint32_t fencePollUs(uint64_t ns) {
        if (&nt01_hwsched_irq_active && nt01_hwsched_irq_active()) return 16000u;
        return (ns < 12000000ull) ? 80u : 250u;
    }
    bool traceGpuComplete=false;
    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        traceGpuComplete=false;
        if(fenceFor!=request) {
            fenceFor=request;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;
        }
        uint32_t submitted=0,retired=0,detail[3]={0,0,4};
        // Preserve the CPU-only backend when no GPU fence interface is linked.
        if(!&native_adreno_fences_detail && !&native_adreno_fences && !&nt01_hwsched_fences_poll && !&nt01_hwsched_fences) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;
        }
        __atomic_store_n(&gGpuFenceWaiting,1u,__ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const uint32_t encTarget=validatedEncSeq(request);
        const bool encReady=!encTarget || !&nt01_adreno_bb_encode_done || nt01_adreno_bb_encode_done(encTarget);
        bool known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):
            (&native_adreno_fences && native_adreno_fences(&submitted,&retired));
        if(!known) {
            const bool hwKnown=&nt01_hwsched_fences_poll?nt01_hwsched_fences_poll(&submitted,&retired):
                (&nt01_hwsched_fences && nt01_hwsched_fences(&submitted,&retired));
            if(hwKnown) {
                known=true;detail[2]=2;
            }
        }
        if(!fenceCaptured) {
            const uint64_t vf=validatedFence(request);
            if(vf!=0) {
                fenceTarget=uint32_t(vf);
                fenceCaptured=true;
                native_legacy_fence_exact[0]=native_legacy_fence_exact[0]+1;
            } else if(encReady && known) {
                uint32_t exactFence=0;
                if(encTarget && &nt01_adreno_bb_fence_for_seq && nt01_adreno_bb_fence_for_seq(encTarget,&exactFence)) {
                    fenceTarget=exactFence;
                    native_legacy_fence_exact[0]=native_legacy_fence_exact[0]+1;
                } else {
                    fenceTarget=submitted;
                    native_legacy_fence_exact[1]=native_legacy_fence_exact[1]+1;
                }
                fenceCaptured=true;
            }
        }
        if(known && fenceCaptured && nt01FenceDone(fenceTarget,submitted,retired)) {
            traceGpuComplete=true;
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),1,fenceTarget,submitted,retired,0,detail[0],detail[1],detail[2]);
            if(fenceSince)note(3,-1,request);
            if(fenceSince) {
                uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                const uint32_t us=uint32_t(ns/1000);
                native_legacy_direct[10]=native_legacy_direct[10]+us;
                if(us>native_legacy_direct[11])native_legacy_direct[11]=us;
                if(us>=8000)native_legacy_direct[13]=native_legacy_direct[13]+1;
            }
            __atomic_store_n(&gGpuFenceWaiting,0u,__ATOMIC_RELEASE);
            if(fenceTimer)fenceTimer->cancelTimeout();
            fenceFor=nullptr;return true;
        }
        if(!fenceSince) {fenceSince=mach_absolute_time();native_legacy_direct[9]=native_legacy_direct[9]+1;stat(6);note(2,-1,request);}
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
        if(ns>=250000000ull && !fenceSlow) {
            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),2,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
            native_legacy_direct[12]=native_legacy_direct[12]+1;
            fenceSlow=true;
        }
        gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),known?3:4,fenceTarget,submitted,retired,ns,detail[0],detail[1],detail[2]);
        __atomic_store_n(&gGpuFenceWaiting,1u,__ATOMIC_RELEASE);
        fenceTimer->setTimeoutUS(fencePollUs(ns));
        return false;
    }
    static void gpuWakeFired(OSObject *owner,IOInterruptEventSource *,int) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick();}
    static void fenceFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->fenceTick();}
    void fenceTick() {
        if(!fenceFor || pendingSwapRequest()!=fenceFor) {
            __atomic_store_n(&gGpuFenceWaiting,0u,__ATOMIC_RELEASE);
            return;
        }
        if(&native_adreno_fences_detail) {
            if(!fenceCaptured) {
                const uint32_t encTarget=validatedEncSeq(fenceFor);
                if(encTarget && &nt01_adreno_bb_encode_done && !nt01_adreno_bb_encode_done(encTarget)) {
                    uint64_t ns=0;
                    if(fenceSince && !fenceSlow) absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                    if(ns<250000000ull) { __atomic_store_n(&gGpuFenceWaiting,1u,__ATOMIC_RELEASE); fenceTimer->setTimeoutUS(fencePollUs(ns)); return; }
                }
            } else {
                uint32_t submitted=0,retired=0,detail[3]={};
                bool known=native_adreno_fences_detail(&submitted,&retired,detail);
                if(!known) known=&nt01_hwsched_fences_poll?nt01_hwsched_fences_poll(&submitted,&retired):(&nt01_hwsched_fences && nt01_hwsched_fences(&submitted,&retired));
                if(known && !nt01FenceDone(fenceTarget,submitted,retired)) {
                    uint64_t ns=0;
                    if(fenceSince && !fenceSlow) absolutetime_to_nanoseconds(mach_absolute_time()-fenceSince,&ns);
                    if(ns<250000000ull) { __atomic_store_n(&gGpuFenceWaiting,1u,__ATOMIC_RELEASE); fenceTimer->setTimeoutUS(fencePollUs(ns)); return; }
                }
            }
        }
        __atomic_store_n(&gGpuFenceWaiting,0u,__ATOMIC_RELEASE);
        if(fenceTimer)fenceTimer->cancelTimeout();
        transferred=false;kickSwapQueue();
    }
    bool armExactLatchAt(uint64_t deadlineAbs) {
        if(!latchExactCall || !vsyncWakeSource)return false;
        (void)thread_call_enter_delayed_with_leeway(latchExactCall,nullptr,deadlineAbs,0,THREAD_CALL_DELAY_SYS_CRITICAL);
        return true;
    }
    bool armExactLatchUS(uint32_t us) {
        uint64_t dl=0;
        clock_interval_to_deadline(us,kMicrosecondScale,&dl);
        return armExactLatchAt(dl);
    }
    void armLatchTimer(uint64_t ns, bool fromVsyncIrq=false) {
        if(!latchTimer)return;
        __atomic_store_n(&gLatchWaiting,1u,__ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(dpuVsyncIrqActive()) {
            if(!fromVsyncIrq && ns<12000000ull) {
                if(latchExactCall)thread_call_cancel(latchExactCall);
                latchTimer->setTimeoutUS(16000u);
                return;
            }
            if(fromVsyncIrq && ns<12000000ull) {
                __atomic_add_fetch(&gDpuIrqEarlyHits,1u,__ATOMIC_RELAXED);
                if(!armExactLatchUS(50u))latchTimer->setTimeoutUS(50u);
                return;
            }
        }
        if(latchPllEnabled && gVsyncPllEnabled && gVsyncPllSamples>=8u &&
           gVsyncPllLastVblankAbs!=0 && gVsyncPllPeriodAbs!=0 && ns<12000000ull) {
            const uint64_t nowAbs=mach_absolute_time();
            if(nowAbs>=gVsyncPllLastVblankAbs && (nowAbs-gVsyncPllLastVblankAbs)<=gVsyncPllPeriodAbs*16ull) {
                const uint64_t elapsed=(nowAbs-gVsyncPllLastVblankAbs)%gVsyncPllPeriodAbs;
                const uint64_t remAbs=gVsyncPllPeriodAbs-elapsed;
                uint64_t marginAbs=0,minSleepAbs=0,maxSleepAbs=0;
                nanoseconds_to_absolutetime(350000ull,&marginAbs);
                nanoseconds_to_absolutetime(450000ull,&minSleepAbs);
                nanoseconds_to_absolutetime(7500000ull,&maxSleepAbs);
                if(elapsed>marginAbs && remAbs>minSleepAbs) {
                    uint64_t sleepAbs=remAbs-marginAbs;
                    if(sleepAbs>maxSleepAbs)sleepAbs=maxSleepAbs;
                    if(!armExactLatchAt(nowAbs+sleepAbs))latchTimer->wakeAtTime(nowAbs+sleepAbs);
                    return;
                }
            }
        }
        const uint32_t pollUs=(ns<12000000ull)?80u:150u;
        if(!armExactLatchUS(pollUs))latchTimer->setTimeoutUS(pollUs);
    }
    static void vsyncWakeFired(OSObject *owner,IOInterruptEventSource *,int) {
        const uint32_t kind=__atomic_exchange_n(&gLatchWakeKind,0u,__ATOMIC_ACQ_REL);
        static_cast<NativeLegacyDisplay *>(owner)->latchTick((kind&1u)!=0u,false);
    }
    static void latchFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->latchTick(false,true);}
    void latchTick(bool fromVsyncIrq=false, bool fromWatchdog=false) {
        if(!latchRequest){__atomic_store_n(&gLatchWaiting,0u,__ATOMIC_RELEASE);return;}
        __atomic_store_n(&gLatchWaiting,1u,__ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(fromWatchdog && dpuVsyncIrqActive())__atomic_add_fetch(&gDpuIrqWatchdogHits,1u,__ATOMIC_RELAXED);
        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-latchStart,&ns);
        gpuTraceEvent(GpuTraceDisplayLatch,0,traceId(latchRequest),mdp[kCtlFlush/4],ns,shownSlot,pendingSlot);
        if((mdp[kCtlFlush/4]&0x3) && ns<50000000ull){armLatchTimer(ns,fromVsyncIrq);return;}
        if(snapPinActive && snapPinSlot==shownSlot && (nowUs()-snapPinStart)<100000ull){latchTimer->setTimeoutUS(500);return;}
        __atomic_store_n(&gLatchWaiting,0u,__ATOMIC_RELEASE);
        if(latchExactCall)thread_call_cancel(latchExactCall);
        if(latchTimer)latchTimer->cancelTimeout();
        if(fromVsyncIrq)__atomic_add_fetch(&gDpuIrqDirectHits,1u,__ATOMIC_RELAXED);
        auto computeVblankAbs=[&](uint64_t nowAbs)->uint64_t {
            if(fromVsyncIrq) {
                const uint64_t irqAbs=__atomic_load_n(&gDpuVsyncLastAbs,__ATOMIC_ACQUIRE);
                if(irqAbs && nowAbs>=irqAbs && (nowAbs-irqAbs)<(gVsyncPllMinPeriodAbs/4ull))return irqAbs;
            }
            return (ns<50000000ull && nowAbs>gVsyncPllHalfPollAbs)?(nowAbs-gVsyncPllHalfPollAbs):nowAbs;
        };
        if(gVsyncPllEnabled && ns<50000000ull) {
            const uint64_t nowAbs=mach_absolute_time();
            const uint64_t vblankAbs=computeVblankAbs(nowAbs);
            if(gVsyncPllLastVblankAbs!=0 && vblankAbs>gVsyncPllLastVblankAbs) {
                const uint64_t dt=vblankAbs-gVsyncPllLastVblankAbs;
                if(dt>=gVsyncPllMinPeriodAbs && dt<=gVsyncPllMaxPeriodAbs) {
                    uint64_t est=(gVsyncPllPeriodAbs*15ull+dt+8ull)/16ull;
                    if(est<gVsyncPllMinPeriodAbs)est=gVsyncPllMinPeriodAbs;
                    if(est>gVsyncPllMaxPeriodAbs)est=gVsyncPllMaxPeriodAbs;
                    gVsyncPllPeriodAbs=est;
                }
            }
            gVsyncPllLastVblankAbs=vblankAbs;
            ++gVsyncPllSamples;
            native_legacy_vsync_pll[0]=gVsyncPllSamples;
            uint64_t perNs=0;absolutetime_to_nanoseconds(gVsyncPllPeriodAbs,&perNs);
            native_legacy_vsync_pll[1]=uint32_t(perNs/1000ull);
            if(gVsyncPllSamples==32u || gVsyncPllSamples==256u) {
                IOLog("NT01_VSYNC_PLL n=%u period_us=%u err_us=%u corr=%u\n",
                      native_legacy_vsync_pll[0],native_legacy_vsync_pll[1],
                      native_legacy_vsync_pll[2],native_legacy_vsync_pll[3]);
            }
        }
        if(ns>=50000000ull)native_legacy_direct[3]=native_legacy_direct[3]+1;
        const uint32_t us=uint32_t(ns/1000);
        if(us>native_legacy_direct[4])native_legacy_direct[4]=us;
        native_legacy_direct[5]=native_legacy_direct[5]+us;
        if(latchSwapId && nt01FrameInfoEnabled()) {
            static uint32_t fiLeadUs=0xffffffffu;
            static uint64_t fiLeadAbs=0;
            if(fiLeadUs==0xffffffffu) {
                uint32_t v=0u;
                PE_parse_boot_argn("fi-lead",&v,sizeof(v));
                if(v>4000u)v=4000u;
                nanoseconds_to_absolutetime(uint64_t(v)*1000ull,&fiLeadAbs);
                fiLeadUs=v;
                IOLog("NT01_FI_LEAD us=%u\n",fiLeadUs);
            }
            const uint64_t nowAbs=mach_absolute_time();
            const uint64_t nowCont=mach_continuous_time();
            const uint64_t vblankAbs=computeVblankAbs(nowAbs);
            const uint64_t presCont=absToContClamped(vblankAbs,nowAbs,nowCont);
            const uint64_t repPres=(presCont>fiLeadAbs)?(presCont-fiLeadAbs):presCont;
            const uint64_t reqCont=(latchStartCont && latchStartCont<=presCont)?latchStartCont:presCont;
            const uint64_t repReq=(reqCont<=repPres)?reqCont:repPres;
            dispatchFrameInfo(latchSwapId,repPres,repReq,repPres);
        }
        latchSwapId=0;latchStartCont=0;
        shownSlot=pendingSlot;pendingSlot=-1;
        stat(10);note(5,shownSlot,latchRequest);
        const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;
        const bool alreadyRetired=directRetired;directRetired=false;
        if(alreadyRetired) {
            transferred=false;kickSwapQueue();
        } else {
            finishTransfer(request,true,false);
        }
    }
    // Back to the boot loader's memory (the blank frame and the copy are drawn there).
    void directToBoot() {
        if(!directOn || directBoot)return;
        PE_Video v={};
        uint32_t iova=kBootIova,stride=kBootStride;
        if(!PE_current_console(&v) && v.v_baseAddr>=0x80000000ULL && v.v_baseAddr<0x100000000ULL && v.v_rowBytes) {
            iova=uint32_t(v.v_baseAddr);stride=uint32_t(v.v_rowBytes);
        }
        flip(iova,stride);directBoot=true;shownSlot=-1;
        native_legacy_direct[8]=native_legacy_direct[8]+1;
    }
    bool vsyncWanted() const {
        const void *head=nullptr;memcpy(&head,reinterpret_cast<const unsigned char *>(this)+kLegacyVsyncClients,sizeof(head));return head;
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void armVsync() {
        if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        const uint64_t period=(gVsyncPllEnabled && gVsyncPllPeriodAbs)?gVsyncPllPeriodAbs:vsyncInterval;
        vsyncNext+=period;
        if(vsyncNext<=now){vsyncNext=now+period;native_legacy_vsync_observed(3,vsyncHz);}
        if(gVsyncPllEnabled && directOn && !directBoot && gVsyncPllLastVblankAbs!=0 && period>0) {
            if(vsyncNext>=gVsyncPllLastVblankAbs && (vsyncNext-gVsyncPllLastVblankAbs)<=period*240ull) {
                const uint64_t idealRef=gVsyncPllLastVblankAbs+gVsyncPllTargetPhaseAbs;
                const uint64_t rem=(vsyncNext>=idealRef)?((vsyncNext-idealRef)%period):((period-((idealRef-vsyncNext)%period))%period);
                const int64_t err=(rem<=period/2ull)?int64_t(rem):(int64_t(rem)-int64_t(period));
                uint64_t errNs=0;absolutetime_to_nanoseconds(uint64_t(err<0?-err:err),&errNs);
                native_legacy_vsync_pll[2]=uint32_t(errNs/1000ull);
                int64_t corr=-(err/2);
                const int64_t maxStep=int64_t(gVsyncPllMaxStepAbs);
                if(corr>maxStep)corr=maxStep;
                if(corr<-maxStep)corr=-maxStep;
                if(corr!=0) {
                    const uint64_t adjusted=uint64_t(int64_t(vsyncNext)+corr);
                    if(adjusted>now+period/2ull) {
                        vsyncNext=adjusted;
                        native_legacy_vsync_pll[3]=native_legacy_vsync_pll[3]+1;
                    }
                }
            }
        }
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
    }
    void startVsync() {
        unsigned hz=native_legacy_refresh_hz();
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        unsigned pll=1;PE_parse_boot_argn("vsync-pll",&pll,sizeof(pll));
        gVsyncPllEnabled=(pll!=0 && hz>=60);
        gVsyncPllLastVblankAbs=0;
        gVsyncPllPeriodAbs=vsyncInterval;
        gVsyncPllMinPeriodAbs=(vsyncInterval*98ull)/100ull;
        gVsyncPllMaxPeriodAbs=(vsyncInterval*102ull)/100ull;
        nanoseconds_to_absolutetime(300000ull,&gVsyncPllTargetPhaseAbs);
        nanoseconds_to_absolutetime(350000ull,&gVsyncPllMaxStepAbs);
        nanoseconds_to_absolutetime(40000ull,&gVsyncPllHalfPollAbs);
        gVsyncPllSamples=0;
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    int captureSnapshot(uint32_t scale,Nt01UsbSnapDesc *out,uint8_t **outAlloc,size_t *outAllocBytes,bool rawOnly=false) {
        if(!out || !outAlloc || !outAllocBytes || !nt01_usb_snap_scale_valid(scale))return -2;
        *outAlloc=nullptr;*outAllocBytes=0;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return -1;
        if(directOn && !directBoot && shownUbwc) {
            if(&nt01_adreno_ubwc_request_snap)(void)nt01_adreno_ubwc_request_snap(250);
            else IOSleep(100);
        }
        struct SnapPin {
            NativeLegacyDisplay *self;
            IOMemoryDescriptor *mem;
            IOMemoryMap *bootMap;
            uint64_t stride;
            uint32_t width,height;
            int slot;
            bool directOn,directBoot,usedDirect,ok;
        } pin={this,nullptr,nullptr,0,0,0,-1,false,false,false,false};
        auto pinAction=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            SnapPin *p=static_cast<SnapPin *>(a0);
            NativeLegacyDisplay *d=p->self;
            if(d->isInactive() || !d->primary)return kIOReturnSuccess;
            d->getDisplayDimensions(&p->width,&p->height);
            if(!p->width || !p->height)return kIOReturnSuccess;
            p->directOn=d->directOn;p->directBoot=d->directBoot;p->slot=d->shownSlot;
            if(d->directOn && !d->directBoot && d->shownSlot>=0 &&
               d->shownSlot<int(kDirectSlots) && d->directSlots[d->shownSlot].memory && d->shownStride) {
                IOMemoryDescriptor *cand=d->directSlots[d->shownSlot].memory;
                cand->retain();
                if(cand->prepare()==kIOReturnSuccess) {
                    uint32_t slotStride=d->directSlots[d->shownSlot].stride;
                    if(!slotStride && d->directSlots[d->shownSlot].surface)
                        slotStride=uint32_t(native_legacy_surface_stride(d->directSlots[d->shownSlot].surface));
                    d->snapPinSlot=d->shownSlot;
                    d->snapPinStart=nowUs();
                    d->snapPinActive=true;
                    p->mem=cand;p->stride=slotStride?uint64_t(slotStride):uint64_t(d->shownStride);p->usedDirect=true;p->ok=true;return kIOReturnSuccess;
                }
                cand->release();
            }
            if(d->bootMapping) {
                p->bootMap=d->bootMapping;p->bootMap->retain();
                PE_Video v={};
                p->stride=(!PE_current_console(&v) && v.v_rowBytes)?uint64_t(v.v_rowBytes):uint64_t(p->width)*4ull;
                p->ok=true;
            }
            return kIOReturnSuccess;
        };
        loop->runAction(pinAction,this,&pin);
        if(!pin.ok)return -1;
        IOMemoryMap *srcMap=nullptr;
        const uint8_t *srcBase=nullptr;
        uint64_t srcLen=0;
        if(pin.mem) {
            srcMap=pin.mem->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
            if(!srcMap || !srcMap->getVirtualAddress()) {
                if(srcMap){srcMap->release();srcMap=nullptr;}
                srcMap=pin.mem->map(kIOMapAnywhere|kIOMapReadOnly);
            }
            if(srcMap && srcMap->getVirtualAddress()) {
                srcLen=srcMap->getLength();
                flush_dcache64(addr64_t(srcMap->getVirtualAddress()),unsigned(srcLen),false);
                srcBase=reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress());
            }
        } else if(pin.bootMap && pin.bootMap->getVirtualAddress()) {
            srcLen=pin.bootMap->getLength();
            srcBase=reinterpret_cast<const uint8_t *>(pin.bootMap->getVirtualAddress());
        }
        auto releasePin=[&]() {
            if(srcMap){srcMap->release();srcMap=nullptr;}
            if(pin.mem){pin.mem->complete();pin.mem->release();pin.mem=nullptr;}
            if(pin.bootMap){pin.bootMap->release();pin.bootMap=nullptr;}
            if(pin.usedDirect) {
                loop->runAction([](OSObject *,void *a0,void *,void *,void *)->IOReturn {
                    NativeLegacyDisplay *d=static_cast<NativeLegacyDisplay *>(a0);
                    d->snapPinActive=false;
                    d->snapPinSlot=-1;
                    if(d->latchRequest){
                        if(!d->armExactLatchUS(50u) && d->latchTimer)d->latchTimer->setTimeoutUS(50);
                    }
                    return kIOReturnSuccess;
                },this,this);
            }
        };
        if(!srcBase || pin.stride<uint64_t(pin.width)*4ull ||
           srcLen<pin.stride*(pin.height-1u)+uint64_t(pin.width)*4ull) {
            IOLog("NT01_USB_SNAP: fail map base=%p len=%llu stride=%llu dim=%ux%u\n",
                  srcBase,static_cast<unsigned long long>(srcLen),
                  static_cast<unsigned long long>(pin.stride),pin.width,pin.height);
            releasePin();return -2;
        }
        const uint32_t outW=pin.width/scale,outH=pin.height/scale;
        if(!outW || !outH || outW>4096u || outH>4096u){releasePin();return -2;}
        const uint64_t rawBytes64=uint64_t(outW)*uint64_t(outH)*3ull;
        if(rawBytes64>(32ull<<20)){releasePin();return -2;}
        const uint32_t rawBytes=uint32_t(rawBytes64);
        const size_t rowBytes=size_t(outW)*3u;
        const size_t outCap=rawOnly?size_t(rawBytes):(size_t(rawBytes)+65536u);
        uint8_t *rowBuf=rawOnly?nullptr:static_cast<uint8_t *>(IOMallocData(rowBytes));
        uint8_t *outBuf=static_cast<uint8_t *>(IOMallocData(outCap));
        if((!rawOnly && !rowBuf) || !outBuf) {
            IOLog("NT01_USB_SNAP: fail alloc row=%p out=%p cap=%zu\n",rowBuf,outBuf,outCap);
            if(rowBuf)IOFreeData(rowBuf,rowBytes);
            if(outBuf)IOFreeData(outBuf,outCap);
            releasePin();return -2;
        }
        uint8_t encoding=NT01_USB_SNAP_ENC_RAW;
        uint32_t encodedBytes=0;
        if(!rawOnly) {
            z_stream zs={};zs.zalloc=snapZAlloc;zs.zfree=snapZFree;
            if(deflateInit2(&zs,Z_BEST_SPEED,Z_DEFLATED,15,8,Z_DEFAULT_STRATEGY)==Z_OK) {
                zs.next_out=outBuf;zs.avail_out=uInt(outCap);
                bool zok=true;
                for(uint32_t oy=0;oy<outH && zok;++oy) {
                    snapExtractRow(srcBase,pin.stride,scale,outW,oy,rowBuf);
                    zs.next_in=rowBuf;zs.avail_in=uInt(rowBytes);
                    const int flush=(oy+1u==outH)?Z_FINISH:Z_NO_FLUSH;
                    for(;;) {
                        const int zr=deflate(&zs,flush);
                        if(zr==Z_STREAM_ERROR){zok=false;break;}
                        if(flush==Z_FINISH){if(zr==Z_STREAM_END)break;if(zs.avail_out==0){zok=false;break;}}
                        else{if(zs.avail_in==0)break;if(zs.avail_out==0){zok=false;break;}}
                    }
                }
                if(zok && zs.total_out>0 && zs.total_out<=rawBytes) {
                    encoding=NT01_USB_SNAP_ENC_ZLIB;
                    encodedBytes=uint32_t(zs.total_out);
                }
                deflateEnd(&zs);
            }
        }
        if(!encodedBytes) {
            for(uint32_t oy=0;oy<outH;++oy)
                snapExtractRow(srcBase,pin.stride,scale,outW,oy,outBuf+size_t(oy)*rowBytes);
            encoding=NT01_USB_SNAP_ENC_RAW;
            encodedBytes=rawBytes;
        }
        if(rowBuf)IOFreeData(rowBuf,rowBytes);
        releasePin();
        out->width=outW;out->height=outH;out->scale=scale;
        out->raw_bytes=rawBytes;out->encoded_bytes=encodedBytes;
        out->crc32=rawOnly?0u:nt01_usb_snap_crc32(outBuf,encodedBytes);
        out->encoding=encoding;out->reserved[0]=out->reserved[1]=out->reserved[2]=0;
        out->data=outBuf;
        *outAlloc=outBuf;*outAllocBytes=outCap;
        IOLog("NT01_USB_SNAP: cap %ux%u s=%u enc=%s %u->%u crc=0x%08x src=%s slot=%d on=%d boot=%d\n",
              outW,outH,scale,nt01_usb_snap_encoding_name(encoding),rawBytes,encodedBytes,out->crc32,
              pin.usedDirect?"direct":"boot",pin.slot,pin.directOn?1:0,pin.directBoot?1:0);
        return 1;
    }
    void free() override {stopVsync();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();}
    void stop(IOService *provider) override {
        if(IOLock *lk=ensureSnapLock()) {
            NativeLegacyDisplay *old=nullptr;
            IOLockLock(lk);
            if(gSnapDisplay==this){old=gSnapDisplay;gSnapDisplay=nullptr;}
            IOLockUnlock(lk);
            if(old)old->release();
        }
        if(nt01_framebuffer_eligible(this)){
            Nt01Panel::Request restore{Nt01Panel::RequestKind::Restore,nullptr,nullptr,0,0,0};
            (void)nt01_framebuffer_submit(this,&restore);
        }
        nt01_panel_unpublish_framebuffer(this);
        stopVsync();
        gVsyncPllLastVblankAbs=0;gVsyncPllPeriodAbs=0;gVsyncPllSamples=0;
        transferred=false;for(auto &entry: validated)entry=nullptr;for(auto &s: gValidatedEncSeq)s=0;for(auto &f: gValidatedFence)f=0;gpuRequest=nullptr;gpuRetired=false;
        snapPinActive=false;snapPinSlot=-1;
        directToBoot();latchRequest=nullptr;latchSwapId=0;latchStartCont=0;fiLastSentSwapId=0;pendingSlot=-1;directRetired=false;
        for(unsigned k=0;k<kDirectSlots;++k) {
            if(directSlots[k].ubwcHold) {
                if(&nt01_adreno_ubwc_release)nt01_adreno_ubwc_release(directSlots[k].ubwcHold);
                directSlots[k].ubwcHold=nullptr;
            }
            if(directSlots[k].surface) {
                directSlots[k].memory->complete();
                OSSafeReleaseNULL(directSlots[k].memory);
                OSSafeReleaseNULL(directSlots[k].surface);
            }
            directSlots[k]={};
        }
        if(__atomic_exchange_n(&gDpuIrqEnabled,0u,__ATOMIC_ACQ_REL)) {
            if(mdp){mdp[kDpuTopIntrEn/4]=mdp[kDpuTopIntrEn/4]&~kDpuIntfVsyncBit;__asm__ volatile("dsb sy" ::: "memory");}
            if(&armcpu_spi_mask_owned)armcpu_spi_mask_owned(kDpuMdssSpiIntid,&gDpuIrqCookie,true);
        }
        __atomic_store_n(&gLatchWaiting,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gVsyncWakeSource,static_cast<IOInterruptEventSource *>(nullptr),__ATOMIC_RELEASE);
        __atomic_store_n(&gDpuMdp,static_cast<volatile uint32_t *>(nullptr),__ATOMIC_RELEASE);
        __atomic_store_n(&gDpuMdss,static_cast<volatile uint32_t *>(nullptr),__ATOMIC_RELEASE);
        if(latchExactCall){thread_call_cancel(latchExactCall);thread_call_free(latchExactCall);latchExactCall=nullptr;}
        if(vsyncWakeSource){if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncWakeSource);OSSafeReleaseNULL(vsyncWakeSource);}
        OSSafeReleaseNULL(mdssMap);mdss=nullptr;
        __atomic_store_n(&gGpuFenceWaiting,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gGpuWakeSource,static_cast<IOInterruptEventSource *>(nullptr),__ATOMIC_RELEASE);
        if(gpuWakeSource){if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(gpuWakeSource);OSSafeReleaseNULL(gpuWakeSource);}
        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}
        if(latchTimer){latchTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(latchTimer);OSSafeReleaseNULL(latchTimer);}
        directOn=false;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (the "powered" word
    // of the state pair) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (the virtual the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        OriginalLegacyStateRequest request={1,0,0,1,1,{}};
        applyStateRequest(&request,false);
    }
    bool start(IOService *provider) override {
        if(!startDisplay(provider))return false;
        publishOneLayer();
        startVsync();startDirect();
        if(primary) {
            if(IOLock *lk=ensureSnapLock()) {
                NativeLegacyDisplay *old=nullptr;
                IOLockLock(lk);
                if(gSnapDisplay!=this){old=gSnapDisplay;retain();gSnapDisplay=this;}
                IOLockUnlock(lk);
                if(old)old->release();
            }
        }
        return true;
    }
    // CoreAnimation reads how many layers the display scans out from IOMFBNumLayers (MaxNumLayers). Without the property it may hand a
    // full-screen layer (an app's Metal layer) to the display as a detached layer of its own, copied through the IOSurfaceAccelerator
    // scaler, which does not exist here (backboardd aborts: "Failed to create IOSurfaceAccelerator"). This display scans out one layer.
    void publishOneLayer() {
        OSDictionary *layers=OSDictionary::withCapacity(1);
        OSNumber *count=OSNumber::withNumber(1ULL,32);
        if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
        OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        if(!native_legacy_ring) {
            const uint32_t cap=65536;
            volatile uint64_t (*memory)[2]=(volatile uint64_t (*)[2])IOMallocZero(sizeof(uint64_t)*2*cap);
            if(memory) {native_legacy_ring=memory;native_legacy_ring_cap=cap;}
        }
        if(primary && bootMapping)announcePoweredByFirmware();
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when vsync asks for more.
        unsigned hz=native_legacy_refresh_hz();
        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
        if(primary&&bootMapping)nt01_panel_publish_framebuffer(this);
    }
    bool isMainDisplay() override {return primary;}
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to vsync Hz range. The panel has no
    // variable refresh, so vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=native_legacy_refresh_hz();
        if(hz<=60 || hz>240)return true;
        unsigned locked=0;PE_parse_boot_argn("vsync-fixed",&locked,sizeof(locked));
        const uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        nt01_family_event(8,logicalPM,primary,bootMapping!=nullptr,transferred);
        armVsync();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    bool nt01RestoreForFallback() {
        if(!nt01_framebuffer_eligible(this))return true;
        Nt01Panel::Request restore{Nt01Panel::RequestKind::Restore,nullptr,nullptr,0,0,0};
        const auto r=nt01_framebuffer_submit(this,&restore);
        return r==kIOReturnSuccess || r==kIOReturnUnsupported;
    }
    void kickOnce() {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        stat(1);
        if(enabled!=1 || !logicalPM || !bootMapping || !primary){stat(3);return;}
        if(transferred){stat(2);return;}
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request)){stat(4);return;}
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        if(!surface && !nt01RestoreForFallback())return;
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            stat(8);note(8,-1,request);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            finishTransfer(request);
            return;
        }
        if(!surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeScanoutFormat(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        nt01_family_event(10,sourceStride,width,height,native_legacy_surface_format(surface));
        noteSurface(surface,memory);
        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));
        if(half) {
            // Every 32nd half-float frame: the centre pixel's four raw components and the sample count, for the boot log. They tell
            // whether a compositor writes linear or encoded values (a mid grey is 0.214 linear and 0.5 encoded).
            static uint32_t tick;
            if((tick++&31)==0) {
                uint16_t pixel[4]={};
                IOMemoryDescriptor *descriptor=OSDynamicCast(IOMemoryDescriptor,memory);
                const uint64_t offset=(uint64_t)(height/2)*sourceStride+(uint64_t)(width/2)*8;
                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {
                    native_legacy_center_half[0]=(uint64_t)pixel[0]|(uint64_t)pixel[1]<<16|(uint64_t)pixel[2]<<32|(uint64_t)pixel[3]<<48;
                    native_legacy_center_half[1]=native_legacy_center_half[1]+1;
                }
            }
        }
        // This path consumes only a genuine, resolved GPU retirement fence.
        // A missing/unknown producer stays with its existing backend policy.
        if(!half && !gpuBypass && nt01_framebuffer_eligible(this) && nt01GpuProvider(request) && currentPanelFenceTimer()){
            if(!gpuWrote(request)){transferred=true;return;}
            if(traceGpuComplete){
                uint32_t submitted=0,fenceObservedRetired=0,detail[3]{};
                if(!native_adreno_fences_detail(&submitted,&fenceObservedRetired,detail)||int32_t(fenceObservedRetired-fenceTarget)<0){
                    fenceFor=request;fenceCaptured=true;transferred=true;fenceTimer->setTimeoutUS(50);return;
                }
                Nt01Panel::Request panel{Nt01Panel::RequestKind::ReadyFamilySurface,surface,memory,fenceTarget,fenceObservedRetired,sourceStride};
                const auto result=nt01_framebuffer_submit(this,&panel);
                if(result==kIOReturnSuccess){
                    transferred=true;native_legacy_transfer_observed(result,request,length);finishTransfer(request,true);return;
                }
                if(panel.touched&&!panel.restored){native_legacy_transfer_observed(result,request,0);return;}
            }
        }
        if(!nt01RestoreForFallback())return;
        if(directOn && !half && !gpuBypass && latchRequest)stat(5);
        if(directOn && !half && !gpuBypass && !latchRequest) {
            if(!gpuWrote(request)) {transferred=true;return;}
            if(directBoot && (&native_adreno_fences_detail || &native_adreno_fences) && !traceGpuComplete) {
                transferred=true;
                fenceFor=request;
                __atomic_store_n(&gGpuFenceWaiting,1u,__ATOMIC_RELEASE);
                if(currentPanelFenceTimer())fenceTimer->setTimeoutUS(fencePollUs(0));
                return;
            }
            const int slot=directSlot(surface,memory);
            if(slot>=0) {
                native_legacy_swap_stage(1);
                directSlots[slot].stride=uint32_t(sourceStride);
                flip(directSlots[slot].iova,uint32_t(sourceStride),&directSlots[slot]);directBoot=false;
                native_legacy_direct[0]=native_legacy_direct[0]+1;countFormat(5);
                stat(9);note(4,slot,request);noteFlipDelay(request);
                shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;
                latchStart=mach_absolute_time();latchStartCont=mach_continuous_time();latchSwapId=readSwapID(request);
                unsigned directEarly=0;PE_parse_boot_argn("direct-early-retire",&directEarly,sizeof(directEarly));
                if(directEarly==1 && retireSwap(request,true,false)) {
                    directRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
                }
                __atomic_store_n(&gLatchWaiting,1u,__ATOMIC_SEQ_CST);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                if(!(mdp[kCtlFlush/4]&0x3))latchTick(false,false);
                else armLatchTimer(0,false);
                return;
            }
            native_legacy_direct[7]=native_legacy_direct[7]+1;
        }
        directToBoot();
        stat(7);note(7,-1,request);
        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);countFormat(half?7:6);
            shadowValid=false;gpuRequest=request;gpuTraceRequest=traceId(request);gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        // Surfaces may be write-combined (iPadOS 27 display surfaces are): reading them uncached costs seconds per frame. Read through
        // a cacheable view, after cleaning and invalidating it so lines from the previous frame are not reused.
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
        }
        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
        if(half) {
            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,
                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}
            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(9);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request);
            return;
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        if(!native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            stored=length;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        OSSafeReleaseNULL(source);transferred=true;countFormat(8);
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force,bool emitFrameInfo=true) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        const uint32_t swapID=emitFrameInfo?readSwapID(request):0;
        if(!activateOnlyPendingSwap(request))return false;
        stat(11);note(6,-1,request);
        removeValidated(request);
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        if(swapID && nt01FrameInfoEnabled()) {
            const uint64_t nowCont=mach_continuous_time();
            dispatchFrameInfo(swapID,nowCont,nowCont,nowCont);
        }
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false,bool emitFrameInfo=true) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force,emitFrameInfo))return;
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        kickSwapQueue();
    }
#if defined(NATIVE_LEGACY_CANCEL_SWAPS) && NATIVE_LEGACY_CANCEL_SWAPS
    // swap_wait_gated gives up on a swap that has not completed in 5 s ("CommandWake didn't happen even after 5 seconds ... cancelling
    // swaps") and calls this first, then cancels its own queue. Forget the swaps this class tracks: a GPU copy that ends later finds no
    // request (finishGpuSwap), a request the family cancelled is no longer its queue's head, so nothing completes twice and the next
    // frame is not held behind the cancelled one. The family only logs the result; the slot used to be a guard that panicked.
    bool cancelSwapsAfterTimeout() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        __atomic_store_n(&gGpuFenceWaiting,0u,__ATOMIC_RELEASE);
        if(fenceTimer)fenceTimer->cancelTimeout();
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        for(auto &entry: validated)entry=nullptr;
        for(auto &s: gValidatedEncSeq)s=0;
        for(auto &f: gValidatedFence)f=0;
        gpuRequest=nullptr;gpuRetired=false;transferred=false;
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
        // macOS names this slot are_timings_enabled: disp_has_no_clients_gated reprograms the display with a dummy swap when it is
        // true. The virtual-machine display answers false, as a display with no timing generator does.
        return false;
#else
        return true;
#endif
    }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    // macOS: the family calls this slot (notify_swap_done_gated) as the current swap completes. Its swap info goes to the clients
    // that asked for it (swap_info_notify_dispatch_gated, which calls doSwapInfoNotify per request) unless notifications are held,
    // then the held ones go first. Layout and words as the virtual-machine display fills them: swap ID, then the family's swap time,
    // 0, and the swap's two completion words.
    struct SwapInfo {uint32_t swapID,pad;uint64_t words[5];};
    static_assert(sizeof(SwapInfo)==48,"IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing=6;
    SwapInfo swapInfo[kSwapInfoRing];   // no initializers: IOKit objects are allocated zeroed (see validatedAt)
    unsigned swapInfoRead,swapInfoWrite;
    IOReturn collectCompletionReports(uint32_t swapID,void *,uint32_t *,uint32_t) override {
        auto self=reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap=nullptr;memcpy(&swap,self+kLegacyCurrentSwap,sizeof(swap));
        uint32_t dropped=0;
        if(swap)memcpy(&dropped,swap+kRequestDropReasons,4);
        if(!swap || dropped)return kIOReturnUnsupported;
        SwapInfo &info=swapInfo[swapInfoWrite];
        info={};info.swapID=swapID;
        memcpy(&info.words[0],self+kLegacySwapInfoTime,8);
        memcpy(&info.words[2],swap+kRequestSwapInfoA,8);
        uint32_t second=0;memcpy(&second,swap+kRequestSwapInfoB,4);info.words[3]=second;
        uint16_t held=0;memcpy(&held,self+kLegacySwapInfoHeld,2);
        if(held){swapInfoWrite=(swapInfoWrite+1)%kSwapInfoRing;return kIOReturnSuccess;}
        for(;swapInfoRead!=swapInfoWrite;swapInfoRead=(swapInfoRead+1)%kSwapInfoRing)native_legacy_swap_info_dispatch(this,&swapInfo[swapInfoRead]);
        native_legacy_swap_info_dispatch(this,&info);
        return kIOReturnSuccess;
    }
    // The client's async result: the mask, the swap ID and each word the mask asks for (word 1 is the time since its previous
    // notification), as 64-bit values or, with mask bit 31, 32-bit halves; at most 12 values.
    IOReturn doSwapInfoNotify(void *request,const void *blob) override {
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const SwapInfo *>(blob);
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,4);
        uint64_t last=0;memcpy(&last,r+kNotifyLastTime,8);
        io_user_reference_t args[12]={mask,info->swapID};
        unsigned count=2;
        for(unsigned word=0;word<5;++word) {
            if(!(mask>>word&1))continue;
            const uint64_t value=word==1?info->words[0]-last:info->words[word];
            const unsigned need=mask>>31?2:1;
            if(count+need>12){IOLog("IOMFB Packer put: ran out of space\n");continue;}
            if(need==2){args[count++]=uint32_t(value);args[count++]=value>>32;}
            else args[count++]=value;
        }
        memcpy(r+kNotifyLastTime,&info->words[0],8);
        return nativeSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference),kIOReturnSuccess,args,count,
                                     kIOUserNotifyOptionCanDrop);
    }
    // Swap info notifications (type 3) keep their word mask in the request; the display has no other notification type.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(type!=3)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,4);return kIOReturnSuccess;
    }
    // No factory calibration, frame-info trace or CRC on a GOP scanout.
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn setFrameInfoNotificationState(void *,bool) override {return kIOReturnSuccess;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnSuccess;}
#else
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
    // Track 7 (ilk=3): store requested key bitmask from selector 73 into the UserClient notify entry.
    IOReturn setNotifyTagMaskGated(uint32_t type,void *request,uint32_t mask) override {
        if(type!=3 || !request)return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&mask,sizeof(mask));
        fiLastMask=mask;
        if(!fiLoggedMask) {
            fiLoggedMask=true;
            IOLog("NT01_FI mask=%#x\n",mask);
        }
        return kIOReturnSuccess;
    }
    IOReturn setFrameInfoNotificationState(void *request,bool enabled) override {
        if(enabled) {
            ++fiReg;++fiActive;
            IOLog("NT01_FI reg count=%u active=%u mask=%#x\n",fiReg,fiActive,fiLastMask);
        } else {
            if(fiActive)--fiActive;
            if(request){const uint32_t zero=0;memcpy(static_cast<unsigned char *>(request)+kNotifyMask,&zero,sizeof(zero));}
            IOLog("NT01_FI unreg reg=%u active=%u tx=%u drop=%u\n",fiReg,fiActive,fiTx,fiDrop);
        }
        return kIOReturnSuccess;
    }
    // Delivers non-IRQ FrameInfo async notification (ilk=3, flags=0 Mach asyncRef) to QuartzCore.
    IOReturn doFrameInfoNotify(void *request,const void *blob) override {
        if(!request || !blob || !nt01FrameInfoEnabled())return kIOReturnSuccess;
        auto r=static_cast<unsigned char *>(request);
        auto info=static_cast<const FrameInfoBlob *>(blob);
        uint8_t active=0;memcpy(&active,r+kNotifyActive,sizeof(active));
        uint32_t mask=0;memcpy(&mask,r+kNotifyMask,sizeof(mask));
        mask&=0x7u;
        if(!active || !mask)return kIOReturnSuccess;
        auto asyncRef=reinterpret_cast<io_user_reference_t *>(r+kNotifyAsyncReference);
        const bool is64=(asyncRef[0]&1u)!=0;
        const uint32_t outMask=mask|(is64?0u:0x80000000u);
        io_user_reference_t args[8]={outMask,info->swapID};
        unsigned count=2;
        for(unsigned bit=0;bit<3;++bit) {
            if(!((mask>>bit)&1u))continue;
            const uint64_t val=info->words[bit];
            if(is64) {
                args[count++]=val;
            } else {
                args[count++]=uint32_t(val);
                args[count++]=uint32_t(val>>32);
            }
        }
        const IOReturn rc=nativeSendAsyncResult(asyncRef,kIOReturnSuccess,args,count,1u /* kIOUserNotifyOptionCanDrop */);
        if(rc==kIOReturnSuccess) {
            ++fiTx;
            if(fiTx==1u || fiTx==10u || fiTx==120u || (fiTx%1200u)==0u) {
                IOLog("NT01_FI tx=%u swap=%u mask=%#x reg=%u drop=%u\n",fiTx,info->swapID,outMask,fiReg,fiDrop);
            }
        } else {
            ++fiDrop;
            if(fiDrop==1u || (fiDrop%120u)==0u) {
                IOLog("NT01_FI drop=%u rc=%#x tx=%u swap=%u\n",fiDrop,(unsigned)rc,fiTx,info->swapID);
            }
        }
        return rc;
    }
    // Use standard Mach async notifications (flags=0) rather than IOSharedDataQueue.
    bool useFrameInfoDataQueue() override {return !nt01FrameInfoEnabled();}
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    bool consoleReleased=false;
#endif
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=3;bool rectangles=true;
                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};
                for(unsigned offset: rectOffsets) {
                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));
                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;
                }
                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the display (rows or lines padded to the GPU's alignment) is accepted: only the visible rectangle,
                    // which the request's rectangles already name as the whole display, is copied.
                    const uint32_t format=native_legacy_surface_format(surface),planes=native_legacy_surface_planes(surface);
                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&
                       nativeScanoutFormat(format,planes) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                        countFormat(nativeHalf(format,planes)?2:format==0x26424741?1:0);
                    } else {
                        if(!nativeScanoutFormat(format,planes)) {countFormat(3);native_legacy_formats[4]=format;}
                        native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kRequestSurfaces,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {
                reason=5;accepted=true;
            }
        }
        if(accepted){
            // The OS's compositor now owns the panel: the kernel console stops drawing into the framebuffer and stays on the serial
            // console, as IOFramebuffer does when the window server takes a Mac's display over. With vc-text=1 (text console on the
            // boot framebuffer), console lines kept landing over the compositor's frames (macOS run35).
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
            if(!consoleReleased){consoleReleased=true;PE_initialize_console(nullptr,kPEDisableScreen);}
#endif
            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}
        else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates supported FrameInfo trace keys (ilk=3). Report 3 timing keys with flags=0 (Mach async notifications).
    IOReturn supportedFrameInfo(uint32_t index,uint32_t *count,char *key,uint32_t *flags) override {
        if(!count || !key || !flags)return kIOReturnBadArgument;
        bzero(key,64);
        if(!nt01FrameInfoEnabled()) {*count=0;*flags=0;return kIOReturnUnsupported;}
        static const char *const kKeys[3]={"Presentation_time","Requested_presentation","Last_Fence_or_Event_Time"};
        *count=3;*flags=0;
        if(index>=3)return kIOReturnBadArgument;
        memcpy(key,kKeys[index],strlen(kKeys[index])+1);
        if(!fiLoggedSup && index==0) {
            fiLoggedSup=true;
            IOLog("NT01_FI supported count=%u flags=0 key0=%s\n",*count,key);
        }
        return kIOReturnSuccess;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
#if defined(NATIVE_LEGACY_DEFAULT_SURFACE) && NATIVE_LEGACY_DEFAULT_SURFACE
                // The family calls its void slot 316 after startHardware. Our backend supplies the client's default surface.
                if(valid){
                    valid=installDefaultSurface(width,height);
                    OSObject *original=nullptr;
                    memcpy(&original,reinterpret_cast<const uint8_t*>(this)+kLegacyDefaultSurface,sizeof(original));
                    IOMemoryDescriptor *backing=original && original->metaCast("IOSurface")?native_legacy_surface_descriptor(original):nullptr;
                    if(valid&&backing)nt01_retain_default_for_present(original);
                    nt01_family_event(5,valid,backing?native_legacy_surface_stride(original):0,backing?backing->getLength():0,backing?native_legacy_surface_format(original):0);
                }
#endif
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\n");
                if(valid)publishDisplayContainer(width,height);
                // The panel is always connected: reported plugged in, as Apple's virtual-machine display does in start_hardware. While the
                // state stays unplugged, WindowServer keeps this display disabled and composites a virtual main display (macOS-DroidVM).
                if(valid)native_legacy_hotplug_notify(this,1);
#endif
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#if defined(NATIVE_LEGACY_MACOS) && NATIVE_LEGACY_MACOS
    static bool putNumber(OSDictionary *d,const char *key,uint64_t value,unsigned bits=32) {
        OSNumber *n=OSNumber::withNumber(value,bits);bool ok=n && d->setObject(key,n);OSSafeReleaseNULL(n);return ok;
    }
    static bool putString(OSDictionary *d,const char *key,const char *value) {
        OSString *v=OSString::withCString(value);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    static OSDictionary *point(uint32_t x,uint32_t y) {
        OSDictionary *d=OSDictionary::withCapacity(3);
        if(d && (!putNumber(d,"X",x) || !putNumber(d,"Y",y)))OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d,const char *key,uint32_t x,uint32_t y) {
        OSDictionary *v=point(x,y);bool ok=v && d->setObject(key,v);OSSafeReleaseNULL(v);return ok;
    }
    // The display as macOS reads it: one timing element and one color element, the display attributes, the transport and the
    // source and scaling limits, as the virtual-machine display (AppleParavirtDisplay) publishes them for its single mode.
    // What is measured: the active size is the GOP mode this backend scans out, the refresh rate is the rate of its own refresh
    // tick (vsync=, 60 by default). What is derived: the blanking, from the CVT reduced-blanking rule for that size (a GOP display
    // has no timing generator), and the pixel clock from it. The color element is 8-bit RGB SDR with sRGB chromaticities. The
    // physical size comes only from the provider's dot pitch; without one it is left out, as no panel size is known here.
    bool publishDisplayAttributes(uint32_t width,uint32_t height) {
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        uint8_t timingData[80]={};
        uint32_t hTotal=width+160,vTotal=height+23;
        auto word=[&](unsigned offset,uint32_t value){memcpy(timingData+offset,&value,4);};
        word(4,hTotal);word(8,width);word(12,32);word(16,80);word(20,48);word(28,1);
        word(36,vTotal);word(40,height);word(44,6);word(48,14);word(52,3);word(56,hz<<16);
        word(68,(uint32_t)((uint64_t)hTotal*vTotal*hz));
        OSObject *timing=native_legacy_ioav_timing(timingData,2,4);
        OSObject *color=native_legacy_ioav_color(2,8,0,0,0,16,false,nullptr,nullptr,nullptr,nullptr);
        OSDictionary *attributes=OSDictionary::withCapacity(16),*product=OSDictionary::withCapacity(8),*chromaticity=OSDictionary::withCapacity(3);
        OSDictionary *white=point(20493,21561),*transport=OSDictionary::withCapacity(2),*source=OSDictionary::withCapacity(5),*scaling=OSDictionary::withCapacity(2);
        OSArray *colors=OSArray::withCapacity(1),*timings=OSArray::withCapacity(1),*timingColors=OSArray::withCapacity(1);
        bool done=false;
        do {
            if(!timing || !color || !attributes || !product || !chromaticity || !white || !transport || !source || !scaling ||
               !colors || !timings || !timingColors)break;
            auto ident=[](OSObject *element,uint64_t id){
                auto base=reinterpret_cast<uint8_t *>(element);uint32_t score=(uint32_t)id;
                memcpy(base+kIOAVElementID,&id,8);memcpy(base+kIOAVElementScore,&score,4);
            };
            ident(color,kDisplayColorID);ident(timing,kDisplayTimingID);
            if(!colors->setObject(color) || !timingColors->setObject(color) || !timings->setObject(timing))break;
            native_legacy_ioav_timing_colors(timing,timingColors);
            if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||
               !putString(product,"ProductName","UniXNU Display"))break;
            if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||
               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;
            if(!attributes->setObject("SupportsPQEOTF",kOSBooleanFalse) || !attributes->setObject("ProductAttributes",product) ||
               !attributes->setObject("Chromaticity",chromaticity) || !attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse) ||
               !attributes->setObject("DefaultWhitePoint",white) || !attributes->setObject("SupportsStandby",kOSBooleanTrue) ||
               !putNumber(attributes,"ContinuousFrequencySupport",3) ||
               !putNumber(attributes,"NativeFormatHorizontalPixels",width) || !putNumber(attributes,"NativeFormatVerticalPixels",height) ||
               !putNumber(attributes,"PreciseAspectRatio",((uint64_t)width<<16)/height))break;
            uint32_t pitch=0;
            if(getDotPitch(&pitch)==kIOReturnSuccess && pitch) {
                // Dot pitch in dots per inch; image size in centimetres.
                if(!putNumber(attributes,"MaxHorizontalImageSize",(width*254ULL/pitch+50)/100) ||
                   !putNumber(attributes,"MaxVerticalImageSize",(height*254ULL/pitch+50)/100))break;
            }
            if(!putString(transport,"Upstream","Other") || !putString(transport,"Downstream","Other"))break;
            if(!putNumber(source,"MaxSrcBufferWidth",16384) || !putNumber(source,"MaxSrcBufferHeight",16384) ||
               !putNumber(source,"MaxSrcRectWidth",8192) || !putNumber(source,"MaxSrcRectTotal",0) ||
               !putNumber(source,"IOMFBMaxCompressedSizeInBytes",0))break;
            if(!putNumber(scaling,"RGBLayer_MinScaleFraction",4) || !putNumber(scaling,"RGBLayer_MaxScale",4))break;
            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&
                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);
        } while(false);
        OSSafeReleaseNULL(attributes);OSSafeReleaseNULL(product);OSSafeReleaseNULL(chromaticity);OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);OSSafeReleaseNULL(source);OSSafeReleaseNULL(scaling);OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);OSSafeReleaseNULL(timingColors);OSSafeReleaseNULL(color);OSSafeReleaseNULL(timing);
        return done;
    }
    // The display's container identifier, as macOS ties a touch screen to its display: WindowServer (WSHIDDisplayEventListener) takes
    // a digitizer's kUSBContainerID string as a UUID and finds the display whose CoreDisplay container ID equals it
    // (CGXDisplayDeviceWithContainerID). CoreDisplay reads that ID (IODisplayCreateInfoDictionary, "ContainerID") from the IODisplayEDID of
    // the first IODisplay at or below the display's service: the Container ID data block (tag 0x29, revision 0, 16 bytes) of a
    // DisplayID extension (tag 0x70). So a display object of the original IOGraphicsFamily class, never started or registered (no
    // IOGraphics display behavior), sits below this framebuffer with a 256-byte EDID: a base block describing the scanned-out mode
    // (the same derived timing as the timing element) and that extension. The touch screen (ShengHidInput) publishes the same UUID.
    static void containerID(uint8_t uuid[16]) {
        // FNV-1a of /chosen/unique-chip-id, then of the label; name-based (version 5 bits), RFC 4122 variant. The touch device makes it the
        // same way (NativeHidInput.cpp); without a chip id both use the label alone.
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)uuid[half*8+i]=(uint8_t)(h>>(8*i));
        }
        uuid[6]=(uint8_t)((uuid[6]&0x0f)|0x50);uuid[8]=(uint8_t)((uuid[8]&0x3f)|0x80);
    }
    void publishDisplayContainer(uint32_t width,uint32_t height) {
        uint8_t edid[256]={};
        static const uint8_t header[8]={0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00};
        memcpy(edid,header,8);
        edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes' ManufacturerID
        edid[10]=0x01;                         // product 1
        edid[17]=2026-1990;edid[18]=1;edid[19]=4;   // EDID 1.4
        edid[20]=0xa0;                         // digital, 8 bits per color
        uint32_t pitch=0;
        uint32_t widthMm=0,heightMm=0;
        if(getDotPitch(&pitch)==kIOReturnSuccess && pitch){widthMm=(uint32_t)(width*254ULL/pitch/10);heightMm=(uint32_t)(height*254ULL/pitch/10);}
        edid[21]=(uint8_t)((widthMm+5)/10>255?255:(widthMm+5)/10);edid[22]=(uint8_t)((heightMm+5)/10>255?255:(heightMm+5)/10);
        edid[23]=120;                          // gamma 2.2
        edid[24]=0x02;                         // RGB 4:4:4; the preferred timing is the native mode
        static const uint8_t srgb[10]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
        memcpy(edid+25,srgb,10);
        for(unsigned i=38;i<54;++i)edid[i]=0x01;   // no standard timings
        // Detailed timing: the derived reduced-blanking timing of publishDisplayAttributes (blanking 160 x 23, sync 32 x 6, front 48 x 3).
        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;
        const uint32_t hBlank=160,vBlank=23,hFront=48,hSync=32,vFront=3,vSync=6;
        uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;
        uint8_t *d=edid+54;
        d[0]=(uint8_t)clock;d[1]=(uint8_t)(clock>>8);
        d[2]=(uint8_t)width;d[3]=(uint8_t)hBlank;d[4]=(uint8_t)(((width>>8)&0xf)<<4|((hBlank>>8)&0xf));
        d[5]=(uint8_t)height;d[6]=(uint8_t)vBlank;d[7]=(uint8_t)(((height>>8)&0xf)<<4|((vBlank>>8)&0xf));
        d[8]=(uint8_t)hFront;d[9]=(uint8_t)hSync;d[10]=(uint8_t)((vFront&0xf)<<4|(vSync&0xf));d[11]=0;
        d[12]=(uint8_t)widthMm;d[13]=(uint8_t)heightMm;d[14]=(uint8_t)(((widthMm>>8)&0xf)<<4|((heightMm>>8)&0xf));
        d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)
        static const uint8_t name[18]={0,0,0,0xfc,0,'U','n','i','X','N','U','\n',' ',' ',' ',' ',' ',' '};
        memcpy(edid+72,name,18);
        for(unsigned at=90;at<126;at+=18)edid[at+3]=0x10;   // dummy descriptors
        edid[126]=1;
        uint8_t *x=edid+128;
        x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks
        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);
        unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));
        for(unsigned block=0;block<2;++block) {
            unsigned total=0;for(unsigned i=0;i<127;++i)total+=edid[block*128+i];edid[block*128+127]=(uint8_t)(0x100-(total&0xff));
        }
        // The display's UUID, read by QuartzCore's IOMFB display (IOMobileFramebufferCopyProperty "IOMFBUUID", a string) before it makes
        // one up. WindowServer ties a touch screen to the display whose UUID is the digitizer's "displayUUID" property
        // (WSHIDDisplayEventListener::handle_digitizer_added; macOS run41: "no usable displayUUID property; treating as no digitizer
        // added"), so the framebuffer gives the one the touch device publishes: the container UUID.
        {
            uint8_t u[16];containerID(u);char text[37];
            snprintf(text,sizeof(text),"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                     u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
            setProperty("IOMFBUUID",text);
        }
        OSData *data=OSData::withBytes(edid,sizeof(edid));
        if(!data)return;
        setProperty("NativeDisplayEDID",data);   // kept for the worker below, which attaches the display object
        data->release();
        retain();
        thread_t thread=nullptr;
        if(kernel_thread_start(attachDisplayObject,this,&thread)==KERN_SUCCESS)thread_deallocate(thread);
        else release();
    }
    // The IODisplay class is IOGraphicsFamily's, loaded here if nothing has loaded it yet (outside the framebuffer's start).
    static void attachDisplayObject(void *context,wait_result_t) {
        NativeLegacyDisplay *self=static_cast<NativeLegacyDisplay *>(context);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;
        IOService *display=OSDynamicCast(IOService,object);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if(display && edid && display->init()) {
            const uint8_t *bytes=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            display->setProperty("IODisplayEDID",edid);
            display->setProperty("DisplayVendorID",(unsigned long long)(bytes[8]<<8|bytes[9]),32);
            display->setProperty("DisplayProductID",(unsigned long long)(bytes[10]|bytes[11]<<8),32);
            display->setName("NativeDisplay");
            attached=display->attach(self);
        }
        IOLog("NativeLegacyDisplay: display object %s (kext %d)\n",attached?"attached":"not attached",(int)loaded);
        OSSafeReleaseNULL(object);
        self->release();
        thread_terminate(current_thread());
    }
    // Family slots whose IOMobileFramebufferLegacy code answers kIOReturnUnsupported and that macOS's display clients call to bring
    // the display up, implemented as the virtual-machine display does. The mode is the one color and timing element published
    // above; the active size stays the GOP mode the backend scans out.
    uint32_t colorRemapMode=6;   // what the family's get_color_remap_mode answers before any change
    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {
        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);
        return kIOReturnSuccess;
    }
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    // No gamma hardware: the scanout is the surface as given. The family's get_gamma_table keeps answering unsupported.
    IOReturn setGammaTable(void *) override {return kIOReturnSuccess;}
    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}
    // No color matrix hardware either; the compositor's matrix is accepted, as the virtual-machine display accepts it.
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#endif
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
extern "C" void native_legacy_direct_snapshot(void) {if(gDirectDisplay)gDirectDisplay->snapshot();}
extern "C" void native_legacy_display_gpu_wake(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if(!__atomic_load_n(&gGpuFenceWaiting,__ATOMIC_SEQ_CST))return;
    IOInterruptEventSource *src=__atomic_load_n(&gGpuWakeSource,__ATOMIC_ACQUIRE);
    if(src)src->interruptOccurred(nullptr,nullptr,0);
}
extern "C" void native_legacy_dpu_irq_stats(uint32_t out[8]) {
    if(!out)return;
    out[0]=__atomic_load_n(&gDpuIrqCount,__ATOMIC_ACQUIRE);
    out[1]=__atomic_load_n(&gDpuIrqEmpty,__ATOMIC_ACQUIRE);
    out[2]=__atomic_load_n(&gDpuIrqStorm,__ATOMIC_ACQUIRE);
    out[3]=__atomic_load_n(&gDpuIrqDirectHits,__ATOMIC_ACQUIRE);
    out[4]=__atomic_load_n(&gDpuIrqEarlyHits,__ATOMIC_ACQUIRE);
    out[5]=__atomic_load_n(&gDpuIrqWatchdogHits,__ATOMIC_ACQUIRE);
    out[6]=__atomic_load_n(&gDpuIrqLastHw,__ATOMIC_ACQUIRE);
    out[7]=__atomic_load_n(&gDpuIrqLastSt,__ATOMIC_ACQUIRE);
}
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}
static int nt01_usb_snap_acquire_impl(uint32_t scale,Nt01UsbSnapDesc *out,bool rawOnly) {
    IOLock *lk=ensureSnapLock();
    if(!lk)return -1;
    IOLockLock(lk);
    if(gSnapBusy || gSnapBuf){IOLockUnlock(lk);return -3;}
    NativeLegacyDisplay *disp=gSnapDisplay;
    if(disp)disp->retain();
    gSnapBusy=true;
    IOLockUnlock(lk);
    if(!disp) {
        IOLockLock(lk);gSnapBusy=false;IOLockUnlock(lk);
        return -1;
    }
    uint8_t *buf=nullptr;size_t bufBytes=0;
    const int rc=disp->captureSnapshot(scale,out,&buf,&bufBytes,rawOnly);
    disp->release();
    IOLockLock(lk);
    if(rc==1 && buf) {
        gSnapBuf=buf;gSnapBufBytes=bufBytes;
    } else {
        gSnapBusy=false;
        if(buf)IOFreeData(buf,bufBytes);
        if(out)out->data=nullptr;
    }
    IOLockUnlock(lk);
    return rc;
}
extern "C" int nt01_usb_snap_acquire(uint32_t scale,Nt01UsbSnapDesc *out) {
    return nt01_usb_snap_acquire_impl(scale,out,false);
}
extern "C" int nt01_usb_snap_acquire_raw(uint32_t scale,Nt01UsbSnapDesc *out) {
    return nt01_usb_snap_acquire_impl(scale,out,true);
}
extern "C" void nt01_usb_snap_release(void) {
    IOLock *lk=ensureSnapLock();
    if(!lk)return;
    IOLockLock(lk);
    uint8_t *buf=gSnapBuf;const size_t bytes=gSnapBufBytes;
    gSnapBuf=nullptr;gSnapBufBytes=0;gSnapBusy=false;
    IOLockUnlock(lk);
    if(buf)IOFreeData(buf,bytes);
}
extern "C" void *nt01_usb_snap_alloc(size_t bytes) {
    return bytes?IOMallocData(bytes):nullptr;
}
extern "C" void nt01_usb_snap_free(void *ptr,size_t bytes) {
    if(ptr && bytes)IOFreeData(ptr,bytes);
}
