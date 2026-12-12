extern "C" void nt01_hwsched_drain_vm(void *, unsigned) __attribute__((weak_import));
extern "C" bool nt01_hwsched_vm_busy(void *) __attribute__((weak_import));
extern "C" bool nt01_hwsched_needs_pace(void *) __attribute__((weak_import));
extern "C" void nt01_hwsched_pace_wait(void *) __attribute__((weak_import));
extern "C" void native_legacy_display_gpu_wake(void) __attribute__((weak_import));
/* SPDX-License-Identifier: MIT */
/* IOKit surface for an already-running GPU context. The board code (kits/sheng) brings the GPU up, then hands this file
 * the live VM, submit object, ring, clock and optional timer; one IOService is published and each IOServiceOpen creates a
 * connection that mounts its own NativeAdrenoUserClient core. Every connection of a user process gets its own GPU address space
 * (NativeAdrenoProcessVm: its own page table and ASID, switched into the GPU's context bank for its submissions) and its own queue
 * range on the one ring; there is no fixed number of connections. Closing a connection waits for its own jobs, unmaps and frees
 * everything it created and frees its address space. The board's kernel connection uses the kernel table. A GPU hang is found by msm's
 * hangcheck and restarted through the board's hook; only the client whose submission hung sees its device lost. This is not the Metal
 * or Turnip ABI; it carries NativeAdrenoABI.h unchanged.
 * BO CPU mappings are handed out as uncached physical-range mappings to match the GPU's non-cacheable PTEs; a system BO's view maps
 * its own descriptor, and a pool BO's view its physical runs, write-combined (NativeAdrenoPoolView).
 * The connection class is named AGXDeviceUserClient on purpose: the original sandbox profiles of the processes that use Metal
 * allow IOServiceOpen for that user-client class name, and nothing else in this system can create one (the Apple AGX kext is
 * never loaded without an Apple GPU), so the name only decides whether the Adreno Metal plugin may open its own driver. */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOUserClient.h>
#include <string.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPool.h"
#include "NativeGpuTrace.inc"

struct Nt01PreparedImport {
    void *task;
    uint64_t address;
    size_t bytes;
    unsigned bits;
    IOMemoryDescriptor *imported;
    NativeAdrenoPhysicalSpan *spans;
    size_t span_count;
    size_t span_capacity;
    bool read_only;
    bool owner_uncached;
    IOReturn status;
    uint32_t fail_stage;
    uint64_t fail_pa;
    uint64_t fail_offset;
};
extern "C" void nt01_adreno_prepare_import(void *task, uint64_t address, size_t bytes, unsigned bits, Nt01PreparedImport *out);
extern "C" void nt01_adreno_offer_prepared_import(Nt01PreparedImport *prep);
extern "C" void nt01_adreno_discard_import(Nt01PreparedImport *prep);
extern "C" void nt01_adreno_collect_freed_import(IOMemoryDescriptor **out);

extern "C" void proc_selfname(char *, int);
/* The system's render server, the process that composes the display: backboardd on iPadOS, WindowServer on macOS. It gets the
 * reserved row 0 and its mailbox page, the cache export and its own report line. */
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
static constexpr char kRenderServer[]="WindowServer";
#else
static constexpr char kRenderServer[]="backboardd";
#endif
static bool isRenderServer(const char *name,size_t size) {return !strncmp(name,kRenderServer,size);}
extern "C" volatile uint32_t native_adreno_table_switches[8];
/* The plugin's telemetry table (rows of text the Metal bridge keeps), sent as markers: 0xC000|row starts a row, 0x8000|(a<<7)|b appends two characters. */
extern "C" {char native_adreno_metal_rows[48][96];volatile uint32_t native_adreno_metal_rows_seq;}

extern "C" {
/* What the processes that reached this driver did, for the boot diagnostic page. Plain counters and short strings. */
struct NativeAdrenoMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];      /* process names of the latest connections, newest first */
    char reader[3][17];      /* process names that read a registry property of the accelerator, newest first */
    char name_reader[17];    /* latest process that read MetalPluginName specifically */
    char starter[3][17];     /* processes that sent plugin marker 1 (the plugin's initWithAcceleratorPort: started), newest first */
    char report[64];         /* the plugin's own result line (SetMetadata text), latest */
    char report2[64];        /* the plugin's Turnip-phase line (text starting "T " or "W "), latest */
    uint32_t grants;         /* opens granted to the render server by this driver in place of the sandbox verdict (the view in GpuPowerProbe.cpp ends before this) */
} native_adreno_metal_diag;
/* BO CPU views (clientMemoryForType for a BO token): [0] calls, [1] new descriptors, [2] served from the view cache, [3] refused (not a BO / out of
 * resources), [4] last refusal's IOReturn, [5] threads inside now. int-115 showed a backboardd thread in IOConnectMapMemory64 ~650 times a second. */
extern "C" {volatile uint32_t native_adreno_view_diag[6],native_adreno_view_kept;}   /* kept: BoCpuUnmap calls that left the view for another lease */
/* The BO views each process holds, as native_adreno_bo_owners holds the BOs: {pid, live KiB, live views, peak KiB}. A view is an IOKit
 * mapping of the BO's memory in the client, and the VM bills such a mapping to the task that maps it by its whole size (vm_map_enter's
 * iokit_acct entries: the iokit_mapped ledger, which is part of the footprint the memory limits judge). A BO no process views is billed
 * to none. A view mapped twice is billed twice and counted once here. */
volatile uint32_t native_adreno_view_owners[24][4];
}

/* The open type the Adreno plugin passes to IOServiceOpen ('AG'); it lets the driver tell the plugin from the original IOGPU library
 * (type 1 plus an API value) and from any other client of the accelerator. */
enum : UInt32 {NativeAdrenoPluginOpenType=0x4147,NativeAdrenoTunnelMagic=0x4e544e4c /* 'NTNL' */};
/* The display hand-off (boot-arg fb-gpu=1, drivers/GopFramebuffer) reaches the plugin through this already admitted connection: the
 * original sandbox profiles admit this class but not the presenter's own service. Methods 0x7000 + the presenter's NGP_METHOD numbers (mode,
 * wait for a frame, complete it) are forwarded unchanged, without the GPU lock (a wait sleeps); memory type NativeAdrenoScanoutType is the
 * writable scanout. Nothing here touches the GPU. */
enum : UInt32 {NativeAdrenoHandoffBase=0x7000,NativeAdrenoHandoffLast=0x7003,NativeAdrenoScanoutType=0x5343,
               NativeAdrenoHandoffOpenType=0x4148};
/* Open type 0x4148 is a connection that serves only the hand-off: it does not mount a GPU core, so it does not need (or take) a
 * GPU connection slot (the Vulkan driver holds one for as long as the Metal device lives). Same class, so the same sandbox admission. */
extern "C" IOReturn native_gop_handoff_call(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize);
/* Export (int-147): method NativeAdrenoExportMethod hands one in-order piece of a blob to the board's UFS log (kits/sheng/BootLog.c), which writes
 * the newest complete blob to its export area. The render server sends its pipeline caches this way, so a later image can be built with them.
 * Input: {generation, total, offset, bytes} then the bytes. No GPU state is touched; any connection of the render server may send it. */
enum : UInt32 {NativeAdrenoExportMethod=0x7100,NativeAdrenoExportMaxPiece=3968,NativeAdrenoUbwcRegMethod=0x7103,NativeAdrenoXprocUbwcMethod=0x7104};
static_assert(NativeAdrenoUbwcRegMethod!=NativeGpuTraceMethod,"ubwc method collision");
static_assert(NativeAdrenoXprocUbwcMethod!=NativeGpuTraceMethod && NativeAdrenoXprocUbwcMethod!=NativeAdrenoUbwcRegMethod,"xproc ubwc method collision");
struct Nt01XprocUbwcIn {
    uint32_t op;
    uint32_t base_fmt;
    uint64_t linear_va;
    uint64_t shadow_handle;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t ios_seed;
    uint32_t reserved;
};
struct Nt01XprocUbwcOut {
    uint32_t accepted;
    uint32_t gen;
    uint32_t ios_seed;
    uint32_t base_fmt;
    uint64_t handle;
    uint64_t bytes;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
};
static_assert(sizeof(Nt01XprocUbwcIn)==56,"xproc ubwc in");
static_assert(sizeof(Nt01XprocUbwcOut)==56,"xproc ubwc out");
struct Nt01XprocUbwcHold {
    volatile int32_t refcnt;
    size_t bytes;
    size_t span_count;
    bool write_combined;
    IOBufferMemoryDescriptor *desc;
    NativeAdrenoPhysicalSpan *spans;
};
struct Nt01XprocUbwcEntry {
    bool used;
    const void *owner;
    uint64_t linear_va;
    uint64_t linear_pa0;
    uint32_t data_off;
    uint32_t data_pitch;
    uint32_t meta_off;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t base_fmt;
    uint32_t ios_seed;
    uint32_t gen;
    Nt01XprocUbwcHold *hold;
};
static constexpr unsigned kNt01XprocUbwcMaxEntries=32u;
static constexpr uint32_t kNt01XprocOpRegister=1u;
static constexpr uint32_t kNt01XprocOpUpdateSeed=2u;
static constexpr uint32_t kNt01XprocOpUnregister=3u;
static constexpr uint32_t kNt01XprocOpLookupImport=4u;
static IOLock *gXprocUbwcLock=nullptr;
static Nt01XprocUbwcEntry gXprocUbwc[kNt01XprocUbwcMaxEntries]={};
static uint32_t gXprocGenSeq=0;
static IOLock *ensureXprocUbwcLock() {
    IOLock *lk=__atomic_load_n(&gXprocUbwcLock,__ATOMIC_ACQUIRE);
    if(lk)return lk;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&gXprocUbwcLock,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}
static void nt01XprocHoldRelease(Nt01XprocUbwcHold *h) {
    if(!h)return;
    if(__atomic_sub_fetch(&h->refcnt,1,__ATOMIC_ACQ_REL)==0) {
        if(h->desc){(void)h->desc->complete();h->desc->release();h->desc=nullptr;}
        if(h->spans && h->span_count){IODeleteData(h->spans,NativeAdrenoPhysicalSpan,h->span_count);h->spans=nullptr;}
        IOFree(h,sizeof(*h));
    }
}
static void nt01XprocUbwcUnregisterOwner(const void *owner,uint64_t linearVa,bool matchVa) {
    IOLock *lk=ensureXprocUbwcLock();
    if(!lk)return;
    Nt01XprocUbwcHold *drop[kNt01XprocUbwcMaxEntries]={};
    unsigned dropCnt=0;
    IOLockLock(lk);
    for(unsigned i=0;i<kNt01XprocUbwcMaxEntries;++i) {
        if(gXprocUbwc[i].used && gXprocUbwc[i].owner==owner &&
           (!matchVa || gXprocUbwc[i].linear_va==linearVa)) {
            drop[dropCnt++]=gXprocUbwc[i].hold;
            gXprocUbwc[i]={};
        }
    }
    IOLockUnlock(lk);
    for(unsigned i=0;i<dropCnt;++i)nt01XprocHoldRelease(drop[i]);
}
struct Nt01UbwcRegIn {
    uint64_t linear_va;
    uint64_t shadow_handle;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t reserved;
};
struct Nt01UbwcRegOut {
    uint32_t accepted;
    uint32_t gen;
};
static_assert(sizeof(Nt01UbwcRegIn)==48,"ubwc reg in");
static_assert(sizeof(Nt01UbwcRegOut)==8,"ubwc reg out");

struct Nt01UbwcHold {
    volatile int32_t refcnt;
    unsigned page_count;
    IOBufferMemoryDescriptor *desc;
    NativeAdrenoPoolGrant *grant;
    uint64_t *pages;
};
struct Nt01UbwcEntry {
    bool used;
    const void *owner;
    uint64_t linear_va;
    uint64_t linear_pa0;
    uint32_t data_off;
    uint32_t data_pitch;
    uint32_t meta_off;
    uint32_t meta_pitch;
    uint32_t gen;
    Nt01UbwcHold *hold;
};
static constexpr unsigned kNt01UbwcMaxEntries=16u;
static IOLock *gUbwcLock=nullptr;
static Nt01UbwcEntry gUbwcEntries[kNt01UbwcMaxEntries]={};
static uint32_t gUbwcGenSeq=0;
static uint32_t gUbwcSnapReq=0;
static uint32_t gUbwcSnapDone=0;
static uint32_t gUbwcSnapClients=0;
static constexpr uint32_t kNt01UbwcFlagWaitSnap=1u;
static constexpr uint32_t kNt01UbwcFlagSnapDone=2u;
static constexpr unsigned kNt01DpuObservedMax=16u;
static uint64_t gDpuObservedPa0[kNt01DpuObservedMax]={};
static unsigned gDpuObservedCnt=0u;
static void nt01UbwcNoteDpuPa0Locked(uint64_t pa0) {
    if(!pa0)return;
    for(unsigned i=0;i<kNt01DpuObservedMax;++i) {
        if(gDpuObservedPa0[i]==pa0)return;
    }
    const unsigned idx=(gDpuObservedCnt++)%kNt01DpuObservedMax;
    gDpuObservedPa0[idx]=pa0;
}
static bool nt01UbwcIsDpuPa0Locked(uint64_t pa0) {
    if(!pa0)return false;
    for(unsigned i=0;i<kNt01DpuObservedMax;++i) {
        if(gDpuObservedPa0[i]==pa0)return true;
    }
    return false;
}

static IOLock *ensureUbwcLock() {
    IOLock *lk=__atomic_load_n(&gUbwcLock,__ATOMIC_ACQUIRE);
    if(lk)return lk;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return nullptr;
    IOLock *expected=nullptr;
    if(!__atomic_compare_exchange_n(&gUbwcLock,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}
static void nt01UbwcHoldRelease(Nt01UbwcHold *h) {
    if(!h)return;
    if(__atomic_sub_fetch(&h->refcnt,1,__ATOMIC_ACQ_REL)==0) {
        if(h->desc){(void)h->desc->complete();h->desc->release();h->desc=nullptr;}
        if(h->grant){NativeAdrenoPoolRelease(h->grant);h->grant=nullptr;}
        if(h->pages && h->page_count){IOFreeData(h->pages,size_t(h->page_count)*sizeof(uint64_t));h->pages=nullptr;}
        IOFree(h,sizeof(*h));
    }
}
static void nt01UbwcUnregisterOwner(const void *owner,uint64_t linearVa,bool matchVa,bool *snapActive=nullptr) {
    IOLock *lk=ensureUbwcLock();
    if(!lk)return;
    Nt01UbwcHold *drop[kNt01UbwcMaxEntries]={};
    unsigned dropCnt=0;
    IOLockLock(lk);
    for(unsigned i=0;i<kNt01UbwcMaxEntries;++i) {
        if(gUbwcEntries[i].used && gUbwcEntries[i].owner==owner &&
           (!matchVa || gUbwcEntries[i].linear_va==linearVa)) {
            drop[dropCnt++]=gUbwcEntries[i].hold;
            gUbwcEntries[i]={};
        }
    }
    if(!matchVa) {
        if(snapActive && *snapActive) {
            *snapActive=false;
            if(gUbwcSnapClients>0u)--gUbwcSnapClients;
        }
        IOLockWakeup(lk,&gUbwcSnapReq,false);
        IOLockWakeup(lk,&gUbwcSnapDone,false);
    }
    IOLockUnlock(lk);
    for(unsigned i=0;i<dropCnt;++i)nt01UbwcHoldRelease(drop[i]);
}
extern "C" uint32_t nt01_adreno_ubwc_gen(uint64_t linear_pa0) {
    if(!linear_pa0)return 0u;
    IOLock *lk=ensureUbwcLock();
    if(!lk)return 0u;
    uint32_t gen=0u;
    IOLockLock(lk);
    nt01UbwcNoteDpuPa0Locked(linear_pa0);
    for(unsigned i=0;i<kNt01UbwcMaxEntries;++i) {
        if(gUbwcEntries[i].used && gUbwcEntries[i].linear_pa0==linear_pa0) {
            gen=gUbwcEntries[i].gen;
            break;
        }
    }
    IOLockUnlock(lk);
    return gen;
}
extern "C" bool nt01_adreno_ubwc_request_snap(uint32_t timeoutMs) {
    IOLock *lk=__atomic_load_n(&gUbwcLock,__ATOMIC_ACQUIRE);
    if(!lk)return false;
    const uint64_t startMt=mach_absolute_time();
    IOLockLock(lk);
    if(gUbwcSnapClients==0u) {
        IOLockUnlock(lk);
        return false;
    }
    const uint32_t target=++gUbwcSnapReq;
    IOLockWakeup(lk,&gUbwcSnapReq,false);
    uint64_t deadline=0;
    clock_interval_to_deadline(timeoutMs,kMillisecondScale,&deadline);
    while(int32_t(gUbwcSnapDone-target)<0 && gUbwcSnapClients>0u) {
        if(IOLockSleepDeadline(lk,&gUbwcSnapDone,deadline,THREAD_UNINT)==THREAD_TIMED_OUT)break;
    }
    const uint32_t doneNow=gUbwcSnapDone;
    const uint32_t clientsNow=gUbwcSnapClients;
    const bool ok=(int32_t(doneNow-target)>=0);
    IOLockUnlock(lk);
    uint64_t elapsedNs=0;
    const uint64_t endMt=mach_absolute_time();
    if(endMt>startMt)absolutetime_to_nanoseconds(endMt-startMt,&elapsedNs);
    const uint32_t waitMs=uint32_t(elapsedNs/1000000ULL);
    IOLog("NT01_ADRENO_UBWC_SNAP req=%u done=%u ok=%u wait_ms=%u clients=%u\n",
          target,doneNow,ok?1u:0u,waitMs,clientsNow);
    return ok;
}
extern "C" bool nt01_adreno_ubwc_acquire(uint64_t linear_pa0,uint64_t *pages_out,unsigned max_pages,
    unsigned *page_count_out,uint32_t *data_off_out,uint32_t *data_pitch_out,
    uint32_t *meta_off_out,uint32_t *meta_pitch_out,uint32_t *gen_out,void **hold_out) {
    if(!linear_pa0 || !pages_out || !page_count_out || !data_off_out || !data_pitch_out ||
       !meta_off_out || !meta_pitch_out || !gen_out || !hold_out)return false;
    *hold_out=nullptr;
    IOLock *lk=ensureUbwcLock();
    if(!lk)return false;
    bool ok=false;
    IOLockLock(lk);
    nt01UbwcNoteDpuPa0Locked(linear_pa0);
    for(unsigned i=0;i<kNt01UbwcMaxEntries;++i) {
        Nt01UbwcEntry &e=gUbwcEntries[i];
        if(e.used && e.linear_pa0==linear_pa0 && e.hold && e.hold->pages &&
           e.hold->page_count>0 && e.hold->page_count<=max_pages) {
            __atomic_fetch_add(&e.hold->refcnt,1,__ATOMIC_ACQ_REL);
            memcpy(pages_out,e.hold->pages,size_t(e.hold->page_count)*sizeof(uint64_t));
            *page_count_out=e.hold->page_count;
            *data_off_out=e.data_off;
            *data_pitch_out=e.data_pitch;
            *meta_off_out=e.meta_off;
            *meta_pitch_out=e.meta_pitch;
            *gen_out=e.gen;
            *hold_out=e.hold;
            ok=true;
            break;
        }
    }
    IOLockUnlock(lk);
    return ok;
}
extern "C" void nt01_adreno_ubwc_release(void *hold) {
    nt01UbwcHoldRelease(static_cast<Nt01UbwcHold *>(hold));
}
extern "C" int boot_log_export_put(uint32_t generation,uint32_t total,uint32_t offset,const void *data,uint32_t size) __attribute__((weak_import));
extern "C" {volatile uint32_t native_adreno_export_stats[4];}   /* [0] pieces taken, [1] refused, [2] last generation, [3] its total bytes */
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);

/* Mailbox: a last-resort command channel for a sandbox that admits no external-method selector at all. It is one shared page (memory
 * type NativeAdrenoMailboxType through IOConnectMapMemory64, which the selector filter does not cover) and a kernel poller that runs
 * whatever the live connection writes into it. Layout (little endian dwords): +0 magic, +4 request seq, +8 response seq, +12 method,
 * +16 status, +20 input bytes, +24 output bytes, input at +0x40 (max 0x700), output at +0x800 (max 0x700). */
enum : UInt32 {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* 'MAIL' */};
namespace {
IOBufferMemoryDescriptor *gMailbox=nullptr;
volatile uint32_t *gMailboxWords=nullptr;
volatile bool gPollerStarted=false;
/* True while the owner's task holds a mapping of the mailbox page: only then can a request appear. Written under g.lock; the poller
 * reads it once without the lock as a hint and again under it. Its address is the poller's sleep event. */
bool gMailboxMapped=false;
}
class AGXDeviceUserClient;
/* The render server's connection serves the mailbox; it is retained while set (under g.lock), so the poller never runs on a freed object. */
static AGXDeviceUserClient *gMailboxOwner=nullptr;
void nativeAdrenoMailboxPoller(void *,wait_result_t);
static IOReturn runCore(AGXDeviceUserClient *,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait);
/* Every call into a connection, for the boot export (kernel.gpucalls.bin): when it came in (mach units), microseconds in the driver and
 * of those waiting for the device lock, the ABI method, how long it held the lock (16 us units), the caller's pid, the status, and for an
 * allocation its KiB. The newest 262144; the board's export code allocates the ring once the home screen draws, and no call is recorded
 * before. */
extern "C" volatile uint64_t nt01_abi_prof[16] = {};
struct NativeAdrenoCallRec {uint64_t entered;uint32_t us,lock_us;uint16_t method,held16;int32_t pid;uint32_t status,kib;};
static_assert(sizeof(NativeAdrenoCallRec)==32,"call record");
extern "C" {NativeAdrenoCallRec *native_adreno_call_ring;volatile uint32_t native_adreno_call_count;int proc_selfpid(void);}
/* A call's lock clock: [0] waited for the lock, [1] held it (mach units), [2] when it was last taken. */
enum {LockWaited,LockHeld,LockSince,LockClockWords};
static void lockTimed(uint64_t *clock);
static void unlockTimed(uint64_t *clock);
/* A large BoAlloc's phases for the boot export (kernel.boalloc.bin, the board fills it with the caller's user stack): microseconds waiting
 * for the lock before the client's limit was read, making the descriptor, wiring its pages, cleaning them, waiting for the lock again,
 * the allocation under the lock, and giving back pages it did not take. flags: 1 write-combined, 2 the prepared pages were taken, 4 they
 * were cleaned outside the lock, 8 prepared at all, 16 the pages are pool pages (their taking and zero fill is the time of making the
 * descriptor; nothing is wired or cleaned). spans: the BO's physical runs. Only BOs of 256 KiB and more, once the board sets the
 * hook. */
struct NativeAdrenoBoTrace {uint64_t entered;uint32_t kib,flags,limit_us,create_us,wire_us,clean_us,lock_us,dispatch_us,discard_us,spans;
    int32_t status;uint32_t reserved;};
static_assert(sizeof(NativeAdrenoBoTrace)==56,"bo trace");
extern "C" {void (*native_adreno_bo_hook)(const NativeAdrenoBoTrace *);}
/* BoFrees whose pages were unwired and freed after the lock (the BoFree row of the boot log). */
extern "C" {volatile uint32_t native_adreno_freed_outside;}
extern "C" volatile uint32_t native_adreno_bo_memory[8];   /* NativeAdrenoMemory.cpp: [1] counts the spans of system BOs */

/* The two sandbox gates IOServiceOpen applies after newUserClient (XNU IOUserClient.cpp is_io_service_open_extended): the MACF open check on
 * the client object and the sandbox's filter resolver. They are run here for the caller too, only to record which one refuses it. */
extern "C" int mac_iokit_check_open(void *cred,void *client,unsigned type);
extern "C" void *kauth_cred_get(void);
extern const struct io_filter_callbacks *gIOUCFilterCallbacks;

extern "C" volatile uint32_t native_adreno_trace_stage;
extern "C" {
/* One entry per IOServiceOpen of the accelerator (not markers): who, which type, what the two sandbox gates said. */
struct NativeAdrenoOpenRecord {char name[20]; uint32_t type, macf, res, attach, foreign;};
struct NativeAdrenoOpenRecord native_adreno_open_log[8];
volatile uint32_t native_adreno_open_log_count;
/* One row per process name that opened the plugin type (first eight names): opens granted, refused (sandbox, or no address space),
 * closes, the board log row of its live connection (4 the shared row, 0xff none), the highest GPU address its mappings reached (MiB) and its last refusal. */
struct NativeAdrenoClientRecord {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal;};
struct NativeAdrenoClientRecord native_adreno_client_log[8];
volatile int32_t native_adreno_client_pid[8];
/* The last text line (the plugin's failure reason) each process other than the render server streamed: process name and a 64-byte line. */
struct NativeAdrenoClientText {char name[20]; char text[64];};
struct NativeAdrenoClientText native_adreno_client_text[8];
/* Why the latest mount of a connection failed: [0] 1 no address space, 2 the core's open, 3 the window scope; [1] its IOReturn; [2] the queue base; [3] failures so far. */
volatile uint32_t native_adreno_mount_fail[4];
/* Processes that read MetalPluginName (the Metal discovery), first twelve names, with counts. */
struct NativeAdrenoAskerRecord {char name[20]; uint32_t reads;};
struct NativeAdrenoAskerRecord native_adreno_metal_askers[12];
}
/* Every user connection's GPU addresses: its own address space from GpuClientVaStart (msm ADRENO_VM_START) to the aperture's end, above
 * the kernel buffers' fixed addresses and the GMEM window that each address space also maps, as msm's per-process VM
 * (adreno_private_vm_size: BIT(ias) - ADRENO_VM_START). A kernel connection (the board's self-test) maps where it likes. */
static constexpr uint64_t kNt01Low4gVaStart = 0x10000000ULL;
static constexpr uint64_t kNt01Low4gVaBytes = 0xef000000ULL; // 256 MiB .. 4080 MiB (< 4 GiB, 32-bit descriptor safe!)
static uint64_t clientWindowBytes(uint32_t input_bits)
{return input_bits>32 && input_bits<=48?(UINT64_C(1)<<input_bits)-GpuClientVaStart:0;}
/* The board's qcom_scm_set_gpu_smmu_aperture result ([0] availability, [1] the call's x0: 0 is success); [2] the CP switch check's
 * status, [3] the table mode in use. */
extern "C" {volatile uint32_t native_adreno_cp_aperture[4];
/* The CP switch check: the bank's image (NativeAdrenoGpuContext::observeContext) before the switch [0..7] and after it [8..15], and the
 * kit status of each [16], [17]; a fault the switch left latched: FAR lo, hi, FSYNR0 [18..20] and the status after clearing it [21]. */
volatile uint32_t native_adreno_cp_image[22];
/* The newest 8 GPU restarts: [0] sequence, [1..2] time (us), [3] the fence it hung on, [4] status, [5] jobs replayed, [6] stranded << 0 | guilty << 1,
 * [7] why the second ring was given up (0 not). */
volatile uint32_t native_adreno_recover_log[8][12];volatile uint32_t native_adreno_recover_log_count;
/* checkCpSwitch's step results: createVm, probeBuffer, submit, waitAll, readTtbr0 (each 0 when it passed, ffffffff when not reached). */
volatile uint32_t native_adreno_cp_check[6]={0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu};}
/* Table switching (NativeAdrenoSubmit): 2 the CP switches in the ring (the default once the board opened the CP's SMMU aperture), 1 the
 * CPU writes TTBR0 with the GPU idle. gpu-ttbr=1 or 2 forces one. */
static unsigned tableMode()
{
    unsigned mode=native_adreno_cp_aperture[0] && !(native_adreno_cp_aperture[0]>>31) && !native_adreno_cp_aperture[1]?2:1;
    PE_parse_boot_argn("gpu-ttbr",&mode,sizeof mode);
    return mode==2?2:1;
}

/* The fence waiters' wake path (runCore's WaitFence): [0] GPU interrupts the board delivered (native_adreno_gpu_interrupt), [1] those
 * with the CP's fence bit, [2] completion passes run, [3] waiters a pass woke, [4] waits that slept, [5] sleeps that ended at the caller's
 * deadline, [6] waiters the periodic pass woke (their interrupt never came or came before they slept), [7] ring switches the passes
 * triggered or completed. */
extern "C" {volatile uint64_t native_adreno_fence_wake[8];}
extern "C" bool nt01_hwsched_fence_pending(uint32_t fence) __attribute__((weak_import));
extern "C" void nt01_hwsched_retire_now(void) __attribute__((weak_import));
extern "C" bool nt01_hwsched_irq_active(void) __attribute__((weak_import));
extern "C" void nt01_hwsched_set_server_vm(void *) __attribute__((weak_import));
extern "C" void nt01_hwsched_clear_server_vm(void *) __attribute__((weak_import));
namespace {
/* A thread waiting for a fence, on its own stack and in g.waiters while it waits. armed: it has not seen its fence complete and may be
 * asleep on its own address; the completion pass disarms and wakes it. */
struct FenceWaiter {uint32_t fence;bool armed;FenceWaiter *next,*prev;};
void shiftName(char names[3][17]) {
    memcpy(names[2], names[1], 17);
    memcpy(names[1], names[0], 17);
    proc_selfname(names[0], 17);
}
struct Published {
    bool published=false;
    NativeAdrenoVm *vm=nullptr;
    NativeAdrenoSubmit *submit=nullptr;
    NativeAdrenoRing *ring=nullptr;
    NativeAdrenoRingClock clock{};
    const NativeAdrenoTimer *timer=nullptr;
    const NativeAdrenoAbiDeviceInfo *info=nullptr;
    IOLock *lock=nullptr;
    IOService *service=nullptr;
    NativeAdrenoGpuContext *context=nullptr;
    bool rows[4]{};   /* the board log's client rows (NativeAdrenoUserClient::setStatsSlot): 0 the render server, 1..3 the next processes */
    uint32_t next_client=1;   /* queue range n (NativeAdrenoQueueRange) per user connection; range 0 is the kernel connection's */
    bool kernel_client=false;
    uint32_t input_bits=0,output_bits=0;
    uint32_t opened=0,closed=0;
    /* Global fault and restart counts every connection reports (NativeAdrenoUserClient::status adds its own VM's faults). */
    NativeAdrenoStatus status;
    NativeAdrenoRestart restart=nullptr;
    void *restart_cookie=nullptr;
    /* The fence waiters and the completion pass that wakes them. wake_lock guards the list and every waiter's armed flag. It is a
     * leaf: the pass takes it while it holds `lock`, a waiter takes it alone, and nothing takes `lock` while holding it. */
    IOLock *wake_lock=nullptr;
    FenceWaiter *waiters=nullptr;
    thread_call_t fence_call=nullptr;
    /* The board hands its GPU interrupts to native_adreno_gpu_interrupt (seen once one asked for a pass); until then, or with
     * gpu-fence-wake=0, a waiter pauses on the board's clock instead. */
    volatile bool interrupts=false;
    bool wake_by_interrupt=true;
} g;
/* The completion pass: what msm does on every CP_CACHE_FLUSH_TS interrupt (a6xx_irq: msm_gpu_retire, then a6xx_preempt_trigger) and
 * once per hang check period for an interrupt that never came (hangcheck_handler). Finished jobs are retired, which lets go of their
 * buffers and looks at the switch between the two rings again: a ring that went idle leaves the CP to the other ring's queued work, and
 * a switch the CP finished is completed here even when its own handler found the lock busy. Then every waiter whose fence the CP has
 * written is woken. Runs on a thread (it takes the driver's lock), never in the interrupt. */
void fencePass(bool periodic)
{
    if(!g.published || !g.submit || !g.wake_lock)return;
    uint32_t woken=0;
    if(&nt01_hwsched_retire_now && &nt01_hwsched_fence_pending) {
        nt01_hwsched_retire_now();
        IOLockLock(g.wake_lock);
        for(FenceWaiter *w=g.waiters;w;w=w->next)
            if(w->armed && !nt01_hwsched_fence_pending(w->fence)) {w->armed=false;++woken;IOLockWakeup(g.wake_lock,w,false);}
        native_adreno_fence_wake[2]=native_adreno_fence_wake[2]+1;
        native_adreno_fence_wake[periodic?6:3]=native_adreno_fence_wake[periodic?6:3]+woken;
        IOLockUnlock(g.wake_lock);
        return;
    }
    IOLockLock(g.lock);
    const NativeAdrenoPreemptStats before=g.submit->preemptStats();
    (void)g.submit->retireCompleted();
    const NativeAdrenoPreemptStats after=g.submit->preemptStats();
    IOLockLock(g.wake_lock);
    for(FenceWaiter *w=g.waiters;w;w=w->next)
        if(w->armed && !g.submit->fencePending(w->fence)) {w->armed=false;++woken;IOLockWakeup(g.wake_lock,w,false);}
    native_adreno_fence_wake[2]=native_adreno_fence_wake[2]+1;
    native_adreno_fence_wake[periodic?6:3]=native_adreno_fence_wake[periodic?6:3]+woken;
    native_adreno_fence_wake[7]=native_adreno_fence_wake[7]+(after.triggers-before.triggers)+(after.completed-before.completed);
    IOLockUnlock(g.wake_lock);
    IOLockUnlock(g.lock);
}
void fenceCall(thread_call_param_t,thread_call_param_t) {fencePass(false);}
}
/* The board's GPU interrupt handler calls this with the RBBM_INT_0_STATUS word it read and cleared, in interrupt context. A fence the
 * CP wrote (CP_CACHE_FLUSH_TS, bit 20) or a finished ring switch (CP_SW, bit 8) asks for the completion pass; nothing else is done
 * here, and nothing here blocks. */
extern "C" void native_adreno_gpu_interrupt(uint32_t status)
{
    native_adreno_fence_wake[0]=native_adreno_fence_wake[0]+1;
    if(status&(1u<<20))native_adreno_fence_wake[1]=native_adreno_fence_wake[1]+1;
    if(!(status&((1u<<20)|(1u<<8))) || !g.fence_call)return;
    g.interrupts=true;
    (void)thread_call_enter(g.fence_call);
}
extern "C" void native_adreno_hwsched_wake(void)
{
    if(!g.published || !g.wake_lock || !nt01_hwsched_fence_pending)return;
    uint32_t woken = 0;
    IOLockLock(g.wake_lock);
    for(FenceWaiter *w=g.waiters;w;w=w->next) {
        if(w->armed && !nt01_hwsched_fence_pending(w->fence)) {
            w->armed=false;
            ++woken;
            IOLockWakeup(g.wake_lock,w,false);
        }
    }
    if(woken) native_adreno_fence_wake[3] = native_adreno_fence_wake[3] + woken;
    IOLockUnlock(g.wake_lock);
    if(&native_legacy_display_gpu_wake)native_legacy_display_gpu_wake();
}
/* GPU hangs (msm hangcheck, NativeAdrenoSubmit::hangCheck) and restarts: [0] hangs, [1] restarts, [2] failed restarts, [3] the last hung
 * fence, [4] the last restart's IOReturn, [5] submissions replayed so far, [6] hangs with a guilty job, [7] hangs of the kernel's own VM. */
extern "C" {volatile uint32_t native_adreno_recovery[8];}
/* SMMU context faults ended before a restart (NativeAdrenoGpuContext::endFault): [0] how many, then the last one's FSR, FAR lo, FAR hi,
 * FSYNR0. A latched FSR fails every later table operation's proof of the bank, so a restart that left it would poison the tables. */
extern "C" {volatile uint32_t native_adreno_recovery_fault[5];}
/* The board's GPU restart (a6xx_recover's reset and hw_init), installed before or after publication. */
extern "C" void native_adreno_set_restart(NativeAdrenoRestart restart,void *cookie)
{
    if(g.lock)IOLockLock(g.lock);
    g.restart=restart;g.restart_cookie=cookie;
    if(g.lock)IOLockUnlock(g.lock);
}
/* msm's hangcheck timer: every DRM_MSM_HANGCHECK_DEFAULT_PERIOD (500 ms, msm_gpu.h) the ring is checked for progress; a hang restarts the
 * GPU through the board's hook and replays the other submissions (recover_worker). Without a hook a hang is only counted. */
static void nativeAdrenoHangcheck(void *,wait_result_t)
{
    for(;;) {
        IOSleep(500);
        IOLockLock(g.lock);
        bool hung=false;
        if(g.submit && !g.submit->hangCheck(&hung) && hung) {
            native_adreno_recovery[0]=native_adreno_recovery[0]+1;
            if(g.restart) {
                uint32_t fault[4]={};
                if(g.context && !g.context->endFault(fault) && fault[0]) {
                    native_adreno_recovery_fault[0]=native_adreno_recovery_fault[0]+1;
                    for(unsigned i=0;i<4;++i)native_adreno_recovery_fault[1+i]=fault[i];
                }
                NativeAdrenoRecovery result{};
                const IOReturn status=g.submit->recover(g.restart,g.restart_cookie,&g.clock,&result);
                native_adreno_recovery[3]=result.fence;native_adreno_recovery[4]=uint32_t(status?status:result.status);
                native_adreno_recovery[5]=native_adreno_recovery[5]+result.replayed;
                if(result.guilty)native_adreno_recovery[6]=native_adreno_recovery[6]+1;
                if(result.guilty==g.vm)native_adreno_recovery[7]=native_adreno_recovery[7]+1;
                if(status)native_adreno_recovery[2]=native_adreno_recovery[2]+1;
                else native_adreno_recovery[1]=native_adreno_recovery[1]+1;
                /* Only a GPU that did not come back is everyone's loss; after a restart every client goes on, as Metal's do. */
                {
                    const uint32_t n=native_adreno_recover_log_count;volatile uint32_t *row=native_adreno_recover_log[n&7];
                    const uint64_t now=g.clock.now_us?g.clock.now_us(g.clock.cookie):0;
                    row[0]=n+1;row[1]=uint32_t(now);row[2]=uint32_t(now>>32);row[3]=result.fence;row[4]=uint32_t(status?status:result.status);
                    row[5]=result.replayed;row[6]=(g.submit->lastRecoveryStranded()?1u:0u)|(result.guilty?2u:0u);row[7]=g.submit->deadReason();
                    for(unsigned i=0;i<4;++i)row[8+i]=g.submit->recoveryInfo(i);
                    native_adreno_recover_log_count=n+1;
                }
                if(status)g.status.noteFault();
                if(!status)g.status.noteSuspend();
            }
        }
        IOLockUnlock(g.lock);
        /* msm's hangcheck_handler retires here too ("workaround for missing irq"): a fence whose interrupt was lost still wakes its
         * waiters and moves the rings within one period. */
        fencePass(true);
    }
}

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    IOReturn newUserClient(task_t owningTask,void *securityID,UInt32 type,
        OSDictionary *properties,IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished,IOService)

/* A client's view of a pool BO (NativeAdrenoPool.h): a descriptor of the grant's physical runs whose mappings are write-combined
 * unless the client asks IOKit for another mode. Pool pages have no VM object that keeps them alive for a mapping, so the view
 * does: it holds a reference to the grant from its making until its own free, and IOKit frees a descriptor only after every
 * IOMemoryMap made from it, in whatever task, is gone. A BO freed while a client still maps it therefore leaves its pages out of
 * the pool, as a view of a descriptor BO keeps that BO's VM object.
 * A mapping IOKit does not know of is the other way to keep the pages mapped: the client can copy its mapping in the VM
 * (mach_vm_remap, a memory entry), which holds the VM object of this descriptor's device pager, not the descriptor. Where the kernel
 * reports the pager's close (iokit_physical_descriptor_close_notify), the view's reference goes only then, when no map entry, memory
 * entry or copy refers to that VM object any more, and the pages return to the pool. Without that report the pool does not reuse
 * the pages of a grant that had a view unless the board set gpu-pool=2 (NativeAdrenoPool.h). */
extern "C" kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor *,void (*)(void *),void *) __attribute__((weak_import));
class NativeAdrenoPoolView : public IOGeneralMemoryDescriptor {
    OSDeclareDefaultStructors(NativeAdrenoPoolView)
    NativeAdrenoPoolGrant *grant_=nullptr;
    bool tracked_=false;   /* the kernel drops the grant's reference at the pager's close (NativeAdrenoPoolViewClosed), not free() */
public:
    static NativeAdrenoPoolView *make(NativeAdrenoPoolGrant *grant);
    void free() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NativeAdrenoPoolView,IOGeneralMemoryDescriptor)
NativeAdrenoPoolView *NativeAdrenoPoolView::make(NativeAdrenoPoolGrant *grant)
{
    if(!grant || !grant->count)return nullptr;
    IOAddressRange *ranges=IONewData(IOAddressRange,grant->count);
    if(!ranges)return nullptr;
    for(uint32_t i=0;i<grant->count;++i)ranges[i]={grant->runs[i].physical,grant->runs[i].bytes};
    NativeAdrenoPoolView *view=new NativeAdrenoPoolView;
    /* The descriptor copies the ranges. Its own cache mode is what a mapping that names none gets. */
    if(view && !view->initWithOptions(ranges,grant->count,0,nullptr,static_cast<IOOptionBits>(kIODirectionInOut)|
        static_cast<IOOptionBits>(kIOMemoryTypePhysical64)|(static_cast<IOOptionBits>(kIOWriteCombineCache)<<kIOMemoryBufferCacheShift),nullptr)) {
        view->release();view=nullptr;
    }
    IODeleteData(ranges,IOAddressRange,grant->count);
    if(view) {
        NativeAdrenoPoolRetain(grant);
        /* Before anything can map the view: from here on the reference belongs to the kernel's report, which comes exactly once. */
        const bool hook=&iokit_physical_descriptor_close_notify!=nullptr;
        native_adreno_pool_views[4]=hook?1:0;
        view->tracked_=hook && iokit_physical_descriptor_close_notify(view,NativeAdrenoPoolViewClosed,grant)==KERN_SUCCESS;
        NativeAdrenoPoolNoteView(grant,view->tracked_);   /* a client can map the pages from here on */
        view->grant_=grant;
    }
    return view;
}
void NativeAdrenoPoolView::free()
{
    /* Every IOMemoryMap of this descriptor is gone: each held a reference to it. */
    NativeAdrenoPoolGrant *const grant=grant_;
    const bool tracked=tracked_;
    grant_=nullptr;
    /* A tracked view's reference goes with the kernel's report, from this free (never mapped) or from the VM's last unmap later. */
    IOGeneralMemoryDescriptor::free();
    if(!tracked)NativeAdrenoPoolRelease(grant);
}

class AGXDeviceUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
    bool live_=false;
    bool closing_=false;   /* guarded by g.lock; blocks new core_/space_ ops while clientClose() drains active_refs_ */
    uint32_t active_refs_=0;   /* guarded by g.lock; in-flight core_/space_ users across unlocked waits/misses */
    bool handoffOnly_=false;
    bool ubwcSnapActive_=false;
    bool kernel_=false;
    NativeAdrenoUserClient *core_=nullptr;   /* own core; deleted on successful close or in free(), never while live_ or active_refs_>0 */
    NativeAdrenoProcessVm *space_=nullptr;   /* a user connection's own address space */
    unsigned row_=4;
    int32_t pid_=0;   /* the process that opened it, for the views' table */
    char name_[20]{};
    /* One user-view descriptor per BO token, reused by every clientMemoryForType call. IOConnectUnmapMemory64 asks clientMemoryForType for
     * the descriptor again and unmaps only a mapping that belongs to THAT descriptor (kIOMapReference); a fresh descriptor per call made the
     * unmap a silent no-op, the user PTEs outlived BoCpuUnmap, and BoFree handed pages with a live user mapping to the VM:
     * pmap_assert_free panicked the freeing core and the panic screen parked it (the "BoFree hang", dead touch). */
    struct View {uint32_t token;IOMemoryDescriptor *descriptor;uint64_t bytes;};
    /* One view per live BO token. The cache holds every BO the client has (it grows with the tokens): a BO whose view is not cached makes
     * IOConnectUnmapMemory64 (which asks clientMemoryForType again) a no-op, the user mapping outlives BoFree and the freed pages panic
     * pmap_assert_free. A cache of 64 held until the render server's hundreds of mapped BOs (int-087). */
    /* A token is its BO's entry index plus one, so it names its own slot (a walk over every slot ran on each CPU map and unmap). */
    /* Lock ordering: view_lock_ is a per-connection leaf lock guarding views_ and view_capacity_.
     * NEVER acquire g.lock while holding view_lock_ (and in practice g.lock and view_lock_ are never nested). */
    IOLock *view_lock_=nullptr;
    View *viewSlot(uint32_t token) {return views_ && token && token<=view_capacity_?&views_[token-1]:nullptr;}
    View *views_=nullptr;   /* on the heap, grown to the highest token (growViews), guarded by view_lock_ */
    size_t view_capacity_=0;
    bool growViews(uint32_t token);
    void dropViews(uint32_t token);
    bool acquireCoreRefLocked() {
        if(!live_ || closing_ || !core_)return false;
        ++active_refs_;
        return true;
    }
    void releaseCoreRefLocked() {
        if(active_refs_ && --active_refs_==0 && closing_)IOLockWakeup(g.lock,&active_refs_,false);
    }
    static IOReturn action(OSObject *target,void *reference,IOExternalMethodArguments *arguments);
    IOReturn run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn runTimed(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait);
public:
    void setHandoffOnly() {handoffOnly_=true;}
    bool mount(bool kernel);
    friend IOReturn runCore(AGXDeviceUserClient *,uint32_t,const void *,size_t,void *,size_t,uint64_t *);
    friend void nativeAdrenoMailboxPoller(void *,wait_result_t);
    bool initWithTask(task_t owningTask,void *securityID,UInt32 type,OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOUserClient)

bool AGXDeviceUserClient::initWithTask(task_t owningTask,void *securityID,UInt32 type,OSDictionary *properties)
{
    if(!IOUserClient::initWithTask(owningTask,securityID,type,properties))return false;
    view_lock_=IOLockAlloc();
    return view_lock_!=nullptr;
}

void nativeAdrenoMailboxPoller(void *,wait_result_t)
{
    thread_set_thread_name(current_thread(),"gpu-mailbox");
    uint32_t last=0;
    for(;;) {
        /* A request is a store into the shared page, so nothing can signal it; the page being mapped can. */
        if(!gMailboxMapped) {
            IOLockLock(g.lock);
            while(!gMailboxMapped)IOLockSleep(g.lock,&gMailboxMapped,THREAD_UNINT);
            IOLockUnlock(g.lock);
        }
        IOSleep(1);
        if(!gMailboxOwner || !gMailboxWords)continue;
        const uint32_t request=gMailboxWords[1];
        if(request==last || request==gMailboxWords[2])continue;
        last=request;
        const uint32_t method=gMailboxWords[3],in_size=gMailboxWords[5],out_size=gMailboxWords[6];
        IOReturn status=kIOReturnBadArgument;
        if(in_size<=0x700 && out_size<=0x700) {
            uint8_t input[0x700],output[0x700];
            memcpy(input,const_cast<uint32_t *>(gMailboxWords)+0x10,in_size);
            IOLockLock(g.lock);
            AGXDeviceUserClient *owner=gMailboxOwner;
            if(owner)owner->retain();
            IOLockUnlock(g.lock);
            status=owner?runCore(owner,method,input,in_size,output,out_size,nullptr):kIOReturnNotReady;
            if(owner)owner->release();
            if(!status)memcpy(const_cast<uint32_t *>(gMailboxWords)+0x200,output,out_size);
        }
        native_adreno_metal_diag.mb_calls=native_adreno_metal_diag.mb_calls+1;
        gMailboxWords[4]=uint32_t(status);
        __asm__ volatile("dmb sy" ::: "memory");
        gMailboxWords[2]=request;
        __asm__ volatile("dmb sy" ::: "memory");
    }
}

/* The client log row of name (created for the first eight names); null when the table is full. Under g.lock. */
static NativeAdrenoClientRecord *clientRecord(const char *name)
{
    for(auto &record:native_adreno_client_log) {
        if(!record.name[0]) {strlcpy(record.name,name,sizeof record.name);record.slot=0xff;return &record;}
        if(!strncmp(record.name,name,sizeof record.name))return &record;
    }
    return nullptr;
}
static inline void noteClientPid(const NativeAdrenoClientRecord *record,int32_t pid)
{
    if(record && pid>0) {
        const ptrdiff_t idx=record-native_adreno_client_log;
        if(idx>=0 && idx<8)native_adreno_client_pid[idx]=pid;
    }
}
bool AGXDeviceUserClient::mount(bool kernel)
{
    proc_selfname(name_,sizeof name_);
    pid_=proc_selfpid();
    if(!view_lock_) {
        view_lock_=IOLockAlloc();
        if(!view_lock_)return false;
    }
    NativeAdrenoUserClient *core=new NativeAdrenoUserClient;
    if(!core)return false;
    const bool server=!kernel && isRenderServer(name_,sizeof name_);
    /* Allocate SMMU page tables and attach the per-process VM completely outside g.lock. */
    NativeAdrenoProcessVm *space=nullptr;
    IOReturn vmStatus=kIOReturnSuccess;
    if(!kernel)vmStatus=g.context?g.context->createVm(&space):kIOReturnNotReady;
    IOLockLock(g.lock);
    bool ok=false;
    bool needCoreCleanup=false;
    IOReturn opened=kernel?(g.kernel_client?kIOReturnBusy:kIOReturnSuccess):vmStatus;
    NativeAdrenoVm *vm=kernel?g.vm:space?space->vm():nullptr;
    if(!opened && !vm)opened=kIOReturnNotReady;
    if(!opened)opened=core->open(NativeAdrenoAbiVersion,vm,g.submit,g.ring,g.input_bits,g.output_bits);
    if(opened!=kIOReturnSuccess) {native_adreno_mount_fail[0]=space?2:1;native_adreno_mount_fail[1]=uint32_t(opened);native_adreno_mount_fail[2]=0;native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;}
    if(opened==kIOReturnSuccess) {
        if(g.timer)core->attachTimer(g.timer);
        if(g.info)core->attachDeviceInfo(g.info);
        core->attachStatus(&g.status);
        /* Queue ranges: the kernel connection keeps range 0; each user connection a range of its own, never reused while the system runs. */
        uint64_t base=0;
        IOReturn scoped=kIOReturnSuccess;
        if(!kernel) {
            base=(uint64_t)g.next_client*NativeAdrenoQueueRange;
            const uint64_t window=clientWindowBytes(g.input_bits);
            scoped=!g.next_client || !window?kIOReturnNoResources:core->setScope(base,GpuClientVaStart,window);
        } else scoped=core->setScope(0,0,0);
        if(scoped==kIOReturnSuccess) {
            if(!kernel)++g.next_client;
            unsigned row=4;
            if(server && !g.rows[0])row=0;
            for(unsigned i=1;!server && row==4 && i<4;++i)if(!g.rows[i])row=i;
            if(row<4)g.rows[row]=true;
            core->setStatsSlot(row);
            core_=core;core=nullptr;space_=space;space=nullptr;row_=row;kernel_=kernel;
            __atomic_store_n(&live_,true,__ATOMIC_RELEASE);
            ok=true;
            if(kernel)g.kernel_client=true;
            ++g.opened;
            if(NativeAdrenoClientRecord *record=clientRecord(name_)) {
                record->slot=row;
                noteClientPid(record,pid_);
            }
        } else {
            native_adreno_mount_fail[0]=3;native_adreno_mount_fail[1]=uint32_t(scoped);native_adreno_mount_fail[2]=uint32_t(base>>32);native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;
            needCoreCleanup=true;
        }
    }
    /* The mailbox page and its poller serve the render server's connection only. */
    if(ok && server && row_==0) {
        if(&nt01_hwsched_set_server_vm && space_ && space_->vm())nt01_hwsched_set_server_vm(space_->vm());
        if(!gMailbox) {
            gMailbox=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,4096,4096);
            if(gMailbox) {gMailboxWords=static_cast<volatile uint32_t *>(gMailbox->getBytesNoCopy());memset(const_cast<uint32_t *>(gMailboxWords),0,4096);}
        }
        if(gMailboxWords) {
            memset(const_cast<uint32_t *>(gMailboxWords),0,4096);
            gMailboxWords[0]=NativeAdrenoMailboxMagic;
            if(!gPollerStarted) {
                thread_t thread=nullptr;
                if(kernel_thread_start(nativeAdrenoMailboxPoller,nullptr,&thread)==KERN_SUCCESS) {thread_deallocate(thread);gPollerStarted=true;}
            }
        }
        if(gMailboxOwner)gMailboxOwner->release();
        retain();gMailboxOwner=this;gMailboxMapped=false;
    }
    IOLockUnlock(g.lock);
    /* Cleanup of a failed mount runs completely outside g.lock (never submitted to GPU). */
    if(needCoreCleanup && core)core->releaseAll(&g.clock,0);
    if(space && g.context && g.context->destroyVm(space)) {}
    if(core)delete core;
    return ok;
}
/* Removes the cached view(s) of token (0 = all) and tears down every user mapping of them, so the BO's pages are never freed while a user
 * PTE still points at them, whether or not the client unmapped. */
void AGXDeviceUserClient::dropViews(uint32_t token)
{
    if(!view_lock_)return;
    for(;;) {
        IOMemoryDescriptor *view=nullptr;
        IOLockLock(view_lock_);
        uint64_t bytes=0;
        if(token) {View *v=viewSlot(token);if(v && v->descriptor && v->token==token) {view=v->descriptor;bytes=v->bytes;v->descriptor=nullptr;v->token=0;v->bytes=0;}}
        else if(views_)for(size_t i=0;i<view_capacity_;++i) {View &v=views_[i];if(v.descriptor) {view=v.descriptor;bytes=v.bytes;v.descriptor=nullptr;v.token=0;v.bytes=0;break;}}
        if(view)NativeAdrenoNoteHolder(native_adreno_view_owners,pid_,-int64_t(bytes));
        IOLockUnlock(view_lock_);
        if(!view)return;
        /* The returned reference is the last one outside the descriptor's own list: dropping it frees the map, which unmaps the user range. */
        /* A pool view's mappings are dropped here for certain: a mapping left behind would keep the view, and with it the grant's
         * pages, out of the pool for as long as the connection lives. */
        const bool pool=OSDynamicCast(NativeAdrenoPoolView,view)!=nullptr;
        while(IOMemoryMap *map=removeMappingForDescriptor(view)) {
            native_adreno_metal_diag.forced_unmaps=native_adreno_metal_diag.forced_unmaps+1;
            if(pool)map->release();
        }
        view->release();
    }
}
/* Room for token's view slot (tokens are entry indices plus one, so they stay below the client's object count). */
bool AGXDeviceUserClient::growViews(uint32_t token)
{
    if(!token)return true;
    if(token<=view_capacity_)return true;
    size_t size=view_capacity_?view_capacity_:64;
    while(size<token)size*=2;
    View *made=IONewZero(View,size);
    if(!made)return false;
    for(size_t i=0;i<view_capacity_;++i)made[i]=views_[i];
    if(views_)IODelete(views_,View,view_capacity_);
    views_=made;view_capacity_=size;
    return true;
}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired);
static volatile uint64_t g_nt01_bb_seqs=0;
static volatile uint64_t g_nt01_bb_progress_mt=0;
static volatile uint32_t g_nt01_bb_note_gen=0;
static volatile int g_nt01_bb_pid=0;
static constexpr uint32_t kNt01BbSeqFenceCap=256u;
static volatile uint64_t *g_nt01_bb_seq_fence=nullptr;
static bool nt01SyncSchedOptOut(void)
{
    static int sOpt=-1;
    if(sOpt<0) {
        unsigned v=0;
        PE_parse_boot_argn("nt01-sync-sched",&v,sizeof(v));
        sOpt=(v==1)?1:0;
    }
    return sOpt==1;
}
extern "C" uint32_t nt01_adreno_bb_committed_seq(void)
{
    if(nt01SyncSchedOptOut())return 0;
    const uint64_t seqs=__atomic_load_n(&g_nt01_bb_seqs,__ATOMIC_ACQUIRE);
    return uint32_t(seqs>>32);
}
extern "C" bool nt01_adreno_bb_encode_done(uint32_t targetSeq)
{
    if(!targetSeq || nt01SyncSchedOptOut())return true;
    const uint64_t seqs=__atomic_load_n(&g_nt01_bb_seqs,__ATOMIC_ACQUIRE);
    const uint32_t comm=uint32_t(seqs>>32);
    const uint32_t done=uint32_t(seqs);
    if(!comm || int32_t(done-targetSeq)>=0)return true;
    const uint64_t since=__atomic_load_n(&g_nt01_bb_progress_mt,__ATOMIC_ACQUIRE);
    if(since) {
        uint64_t ns=0;
        const uint64_t now=mach_absolute_time();
        if(now>since)absolutetime_to_nanoseconds(now-since,&ns);
        if(ns>=120000000ULL)return true;
    }
    return false;
}
extern "C" bool nt01_adreno_bb_fence_for_seq(uint32_t targetSeq,uint32_t *fenceOut)
{
    if(!targetSeq || !fenceOut || nt01SyncSchedOptOut())return false;
    volatile uint64_t *sf=__atomic_load_n(&g_nt01_bb_seq_fence,__ATOMIC_ACQUIRE);
    if(!sf)return false;
    const uint64_t seqs=__atomic_load_n(&g_nt01_bb_seqs,__ATOMIC_ACQUIRE);
    const uint32_t done=uint32_t(seqs);
    if(int32_t(done-targetSeq)<0)return false;
    const uint64_t entry=__atomic_load_n(&sf[targetSeq&(kNt01BbSeqFenceCap-1u)],__ATOMIC_ACQUIRE);
    if(uint32_t(entry>>32)!=targetSeq)return false;
    *fenceOut=uint32_t(entry);
    return true;
}
IOReturn AGXDeviceUserClient::clientClose()
{
    if(pid_ && pid_==__atomic_load_n(&g_nt01_bb_pid,__ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_nt01_bb_seqs,0ULL,__ATOMIC_RELEASE);
        __atomic_store_n(&g_nt01_bb_note_gen,0U,__ATOMIC_RELEASE);
        volatile uint64_t *sf=__atomic_load_n(&g_nt01_bb_seq_fence,__ATOMIC_ACQUIRE);
        if(sf)for(uint32_t i=0;i<kNt01BbSeqFenceCap;++i)__atomic_store_n(&sf[i],0ULL,__ATOMIC_RELEASE);
    }
    IOReturn status=kIOReturnSuccess;
    AGXDeviceUserClient *mailbox=nullptr;
    NativeAdrenoUserClient *closingCore=nullptr;
    NativeAdrenoProcessVm *closingSpace=nullptr;
    uint64_t peak=0;
    bool wasLive=false;
    bool wasKernel=false;

    /* Brief g.lock section: detach mailbox owner, block new core_/space_ ops, drain in-flight active_refs_,
     * release shared slot/kernel_client metadata, and move core_/space_ to local pointers.
     * The 2s GPU wait, VM drain, BO unmaps/releases, forgetVm and SMMU table teardown run outside g.lock. */
    IOLockLock(g.lock);
    __atomic_store_n(&closing_,true,__ATOMIC_RELEASE);
    if(gMailboxOwner==this) {mailbox=gMailboxOwner;gMailboxOwner=nullptr;gMailboxMapped=false;}
    if(live_) {
        wasLive=true;
        __atomic_store_n(&live_,false,__ATOMIC_RELEASE);
        while(active_refs_>0)IOLockSleep(g.lock,&active_refs_,THREAD_UNINT);
        closingCore=core_;core_=nullptr;
        closingSpace=space_;space_=nullptr;
        wasKernel=kernel_;
        peak=closingCore?closingCore->windowPeak():0;
        if(kernel_)g.kernel_client=false;
        if(row_<4)g.rows[row_]=false;
        row_=4;
    }
    IOLockUnlock(g.lock);

    nt01UbwcUnregisterOwner(this,0,false,&ubwcSnapActive_);
    nt01XprocUbwcUnregisterOwner(this,0,false);
    if(mailbox)mailbox->release();
    dropViews(0);

    if(wasLive) {
        NativeAdrenoVm *const vm=closingSpace?closingSpace->vm():nullptr;
        if(&nt01_hwsched_clear_server_vm && vm)nt01_hwsched_clear_server_vm(vm);
        const bool hwsched=&nt01_hwsched_drain_vm && g.context && g.context->isExternal();
        if(hwsched && !wasKernel) {
            if(vm)nt01_hwsched_drain_vm(vm,2000000);
            if(closingCore)status=closingCore->releaseAll(&g.clock,2000000);
            if(!status && vm)status=g.submit->forgetVm(vm,&g.clock,2000000);
            if(!status && closingSpace)status=g.context->destroyVm(closingSpace);
        } else {
            /* Legacy non-hwsched NativeAdrenoSubmit or shared kernel VM has no internal lock. */
            IOLockLock(g.lock);
            if(closingCore)status=closingCore->releaseAll(&g.clock,2000000);
            if(!status && vm)status=g.submit->forgetVm(vm,&g.clock,2000000);
            if(!status && closingSpace)status=g.context->destroyVm(closingSpace);
            IOLockUnlock(g.lock);
        }
        /* A failed teardown leaves closingCore and closingSpace live/leaked so GPU/VM/ring never hit freed memory. */
        if(!status) {
            if(closingCore) {delete closingCore;closingCore=nullptr;}
            closingSpace=nullptr;
            IOLockLock(g.lock);
            ++g.closed;native_adreno_metal_diag.closes=native_adreno_metal_diag.closes+1;
            if(NativeAdrenoClientRecord *record=clientRecord(name_)) {
                record->closes=record->closes+1;record->slot=0xff;
                if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
            }
            IOLockUnlock(g.lock);
        }
    }
    if(!status)terminate();
    return status;
}
void AGXDeviceUserClient::free()
{
    nt01UbwcUnregisterOwner(this,0,false,&ubwcSnapActive_);
    nt01XprocUbwcUnregisterOwner(this,0,false);
    dropViews(0);
    if(view_lock_)IOLockLock(view_lock_);
    if(views_) {IODelete(views_,View,view_capacity_);views_=nullptr;view_capacity_=0;}
    if(view_lock_) {IOLockUnlock(view_lock_);IOLockFree(view_lock_);view_lock_=nullptr;}
    /* Still live only when a teardown failed: its objects stay referenced by the VM and the ring, so the core is kept, not freed. */
    if(core_ && !live_) {delete core_;core_=nullptr;}
    IOUserClient::free();
}
IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory)
{
    if(memory)*memory=nullptr;
    if(!memory || !options)return kIOReturnBadArgument;
    IOReturn status=kIOReturnNotFound;
    if(type==NativeAdrenoScanoutType) {
        if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE) && !handoffOnly_)return kIOReturnNotReady;
        IOMemoryDescriptor *scanout=native_gop_handoff_memory();
        if(!scanout)return kIOReturnNotReady;
        *memory=scanout;                        /* already retained for the caller */
        *options=kIOMapAnywhere|kIOMapInhibitCache;   /* firmware framebuffer: device memory, never cached by the CPU */
        return kIOReturnSuccess;
    }
    if(type==NativeAdrenoMailboxType) {
        IOLockLock(g.lock);
        const bool ok=__atomic_load_n(&live_,__ATOMIC_ACQUIRE) && gMailbox && gMailboxOwner==this;
        if(ok) {
            gMailbox->retain();
            *memory=gMailbox;
            *options=kIOMapAnywhere;   /* ordinary cached memory: both sides are CPUs, so it is coherent */
            native_adreno_metal_diag.mb_maps=native_adreno_metal_diag.mb_maps+1;
            gMailboxMapped=true;
            IOLockWakeup(g.lock,&gMailboxMapped,false);
        }
        IOLockUnlock(g.lock);
        return ok?kIOReturnSuccess:kIOReturnNotReady;
    }
    if(!view_lock_)return kIOReturnNotReady;
    native_adreno_view_diag[0]=native_adreno_view_diag[0]+1;
    /* [5]: threads inside this function right now (a thread stuck here, on the gate or in a mapping, shows as a non-zero count that stays). */
    struct Inside {Inside() {__atomic_fetch_add(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);} ~Inside() {__atomic_fetch_sub(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);}} inside;
    /* Fast path: cache hits take only per-connection view_lock_, never g.lock. */
    IOLockLock(view_lock_);
    if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE)) {IOLockUnlock(view_lock_);return kIOReturnNotReady;}
    if(!growViews(type)) {IOLockUnlock(view_lock_);return kIOReturnNoMemory;}
    View *v=viewSlot(type);
    if(v && v->descriptor && v->token==type) {
        v->descriptor->retain();*memory=v->descriptor;
        *options=kIOMapAnywhere|(OSDynamicCast(NativeAdrenoPoolView,v->descriptor)?kIOMapWriteCombineCache:kIOMapInhibitCache);
        native_adreno_view_diag[2]=native_adreno_view_diag[2]+1;
        IOLockUnlock(view_lock_);
        return kIOReturnSuccess;
    }
    IOLockUnlock(view_lock_);

    /* Cache miss: release view_lock_ before taking g.lock (lock ordering: never take g.lock under view_lock_). */
    IOMemoryDescriptor *descriptor=nullptr;
    NativeAdrenoPoolGrant *poolGrant=nullptr;
    IOAddressRange *ranges=nullptr;
    size_t rangeCount=0;
    uint64_t viewBytes=0;
    IOOptionBits viewOpts=kIOMapAnywhere;
    bool heldRef=false;
    IOLockLock(g.lock);
    if(!acquireCoreRefLocked()) {
        status=kIOReturnNotReady;
    } else {
        heldRef=true;
        NativeAdrenoMemory *backing=core_->memoryForToken(type);
        if(backing && backing->system() && backing->descriptor()) {
            /* System memory: the view maps the BO's own descriptor, its VM object, as Metal's resources are mapped into their process. */
            descriptor=backing->descriptor();
            descriptor->retain();
            viewBytes=backing->bytes();
            viewOpts=kIOMapAnywhere;
        } else if(backing && backing->poolGrant()) {
            /* Pool pages: retain the grant under g.lock, construct the NativeAdrenoPoolView outside locks. */
            poolGrant=backing->poolGrant();
            NativeAdrenoPoolRetain(poolGrant);
            viewBytes=backing->bytes();
            viewOpts=kIOMapAnywhere|kIOMapWriteCombineCache;
        } else if(backing) {
            const size_t count=backing->spanCount();
            if(!count)status=kIOReturnNoResources;
            else {
                ranges=IONewData(IOAddressRange,count);
                if(!ranges)status=kIOReturnNoMemory;
                else {
                    for(size_t i=0;i<count;++i)ranges[i]={backing->spans()[i].physical,backing->spans()[i].bytes};
                    rangeCount=count;
                    viewBytes=backing->bytes();
                    viewOpts=kIOMapAnywhere|kIOMapInhibitCache;
                }
            }
        }
    }
    IOLockUnlock(g.lock);

    if(poolGrant) {
        descriptor=NativeAdrenoPoolView::make(poolGrant);
        NativeAdrenoPoolRelease(poolGrant);
        poolGrant=nullptr;
        if(!descriptor)status=kIOReturnNoMemory;
    } else if(ranges) {
        descriptor=IOMemoryDescriptor::withAddressRanges(ranges,(UInt32)rangeCount,
            static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryTypePhysical64),nullptr);
        IODeleteData(ranges,IOAddressRange,rangeCount);
        ranges=nullptr;
        if(!descriptor)status=kIOReturnNoMemory;
    }

    if(descriptor) {
        IOLockLock(view_lock_);
        if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE)) {
            IOLockUnlock(view_lock_);
            descriptor->release();
            status=kIOReturnNotReady;
        } else if(!growViews(type)) {
            IOLockUnlock(view_lock_);
            descriptor->release();
            status=kIOReturnNoMemory;
        } else {
            View *v=viewSlot(type);
            if(v && v->descriptor && v->token==type) {
                /* Another thread populated this slot while we built the descriptor; reuse the cached one. */
                v->descriptor->retain();*memory=v->descriptor;
                *options=kIOMapAnywhere|(OSDynamicCast(NativeAdrenoPoolView,v->descriptor)?kIOMapWriteCombineCache:kIOMapInhibitCache);
                native_adreno_view_diag[2]=native_adreno_view_diag[2]+1;
                IOLockUnlock(view_lock_);
                descriptor->release();
                status=kIOReturnSuccess;
            } else if(v && !v->descriptor) {
                v->token=type;v->descriptor=descriptor;v->bytes=viewBytes;
                NativeAdrenoNoteHolder(native_adreno_view_owners,pid_,int64_t(v->bytes));
                descriptor->retain();*memory=descriptor;*options=viewOpts;
                native_adreno_view_diag[1]=native_adreno_view_diag[1]+1;
                IOLockUnlock(view_lock_);
                status=kIOReturnSuccess;
            } else {
                IOLockUnlock(view_lock_);
                descriptor->release();
                status=kIOReturnNoResources;
            }
        }
    }

    if(heldRef) {
        IOLockLock(g.lock);
        releaseCoreRefLocked();
        IOLockUnlock(g.lock);
    }
    if(status){native_adreno_view_diag[3]=native_adreno_view_diag[3]+1;native_adreno_view_diag[4]=(uint32_t)status;}
    return status;
}
/* Fence waits as the callers see them (int-147; method 6's own statistics count every poll): [0] waits, [1] us waited in total, [2] pauses
 * taken outside the connection lock, [3] the longest wait in us, [4] polls answered without the lock. */
extern "C" {volatile uint64_t native_adreno_wait_outer[5];}
static void lockTimed(uint64_t *clock)
{
    if(!clock) {IOLockLock(g.lock);return;}
    if(!IOLockTryLock(g.lock)) {
        const uint64_t began=mach_absolute_time();
        IOLockLock(g.lock);
        clock[LockWaited]+=mach_absolute_time()-began;
    }
    clock[LockSince]=mach_absolute_time();
}
static void unlockTimed(uint64_t *clock)
{
    const uint64_t now=mach_absolute_time();
    IOLockUnlock(g.lock);
    if(clock)clock[LockHeld]+=now-clock[LockSince];
}
static uint32_t microseconds(uint64_t from,uint64_t to)
{
    uint64_t ns=0;
    if(to>from)absolutetime_to_nanoseconds(to-from,&ns);
    return uint32_t(ns/1000>UINT32_MAX?UINT32_MAX:ns/1000);
}
/* Whether the CP has not reached fence yet on the ring that issued it (NativeAdrenoSubmit::fencePending), read when the lock is free.
 * False when the answer needs the locked path: the lock is busy, the fence is not one a job holds, or the submit object is poisoned.
 * The display's prefix (native_adreno_fences) is not the measure here: it stays below a finished fence of the high ring for as long
 * as an older fence of the low ring is pending, and a waiter that trusted it slept until its deadline with its own fence written. */
static bool fencePending(uint64_t fence)
{
    if(!fence || fence>UINT32_MAX || !g.submit)return false;
    if(nt01_hwsched_fence_pending)return nt01_hwsched_fence_pending(uint32_t(fence));
    if(!IOLockTryLock(g.lock))return false;
    const bool pending=g.submit->fencePending(uint32_t(fence));
    IOLockUnlock(g.lock);
    return pending;
}
static IOReturn runCore(AGXDeviceUserClient *connection,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait)
{
    if(method==NativeAdrenoMethodSetMetadata && input && input_size==sizeof(NativeAdrenoAbiMetadata)) {
        const NativeAdrenoAbiMetadata *meta=static_cast<const NativeAdrenoAbiMetadata *>(input);
        /* The raw test's line and the Turnip phase's line ("T ..." result or "W ..." watchdog sample) are kept apart, so neither hides the other. */
        const bool turnip=meta->bytes>=2 && (meta->text[0]=='T' || meta->text[0]=='W') && meta->text[1]==' ';
        char *line=turnip?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
        uint32_t n=meta->bytes<sizeof(native_adreno_metal_diag.report)-1?meta->bytes:uint32_t(sizeof(native_adreno_metal_diag.report)-1);
        memset(line,0,sizeof(native_adreno_metal_diag.report));
        memcpy(line,meta->text,n);
        native_adreno_metal_diag.reports=native_adreno_metal_diag.reports+1;
    }
    /* A call that is still running when the boot page is photographed shows as inflight = its method number + 1 (0 = none), so a hang in the
     * kernel is attributable to one ABI method. */
    native_adreno_metal_diag.inflight=method+1;
    native_adreno_metal_diag.inflight_since_calls=native_adreno_metal_diag.calls;
    IOReturn status;
    if(method==NativeAdrenoMethodWaitFence && __atomic_load_n(&connection->live_,__ATOMIC_ACQUIRE) && input && input_size==sizeof(NativeAdrenoAbiWaitFence) && g.clock.now_us) {
        /* A fence wait sleeps outside the lock: under it every other thread's submit, map or allocation would wait for the GPU to
         * finish unrelated work. While the CP has not reached the fence the check reads the ring's fence word when the lock is free;
         * the core's own zero-timeout wait (retirement, statistics, the stall handler) runs under the lock once the fence has passed
         * and when the time is up.
         * With the board's interrupts (native_adreno_gpu_interrupt) the waiter sleeps on its own record until the completion pass
         * finds its fence written, and the only timeout is the caller's deadline. It arms itself before it looks at the fence, so a
         * completion between the look and the sleep is not lost: the pass that follows that completion disarms it, and a disarmed
         * waiter does not sleep. Without them the pause is the board's (until the next GPU interrupt, at most its pause time). */
        NativeAdrenoAbiWaitFence poll{};
        memcpy(&poll,input,sizeof(poll));
        const uint64_t timeout_us=poll.timeout_ns/1000,began=g.clock.now_us(g.clock.cookie);
        poll.timeout_ns=0;
        uint64_t waited=0;
        status=kIOReturnTimeout;
        FenceWaiter self{uint32_t(poll.fence),false,nullptr,nullptr};
        const bool hasWaitList=timeout_us && g.wake_lock;
        const bool wake=hasWaitList && g.interrupts && g.wake_by_interrupt &&
            (!&nt01_hwsched_irq_active || nt01_hwsched_irq_active());
        bool slept=false;
        if(hasWaitList) {
            IOLockLock(g.wake_lock);
            self.next=g.waiters;if(g.waiters)g.waiters->prev=&self;g.waiters=&self;
            IOLockUnlock(g.wake_lock);
        }
        for(;;) {
            waited=g.clock.now_us(g.clock.cookie)-began;
            bool polled=false;
            if(wake) {IOLockLock(g.wake_lock);self.armed=true;IOLockUnlock(g.wake_lock);}
            if(waited>=timeout_us || !fencePending(poll.fence)) {
                /* The connection's own core while it is live; a close that ran between two polls ends the wait. */
                lockTimed(lockWait);
                status=(connection->live_ && !connection->closing_ && connection->core_)?
                    connection->core_->dispatch(method,&poll,sizeof(poll),output,output_size,&g.clock):kIOReturnNotReady;
                unlockTimed(lockWait);
                polled=true;
                waited=g.clock.now_us(g.clock.cookie)-began;
                if(status!=kIOReturnTimeout || waited>=timeout_us)break;
            } else native_adreno_wait_outer[4]=native_adreno_wait_outer[4]+1;
            native_adreno_wait_outer[2]=native_adreno_wait_outer[2]+1;
            if(wake) {
                const uint64_t left=timeout_us-waited;
                const bool hasSafety=(&nt01_hwsched_retire_now!=nullptr) && (left>16000u);
                const uint64_t step=hasSafety?16000u:left;
                uint64_t deadline=0;
                clock_interval_to_deadline(step>UINT32_MAX?UINT32_MAX:uint32_t(step),NSEC_PER_USEC,&deadline);
                bool timedOut=false;
                IOLockLock(g.wake_lock);
                if(self.armed) {
                    slept=true;
                    if(IOLockSleepDeadline(g.wake_lock,&self,deadline,THREAD_UNINT)==THREAD_TIMED_OUT) {
                        native_adreno_fence_wake[5]=native_adreno_fence_wake[5]+1;
                        timedOut=true;
                    }
                }
                IOLockUnlock(g.wake_lock);
                if(timedOut && &nt01_hwsched_retire_now) nt01_hwsched_retire_now();
                continue;
            }
            if(hasWaitList && nt01_hwsched_retire_now && waited>=240u) {
                const uint32_t stepUs=waited<2000u?60u:120u;
                const uint64_t left=timeout_us>waited?timeout_us-waited:0;
                const uint32_t sleepUs=left<stepUs?uint32_t(left):stepUs;
                if(sleepUs>0) {
                    uint64_t deadline=0;
                    clock_interval_to_deadline(sleepUs,NSEC_PER_USEC,&deadline);
                    IOLockLock(g.wake_lock);
                    self.armed=true;
                    if(fencePending(poll.fence)) {
                        (void)IOLockSleepDeadline(g.wake_lock,&self,deadline,THREAD_UNINT);
                    }
                    self.armed=false;
                    IOLockUnlock(g.wake_lock);
                    nt01_hwsched_retire_now();
                    continue;
                }
            }
            if(!g.clock.idle || g.clock.idle(g.clock.cookie)) {
                if(!polled) {
                    lockTimed(lockWait);
                    status=(connection->live_ && !connection->closing_ && connection->core_)?
                        connection->core_->dispatch(method,&poll,sizeof(poll),output,output_size,&g.clock):kIOReturnNotReady;
                    unlockTimed(lockWait);
                    waited=g.clock.now_us(g.clock.cookie)-began;
                }
                break;
            }
        }
        if(hasWaitList) {
            IOLockLock(g.wake_lock);
            if(self.prev)self.prev->next=self.next;else g.waiters=self.next;
            if(self.next)self.next->prev=self.prev;
            if(wake && slept)native_adreno_fence_wake[4]=native_adreno_fence_wake[4]+1;
            IOLockUnlock(g.wake_lock);
        }
        native_adreno_wait_outer[0]=native_adreno_wait_outer[0]+1;native_adreno_wait_outer[1]=native_adreno_wait_outer[1]+waited;
        if(waited>native_adreno_wait_outer[3])native_adreno_wait_outer[3]=waited;
    } else {
        /* A BoAlloc's system pages are made and wired before the lock is taken (NativeAdrenoMemory::prepareSystem): i14aef633e spent 4.0 s
         * in 5454 allocations under it, while every other process's submit, map and wait poll queued behind. The lock is held briefly
         * first for the client's limits; pages the call does not take are given back after it. */
        NativeAdrenoSystemPages pages{};
        const bool alloc=method==NativeAdrenoMethodBoAlloc && input && input_size==sizeof(NativeAdrenoAbiBoAlloc);
        NativeAdrenoAbiBoAlloc request{};
        uint64_t began=0,limited=0,made=0,wired=0,prepared=0,locked=0,dispatched=0;
        uint32_t spans=0;
        bool offered=false,cleaned=false,pooled=false;
        if(alloc) {
            memcpy(&request,input,sizeof(request));
            began=mach_absolute_time();
            lockTimed(lockWait);
            const bool alive=connection->live_ && !connection->closing_ && connection->core_;
            const uint64_t limit=alive?connection->core_->boLimit():0;
            const unsigned bits=alive?connection->core_->outputBits():0;
            unlockTimed(lockWait);
            limited=mach_absolute_time();
            /* Pool pages when the board registered some (zero-filled here), else the VM's. */
            if(!request.contiguous && request.bytes && !(request.bytes&4095) && request.bytes<=limit)
                (void)NativeAdrenoMemory::prepareSystem((size_t)request.bytes,NativeAdrenoUserClient::systemWriteCombined(),&pages,bits);
            offered=pages.held();pooled=pages.grant!=nullptr;made=pages.made;wired=pages.wired;cleaned=pages.cleaned;
            prepared=mach_absolute_time();
        }
        /* i e38a0b1eb: a BoFree held the lock up to 38 ms, unwiring and freeing a large BO's pages; they now go after the lock. */
        NativeAdrenoSystemPages freed{};
        IOMemoryDescriptor *freedImport=nullptr;
        const bool freeing=method==NativeAdrenoMethodBoFree;
        lockTimed(lockWait);
        if(!connection->acquireCoreRefLocked()) {
            unlockTimed(lockWait);
            status=kIOReturnNotReady;
        } else {
            if(freeing && &nt01_hwsched_vm_busy && &nt01_hwsched_drain_vm) {
                for(unsigned dTry=0;dTry<8u && connection->live_ && !connection->closing_ && connection->space_;++dTry) {
                    void *drainVm=static_cast<void *>(connection->space_->vm());
                    if(!drainVm || !nt01_hwsched_vm_busy(drainVm))break;
                    unlockTimed(lockWait);
                    nt01_hwsched_drain_vm(drainVm,250000);
                    lockTimed(lockWait);
                }
            }
            if(method==NativeAdrenoMethodSubmit && &nt01_hwsched_needs_pace && &nt01_hwsched_pace_wait &&
               connection->live_ && !connection->closing_ && connection->space_) {
                void *paceVm=static_cast<void *>(connection->space_->vm());
                if(paceVm && nt01_hwsched_needs_pace(paceVm)) {
                    unlockTimed(lockWait);
                    nt01_hwsched_pace_wait(paceVm);
                    lockTimed(lockWait);
                }
            }
            const bool aliveNow=connection->live_ && !connection->closing_ && connection->core_;
            locked=mach_absolute_time();
            spans=native_adreno_bo_memory[1];
            /* Offered for every BoAlloc, held or not: allocateSystem then knows it runs under the lock and leaves the pool alone. */
            if(aliveNow)connection->core_->offerSystemPages(alloc?&pages:nullptr);
            if(aliveNow && freeing) {
                connection->core_->collectFreedPages(&freed);
                nt01_adreno_collect_freed_import(&freedImport);
            }
            const void *dispIn=input;
            bool skipDisp=false;
            if(method==NativeAdrenoMethodSubmit && aliveNow && input && input_size==sizeof(NativeAdrenoAbiSubmit)) {
                const auto *inS=static_cast<const NativeAdrenoAbiSubmit *>(input);
                if(inS->buffer_count>0 && inS->buffer_count<=NativeAdrenoAbiMaxBuffers) {
                    bool hasZero=false;
                    for(uint32_t i=0;i<inS->buffer_count;++i) if(!inS->buffers[i].bytes){hasZero=true;break;}
                    if(hasZero) {
                        static NativeAdrenoAbiSubmit *sClean=nullptr;
                        if(!sClean) sClean=static_cast<NativeAdrenoAbiSubmit *>(IOMalloc(sizeof(NativeAdrenoAbiSubmit)));
                        if(sClean) {
                            memset(sClean,0,sizeof(*sClean));
                            sClean->queue=inS->queue;sClean->wait_fence=inS->wait_fence;
                            sClean->wait_timeout_ns=inS->wait_timeout_ns;sClean->reserved=inS->reserved;
                            uint32_t outCnt=0;
                            for(uint32_t i=0;i<inS->buffer_count;++i) if(inS->buffers[i].bytes) sClean->buffers[outCnt++]=inS->buffers[i];
                            sClean->buffer_count=outCnt;
                            IOLog("NT01_ZERO_IB pid=%d cnt=%u->%u\n",connection->pid_,inS->buffer_count,outCnt);
                            if(!outCnt) {
                                uint32_t fSub=0,fRet=0;if(g.submit)(void)g.submit->fenceProgress(&fSub,&fRet,nullptr);
                                NativeAdrenoAbiSubmitReply rep{fSub?uint64_t(fSub):1ULL};
                                if(output && output_size==sizeof(rep)) memcpy(output,&rep,sizeof(rep));
                                status=kIOReturnSuccess;skipDisp=true;
                            } else dispIn=sClean;
                        }
                    }
                }
            }
            if(!skipDisp) status=aliveNow?connection->core_->dispatch(method,dispIn,input_size,output,output_size,&g.clock):kIOReturnNotReady;
            if(method==NativeAdrenoMethodSubmit && status){
                static unsigned sSubErrLog=0;
                if(sSubErrLog<16 && dispIn && input_size==sizeof(NativeAdrenoAbiSubmit)){
                    ++sSubErrLog;
                    const auto *s=static_cast<const NativeAdrenoAbiSubmit *>(dispIn);
                    uint32_t bi=0;
                    for(uint32_t i=0;i<s->buffer_count && i<NativeAdrenoAbiMaxBuffers;++i){
                        if(!s->buffers[i].bytes || (s->buffers[i].bytes&3) || (aliveNow && !connection->core_->mapped(s->buffers[i].handle))){bi=i;break;}
                    }
                    const auto &b=s->buffers[bi<NativeAdrenoAbiMaxBuffers?bi:0];
                    IOLog("NT01_SUBMIT_ERR pid=%d st=0x%x cnt=%u q=%llu wf=%llu bi=%u h=%llu va=0x%llx sz=0x%llx mp=%d\n",
                          connection->pid_,(unsigned)status,s->buffer_count,(unsigned long long)s->queue,(unsigned long long)s->wait_fence,
                          bi,(unsigned long long)b.handle,(unsigned long long)b.iova,(unsigned long long)b.bytes,
                          aliveNow?(int)connection->core_->mapped(b.handle):-1);
                }
            }
            if(aliveNow)connection->core_->offerSystemPages(nullptr);
            if(aliveNow && freeing) {
                connection->core_->collectFreedPages(nullptr);
                nt01_adreno_collect_freed_import(nullptr);
            }
            if(method==NativeAdrenoMethodBoMap && !status && aliveNow && !connection->kernel_)
                if(NativeAdrenoClientRecord *record=clientRecord(connection->name_))
                    if(connection->core_->windowPeak()>>20>record->peak_mib)record->peak_mib=uint32_t(connection->core_->windowPeak()>>20);
            spans=native_adreno_bo_memory[1]-spans;
            dispatched=mach_absolute_time();
            connection->releaseCoreRefLocked();
            unlockTimed(lockWait);
        }
        const bool taken=offered && !pages.held();
        NativeAdrenoMemory::discardSystem(&pages);
        if(freed.held()) {native_adreno_freed_outside=native_adreno_freed_outside+1;NativeAdrenoMemory::discardSystem(&freed);}
        if(freedImport) {
            native_adreno_freed_outside=native_adreno_freed_outside+1;
            (void)freedImport->complete();
            freedImport->release();
            freedImport=nullptr;
        }
        if(alloc && request.bytes>=(UINT64_C(256)<<10))
            if(void (*hook)(const NativeAdrenoBoTrace *)=native_adreno_bo_hook) {
                NativeAdrenoBoTrace trace{};
                trace.entered=began;trace.kib=uint32_t(request.bytes>>10);
                trace.flags=(NativeAdrenoUserClient::systemWriteCombined()?1u:0u)|(taken?2u:0u)|(cleaned?4u:0u)|(offered?8u:0u)|(pooled?16u:0u);
                trace.limit_us=microseconds(began,limited);
                trace.create_us=microseconds(limited,offered?made:prepared);
                trace.wire_us=offered?microseconds(made,wired):0;
                trace.clean_us=offered?microseconds(wired,prepared):0;
                trace.lock_us=microseconds(prepared,locked);trace.dispatch_us=microseconds(locked,dispatched);
                trace.discard_us=microseconds(dispatched,mach_absolute_time());trace.spans=spans;trace.status=int32_t(status);
                hook(&trace);
            }
    }
    native_adreno_metal_diag.inflight=0;
    native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
    native_adreno_metal_diag.last_selector=method;
    native_adreno_metal_diag.last_status=uint32_t(status);
    return status;
}
IOReturn AGXDeviceUserClient::run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size)
{
    uint64_t lockClock[LockClockWords]={};
    const uint64_t entered=mach_absolute_time();
    const IOReturn status=runTimed(method,input,input_size,output,output_size,lockClock);
    const uint32_t callUs=microseconds(entered,mach_absolute_time());
    const uint32_t waitUs=microseconds(0,lockClock[LockWaited]);
    if(method==NativeAdrenoMethodSubmit) {
        __atomic_fetch_add(&nt01_abi_prof[0],1ULL,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[1],callUs,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[2],waitUs,__ATOMIC_RELAXED);
    } else if(method==NativeAdrenoMethodWaitFence) {
        __atomic_fetch_add(&nt01_abi_prof[3],1ULL,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[4],callUs,__ATOMIC_RELAXED);
        uint64_t cur=nt01_abi_prof[5];
        while(callUs>cur && !__atomic_compare_exchange_n(&nt01_abi_prof[5],&cur,callUs,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
    } else if(method==NativeAdrenoMethodBoAlloc) {
        __atomic_fetch_add(&nt01_abi_prof[6],1ULL,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[7],callUs,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[8],waitUs,__ATOMIC_RELAXED);
    } else if(method==NativeAdrenoMethodBoFree) {
        __atomic_fetch_add(&nt01_abi_prof[9],1ULL,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[10],callUs,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[11],waitUs,__ATOMIC_RELAXED);
    } else if(method==NativeAdrenoMethodBoMap || method==NativeAdrenoMethodBoCpuMap || method==NativeAdrenoMethodBoCpuUnmap) {
        __atomic_fetch_add(&nt01_abi_prof[12],1ULL,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[13],callUs,__ATOMIC_RELAXED);
        __atomic_fetch_add(&nt01_abi_prof[14],waitUs,__ATOMIC_RELAXED);
    } else if(method>=NativeAdrenoHandoffBase && method<=NativeAdrenoHandoffLast) {
        __atomic_fetch_add(&nt01_abi_prof[15],callUs,__ATOMIC_RELAXED);
    }
    if(NativeAdrenoCallRec *ring=native_adreno_call_ring) {
        const uint32_t held=microseconds(0,lockClock[LockHeld])/16;
        const uint32_t n=__atomic_fetch_add(&native_adreno_call_count,1,__ATOMIC_RELAXED);
        NativeAdrenoCallRec &r=ring[n&262143];
        r.entered=entered;r.us=callUs;r.lock_us=waitUs;
        r.method=uint16_t(method);r.held16=uint16_t(held>0xffff?0xffff:held);r.pid=proc_selfpid();
        r.status=uint32_t(status);
        r.kib=method==NativeAdrenoMethodBoAlloc && input && input_size==sizeof(NativeAdrenoAbiBoAlloc)?
            uint32_t(static_cast<const NativeAdrenoAbiBoAlloc *>(input)->bytes>>10):0;
    }
    return status;
}
/* The processes' notes (NativeAdrenoMethodNote): rows of [words used, pid, the record's words], 512 of each kind, allocated at the first
 * note (the kernel's data segment has no room for them as arrays). The board's export reads the two pointers. */
enum { NativeAdrenoNoteRows = 512, NativeAdrenoNoteRowWords = 2+NativeAdrenoNoteWords };
extern "C" {volatile uint32_t *native_adreno_pass_log=nullptr;volatile uint32_t native_adreno_pass_count;
volatile uint32_t *native_adreno_pipe_log=nullptr;volatile uint32_t native_adreno_pipe_count;}
static volatile uint32_t *noteRows(volatile uint32_t **slot)
{
    volatile uint32_t *rows=*slot;
    if(rows)return rows;
    uint32_t *fresh=static_cast<uint32_t *>(IOMallocZero(NativeAdrenoNoteRows*NativeAdrenoNoteRowWords*sizeof(uint32_t)));
    if(!fresh)return nullptr;
    volatile uint32_t *expected=nullptr;
    if(!__atomic_compare_exchange_n(slot,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOFree(fresh,NativeAdrenoNoteRows*NativeAdrenoNoteRowWords*sizeof(uint32_t));
        return expected;
    }
    return fresh;
}
IOReturn AGXDeviceUserClient::runTimed(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait)
{
    if(method==NativeGpuTraceMethod) {
        if(!input || input_size!=sizeof(NativeGpuTraceRecord) || output_size)return kIOReturnBadArgument;
        const auto *record=static_cast<const NativeGpuTraceRecord *>(input);
        if(record->event!=GpuTraceThread && record->event!=GpuTraceProblem && record->event!=GpuTraceTurnipPass &&
           record->event!=GpuTraceTurnipGmemSide && record->event!=GpuTraceTurnipAttachment)return kIOReturnBadArgument;
        native_gpu_trace_record(record->event,proc_selfpid(),record->value,12);
        return kIOReturnSuccess;
    }

    if(method>=NativeAdrenoHandoffBase && method<=NativeAdrenoHandoffLast)
        return native_gop_handoff_call(method-NativeAdrenoHandoffBase,current_task(),input,input_size,output,output_size);
    if(method==NativeAdrenoUbwcRegMethod) {
        auto logUbwcErr=[](unsigned stage,IOReturn errSt,uint64_t va,uint64_t h) {
            static uint32_t sErrLog=0;
            if(__atomic_fetch_add(&sErrLog,1u,__ATOMIC_RELAXED)<8u) {
                IOLog("NT01_ADRENO_UBWC_ERR stage=%u st=0x%x va=0x%llx h=%llu\n",
                      stage,unsigned(errSt),static_cast<unsigned long long>(va),
                      static_cast<unsigned long long>(h));
            }
        };
        char caller[20]={};proc_selfname(caller,sizeof caller);
        if(!isRenderServer(caller,sizeof caller) || !input || input_size!=sizeof(Nt01UbwcRegIn) ||
           !output || output_size!=sizeof(Nt01UbwcRegOut)) {
            logUbwcErr(1u,kIOReturnBadArgument,input_size,output_size);
            return kIOReturnBadArgument;
        }
        unsigned dpuUbwc=1u;PE_parse_boot_argn("dpu-ubwc",&dpuUbwc,sizeof(dpuUbwc));
        if(dpuUbwc==0u) {
            Nt01UbwcRegOut rep{0u,0u};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        Nt01UbwcRegIn req{};
        memcpy(&req,input,sizeof(req));
        if(req.flags==kNt01UbwcFlagWaitSnap) {
            if(!handoffOnly_)return kIOReturnUnsupported;
            IOLock *lk=ensureUbwcLock();
            if(!lk)return kIOReturnNoMemory;
            IOLockLock(lk);
            if(!ubwcSnapActive_ && !__atomic_load_n(&closing_,__ATOMIC_ACQUIRE)) {
                ubwcSnapActive_=true;
                ++gUbwcSnapClients;
            }
            while(!__atomic_load_n(&closing_,__ATOMIC_ACQUIRE) && gUbwcSnapReq==gUbwcSnapDone) {
                if(IOLockSleep(lk,&gUbwcSnapReq,THREAD_ABORTSAFE)!=THREAD_AWAKENED)break;
            }
            const bool fire=(!__atomic_load_n(&closing_,__ATOMIC_ACQUIRE) && gUbwcSnapReq!=gUbwcSnapDone);
            if(!fire && ubwcSnapActive_) {
                ubwcSnapActive_=false;
                if(gUbwcSnapClients>0u)--gUbwcSnapClients;
                IOLockWakeup(lk,&gUbwcSnapDone,false);
            }
            const uint32_t reqSnap=gUbwcSnapReq;
            IOLockUnlock(lk);
            Nt01UbwcRegOut rep{fire?1u:0u,reqSnap};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(req.flags==kNt01UbwcFlagSnapDone) {
            IOLock *lk=ensureUbwcLock();
            if(!lk)return kIOReturnNoMemory;
            IOLockLock(lk);
            gUbwcSnapDone=gUbwcSnapReq;
            IOLockWakeup(lk,&gUbwcSnapDone,false);
            IOLockUnlock(lk);
            Nt01UbwcRegOut rep{1u,gUbwcSnapDone};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(req.shadow_handle==0ULL) {
            nt01UbwcUnregisterOwner(this,req.linear_va,req.linear_va!=0ULL);
            Nt01UbwcRegOut rep{1u,0u};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(!req.linear_va || (req.linear_va&0xfffULL) || !req.data_pitch || !req.meta_pitch ||
           !req.width || !req.height) {
            logUbwcErr(2u,kIOReturnBadArgument,req.linear_va,req.shadow_handle);
            return kIOReturnBadArgument;
        }
        const IOOptionBits mdOpts=static_cast<IOOptionBits>(kIODirectionOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
        IOMemoryDescriptor *linMd=IOMemoryDescriptor::withAddressRange(
            mach_vm_address_t(req.linear_va),4096,mdOpts,current_task());
        if(!linMd) {
            logUbwcErr(3u,kIOReturnBadArgument,req.linear_va,req.shadow_handle);
            return kIOReturnBadArgument;
        }
        const IOReturn prepRc=linMd->prepare();
        if(prepRc!=kIOReturnSuccess) {
            linMd->release();
            logUbwcErr(4u,prepRc,req.linear_va,req.shadow_handle);
            return kIOReturnBadArgument;
        }
        IOByteCount segLen=0;
        const addr64_t linearPa0=linMd->getPhysicalSegment(0,&segLen,kIOMemoryMapperNone);
        (void)linMd->complete();
        linMd->release();
        if(!linearPa0 || (linearPa0&0xfffULL) || segLen<4096) {
            logUbwcErr(5u,kIOReturnBadArgument,linearPa0,segLen);
            return kIOReturnBadArgument;
        }
        IOLock *lkChk=ensureUbwcLock();
        if(!lkChk)return kIOReturnNoMemory;
        IOLockLock(lkChk);
        const bool isDpu=nt01UbwcIsDpuPa0Locked(linearPa0);
        IOLockUnlock(lkChk);
        if(!isDpu) {
            Nt01UbwcRegOut rep{0u,0u};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }

        static constexpr unsigned kMaxDpuPages=8192u;
        uint64_t *tmpPages=static_cast<uint64_t *>(IOMallocData(size_t(kMaxDpuPages)*sizeof(uint64_t)));
        if(!tmpPages) {
            logUbwcErr(6u,kIOReturnNoMemory,req.linear_va,req.shadow_handle);
            return kIOReturnNoMemory;
        }

        IOBufferMemoryDescriptor *shDesc=nullptr;
        NativeAdrenoPoolGrant *shGrant=nullptr;
        unsigned pageCount=0;
        IOReturn st=kIOReturnNotReady;
        unsigned failStage=0;

        lockTimed(lockWait);
        if(acquireCoreRefLocked()) {
            const bool aliveNow=live_ && !closing_ && core_;
            if(aliveNow) {
                NativeAdrenoAbiBoCpuMap cmReq{req.shadow_handle};
                NativeAdrenoAbiBoCpuMapReply cmRep{};
                st=core_->cpuMap(&cmReq,&cmRep);
                if(st!=kIOReturnSuccess) {
                    failStage=7u;
                } else {
                    NativeAdrenoMemory *shMem=core_->memoryForToken(cmRep.token);
                    const uint64_t needBytes=uint64_t(req.data_offset)+uint64_t(req.data_pitch)*uint64_t(req.height);
                    if(!shMem || !shMem->backed() || !shMem->spanCount() ||
                       shMem->bytes()>uint64_t(kMaxDpuPages)*4096ULL || needBytes>shMem->bytes()) {
                        st=kIOReturnBadArgument;
                        failStage=8u;
                    } else {
                        const NativeAdrenoPhysicalSpan *spans=shMem->spans();
                        const size_t spanCnt=shMem->spanCount();
                        bool spanOk=true;
                        for(size_t si=0;si<spanCnt && spanOk;++si) {
                            const uint64_t phys=spans[si].physical;
                            const uint64_t bytes=spans[si].bytes;
                            if(!phys || (phys&0xfffULL) || !bytes || (bytes&0xfffULL)) {spanOk=false;break;}
                            for(uint64_t off=0;off<bytes;off+=4096ULL) {
                                if(pageCount>=kMaxDpuPages){spanOk=false;break;}
                                tmpPages[pageCount++]=phys+off;
                            }
                        }
                        if(!spanOk || !pageCount || uint64_t(pageCount)*4096ULL<needBytes) {
                            st=kIOReturnBadArgument;
                            failStage=9u;
                        } else if(shMem->descriptor()) {
                            shDesc=shMem->descriptor();
                            shDesc->retain();
                        } else if(shMem->poolGrant()) {
                            shGrant=shMem->poolGrant();
                            NativeAdrenoPoolRetain(shGrant);
                        } else {
                            st=kIOReturnUnsupported;
                            failStage=10u;
                        }
                    }
                    NativeAdrenoAbiBoCpuUnmap cuReq{req.shadow_handle,cmRep.token,0};
                    (void)core_->cpuUnmap(&cuReq);
                }
            } else {
                failStage=11u;
            }
            releaseCoreRefLocked();
        } else {
            failStage=12u;
        }
        unlockTimed(lockWait);

        if(st!=kIOReturnSuccess) {
            logUbwcErr(failStage,st,req.linear_va,req.shadow_handle);
            if(shDesc)shDesc->release();
            if(shGrant)NativeAdrenoPoolRelease(shGrant);
            IOFreeData(tmpPages,size_t(kMaxDpuPages)*sizeof(uint64_t));
            return st;
        }
        const IOReturn shPrepRc=shDesc?shDesc->prepare():kIOReturnSuccess;
        if(shPrepRc!=kIOReturnSuccess) {
            logUbwcErr(13u,shPrepRc,req.linear_va,req.shadow_handle);
            shDesc->release();
            IOFreeData(tmpPages,size_t(kMaxDpuPages)*sizeof(uint64_t));
            return kIOReturnNoMemory;
        }
        Nt01UbwcHold *hold=static_cast<Nt01UbwcHold *>(IOMallocZero(sizeof(Nt01UbwcHold)));
        uint64_t *exactPages=hold?static_cast<uint64_t *>(IOMallocData(size_t(pageCount)*sizeof(uint64_t))):nullptr;
        if(!hold || !exactPages) {
            if(exactPages)IOFreeData(exactPages,size_t(pageCount)*sizeof(uint64_t));
            if(hold)IOFree(hold,sizeof(Nt01UbwcHold));
            if(shDesc){(void)shDesc->complete();shDesc->release();}
            if(shGrant)NativeAdrenoPoolRelease(shGrant);
            IOFreeData(tmpPages,size_t(kMaxDpuPages)*sizeof(uint64_t));
            return kIOReturnNoMemory;
        }
        memcpy(exactPages,tmpPages,size_t(pageCount)*sizeof(uint64_t));
        IOFreeData(tmpPages,size_t(kMaxDpuPages)*sizeof(uint64_t));
        hold->refcnt=1;
        hold->page_count=pageCount;
        hold->desc=shDesc;
        hold->grant=shGrant;
        hold->pages=exactPages;

        IOLock *lk=ensureUbwcLock();
        if(!lk) {
            nt01UbwcHoldRelease(hold);
            return kIOReturnNoMemory;
        }
        Nt01UbwcHold *oldHold=nullptr;
        uint32_t newGen=0;
        IOLockLock(lk);
        if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE)) {
            IOLockUnlock(lk);
            nt01UbwcHoldRelease(hold);
            return kIOReturnNotReady;
        }
        int pick=-1;
        int freeIdx=-1;
        int oldestIdx=0;
        for(unsigned i=0;i<kNt01UbwcMaxEntries;++i) {
            if(gUbwcEntries[i].used) {
                if(gUbwcEntries[i].linear_pa0==linearPa0 ||
                   (gUbwcEntries[i].owner==this && gUbwcEntries[i].linear_va==req.linear_va)) {
                    pick=int(i);
                    break;
                }
                if(!gUbwcEntries[oldestIdx].used || int32_t(gUbwcEntries[i].gen-gUbwcEntries[oldestIdx].gen)<0)
                    oldestIdx=int(i);
            } else if(freeIdx<0) {
                freeIdx=int(i);
            }
        }
        if(pick<0)pick=(freeIdx>=0)?freeIdx:oldestIdx;
        if(gUbwcEntries[pick].used)oldHold=gUbwcEntries[pick].hold;
        newGen=++gUbwcGenSeq;
        if(!newGen)newGen=++gUbwcGenSeq;
        gUbwcEntries[pick]={true,this,req.linear_va,linearPa0,req.data_offset,req.data_pitch,
                            req.meta_offset,req.meta_pitch,newGen,hold};
        IOLockUnlock(lk);
        nt01UbwcHoldRelease(oldHold);

        IOLog("NT01_ADRENO_UBWC_REG pa0=0x%llx pages=%u data=%u/%u meta=%u/%u dim=%ux%u gen=%u\n",
              static_cast<unsigned long long>(linearPa0),pageCount,req.data_offset,req.data_pitch,
              req.meta_offset,req.meta_pitch,req.width,req.height,newGen);
        Nt01UbwcRegOut rep{1u,newGen};
        memcpy(output,&rep,sizeof(rep));
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoXprocUbwcMethod) {
        auto logXprocErr=[](unsigned stage,IOReturn errSt,uint64_t va,uint64_t h) {
            static uint32_t sXErrLog=0;
            if(__atomic_fetch_add(&sXErrLog,1u,__ATOMIC_RELAXED)<8u) {
                IOLog("NT01_XPROC_UBWC_ERR stage=%u st=0x%x va=0x%llx h=%llu\n",
                      stage,unsigned(errSt),static_cast<unsigned long long>(va),
                      static_cast<unsigned long long>(h));
            }
        };
        if(!input || input_size!=sizeof(Nt01XprocUbwcIn) || !output || output_size!=sizeof(Nt01XprocUbwcOut)) {
            logXprocErr(1u,kIOReturnBadArgument,input_size,output_size);
            return kIOReturnBadArgument;
        }
        unsigned xprocUbwc=1u;PE_parse_boot_argn("xproc-ubwc",&xprocUbwc,sizeof(xprocUbwc));
        if(xprocUbwc==0u) {
            Nt01XprocUbwcOut rep{};
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        Nt01XprocUbwcIn req{};
        memcpy(&req,input,sizeof(req));
        auto pinLinearPa0=[&](uint64_t va,addr64_t *paOut)->IOReturn {
            *paOut=0;
            if(!va || (va&0xfffULL))return kIOReturnBadArgument;
            const IOOptionBits mdOpts=static_cast<IOOptionBits>(kIODirectionOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
            IOMemoryDescriptor *linMd=IOMemoryDescriptor::withAddressRange(mach_vm_address_t(va),4096,mdOpts,current_task());
            if(!linMd)return kIOReturnBadArgument;
            const IOReturn pRc=linMd->prepare();
            if(pRc!=kIOReturnSuccess){linMd->release();return pRc;}
            IOByteCount segLen=0;
            const addr64_t pa0=linMd->getPhysicalSegment(0,&segLen,kIOMemoryMapperNone);
            (void)linMd->complete();
            linMd->release();
            if(!pa0 || (pa0&0xfffULL) || segLen<4096)return kIOReturnBadArgument;
            *paOut=pa0;
            return kIOReturnSuccess;
        };
        if(req.op==kNt01XprocOpUnregister) {
            nt01XprocUbwcUnregisterOwner(this,req.linear_va,req.linear_va!=0ULL);
            Nt01XprocUbwcOut rep{};
            rep.accepted=1u;
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(req.op==kNt01XprocOpUpdateSeed) {
            if(!req.linear_va)return kIOReturnBadArgument;
            IOLock *lk=ensureXprocUbwcLock();
            if(!lk)return kIOReturnNoMemory;
            Nt01XprocUbwcOut rep{};
            IOLockLock(lk);
            for(unsigned i=0;i<kNt01XprocUbwcMaxEntries;++i) {
                Nt01XprocUbwcEntry &e=gXprocUbwc[i];
                if(e.used && e.owner==this && e.linear_va==req.linear_va) {
                    e.ios_seed=req.ios_seed;
                    uint32_t gNext=++gXprocGenSeq;
                    if(!gNext)gNext=++gXprocGenSeq;
                    e.gen=gNext;
                    rep.accepted=1u;
                    rep.gen=e.gen;
                    rep.ios_seed=e.ios_seed;
                    rep.base_fmt=e.base_fmt;
                    break;
                }
            }
            IOLockUnlock(lk);
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(req.op==kNt01XprocOpRegister) {
            if(!req.linear_va || (req.linear_va&0xfffULL) || !req.shadow_handle ||
               !req.data_pitch || !req.meta_pitch || !req.width || !req.height || !req.base_fmt) {
                logXprocErr(2u,kIOReturnBadArgument,req.linear_va,req.shadow_handle);
                return kIOReturnBadArgument;
            }
            addr64_t linearPa0=0;
            const IOReturn paRc=pinLinearPa0(req.linear_va,&linearPa0);
            if(paRc!=kIOReturnSuccess) {
                logXprocErr(3u,paRc,req.linear_va,req.shadow_handle);
                return kIOReturnBadArgument;
            }
            IOBufferMemoryDescriptor *shDesc=nullptr;
            NativeAdrenoPhysicalSpan *spansCopy=nullptr;
            size_t spanCnt=0;
            size_t shBytes=0;
            bool shWc=false;
            IOReturn st=kIOReturnNotReady;
            unsigned failStage=0;
            lockTimed(lockWait);
            if(acquireCoreRefLocked()) {
                const bool aliveNow=live_ && !closing_ && core_;
                if(aliveNow) {
                    NativeAdrenoAbiBoCpuMap cmReq{req.shadow_handle};
                    NativeAdrenoAbiBoCpuMapReply cmRep{};
                    st=core_->cpuMap(&cmReq,&cmRep);
                    if(st!=kIOReturnSuccess) {
                        failStage=4u;
                    } else {
                        NativeAdrenoMemory *shMem=core_->memoryForToken(cmRep.token);
                        const uint64_t needBytes=uint64_t(req.data_offset)+uint64_t(req.data_pitch)*uint64_t(req.height);
                        if(!shMem || !shMem->backed() || !shMem->spanCount() || !shMem->descriptor() ||
                           needBytes>shMem->bytes()) {
                            st=shMem && !shMem->descriptor()?kIOReturnUnsupported:kIOReturnBadArgument;
                            failStage=5u;
                        } else {
                            spanCnt=shMem->spanCount();
                            shBytes=shMem->bytes();
                            shWc=shMem->writeCombined();
                            spansCopy=IONewData(NativeAdrenoPhysicalSpan,spanCnt);
                            if(!spansCopy) {
                                st=kIOReturnNoMemory;
                                failStage=6u;
                            } else {
                                memcpy(spansCopy,shMem->spans(),spanCnt*sizeof(NativeAdrenoPhysicalSpan));
                                shDesc=shMem->descriptor();
                                shDesc->retain();
                            }
                        }
                        NativeAdrenoAbiBoCpuUnmap cuReq{req.shadow_handle,cmRep.token,0};
                        (void)core_->cpuUnmap(&cuReq);
                    }
                } else {
                    failStage=7u;
                }
                releaseCoreRefLocked();
            } else {
                failStage=8u;
            }
            unlockTimed(lockWait);
            if(st!=kIOReturnSuccess) {
                logXprocErr(failStage,st,req.linear_va,req.shadow_handle);
                if(shDesc)shDesc->release();
                if(spansCopy)IODeleteData(spansCopy,NativeAdrenoPhysicalSpan,spanCnt);
                return st;
            }
            const IOReturn shPrepRc=shDesc->prepare();
            if(shPrepRc!=kIOReturnSuccess) {
                logXprocErr(9u,shPrepRc,req.linear_va,req.shadow_handle);
                shDesc->release();
                IODeleteData(spansCopy,NativeAdrenoPhysicalSpan,spanCnt);
                return kIOReturnNoMemory;
            }
            Nt01XprocUbwcHold *hold=static_cast<Nt01XprocUbwcHold *>(IOMallocZero(sizeof(Nt01XprocUbwcHold)));
            if(!hold) {
                (void)shDesc->complete();
                shDesc->release();
                IODeleteData(spansCopy,NativeAdrenoPhysicalSpan,spanCnt);
                return kIOReturnNoMemory;
            }
            hold->refcnt=1;
            hold->bytes=shBytes;
            hold->span_count=spanCnt;
            hold->write_combined=shWc;
            hold->desc=shDesc;
            hold->spans=spansCopy;
            IOLock *lk=ensureXprocUbwcLock();
            if(!lk) {
                nt01XprocHoldRelease(hold);
                return kIOReturnNoMemory;
            }
            Nt01XprocUbwcHold *oldHold=nullptr;
            uint32_t newGen=0;
            IOLockLock(lk);
            if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE)) {
                IOLockUnlock(lk);
                nt01XprocHoldRelease(hold);
                return kIOReturnNotReady;
            }
            int pick=-1,freeIdx=-1,oldestIdx=0;
            for(unsigned i=0;i<kNt01XprocUbwcMaxEntries;++i) {
                if(gXprocUbwc[i].used) {
                    if(gXprocUbwc[i].linear_pa0==linearPa0 ||
                       (gXprocUbwc[i].owner==this && gXprocUbwc[i].linear_va==req.linear_va)) {
                        pick=int(i);
                        break;
                    }
                    if(!gXprocUbwc[oldestIdx].used || int32_t(gXprocUbwc[i].gen-gXprocUbwc[oldestIdx].gen)<0)
                        oldestIdx=int(i);
                } else if(freeIdx<0) {
                    freeIdx=int(i);
                }
            }
            if(pick<0)pick=(freeIdx>=0)?freeIdx:oldestIdx;
            if(gXprocUbwc[pick].used)oldHold=gXprocUbwc[pick].hold;
            newGen=++gXprocGenSeq;
            if(!newGen)newGen=++gXprocGenSeq;
            gXprocUbwc[pick]={true,this,req.linear_va,linearPa0,req.data_offset,req.data_pitch,
                              req.meta_offset,req.meta_pitch,req.width,req.height,req.base_fmt,
                              req.ios_seed,newGen,hold};
            IOLockUnlock(lk);
            nt01XprocHoldRelease(oldHold);
            static uint32_t sXRegLog=0;
            if(__atomic_fetch_add(&sXRegLog,1u,__ATOMIC_RELAXED)<8u) {
                char caller[20]={};proc_selfname(caller,sizeof caller);
                IOLog("NT01_XPROC_UBWC_REG proc=%s pa0=0x%llx bytes=%zu spans=%zu dim=%ux%u fmt=%u seed=%u gen=%u\n",
                      caller,static_cast<unsigned long long>(linearPa0),shBytes,spanCnt,
                      req.width,req.height,req.base_fmt,req.ios_seed,newGen);
            }
            Nt01XprocUbwcOut rep{};
            rep.accepted=1u;
            rep.gen=newGen;
            rep.ios_seed=req.ios_seed;
            rep.base_fmt=req.base_fmt;
            rep.bytes=shBytes;
            rep.data_offset=req.data_offset;
            rep.data_pitch=req.data_pitch;
            rep.meta_offset=req.meta_offset;
            rep.meta_pitch=req.meta_pitch;
            rep.width=req.width;
            rep.height=req.height;
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        if(req.op==kNt01XprocOpLookupImport) {
            char caller[20]={};proc_selfname(caller,sizeof caller);
            if(!isRenderServer(caller,sizeof caller)) {
                logXprocErr(10u,kIOReturnNotPermitted,req.linear_va,0ULL);
                return kIOReturnNotPermitted;
            }
            addr64_t linearPa0=0;
            const IOReturn paRc=pinLinearPa0(req.linear_va,&linearPa0);
            if(paRc!=kIOReturnSuccess) {
                Nt01XprocUbwcOut rep{};
                memcpy(output,&rep,sizeof(rep));
                return kIOReturnSuccess;
            }
            IOLock *lk=ensureXprocUbwcLock();
            if(!lk)return kIOReturnNoMemory;
            Nt01XprocUbwcEntry snap{};
            Nt01XprocUbwcHold *hold=nullptr;
            IOLockLock(lk);
            for(unsigned i=0;i<kNt01XprocUbwcMaxEntries;++i) {
                Nt01XprocUbwcEntry &e=gXprocUbwc[i];
                if(e.used && e.linear_pa0==linearPa0 && e.hold) {
                    snap=e;
                    if(req.shadow_handle!=0ULL && uint32_t(req.shadow_handle)==e.gen) {
                        IOLockUnlock(lk);
                        Nt01XprocUbwcOut rep{};
                        rep.accepted=1u;
                        rep.gen=snap.gen;
                        rep.ios_seed=snap.ios_seed;
                        rep.base_fmt=snap.base_fmt;
                        rep.handle=0ULL;
                        rep.bytes=e.hold->bytes;
                        rep.data_offset=snap.data_off;
                        rep.data_pitch=snap.data_pitch;
                        rep.meta_offset=snap.meta_off;
                        rep.meta_pitch=snap.meta_pitch;
                        rep.width=snap.width;
                        rep.height=snap.height;
                        memcpy(output,&rep,sizeof(rep));
                        return kIOReturnSuccess;
                    }
                    __atomic_fetch_add(&e.hold->refcnt,1,__ATOMIC_ACQ_REL);
                    hold=e.hold;
                    break;
                }
            }
            IOLockUnlock(lk);
            if(!hold || !hold->desc || !hold->spans || !hold->span_count) {
                if(hold)nt01XprocHoldRelease(hold);
                Nt01XprocUbwcOut rep{};
                memcpy(output,&rep,sizeof(rep));
                return kIOReturnSuccess;
            }
            NativeAdrenoPhysicalSpan *spanCopy=IONewData(NativeAdrenoPhysicalSpan,hold->span_count);
            if(!spanCopy) {
                nt01XprocHoldRelease(hold);
                return kIOReturnNoMemory;
            }
            memcpy(spanCopy,hold->spans,hold->span_count*sizeof(NativeAdrenoPhysicalSpan));
            lockTimed(lockWait);
            const bool aliveNow=live_ && !closing_ && core_;
            const uint64_t limit=aliveNow?core_->boLimit():0;
            const unsigned bits=aliveNow?core_->outputBits():0;
            unlockTimed(lockWait);
            const uint64_t holdBytes=uint64_t(hold->bytes);
            if(!aliveNow || !bits || !holdBytes || (holdBytes&4095) || holdBytes>limit) {
                logXprocErr(11u,kIOReturnBadArgument,req.linear_va,holdBytes);
                IODeleteData(spanCopy,NativeAdrenoPhysicalSpan,hold->span_count);
                nt01XprocHoldRelease(hold);
                Nt01XprocUbwcOut rep{};
                memcpy(output,&rep,sizeof(rep));
                return kIOReturnSuccess;
            }
            hold->desc->retain();
            const IOReturn impPrepRc=hold->desc->prepare();
            if(impPrepRc!=kIOReturnSuccess) {
                logXprocErr(12u,impPrepRc,req.linear_va,holdBytes);
                hold->desc->release();
                IODeleteData(spanCopy,NativeAdrenoPhysicalSpan,hold->span_count);
                nt01XprocHoldRelease(hold);
                Nt01XprocUbwcOut rep{};
                memcpy(output,&rep,sizeof(rep));
                return kIOReturnSuccess;
            }
            Nt01PreparedImport prep{};
            prep.task=current_task();
            prep.address=0x10000ULL;
            prep.bytes=size_t(holdBytes);
            prep.bits=bits;
            prep.imported=hold->desc;
            prep.spans=spanCopy;
            prep.span_count=hold->span_count;
            prep.span_capacity=hold->span_count;
            prep.read_only=true;
            prep.owner_uncached=hold->write_combined;
            prep.status=kIOReturnSuccess;
            NativeAdrenoAbiBoImport impReq{0x10000ULL,holdBytes};
            NativeAdrenoAbiBoAllocReply impRep{};
            lockTimed(lockWait);
            nt01_adreno_offer_prepared_import(&prep);
            const IOReturn impSt=(live_ && !closing_ && core_)?core_->importBo(&impReq,current_task(),&impRep):kIOReturnNotReady;
            nt01_adreno_offer_prepared_import(nullptr);
            unlockTimed(lockWait);
            nt01_adreno_discard_import(&prep);
            nt01XprocHoldRelease(hold);
            if(impSt!=kIOReturnSuccess || !impRep.handle) {
                logXprocErr(13u,impSt,req.linear_va,holdBytes);
                Nt01XprocUbwcOut rep{};
                memcpy(output,&rep,sizeof(rep));
                return kIOReturnSuccess;
            }
            static uint32_t sXImpLog=0;
            if(__atomic_fetch_add(&sXImpLog,1u,__ATOMIC_RELAXED)<8u) {
                IOLog("NT01_XPROC_UBWC_IMP pa0=0x%llx h=%llu bytes=%llu dim=%ux%u fmt=%u seed=%u gen=%u\n",
                      static_cast<unsigned long long>(linearPa0),static_cast<unsigned long long>(impRep.handle),
                      static_cast<unsigned long long>(holdBytes),snap.width,snap.height,snap.base_fmt,
                      snap.ios_seed,snap.gen);
            }
            Nt01XprocUbwcOut rep{};
            rep.accepted=1u;
            rep.gen=snap.gen;
            rep.ios_seed=snap.ios_seed;
            rep.base_fmt=snap.base_fmt;
            rep.handle=impRep.handle;
            rep.bytes=holdBytes;
            rep.data_offset=snap.data_off;
            rep.data_pitch=snap.data_pitch;
            rep.meta_offset=snap.meta_off;
            rep.meta_pitch=snap.meta_pitch;
            rep.width=snap.width;
            rep.height=snap.height;
            memcpy(output,&rep,sizeof(rep));
            return kIOReturnSuccess;
        }
        logXprocErr(14u,kIOReturnBadArgument,req.op,0ULL);
        return kIOReturnBadArgument;
    }
    if(method==NativeAdrenoExportMethod) {
        struct Piece {uint32_t generation,total,offset,bytes;};
        char caller[20]={};proc_selfname(caller,sizeof caller);
        Piece piece{};
        if(input && input_size>=sizeof(piece))memcpy(&piece,input,sizeof(piece));
        const bool valid=!output_size && input && input_size>=sizeof(piece) && piece.bytes && piece.bytes<=NativeAdrenoExportMaxPiece &&
            input_size==sizeof(piece)+piece.bytes && isRenderServer(caller,sizeof caller);
        const int stored=valid && boot_log_export_put?boot_log_export_put(piece.generation,piece.total,piece.offset,
            static_cast<const uint8_t *>(input)+sizeof(piece),piece.bytes):-1;
        if(stored) {native_adreno_export_stats[1]=native_adreno_export_stats[1]+1;return kIOReturnBadArgument;}
        native_adreno_export_stats[0]=native_adreno_export_stats[0]+1;
        native_adreno_export_stats[2]=piece.generation;native_adreno_export_stats[3]=piece.total;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoMethodBoCpuUnmap && input && input_size==sizeof(NativeAdrenoAbiBoCpuUnmap)) {
        /* The view is shared by every CPU mapping of the BO, and dropViews removes all of them. A BO mapped twice (the view cache served 207
         * second requests in int-177) lost both mappings at the first unmap, and the other holder's next store hit an unmapped page: the
         * render server's crash in the command stream writes of vkCmdCopyBuffer. Only the last lease takes the view down; the earlier
         * ones leave their mapping until it, or the client unmaps it itself (IOConnectUnmapMemory64 works on the cached view). */
        const uint32_t token=static_cast<const NativeAdrenoAbiBoCpuUnmap *>(input)->token;
        IOLockLock(g.lock);
        const uint32_t leases=(live_ && !closing_ && core_)?core_->mappingLeases(token):0;
        IOLockUnlock(g.lock);
        if(leases>1)native_adreno_view_kept=native_adreno_view_kept+1;
        else dropViews(token);
    }
    if(method==NativeAdrenoMethodNote) {
        /* Rows for the board's export (BootDiagExport.c, rows G and L): kind, the caller's pid and the record's words. A slot is claimed with
         * one atomic add, so processes noting at once never share a row; a reader that laps a writer sees one torn row at worst. */
        if(!input || input_size!=sizeof(NativeAdrenoAbiNote) || output_size)return kIOReturnBadArgument;
        NativeAdrenoAbiNote note{};
        memcpy(&note,input,sizeof(note));
        if(note.kind==NativeAdrenoNotePass && note.count==4 && note.words[0]==0x4e544342u) {
            const int pid=proc_selfpid();
            const uint32_t gen=note.words[1];
            const uint32_t comm=note.words[2];
            const uint32_t done=note.words[3];
            const int prevPid=__atomic_load_n(&g_nt01_bb_pid,__ATOMIC_ACQUIRE);
            uint32_t prevGen=__atomic_load_n(&g_nt01_bb_note_gen,__ATOMIC_ACQUIRE);
            while(pid!=prevPid || int32_t(gen-prevGen)>0) {
                if(__atomic_compare_exchange_n(&g_nt01_bb_note_gen,&prevGen,gen,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                    const uint64_t prevSeqs=__atomic_load_n(&g_nt01_bb_seqs,__ATOMIC_RELAXED);
                    const uint32_t prevComm=uint32_t(prevSeqs>>32);
                    const uint32_t prevDone=uint32_t(prevSeqs);
                    if(pid!=prevPid || done!=prevDone || prevComm==prevDone)
                        __atomic_store_n(&g_nt01_bb_progress_mt,mach_absolute_time(),__ATOMIC_RELEASE);
                    if(done!=prevDone || pid!=prevPid) {
                        uint32_t fSub=0,fRet=0;
                        volatile uint64_t *sf=__atomic_load_n(&g_nt01_bb_seq_fence,__ATOMIC_ACQUIRE);
                        if(sf && native_adreno_fences(&fSub,&fRet)) {
                            uint32_t startSeq=(pid==prevPid && int32_t(done-prevDone)>0 && int32_t(done-prevDone)<=int32_t(kNt01BbSeqFenceCap))?(prevDone+1u):done;
                            for(uint32_t s=startSeq;int32_t(done-s)>=0;++s)
                                __atomic_store_n(&sf[s&(kNt01BbSeqFenceCap-1u)],(uint64_t(s)<<32)|uint64_t(fSub),__ATOMIC_RELEASE);
                        }
                    }
                    __atomic_store_n(&g_nt01_bb_pid,pid,__ATOMIC_RELEASE);
                    __atomic_store_n(&g_nt01_bb_seqs,(uint64_t(comm)<<32)|uint64_t(done),__ATOMIC_RELEASE);
                    if(&native_legacy_display_gpu_wake)native_legacy_display_gpu_wake();
                    break;
                }
            }
            return kIOReturnSuccess;
        }
        if(note.kind==NativeAdrenoNotePass && note.count>=2 && note.words[0]==0x4e545052u && note.count<=NativeAdrenoNoteWords) {
            char msg[120]={};
            const size_t nbytes=(note.count-1)*sizeof(uint32_t);
            memcpy(msg,&note.words[1],nbytes<116?nbytes:116);
            IOLog("NT01_TU_PROF[%d]: %s\n",proc_selfpid(),msg);
            return kIOReturnSuccess;
        }
        if((note.kind!=NativeAdrenoNotePass && note.kind!=NativeAdrenoNotePipeline) || note.count>NativeAdrenoNoteWords)return kIOReturnBadArgument;
        const bool pass=note.kind==NativeAdrenoNotePass;
        volatile uint32_t *count=pass?&native_adreno_pass_count:&native_adreno_pipe_count;
        volatile uint32_t *rows=noteRows(pass?&native_adreno_pass_log:&native_adreno_pipe_log);
        if(!rows)return kIOReturnNoMemory;
        const uint32_t n=__atomic_fetch_add(count,1,__ATOMIC_RELAXED);
        volatile uint32_t *row=rows+(n%NativeAdrenoNoteRows)*NativeAdrenoNoteRowWords;
        row[0]=note.count;row[1]=uint32_t(proc_selfpid());
        for(uint32_t i=0;i<NativeAdrenoNoteWords;++i)row[2+i]=i<note.count?note.words[i]:0;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoMethodSetPriority) {
        /* The GPU priorities this process's Metal queues asked for (MTLGPUPriority numbering): the frontend reports its queues'
         * strongest to its device, which forwards it here once. The switch between the two rings takes the foreground value while
         * the process renders visible UI and the background one otherwise (the process's GPU role, task_get_gpu_role). */
        if(!input || input_size!=sizeof(NativeAdrenoAbiPriority) || output_size)return kIOReturnBadArgument;
        NativeAdrenoAbiPriority request{};
        memcpy(&request,input,sizeof(request));
        if(request.foreground>5 || request.background>5)return kIOReturnBadArgument;
        lockTimed(lockWait);
        const IOReturn status=(live_ && !closing_ && core_)?core_->setPriority(request.foreground,request.background):kIOReturnNotReady;
        unlockTimed(lockWait);
        native_adreno_metal_diag.inflight=0;
        native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
        native_adreno_metal_diag.last_selector=method;
        native_adreno_metal_diag.last_status=uint32_t(status);
        return status;
    }
    if(method==NativeAdrenoMethodBoImport) {
        /* The pages belong to the task making this call (an external method runs in the caller's context). */
        if(!input || input_size!=sizeof(NativeAdrenoAbiBoImport) || !output || output_size!=sizeof(NativeAdrenoAbiBoAllocReply))
            return kIOReturnBadArgument;
        NativeAdrenoAbiBoImport request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        native_adreno_metal_diag.inflight=method+1;
        lockTimed(lockWait);
        const bool alive=live_ && !closing_ && core_;
        const uint64_t limit=alive?core_->boLimit():0;
        const unsigned bits=alive?core_->outputBits():0;
        unlockTimed(lockWait);
        Nt01PreparedImport prep{};
        if(request.address && !((request.address|request.bytes)&4095) && request.bytes && request.bytes<=limit && bits)
            nt01_adreno_prepare_import(current_task(),request.address,(size_t)request.bytes,bits,&prep);
        lockTimed(lockWait);
        nt01_adreno_offer_prepared_import(prep.task?&prep:nullptr);
        const IOReturn status=(live_ && !closing_ && core_)?core_->importBo(&request,current_task(),&reply):kIOReturnNotReady;
        nt01_adreno_offer_prepared_import(nullptr);
        unlockTimed(lockWait);
        nt01_adreno_discard_import(&prep);
        native_adreno_metal_diag.inflight=0;
        native_adreno_metal_diag.calls=native_adreno_metal_diag.calls+1;
        native_adreno_metal_diag.last_selector=method;
        native_adreno_metal_diag.last_status=uint32_t(status);
        if(!status)memcpy(output,&reply,sizeof(reply));
        return status;
    }
    return runCore(this,method,input,input_size,output,output_size,lockWait);
}
IOReturn AGXDeviceUserClient::action(OSObject *target,void *,IOExternalMethodArguments *arguments)
{
    AGXDeviceUserClient *connection=OSDynamicCast(AGXDeviceUserClient,target);
    if(!connection || !arguments)return kIOReturnBadArgument;
    return connection->run(arguments->selector,arguments->structureInput,arguments->structureInputSize,
        arguments->structureOutput,arguments->structureOutputSize);
}
IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *,OSObject *target,void *reference)
{
    if((selector==NativeGpuTraceMethod || selector==NativeAdrenoUbwcRegMethod || selector==NativeAdrenoXprocUbwcMethod) && arguments)
        return run(selector,arguments->structureInput,arguments->structureInputSize,
                   arguments->structureOutput,arguments->structureOutputSize);
    /* One entry per ABI method; sizes are the exact wire records. */
    static const IOExternalMethodDispatch table[]={
        {&action,0,0,0,sizeof(NativeAdrenoAbiParams)},
        {&action,0,sizeof(NativeAdrenoAbiBoAlloc),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoMap),0,sizeof(NativeAdrenoAbiBoMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoFree),0,0},
        {&action,0,sizeof(NativeAdrenoAbiSubmit),0,sizeof(NativeAdrenoAbiSubmitReply)},
        {&action,0,sizeof(NativeAdrenoAbiWaitFence),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiTimestamp)},
        {&action,0,0,0,sizeof(NativeAdrenoAbiStatus)},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,0},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,sizeof(NativeAdrenoAbiMetadata)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,sizeof(NativeAdrenoAbiQueueReply)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,0},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuMap),0,sizeof(NativeAdrenoAbiBoCpuMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuUnmap),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiDeviceInfo)},
        {&action,0,sizeof(NativeAdrenoAbiBoImport),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiPriority),0,0},
        {&action,0,sizeof(NativeAdrenoAbiNote),0,0}};
    native_adreno_metal_diag.ext_entries=native_adreno_metal_diag.ext_entries+1;
    if(selector<256)native_adreno_metal_diag.sel_bits[selector>>5]|=1u<<(selector&31);
    /* Tunnel. The sandbox resolves a filter policy for this class at open time and then admits only the selectors its profile lists,
     * so which selector numbers reach this object is decided outside the driver. A tunnel call carries the real ABI method in its
     * first eight bytes and may use ANY admitted selector: {magic, method, payload...} in, the method's exact output out. Method
     * 0xffffffff is a probe that only proves the selector was admitted. */
    if(arguments && arguments->structureInput && arguments->structureInputSize>=8 &&
        static_cast<const uint32_t *>(arguments->structureInput)[0]==NativeAdrenoTunnelMagic) {
        const uint32_t *header=static_cast<const uint32_t *>(arguments->structureInput);
        if(header[1]==0xffffffffu) {
            native_adreno_metal_diag.probes=native_adreno_metal_diag.probes+1;
            return kIOReturnSuccess;
        }
        native_adreno_metal_diag.tunnel_calls=native_adreno_metal_diag.tunnel_calls+1;
        const IOReturn tunneled=run(header[1],reinterpret_cast<const uint8_t *>(arguments->structureInput)+8,
            arguments->structureInputSize-8,arguments->structureOutput,arguments->structureOutputSize);
        native_adreno_metal_diag.ext_status=uint32_t(tunneled);
        return tunneled;
    }
    native_adreno_metal_diag.ext_selector=selector;
    native_adreno_metal_diag.ext_in=arguments?arguments->structureInputSize:0xffff;
    native_adreno_metal_diag.ext_out=arguments?arguments->structureOutputSize:0xffff;
    if(selector<1 || selector>sizeof(table)/sizeof(table[0])) {
        native_adreno_metal_diag.ext_status=uint32_t(kIOReturnUnsupported);
        return kIOReturnUnsupported;
    }
    const IOReturn result=IOUserClient::externalMethod(selector,arguments,const_cast<IOExternalMethodDispatch *>(&table[selector-1]),
        target?target:this,reference);
    native_adreno_metal_diag.ext_status=uint32_t(result);
    return result;
}
/* limit > 0 caps the connections ever granted: a plugin that crashes its host process on every launch (the process respawns and
 * loads it again) must not be able to keep a system process in a crash loop, so after the cap further opens are refused. */
extern "C" IOReturn native_adreno_new_user_client(IOService *provider,task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler,unsigned limit)
{
    if(handler)*handler=nullptr;
    if(!handler || !g.published)return kIOReturnNotReady;
    /* Progress markers: open types 0x4147xxxx (xxxx nonzero) are not connections. The plugin sends one before and after each step so
     * that a sandbox that admits neither selectors nor mapping, or a crash, still leaves a trace of how far it got. */
    if((type>>16)==NativeAdrenoPluginOpenType && (type&0xffff)) {
        const uint32_t value=type&0xffff,slot=native_adreno_metal_diag.marks_total&15;
        /* Text stream into report2, one character per marker: 0x7fff starts a line, 0x70cc appends character cc. It needs no connection,
         * so the plugin's Turnip watchdog can report while Turnip itself holds its connection slot. Not counted as markers. */
        if(value>=0x8000) {
            static unsigned row=48,length;
            if(value>=0xC000) {
                row=value&0x3f;length=0;
                if(row<48)memset(native_adreno_metal_rows[row],0,sizeof(native_adreno_metal_rows[row]));
                native_adreno_metal_rows_seq=native_adreno_metal_rows_seq+1;
            } else if(row<48) {
                const char pair[2]={char((value>>7)&0x7f),char(value&0x7f)};
                for(unsigned i=0;i<2;++i)if(pair[i] && length<sizeof(native_adreno_metal_rows[row])-1)native_adreno_metal_rows[row][length++]=pair[i];
            }
            return kIOReturnUnsupported;
        }
        if(value>=0x7000 && value<0x8000) {
            /* 0x7ffe starts a line in report (GPU7) instead: the Metal bridge's result, after the raw test's line has been read. */
            static uint32_t length;
            static char *line=native_adreno_metal_diag.report2;
            static_assert(sizeof(native_adreno_metal_diag.report)==sizeof(native_adreno_metal_diag.report2),"stream lines");
            if(value==0x7fff || value==0x7ffe) {
                line=value==0x7fff?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
                /* A line from a process other than the render server goes to that process's own row (native_adreno_client_text): the render server
                 * rewrites report2 every ten seconds, so the reason another process's device failed would be gone from it. */
                char who[20]={};
                proc_selfname(who,sizeof who);
                if(value==0x7fff && !isRenderServer(who,sizeof who)) {
                    for(auto &entry:native_adreno_client_text) {
                        if(!entry.name[0]) strlcpy(entry.name,who,sizeof entry.name);
                        if(!strncmp(entry.name,who,sizeof entry.name)) {line=entry.text;break;}
                    }
                }
                memset(line,0,sizeof(native_adreno_metal_diag.report2));length=0;
            }
            else if(value<0x7100 && length<sizeof(native_adreno_metal_diag.report2)-1) {line[length++]=char(value&0xff);line[length]=0;}
            return kIOReturnUnsupported;
        }
        native_adreno_metal_diag.marks[slot]=value;
        native_adreno_metal_diag.marks_total=native_adreno_metal_diag.marks_total+1;
        if(value==1) {
            memcpy(native_adreno_metal_diag.starter[2],native_adreno_metal_diag.starter[1],17);
            memcpy(native_adreno_metal_diag.starter[1],native_adreno_metal_diag.starter[0],17);
            proc_selfname(native_adreno_metal_diag.starter[0],17);
        }
        return kIOReturnUnsupported;
    }
    shiftName(native_adreno_metal_diag.opener);
    AGXDeviceUserClient *connection=new AGXDeviceUserClient;
    if(!connection)return kIOReturnNoMemory;
    if(!connection->initWithTask(owningTask,securityID,type,properties)) {
        connection->release();
        native_adreno_metal_diag.bad=native_adreno_metal_diag.bad+1;
        return kIOReturnNoResources;
    }
    /* IOService::newUserClient attaches and starts what it creates (a client without a provider chain is also a reason for the sandbox to
     * refuse). Then the two sandbox gates IOServiceOpen would apply afterwards are run here for every opener and logged with the
     * process name and open type, so the boot page shows which processes the sandbox lets reach this class and with which type. */
    unsigned attach_state=0;
    if(provider) {
        const bool attached=connection->attach(provider);
        attach_state=attached?1:2;
        if(attached && !connection->start(provider)) {
            connection->detach(provider);
            attach_state=3;
        }
    }
    native_adreno_metal_diag.attach_status=attach_state;
    const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),connection,type));
    uint32_t resolver=0xfeedfeed;
    if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
        io_filter_policy_t policy=0;
        const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,connection,type,&policy);
        resolver=uint32_t(resolved);
        if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)gIOUCFilterCallbacks->io_filter_release(policy);
    }
    native_adreno_metal_diag.chk_type=type;
    native_adreno_metal_diag.chk_macf=macf;
    native_adreno_metal_diag.chk_res=resolver;
    {
        NativeAdrenoOpenRecord &record=native_adreno_open_log[native_adreno_open_log_count&7];
        proc_selfname(record.name,sizeof(record.name));
        record.type=type;record.macf=macf;record.res=resolver;record.attach=attach_state;record.foreign=type!=NativeAdrenoPluginOpenType;
        native_adreno_open_log_count=native_adreno_open_log_count+1;
    }
    if(type==NativeAdrenoHandoffOpenType) {
        if(owningTask!=kernel_task && (macf || resolver!=uint32_t(kIOReturnSuccess))) {
            connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
        }
        connection->setProperty("IOUserClientDefaultLocking",kOSBooleanFalse);
        connection->setHandoffOnly();
        *handler=connection;
        return kIOReturnSuccess;
    }
    /* Only the Adreno plugin's open (type NativeAdrenoPluginOpenType) is served. The original IOGPU library opens the accelerator with type 1
     * (and an API value in the upper bits) for an IOGPUDeviceUserClient, which this driver is not; refuse it cleanly. */
    if(type!=NativeAdrenoPluginOpenType) {
        connection->release();
        native_adreno_metal_diag.foreign_opens=native_adreno_metal_diag.foreign_opens+1;
        native_adreno_metal_diag.foreign_type=type;
        return kIOReturnUnsupported;
    }
    /* Every process that runs the Adreno plugin opens with its type: on Apple hardware every Metal process opens the AGX user client, and the
     * original profiles here name no class of this driver for the render server (MACF 1 for the plugin's types at every boot since int-038).
     * The plugin's two open types are granted here, by this driver: the grant is a property of the client object that the kernel's open path
     * (patches/xnu/native-adreno-sandbox-grant.patch) honours in place of the sandbox verdict. The verdict is still taken above and logged.
     * Which processes run the plugin at all is the plugin's allow-list (NativeAdrenoMetal.clients). */
    const bool kernel=owningTask==kernel_task;
    char opener[20]={};
    proc_selfname(opener,sizeof opener);
    if(!kernel && (macf || resolver!=uint32_t(kIOReturnSuccess))) {
        connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
        native_adreno_metal_diag.grants=native_adreno_metal_diag.grants+1;
    }
    /* limit (boot-arg gpu-metal-opens, default 0 = none) caps the connections granted to each process name. No cap by default: a
     * client that crashed and restarts (iconservicesagent, i-39b429634) must get the GPU again, or it is left without one for the boot. */
    const unsigned cap=limit;
    IOLockLock(g.lock);
    NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
    const bool capped=cap && record && record->opens>=cap;
    IOLockUnlock(g.lock);
    IOReturn refusal=kIOReturnSuccess;
    if(capped)refusal=kIOReturnBusy;
    else if(!connection->mount(kernel))refusal=kIOReturnBusy;   /* no address space or queue range */
    if(refusal) {
        connection->release();
        native_adreno_metal_diag.busy=native_adreno_metal_diag.busy+1;
        IOLockLock(g.lock);
        if(record) {record->refused=record->refused+1;record->last_refusal=uint32_t(refusal);}
        IOLockUnlock(g.lock);
        return refusal;
    }
    IOLockLock(g.lock);
    if(record)record->opens=record->opens+1;
    IOLockUnlock(g.lock);
    native_adreno_metal_diag.opens=native_adreno_metal_diag.opens+1;
    *handler=connection;
    return kIOReturnSuccess;
}
extern "C" void native_adreno_note_property_read(const char *key)
{
    if(key && !strcmp(key,"MetalPluginName")) {
        proc_selfname(native_adreno_metal_diag.name_reader,17);
        native_adreno_metal_diag.name_reads=native_adreno_metal_diag.name_reads+1;
        char name[20]={};
        proc_selfname(name,sizeof name);
        /* Unlocked: the discovery runs at process start, a lost count is harmless and a row is claimed by its first byte. */
        for(auto &asker:native_adreno_metal_askers) {
            if(!asker.name[0]) {strlcpy(asker.name,name,sizeof asker.name);asker.reads=1;break;}
            if(!strncmp(asker.name,name,sizeof asker.name)) {asker.reads=asker.reads+1;break;}
        }
    }
    shiftName(native_adreno_metal_diag.reader);
    native_adreno_metal_diag.property_reads=native_adreno_metal_diag.property_reads+1;
}
IOReturn NativeAdrenoGpuPublished::newUserClient(task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler)
{
    return native_adreno_new_user_client(this,owningTask,securityID,type,properties,handler,0);
}

static IOReturn checkCpSwitch()
{
    uint32_t kit=0,image[8]={};
    (void)g.context->observeContext(&kit,image);
    native_adreno_cp_image[16]=kit;for(unsigned i=0;i<8;++i)native_adreno_cp_image[i]=image[i];
    NativeAdrenoProcessVm *space=nullptr;
    IOReturn status=g.context->createVm(&space);
    native_adreno_cp_check[0]=uint32_t(status);
    if(status)return status;
    NativeAdrenoSubmitBuffer ib{};
    status=g.context->probeBuffer(space,&ib.handle,&ib.iova,&ib.bytes);
    native_adreno_cp_check[1]=uint32_t(status);
    uint32_t fence=0;
    /* The proof is of the first ring's CP switch, as before there were two rings. */
    g.submit->nextPriority(0);
    if(!status) {
        status=g.submit->submit(space->vm(),&ib,1,0,&fence,&g.clock);
        native_adreno_cp_check[2]=uint32_t(status);
        native_adreno_cp_check[5]=fence;
    }
    g.submit->nextPriority(-1);
    if(!status) {
        status=g.submit->waitAll(&g.clock,2000000);
        native_adreno_cp_check[3]=uint32_t(status);
    }
    uint64_t seen=0;
    if(!status) {
        status=g.context->readTtbr0(&seen);
        native_adreno_cp_check[4]=uint32_t(status);
    }
    if(!status && seen!=space->vm()->ttbr0())status=kIOReturnUnsupported;
    IOReturn freed=g.submit->forgetVm(space->vm(),&g.clock,2000000);
    if(!freed)freed=g.context->destroyVm(space);
    /* Every table operation proves the bank's image (TTBR0 aside): a CP switch that changed another register would fail the next one
     * and poison the kernel table. */
    const IOReturn observed=g.context->observeContext(&kit,image);
    native_adreno_cp_image[17]=kit;for(unsigned i=0;i<8;++i)native_adreno_cp_image[8+i]=image[i];
    if(observed && kit==uint32_t(ArmSmmu4KFault)) {
        uint32_t far[3]={};
        if(!g.context->clearFault(image[7],far)) {
            native_adreno_cp_image[18]=far[0];native_adreno_cp_image[19]=far[1];native_adreno_cp_image[20]=far[2];
            const IOReturn again=g.context->observeContext(&kit,image);
            native_adreno_cp_image[21]=kit|0x100;
            /* The GPU touched an address the probe's table does not map: the switch itself worked. */
            if(!again && !status && !freed)return kIOReturnSuccess;
        }
    }
    if(!status && !freed && observed)status=kIOReturnNotPermitted;
    return status?status:freed;
}
/* The GPU interrupt's side of a preemption switch (GpuPowerProbe.cpp's handler calls it): the CP moved to the other ring, whose
 * write pointer is given again. False when no switch was in flight. */
/* For the boot log: out[0..6] the switch counters (triggers, completed, skipped, faulted, disjoint skips, wptr restores, last us),
 * out[7] the ring the CP runs, out[8] a switch in flight, out[9] CP_CONTEXT_SWITCH_CNTL read now, out[10..15] checkCpSwitch's steps, out[16] why the second ring was given up (0 not; 1 the trigger refused, 2 a switch
 * did not finish, 3 a job there waited too long), out[17] restarts that replayed its jobs, out[18..25] ring 0's then ring 1's record words (rptr, wptr, errno, info). False
 * when preemption is off or the lock is busy. */
extern "C" bool native_adreno_preempt_stats(uint32_t *out)
{
    if(!out)return false;
    for(unsigned i=0;i<6;++i)out[10+i]=native_adreno_cp_check[i];
    if(!g.published || !g.submit || !IOLockTryLock(g.lock))return false;
    NativeAdrenoPreemptStats st{};uint32_t loaded=0,cntl=0,dead=0,rescues=0;bool flight=false;
    const bool on=g.submit->preemptStats(&st,&loaded,&flight,&cntl,&dead,&rescues);
    IOLockUnlock(g.lock);
    if(!on)return false;
    out[0]=st.triggers;out[1]=st.completed;out[2]=st.skipped;out[3]=st.faulted;out[4]=st.disjoint_skips;out[5]=st.restored_wptr;
    out[6]=st.last_us;out[7]=loaded;out[8]=flight;out[9]=cntl;out[16]=dead;out[17]=rescues;
    /* each record as the CPU sees it: read pointer, write pointer, errno, info (the CP's words are only as fresh as the mapping) */
    for(unsigned r=0;r<2;++r) {
        out[18+r*4]=g.submit->recordWord(r,20);out[19+r*4]=g.submit->recordWord(r,24);
        out[20+r*4]=g.submit->recordWord(r,8);out[21+r*4]=g.submit->recordWord(r,4);
    }
    return true;
}
/* The board's submission clock in us, for the logs written outside the submit path (0 before the GPU is published). */
extern "C" uint64_t native_adreno_now_us(void)
{
    return g.published && g.clock.now_us?g.clock.now_us(g.clock.cookie):0;
}
extern "C" bool native_adreno_preempt_irq()
{
    if(!g.published || !g.submit)return false;
    /* The interrupt's handler may run where a thread holds the lock: the switch's completion is taken here when the lock is free,
     * and otherwise by the next submission's or retirement's pass (NativeAdrenoSubmit::driveSwitch completes a switch in flight
     * before it starts another), so nothing waits on the lock from this path. */
    if(!IOLockTryLock(g.lock))return false;
    const bool done=g.submit->preemptIrq();
    IOLockUnlock(g.lock);
    return done;
}
/* For the display's direct scanout (NativeLegacyDisplay): the newest fence handed out and the newest one the CP has written. The compositor
 * submits a frame's swap when its command buffer is scheduled, not when the GPU finished it; a display that reads the surface itself waits
 * for the fences handed out before the swap arrived. False before the GPU is published. */
extern "C" bool native_adreno_fences_detail(uint32_t *submitted,uint32_t *retired,uint32_t *detail)
{
    if(detail){detail[0]=detail[1]=detail[2]=0;}
    if(!g.published || !g.submit || !submitted || !retired) {
        return false;
    }
    if(!IOLockTryLock(g.lock)){
        if(detail)detail[2]=1;
        return false;
    }
    const bool known=g.submit->fenceProgress(submitted,retired,detail);
    if(detail)detail[2]=known?2:3;
    IOLockUnlock(g.lock);return known;
}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired)
{
    return native_adreno_fences_detail(submitted,retired,nullptr);
}
/* Publishes the service once. Everything passed in must outlive the system (the board probe keeps them in statics) and
 * the VM, submit object and ring must already be attached to the live GPU context. The core must not be open. */
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,
    const NativeAdrenoRingClock *clock,const NativeAdrenoTimer *timer,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits)
{
    if(g.published || !vm || !submit || !ring || !clock || !clock->now_us)return kIOReturnBadArgument;
    gpuTraceInit();
    if(!__atomic_load_n(&g_nt01_bb_seq_fence,__ATOMIC_ACQUIRE)) {
        auto *ringBuf=static_cast<uint64_t *>(IOMallocData(kNt01BbSeqFenceCap*sizeof(uint64_t)));
        if(ringBuf) {
            memset(ringBuf,0,kNt01BbSeqFenceCap*sizeof(uint64_t));
            __atomic_store_n(&g_nt01_bb_seq_fence,ringBuf,__ATOMIC_RELEASE);
        }
    }
    g.lock=IOLockAlloc();
    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;
    if(!g.lock || !service || !service->init() || !service->attach(IOService::getPlatform())) {
        if(service)service->release();
        return kIOReturnNoMemory;
    }
    /* The fence waiters' wake path. Without its lock or its thread call the waiters keep the board's pause. gpu-fence-wake=0 keeps
     * that pause too, for a comparison on the same image. */
    {
        unsigned by_interrupt=1;
        PE_parse_boot_argn("gpu-fence-wake",&by_interrupt,sizeof by_interrupt);
        g.wake_by_interrupt=by_interrupt!=0;
        g.wake_lock=IOLockAlloc();
        g.fence_call=g.wake_lock?thread_call_allocate_with_options(fenceCall,nullptr,
            THREAD_CALL_PRIORITY_HIGH,THREAD_CALL_OPTIONS_ONCE):nullptr;
    }
    g.vm=vm;g.submit=submit;g.ring=ring;g.clock=*clock;g.timer=timer;g.info=info;g.input_bits=input_bits;g.output_bits=output_bits;
    /* Per-process address spaces: without table switching every user connection would be refused (createVm needs it). */
    g.context=NativeAdrenoGpuContextObject();
    IOReturn switching=g.context?g.context->enableSwitching():kIOReturnNotReady;
    if(!switching)switching=submit->setTableSwitching(tableMode(),
        [](void *cookie,uint64_t ttbr0)->IOReturn {return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);},g.context);
    native_adreno_table_switches[6]=uint32_t(switching);
    if(switching)g.context=nullptr;
    else if(submit->tableMode()==2) {
        /* The CP's switch must reach the bank: one NOP submission on a fresh address space, then the bank's TTBR0 is read back. A
         * switch that did not land falls back to the CPU's. */
        const IOReturn checked=checkCpSwitch();
        native_adreno_cp_aperture[2]=uint32_t(checked);
        if(checked && !submit->outstanding())(void)submit->setTableSwitching(1,
            [](void *cookie,uint64_t ttbr0)->IOReturn {return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);},g.context);
    }
    native_adreno_cp_aperture[3]=submit->tableMode();
    g.service=service;g.published=true;
    gpuTraceEvent(GpuTraceConfig,0,1,submit->tableMode(),submit->preemption(),input_bits,output_bits,submit->preemptionMode());
#ifdef NATIVE_GPU_BUILD_ID
    const uint64_t build[]={NATIVE_GPU_BUILD_ID};
    native_gpu_trace_record(GpuTraceBuild,0,build,1);
#endif
    {
        thread_t thread=nullptr;
        if(kernel_thread_start(nativeAdrenoHangcheck,nullptr,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    }
    service->setName("NativeAdrenoGpu");
    service->registerService();
    return kIOReturnSuccess;
}
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed)
{
    if(closed)*closed=g.closed;
    return g.opened;
}
extern "C" IOService *native_adreno_published_service()
{
    return g.service;
}
