// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8550 UFSHCI transport, DMA/PRDT, slot pool, completion IRQ,
// persistent Data store, diagnostic log, and LUN/GPT helpers (compiled -O2).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/crypto/sha2.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <vm/vm_kern.h>
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif

extern "C" {
#include <kern/ast.h>
}

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#include "verified_root.h"
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
}
#endif

#include "CompletionWait.h"
#include "QcomUfs.h"
#include "QcomUfsInternal.h"
extern "C" void velo_fb_progress_set(uint32_t permille);
#include "QcomUfsPlatform.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "UfsTransportLayout.h"
#include "VeloDsuExtent.h"

#define VELO_DSU_ENABLED 1
static VeloDsu::Disk *gVeloDsu = nullptr;
static VeloDsu::Disk *gVeloDsuTarget = nullptr;
static bool gVeloDsuSeeding = false;

static bool veloDsuTranslate(uint64_t virtLba, uint32_t blocks, uint64_t *physLbaOut, uint32_t *chunkOut)
{
  return gVeloDsu ? gVeloDsu->translate(virtLba, blocks, physLbaOut, chunkOut) : false;
}

extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *)
    __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));

namespace QcomUfsInternal {
UfsRootDiagnostics gDiagnostic = {};
bool gDiagnosticEnabled = false;
volatile uint32_t *gNt01Record = nullptr;
bool gNt01Mount = false;
uint64_t gNt01MountStart = 0;
uint32_t gNt01Stage = 0;
char gDiagnosticText[2500] = {};
char gMediaText[1000] = {};
}  // namespace QcomUfsInternal

static UfsRootDiagnostics &gRootDiagnostic = QcomUfsInternal::gDiagnostic;
static bool &gRootDiagnosticEnabled = QcomUfsInternal::gDiagnosticEnabled;

extern "C" {
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
volatile uint32_t native_ufs_slots = 0;
volatile uint32_t native_ufs_list_mode = 0;
volatile uint32_t native_ufs_irq_mode = 0;
volatile uint64_t native_ufs_irq_sleeps = 0;
volatile uint64_t native_ufs_irqs = 0;
volatile uint64_t native_ufs_store_rd_ops = 0;
volatile uint64_t native_ufs_store_rd_ticks = 0;
volatile uint64_t native_ufs_store_wr_ops = 0;
volatile uint64_t native_ufs_store_wr_ticks = 0;
volatile uint64_t native_ufs_store_sync_ops = 0;
volatile uint64_t native_ufs_store_sync_ticks = 0;
volatile uint64_t native_ufs_store_max_ticks = 0;
}

static uint32_t read32(uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

static void write32(uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
}

static bool qcomUfsWaitSet(uintptr_t base, unsigned offset, uint32_t mask, unsigned loops)
{
  for (unsigned index = 0; index < loops; index++) {
    if ((read32(base, offset) & mask) == mask) return true;
    IODelay(1);
  }
  return false;
}

static uintptr_t mapPhys(uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
  if (!memory) return 0;
  keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release();
  return keep ? static_cast<uintptr_t>(keep->getVirtualAddress()) : 0;
}

static uintptr_t mapPhysRaw(uint64_t phys, uint64_t length, IOMemoryMap **keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
  if (!memory) return 0;
  IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
  memory->release();
  if (keep) *keep = map;
  return map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0;
}

static void publishNt01UfsProbe(volatile uint32_t *page, uint32_t step, const uint32_t *values)
{
  if (!page) return;
  const uint32_t tag = page[0x1f0 / sizeof(uint32_t)];
  volatile uint32_t *record = page + 0xf80 / sizeof(uint32_t);
  record[0] = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  record[1] = tag;
  record[2] = ~tag;
  record[3] = step;
  for (unsigned i = 0; i < 10; ++i) record[4 + i] = values[i];
  __asm__ volatile("dsb sy" ::: "memory");
  record[0] = 0x41355546;
  __asm__ volatile("dsb sy" ::: "memory");
}

namespace {
struct UfsResult {
  uint32_t ocs;
  uint32_t response;
  uint32_t scsi;
  uint32_t sense;
  uint32_t senseLen;
  uint32_t seg;
};

static void be32(uint8_t *at, uint32_t value)
{
  at[0] = value >> 24;
  at[1] = value >> 16;
  at[2] = value >> 8;
  at[3] = value;
}

static uint32_t getBe32(const uint8_t *at)
{
  return (uint32_t(at[0]) << 24) | (uint32_t(at[1]) << 16) | (uint32_t(at[2]) << 8) | at[3];
}
}  // namespace

static void cacheClean(const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile("dc cvac, %0" :: "r"(address) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void cacheCleanInvalidate(const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile("dc civac, %0" :: "r"(address) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void zero32(void *start, size_t length)
{
  volatile uint32_t *word = static_cast<volatile uint32_t *>(start);
  for (size_t index = 0; index < length / 4; index++) {
    word[index] = 0;
  }
}

static void qcomUfsBypassStream(uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                                uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys(QCOM_APPS_SMMU_PHYS, QCOM_APPS_SMMU_SIZE, keep);
  QcomAppsSmmuDiag diag = {};
  const bool ok = smmu && qcom_apps_smmu_bypass_stream(smmu, stream, report, dma, bytes, &diag);
  gRootDiagnostic.smmuId1 = diag.id1;
  gRootDiagnostic.smmuId2 = diag.id2;
  gRootDiagnostic.smmuSlot = diag.slot;
  gRootDiagnostic.smr = diag.smr;
  gRootDiagnostic.s2cr = diag.s2cr;
  gRootDiagnostic.cbar = diag.cbar;
  gRootDiagnostic.sctlr = diag.sctlr;
  gRootDiagnostic.cba2r = diag.cba2r;
  if (!ok) {
    gRootDiagnostic.stage = diag.stage ? diag.stage : "SMMU bypass";
    gRootDiagnostic.result = static_cast<uint32_t>(kIOReturnNotReady);
    QcomUfsInternal::recordDiagnosticFailure(diag.error ? diag.error : "map failed");
    panic("QCOM_UFS smmu: %s slot=%u smr=%x s2cr=%x",
          diag.error ? diag.error : "map failed", diag.slot, diag.smr, diag.s2cr);
  }
}

#include "QcomUfsProbes.inc"

namespace {

struct UfsHost {
  IOMemoryMap *hcMap = nullptr;
  uintptr_t hc = 0;
  IOBufferMemoryDescriptor *dma = nullptr;
  uint8_t *virt = nullptr;
  uint64_t phys = 0;
  uint32_t dmaBytes = 0;
  IOLock *lock = nullptr;
  bool ready = false;
  bool poisoned = false;
  uintptr_t smmu = 0;
  uintptr_t cb = 0;
};
UfsHost gHost = {};

static IOReturn recordTransport(IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t>(result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    gRootDiagnostic.hcs = read32(gHost.hc, 0x30);
    gRootDiagnostic.hce = read32(gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32(gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32(gHost.hc, 0x20);
    gRootDiagnostic.list =
        uint64_t(read32(gHost.hc, 0x50)) | (uint64_t(read32(gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32(gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32(gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32(gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32(gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32(gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32(gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32(gHost.cb, 0x68);
      gRootDiagnostic.far =
          uint64_t(read32(gHost.cb, 0x60)) | (uint64_t(read32(gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivac(const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile("dc civac, %0" :: "r"(address) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void cacheInvalidate(const void *start, size_t length)
{
  __asm__ volatile("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t>(start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile("dc ivac, %0" :: "r"(address) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void hostWrite(unsigned offset, uint32_t value)
{
  __asm__ volatile("dsb sy" ::: "memory");
  write32(gHost.hc, offset, value);
  __asm__ volatile("dsb sy" ::: "memory");
}

#include "UfsQueue.h"

static uint32_t hostCompletionCount(unsigned slot);
static bool hostInterruptMode(void);
static void hostWaitCompletion(unsigned slot, uint32_t seen, uint64_t started);
static void hostWaitDone(uint64_t started);
static uint64_t hostDmaAddress(const void *va);

static volatile uint32_t gReadErrLogs = 0;
static void hostLogReadError(unsigned slotIdx, uint32_t entry, uint8_t lun, uint64_t lba, uint32_t blocks,
                             unsigned prds, uint64_t pa0, IOReturn rc, uint32_t ocs, uint32_t scsi, uint32_t sense)
{
  const uint32_t n = __atomic_add_fetch(&gReadErrLogs, 1U, __ATOMIC_RELAXED);
  if (n > 16U) return;
  const uint32_t isReg = gHost.hc ? read32(gHost.hc, 0x20) : 0U;
  const uint32_t ahit = gHost.hc ? read32(gHost.hc, 0x18) : 0U;
  const uint32_t u0 = gHost.hc ? read32(gHost.hc, 0x38) : 0U;
  const uint32_t u1 = gHost.hc ? read32(gHost.hc, 0x3c) : 0U;
  const uint32_t u2 = gHost.hc ? read32(gHost.hc, 0x40) : 0U;
  const uint32_t u3 = gHost.hc ? read32(gHost.hc, 0x44) : 0U;
  const uint32_t u4 = gHost.hc ? read32(gHost.hc, 0x48) : 0U;
  IOLog("NT01_UFS_ERR #%u slot=%u entry=%u lun=%u lba=%llu blks=%u prds=%u pa0=0x%llx rc=0x%x ocs=0x%x scsi=0x%x sense=0x%x is=0x%x ahit=0x%x uec=%x/%x/%x/%x/%x poison=%u\n",
        n, slotIdx, entry, lun, static_cast<unsigned long long>(lba), blocks, prds,
        static_cast<unsigned long long>(pa0), static_cast<uint32_t>(rc), ocs, scsi, sense,
        isReg, ahit, u0, u1, u2, u3, u4, gHost.poisoned ? 1U : 0U);
}
#define NT01_UFS_LOG_ERR hostLogReadError
#include "UfsCommands.h"

static volatile uint32_t gIrqCount = 0;
static bool gIrqMode = false;
static uint64_t gSpinTicks = 0;
static uint32_t gSpinTicksUs = ~0U;
static uint32_t gWaitMode = kUfsWaitSpin;
static volatile uint64_t gWaitPauses = 0, gWaitPauseTicks = 0, gIrqWakes = 0, gIrqWakeTicks = 0,
                         gIrqWakeMaxTicks = 0, gIrqTimeouts = 0;
static volatile uint64_t gWaitYields = 0, gWaitRange[kUfsWaitRanges] = {};
struct alignas(64) UfsSlotSpin {
  volatile uint64_t pauses, ticks;
};
static UfsSlotSpin gSlotSpin[kSlots] = {};
static volatile uint64_t gSlotDoneAt[kSlots] = {};

static uint32_t hostCompletionCount(unsigned slot)
{
  return __atomic_load_n(&gSlotGen[slot], __ATOMIC_ACQUIRE);
}

static bool hostInterruptMode(void)
{
  return gIrqMode && !gHostPanic;
}

static void hostWaitCompletion(unsigned slot, uint32_t seen, uint64_t started)
{
  const uint32_t spinUs = *static_cast<volatile uint32_t *>(&gSpinUs);
  if (spinUs != gSpinTicksUs) {
    nanoseconds_to_absolutetime(uint64_t(spinUs) * 1000, &gSpinTicks);
    gSpinTicksUs = spinUs;
  }
  const uint64_t now = mach_absolute_time();
  const bool canBlock = preemption_enabled();
  const bool preemptPending = canBlock && (*ast_pending() & AST_PREEMPTION) != 0;
  const UfsWaitStep step =
      ufsWaitStep(gWaitMode, hostInterruptMode(), canBlock, preemptPending, now - started, gSpinTicks);
  if (step == UfsWaitStep::Spin) {
    __builtin_arm_wfe();
    UfsSlotSpin &spin = gSlotSpin[slot];
    spin.pauses = spin.pauses + 1;
    spin.ticks = spin.ticks + (mach_absolute_time() - now);
    return;
  }
  if (step == UfsWaitStep::Pause) {
    IODelay(2);
    __atomic_fetch_add(&gWaitPauses, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gWaitPauseTicks, mach_absolute_time() - now, __ATOMIC_RELAXED);
    return;
  }
  if (preemptPending && gWaitMode == kUfsWaitSpin && now - started < gSpinTicks) {
    __atomic_fetch_add(&gWaitYields, 1, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&gSlotDoneAt[slot], 0, __ATOMIC_RELAXED);
  // 5 ms guard avoids spurious wake timeouts on normal 1–2 ms UFS flash page reads.
  assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gSlotGen[slot])),
                      THREAD_UNINT, 5000, NSEC_PER_USEC);
  if (hostCompletionCount(slot) != seen) {
    clear_wait(current_thread(), THREAD_AWAKENED);
    return;
  }
  __atomic_fetch_add(&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
  thread_block(THREAD_CONTINUE_NULL);
  if (hostCompletionCount(slot) == seen) {
    __atomic_fetch_add(&gIrqTimeouts, 1, __ATOMIC_RELAXED);
    return;
  }
  const uint64_t done = __atomic_load_n(&gSlotDoneAt[slot], __ATOMIC_RELAXED),
                 woke = mach_absolute_time();
  if (!done) return;
  const uint64_t late = woke > done ? woke - done : 0;
  __atomic_fetch_add(&gIrqWakes, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&gIrqWakeTicks, late, __ATOMIC_RELAXED);
  uint64_t longest = __atomic_load_n(&gIrqWakeMaxTicks, __ATOMIC_RELAXED);
  while (late > longest &&
         !__atomic_compare_exchange_n(&gIrqWakeMaxTicks, &longest, late, false, __ATOMIC_RELAXED,
                                      __ATOMIC_RELAXED)) {
  }
}

static void hostWaitDone(uint64_t started)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
  __atomic_fetch_add(&gWaitRange[ufsWaitRange(ns / 1000)], 1, __ATOMIC_RELAXED);
}

static void hostInterrupt(void *)
{
  if (read32(gHost.hc, 0x20) & 1U) {
    write32(gHost.hc, 0x20, 1);
    __asm__ volatile("dsb sy" ::: "memory");
  }
  __atomic_add_fetch(&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add(&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  uint32_t done = __atomic_load_n(&gOutstanding, __ATOMIC_ACQUIRE) & ~read32(gHost.hc, 0x58);
  const uint64_t now = done ? mach_absolute_time() : 0;
  while (done) {
    const unsigned entry = static_cast<unsigned>(__builtin_ctz(done));
    done &= done - 1;
    const int slot = gEntrySlot[entry];
    if (slot < 0) continue;
    uint64_t clear = 0;
    __atomic_compare_exchange_n(&gSlotDoneAt[slot], &clear, now, false, __ATOMIC_RELAXED,
                                 __ATOMIC_RELAXED);
    __atomic_add_fetch(&gSlotGen[slot], 1, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gSlotGen[slot])));
  }
}

static uint64_t gDmaLimit = 0;
static bool gHostWide = false;
static unsigned gHostEntries = 0;
static unsigned gHostRegionSlots = 0;
static uint32_t gUfsBank = 0;
static bool gTransportUpgraded = false;

static uint64_t hostDmaAddress(const void *va)
{
  const uint64_t address = ml_vtophys(reinterpret_cast<vm_offset_t>(va));
  return address && address < gDmaLimit && gDmaLimit - address >= 4096 ? address : 0;
}

static void hostEnableInterrupt(void)
{
  if (gIrqMode || !&armcpu_spi_attach || !&armcpu_spi_mask) return;
  uint32_t mode = kUfsWaitSpin, spinUs = 0;
  if (PE_parse_boot_argn("native-ufs-wait", &mode, sizeof(mode)) && mode <= kUfsWaitSleep) gWaitMode = mode;
  if (PE_parse_boot_argn("native-ufs-spin-us", &spinUs, sizeof(spinUs))) gSpinUs = spinUs;
  QcomUfsInternal::nt01Stage11Mark(0x1114u);
  const IOReturn rc = armcpu_spi_attach(kQcomUfsIrq, false, hostInterrupt, nullptr, nullptr, nullptr);
  if (rc != kIOReturnSuccess) {
    IOLog("NT01_UFS_IRQ attach_err=0x%x\n", rc);
    return;
  }
  const uint32_t isBefore = read32(gHost.hc, 0x20);
  QcomUfsInternal::nt01Stage11Mark(0x1115u, isBefore);
  if (isBefore & 1U) hostWrite(0x20, 1U);
  __atomic_store_n(&gIrqMode, true, __ATOMIC_RELEASE);
  native_ufs_irq_mode = 1;
  __asm__ volatile("dsb sy" ::: "memory");
  hostWrite(0x24, 1);
  QcomUfsInternal::nt01Stage11Mark(0x1116u);
  if (armcpu_spi_mask(kQcomUfsIrq, false) != kIOReturnSuccess) {
    hostWrite(0x24, 0);
    __atomic_store_n(&gIrqMode, false, __ATOMIC_RELEASE);
    native_ufs_irq_mode = 0;
    return;
  }
  IOLog("NT01_UFS_IRQ ok=1 wait=%u spin=%u\n", gWaitMode, gSpinUs);
}

static IOMemoryMap *gListMap = nullptr;
static IOBufferMemoryDescriptor *gListDma = nullptr, *gRegionB = nullptr;

static IOBufferMemoryDescriptor *hostContiguous(uint32_t bytes, IOOptionBits cache, bool wide,
                                                uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
          static_cast<IOOptionBits>(kIOMemoryMapperNone) | cache,
      bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *>(dma->getBytesNoCopy());
  *phys = dma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes ||
      !qcom_apps_smmu_host_reachable(gHost.smmu, *phys, bytes, wide)) {
    dma->release();
    return nullptr;
  }
  bzero(*virt, bytes);
  cacheCivac(*virt, bytes);
  return dma;
}

static void hostSlotsUpgrade(unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *cached = nullptr;
  uint64_t listPhys = 0;
  IOBufferMemoryDescriptor *list = hostContiguous(4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);
  QcomUfsInternal::nt01Stage11Mark(0x1106u, listPhys);
  if (!list) return;
  IOMemoryMap *map = list->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
  uint8_t *listVirt = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
  QcomUfsInternal::nt01Stage11Mark(0x1107u, listPhys);
  if (!listVirt) {
    if (map) map->release();
    list->release();
    return;
  }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  gListDma = list;
  gListMap = map;
  gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s) {
    hostSlotGeometry(s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset(s),
                     gHost.phys + ufsSlotUcdOffset(s), gHost.virt + ufsSlotDataOffset(s),
                     gHost.phys + ufsSlotDataOffset(s));
  }
  gListUncached = true;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr;
  uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots &&
      (gRegionB = hostContiguous(kRegionBBytes, 0, wide, &b, &bPhys))) {
    QcomUfsInternal::nt01Stage11Mark(0x1108u, bPhys);
    for (unsigned k = 0; k < kRegionSlots; ++k) {
      hostSlotGeometry(kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k,
                       b + k * kUcdStride, bPhys + k * kUcdStride,
                       b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    }
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  QcomUfsInternal::nt01Stage11Mark(0x1109u, total);
  hostSlotsInit(total, gHost.lock);
  native_ufs_slots = gSlotCount;
}

static bool hostBringUp(const char **why, bool observationOnly = false)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) return true;
  gRootDiagnostic.stage = "controller map";
  gHost.hc = mapPhysRaw(UFS_HC_BASE, UFS_HC_SIZE, &gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32(gHost.hc, 0x00);
    gRootDiagnostic.version = read32(gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32(gHost.hc, 0x30);
    gRootDiagnostic.hce = read32(gHost.hc, 0x34);
  }
  gRootDiagnostic.stage = "DMA allocation";
  const bool wide = (read32(gHost.hc, 0) & 0x01000000U) != 0;
  const unsigned entries = (read32(gHost.hc, 0) & 0x1fU) + 1;
  const unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc();
  const uint32_t sizes[3] = {uint32_t(kDmaBytes), uint32_t(kDmaBytesEightSlots), uint32_t(kDmaBytesOneSlot)};
  const unsigned counts[3] = {kRegionSlots, 8, 1};
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
        bytes, 4096);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *>(dma->getBytesNoCopy());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release();
      continue;
    }
    gHost.dma = dma;
    gHost.virt = virt;
    gHost.phys = phys;
    gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots =
      gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  gHostWide = wide;
  gHostEntries = entries;
  gHostRegionSlots = regionSlots;
  hostSlotGeometryRegionA(regionSlots);
  hostSlotsInit(regionSlots, gHost.lock);
  native_ufs_slots = gSlotCount;
  bzero(gHost.virt, gHost.dmaBytes);
  cacheCivac(gHost.virt, gHost.dmaBytes);
  gRootDiagnostic.stage = "SMMU and request list";
  if (observationOnly) {
    QcomUfsInternal::nt01Progress(2);
    gHost.smmu = qcom_apps_smmu_map();
    if (!qcom_apps_smmu_verify_stream_firmware(gHost.smmu, kQcomUfsStreamId, wide, gHost.phys, gHost.dmaBytes,
                                               QcomUfsInternal::gNt01Record, &gHost.cb, nullptr, why)) {
      return false;
    }
    gUfsBank = 0;
    gZeroCopy = false;
    gDmaLimit = 0;
    QcomUfsInternal::nt01Progress(3);
  }
  if (!hostStopQueue(why)) return false;
  if (!observationOnly) {
    gHost.smmu = qcom_apps_smmu_map();
    uint32_t report[3] = {0, 0, 0};
    QcomAppsSmmuDiag diag = {};
    if (!gHost.smmu ||
        !qcom_apps_smmu_bypass_stream(gHost.smmu, kQcomUfsStreamId, report, gHost.phys, gHost.dmaBytes, &diag)) {
      gRootDiagnostic.smmuId1 = diag.id1;
      gRootDiagnostic.smmuId2 = diag.id2;
      gRootDiagnostic.smmuSlot = diag.slot;
      gRootDiagnostic.smr = diag.smr;
      gRootDiagnostic.s2cr = diag.s2cr;
      gRootDiagnostic.cbar = diag.cbar;
      gRootDiagnostic.sctlr = diag.sctlr;
      gRootDiagnostic.cba2r = diag.cba2r;
      gRootDiagnostic.stage = diag.stage ? diag.stage : "SMMU bypass";
      gRootDiagnostic.result = static_cast<uint32_t>(kIOReturnNotReady);
      QcomUfsInternal::recordDiagnosticFailure(diag.error ? diag.error : "SMMU map failed");
      panic("QCOM_UFS smmu: %s slot=%u smr=%x s2cr=%x",
            diag.error ? diag.error : "map failed", diag.slot, diag.smr, diag.s2cr);
    }
    gUfsBank = report[0] >> 16;
    const uint32_t idr1 = read32(gHost.smmu, 0x24);
    gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + gUfsBank) * 4096;
    if (gRootDiagnosticEnabled) {
      gRootDiagnostic.gfsrBefore = diag.gfsr;
      gRootDiagnostic.fsrBefore = diag.fsr;
      gRootDiagnostic.smmuId2 = diag.id2;
      gRootDiagnostic.cba2r = diag.cba2r;
    }
    qcom_apps_smmu_setup_extra(gHost.smmu, gUfsBank);
    gDmaLimit = qcom_apps_smmu_dma_limit(gHost.smmu, wide);
    hostSlotsUpgrade(regionSlots, entries, wide);
    gTransportUpgraded = true;
  } else {
    QcomUfsInternal::nt01Progress(4);
  }
  qcom_apps_smmu_setup_dpu(gHost.smmu);
  if (!hostStartQueue(why)) return false;
  gRootDiagnostic.stage = "NOP OUT";
  if (observationOnly) QcomUfsInternal::nt01Progress(5);
  if (hostNop() != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  gRootDiagnostic.stage = "power mode query";
  if (hostQueryRead(0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if (observationOnly) {
    QcomUfsInternal::gNt01Record[17] = 1;
    QcomUfsInternal::gNt01Record[18] = power;
    QcomUfsInternal::nt01Progress(5);
  }
  if ((power & 0xff) != 0x11) {
    if (observationOnly) {
      switch (power & 255) {
        case 0x00: case 0x10: case 0x20: case 0x22: case 0x30: case 0x33: break;
        default: *why = "unknown UFS power mode"; return false;
      }
      QcomUfsInternal::gNt01Record[17] |= 2;
      QcomUfsInternal::nt01Progress(5);
    }
    gRootDiagnostic.stage = "device wake";
    uint8_t ssu[6] = {0x1b, 0, 0, 0, 0x10, 0};
    uint32_t scsi = 0;
    const IOReturn wakeStatus = hostScsi(0xd0, ssu, 6, false, 0, 500000, &scsi);
    if (observationOnly) {
      QcomUfsInternal::gNt01Record[20] = static_cast<uint32_t>(wakeStatus);
      QcomUfsInternal::gNt01Record[21] = scsi;
      QcomUfsInternal::gNt01Record[22] = gRootDiagnostic.sense;
      QcomUfsInternal::nt01Progress(5);
    }
    if (wakeStatus != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    if (observationOnly) {
      QcomUfsInternal::gNt01Record[17] |= 4;
      QcomUfsInternal::nt01Progress(5);
    }
    IOSleep(50);
    if (observationOnly) {
      uint32_t after = 0;
      if (hostQueryRead(0x03, 0x02, &after) != kIOReturnSuccess) {
        *why = "wake power readback";
        return false;
      }
      QcomUfsInternal::gNt01Record[19] = after;
      QcomUfsInternal::gNt01Record[17] |= 8;
      QcomUfsInternal::nt01Progress(5);
    }
  }
  gRootDiagnostic.stage = "LUN ready";
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = {0, 0, 0, 0, 0, 0};
    uint32_t scsi = 0;
    const IOReturn lunStatus = hostScsi(0, tur, 6, false, 0, 200000, &scsi);
    if (observationOnly) {
      QcomUfsInternal::gNt01Record[29] = static_cast<uint32_t>(lunStatus);
      QcomUfsInternal::gNt01Record[30] = scsi;
      QcomUfsInternal::gNt01Record[31] = gRootDiagnostic.sense;
      if (lunStatus == kIOReturnSuccess) QcomUfsInternal::gNt01Record[17] |= 16;
      QcomUfsInternal::nt01Progress(5);
    }
    if (lunStatus == kIOReturnSuccess) {
      gHost.ready = true;
      if (!observationOnly) hostEnableInterrupt();
      velo_fb_progress_set(480U);
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep(10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}

#define NT01_STAGE11_MARK(sub, detail) QcomUfsInternal::nt01Stage11Mark((sub), (detail))
#include "RootLayout.h"

// Persistent store & diagnostic log geometry and helpers
struct StoreGeometry {
  bool valid = false;
  uint64_t first = 0, last = 0, imageBytes = 0, entriesLba = 0;
  uint32_t headerCrc = 0, entriesCrc = 0, entryCount = 0;
};
StoreGeometry gStoreGeometry;
uint64_t gStoreRegionFirst = 0, gStoreRegionBlocks = 0;
constexpr uint64_t kLogReserveBlocks = 8192;
constexpr uint64_t kExportBlocks = 65536;
uint64_t gLogRegionFirst = 0, gLogRegionBlocks = 0;
constexpr uint32_t kDefaultReserveMiB = 1024;

static uint64_t reserveBlocks(void)
{
  static int64_t cached = -1;
  if (cached < 0) {
    uint32_t mib = kDefaultReserveMiB;
    if (!PE_parse_boot_argn("log-reserve", &mib, sizeof(mib)) || mib > 16384) mib = kDefaultReserveMiB;
    cached = static_cast<int64_t>(mib) * 256;
  }
  return static_cast<uint64_t>(cached);
}

static unsigned storeMode(void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 2;
    if (!PE_parse_boot_argn("data-persist", &value, sizeof(value)) || value != 2) value = 2;
    cached = static_cast<int>(value);
  }
  return static_cast<unsigned>(cached);
}

static unsigned logMode(void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn("log", &value, sizeof(value)) || value > 1) value = 0;
    cached = static_cast<int>(value);
  }
  return static_cast<unsigned>(cached);
}

static volatile uint32_t gStoreMaxKind = 0, gStoreMaxBlocks = 0;
static void storeAccount(volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0, char kind, uint32_t blocks)
{
  const uint64_t spent = mach_absolute_time() - t0;
  __atomic_fetch_add(ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = native_ufs_store_max_ticks;
  while (spent > seen) {
    if (!__atomic_compare_exchange_n(&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED,
                                     __ATOMIC_RELAXED))
      continue;
    __atomic_store_n(&gStoreMaxKind, static_cast<uint32_t>(kind), __ATOMIC_RELAXED);
    __atomic_store_n(&gStoreMaxBlocks, blocks, __ATOMIC_RELAXED);
    break;
  }
}

static int storeWrite(uint64_t rel, uint32_t blocks, const void *src, bool fua)
{
  if (storeMode() != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel)
    return 0;
  const uint64_t t0 = mach_absolute_time();
  const uint32_t asked = blocks;
  int ok = 1;
  while (blocks) {
    const uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t>(kXferMax / 4096) : blocks;
    if (hostWrite4k(0, gStoreRegionFirst + rel, chunk, src, fua) != kIOReturnSuccess) {
      ok = 0;
      break;
    }
    src = static_cast<const uint8_t *>(src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount(&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0, 'w', asked);
  return ok;
}

RootWindow gRootObjects[4] = {};
uint32_t gRootObjectCount = 0;
uint64_t gRootObjectBase = 0;

struct DirectDmaSelfTest {
  uint32_t kmemOk = 0;
  uint32_t metaOk = 0;
  uint64_t kmemPa = 0;
  uint64_t metaPa = 0;
  uint64_t metaSeg = 0;
};

static DirectDmaSelfTest hostSelfTestDirectDma()
{
  DirectDmaSelfTest res = {};
  constexpr uint32_t kTestBlocks = 16;
  constexpr size_t kTestBytes = kTestBlocks * 4096;
  auto checkDmaPages = [](const void *va, size_t bytes, uint64_t *badPaOut) -> bool {
    for (size_t off = 0; off < bytes; off += 4096) {
      const uint64_t pa = hostDmaAddress(static_cast<const uint8_t *>(va) + off);
      if (!pa) {
        if (badPaOut) *badPaOut = ml_vtophys(reinterpret_cast<vm_offset_t>(static_cast<const uint8_t *>(va) + off));
        return false;
      }
    }
    return true;
  };
  vm_offset_t refAddr = 0, gotAddr = 0;
  if (kmem_alloc(kernel_map, &refAddr, kTestBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                 VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS &&
      kmem_alloc(kernel_map, &gotAddr, kTestBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                 VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
    uint8_t *ref = reinterpret_cast<uint8_t *>(refAddr);
    uint8_t *got = reinterpret_cast<uint8_t *>(gotAddr);
    memset(ref, 0x11, kTestBytes);
    memset(got, 0x22, kTestBytes);
    res.kmemPa = ml_vtophys(gotAddr);
    QcomUfsInternal::nt01Stage11Mark(0x110cu, res.kmemPa);
    uint64_t badKmemPa = 0;
    const bool kmemInLimit = checkDmaPages(got, kTestBytes, &badKmemPa);
    if (!kmemInLimit) {
      res.kmemPa = badKmemPa;
      IOLog("QcomUfs: zctest kmem page out of gDmaLimit=0x%llx pa=0x%llx\n",
            static_cast<unsigned long long>(gDmaLimit), static_cast<unsigned long long>(badKmemPa));
    }
    const bool prev = gZeroCopy;
    QcomUfsInternal::nt01Stage11Mark(0x110du, res.kmemPa);
    const IOReturn rc1 = hostRead4k(0, 1, kTestBlocks, ref, false);
    IOReturn rc2 = kIOReturnBadArgument;
    if (kmemInLimit) {
      QcomUfsInternal::nt01Stage11Mark(0x110eu, res.kmemPa);
      gZeroCopy = true;
      rc2 = hostRead4k(0, 1, kTestBlocks, got, true);
      gZeroCopy = prev;
    }
    if (kmemInLimit && rc1 == kIOReturnSuccess && rc2 == kIOReturnSuccess && memcmp(ref, got, kTestBytes) == 0) {
      res.kmemOk = 1;
    }
    constexpr uint32_t kMetaBlocks = 4;
    constexpr size_t kMetaBytes = kMetaBlocks * 4096;
    IOBufferMemoryDescriptor *meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kMetaBytes, 0xfffffffffffff000ULL);
    if (meta) {
      if (meta->prepare() == kIOReturnSuccess) {
        uint8_t *metaVa = static_cast<uint8_t *>(meta->getBytesNoCopy());
        res.metaSeg = meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        QcomUfsInternal::nt01Stage11Mark(0x110fu, res.metaSeg);
        if (metaVa) {
          res.metaPa = ml_vtophys(reinterpret_cast<vm_offset_t>(metaVa));
          uint64_t badMetaPa = 0;
          const bool metaInLimit = checkDmaPages(metaVa, kMetaBytes, &badMetaPa);
          if (!metaInLimit) {
            res.metaPa = badMetaPa;
            IOLog("QcomUfs: zctest meta page out of gDmaLimit=0x%llx pa=0x%llx\n",
                  static_cast<unsigned long long>(gDmaLimit), static_cast<unsigned long long>(badMetaPa));
          } else {
            memset(metaVa, 0x33, kMetaBytes);
            QcomUfsInternal::nt01Stage11Mark(0x1110u, res.metaPa);
            const bool prev2 = gZeroCopy;
            gZeroCopy = true;
            const IOReturn rc3 = hostRead4k(0, 1, kMetaBlocks, metaVa, true);
            gZeroCopy = prev2;
            if (rc1 == kIOReturnSuccess && rc3 == kIOReturnSuccess && memcmp(ref, metaVa, kMetaBytes) == 0) {
              res.metaOk = 1;
            }
          }
        }
        meta->complete();
      }
      meta->release();
    }
  }
  QcomUfsInternal::nt01Stage11Mark(0x1111u, res.kmemPa);
  if (gotAddr) kmem_free(kernel_map, gotAddr, kTestBytes);
  if (refAddr) kmem_free(kernel_map, refAddr, kTestBytes);
  return res;
}

}  // namespace

namespace QcomUfsInternal {

void nt01Progress(uint32_t stage, const char *why)
{
  gNt01Stage = stage;
  if (!gNt01Record) return;
  gNt01Record[0] = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  gNt01Record[3] = stage;
  uint32_t hash = 0;
  if (why) {
    hash = 2166136261U;
    while (*why) hash = (hash ^ static_cast<uint8_t>(*why++)) * 16777619U;
  }
  gNt01Record[4] = hash;
  __asm__ volatile("dsb sy" ::: "memory");
  gNt01Record[0] = 0x41354750;
  __asm__ volatile("dsb sy" ::: "memory");
}

void nt01Stage11Mark(uint32_t sub, uint64_t detail)
{
  if (!gNt01Mount || !gNt01Record || gNt01Stage != 11) return;
  gNt01Record[29] = sub;
  gNt01Record[30] = static_cast<uint32_t>(detail);
  gNt01Record[31] = static_cast<uint32_t>(detail >> 32);
  __asm__ volatile("dsb sy" ::: "memory");
}

void recordDiagnosticFailure(const char *reason)
{
  native_ufs_root_failure = reason;
  if (!gDiagnosticEnabled) return;
  gDiagnostic.published = native_ufs_blocks_published;
  gDiagnostic.reads = native_ufs_block_reads;
  gDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics(gDiagnosticText, sizeof(gDiagnosticText), gDiagnostic, reason);
  gDiagnosticText[sizeof(gDiagnosticText) - 1] = 0;
}

bool bringUp(const char **why, bool observationOnly)
{
  return hostBringUp(why, observationOnly);
}

bool upgradeTransport(const char **why)
{
  if (!gHost.ready || gHost.poisoned) {
    *why = "transport not ready for upgrade";
    return false;
  }
  if (gTransportUpgraded) return true;
  gTransportUpgraded = true;

  uint32_t noUpgrade = 0, noDirect = 0, noSlots = 0, selfTestLoops = 1;
  PE_parse_boot_argn("qcom-ufs-no-upgrade", &noUpgrade, sizeof(noUpgrade));
  PE_parse_boot_argn("qcom-ufs-no-direct", &noDirect, sizeof(noDirect));
  PE_parse_boot_argn("qcom-ufs-no-slots", &noSlots, sizeof(noSlots));
  PE_parse_boot_argn("qcom-ufs-selftest-loops", &selfTestLoops, sizeof(selfTestLoops));
  if (selfTestLoops < 1) selfTestLoops = 1;
  if (selfTestLoops > 200) selfTestLoops = 200;
  if (noUpgrade) return true;

  if (!gHost.smmu) gHost.smmu = qcom_apps_smmu_map();
  QcomUfsInternal::nt01Stage11Mark(0x1103u);
  if (!hostStopQueue(why)) return false;

  if (!noDirect && gHost.smmu) {
    gDmaLimit = qcom_apps_smmu_dma_limit(gHost.smmu, gHostWide);
  }
  QcomUfsInternal::nt01Stage11Mark(0x1104u, gDmaLimit);
  if (!noSlots) {
    QcomUfsInternal::nt01Stage11Mark(0x1105u);
    hostSlotsUpgrade(gHostRegionSlots, gHostEntries, gHostWide);
  }
  QcomUfsInternal::nt01Stage11Mark(0x110au, gUtrlPhys ? gUtrlPhys : gHost.phys);
  if (!hostStartQueue(why)) return false;

  DirectDmaSelfTest zcTest = {};
  if (!noDirect && gDmaLimit != 0) {
    if (selfTestLoops > 1) {
      uint32_t okLoops = 0;
      for (uint32_t loop = 0; loop < selfTestLoops; ++loop) {
        if (loop > 0) {
          QcomUfsInternal::nt01Stage11Mark(0x1103u, loop);
          if (!hostStopQueue(why)) return false;
          QcomUfsInternal::nt01Stage11Mark(0x110au, loop);
          if (!hostStartQueue(why)) return false;
        }
        QcomUfsInternal::nt01Stage11Mark(0x110bu, loop);
        zcTest = hostSelfTestDirectDma();
        if (zcTest.kmemOk != 0 && zcTest.metaOk != 0) ++okLoops;
      }
      IOLog("QcomUfs: selftest_stress loops=%u ok=%u/%u\n", selfTestLoops, okLoops, selfTestLoops);
    } else {
      QcomUfsInternal::nt01Stage11Mark(0x110bu);
      zcTest = hostSelfTestDirectDma();
    }
  }
  gZeroCopy = (!noDirect && gDmaLimit != 0 && zcTest.kmemOk != 0);
  if (gHost.smmu) {
    QcomUfsInternal::nt01Stage11Mark(0x1112u);
    qcom_apps_smmu_setup_extra(gHost.smmu, gUfsBank);
  }
  IOLog("QcomUfs: upgraded list=%u slots=%u zc=%u limit=0x%llx zctest=k:%u/m:%u(pa=0x%llx/0x%llx,seg=0x%llx) ahit=0x%x is=0x%x list_pa=0x%llx regA=0x%llx regB=0x%llx\n",
        native_ufs_list_mode, native_ufs_slots, gZeroCopy ? 1U : 0U,
        static_cast<unsigned long long>(gDmaLimit), zcTest.kmemOk, zcTest.metaOk,
        static_cast<unsigned long long>(zcTest.kmemPa),
        static_cast<unsigned long long>(zcTest.metaPa),
        static_cast<unsigned long long>(zcTest.metaSeg),
        gHost.hc ? read32(gHost.hc, 0x18) : 0U,
        gHost.hc ? read32(gHost.hc, 0x20) : 0U,
        static_cast<unsigned long long>(gUtrlPhys),
        static_cast<unsigned long long>(gHost.phys),
        static_cast<unsigned long long>(gSlotCount > kRegionSlots ? gSlotGeom[kRegionSlots].ucdPhys : 0ULL));
  return true;
}

void enableInterrupt(void)
{
  hostEnableInterrupt();
}

void probeAction(unsigned probe)
{
  if (probe == 2) qcomUfsInspect();
  else if (probe == 8) qcomUfsInspectContextBanks();
  else if (probe == 7) qcomUfsInspectSmmu();
  else if (probe == 6) qcomUfsDumpFirmwareList();
  else if ((probe >= 3 && probe <= 5) || probe == 9) qcomUfsAdoptAndRead(probe);
}

IOReturn read4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  return hostRead4k(lun, lba, blocks, dst);
}

IOReturn write4k(uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua)
{
  return hostWrite4k(lun, lba, blocks, src, fua);
}

IOReturn scsiReadOnly(uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost,
                      uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus)
{
  return hostScsi(lun, cdb, cdbLength, toHost, dataBytes, timeoutUs, scsiStatus);
}

bool isReady(void) { return gHost.ready; }
bool isPoisoned(void) { return gHost.poisoned; }
const uint8_t *slot0Data(void) { return gHost.virt + kDataOffset; }
uint32_t readBe32(const uint8_t *at) { return getBe32(at); }
uint64_t dmaPhys(void) { return gHost.phys; }
uint32_t dmaSize(void) { return gHost.dmaBytes; }

static uint32_t gVeloDsuBase4k = 0U;
static uint32_t gVeloDsuEnd4k  = 0U;

struct VeloSeedCheckpoint {
  uint64_t magic;       // 0x324445534F4C4556ULL "VELOSED2"
  uint64_t srcFirst;
  uint64_t imgBlocks;
  uint64_t doneBlocks;
  uint64_t dsuBlocks;
  uint8_t  pad[4096 - 40];
};
static_assert(sizeof(VeloSeedCheckpoint) == 4096, "checkpoint size");

static inline uint32_t seedLe32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static inline uint64_t seedLe64(const uint8_t *p) {
  return uint64_t(seedLe32(p)) | (uint64_t(seedLe32(p + 4)) << 32);
}
static inline void seedPut32(uint8_t *p, uint32_t v) {
  p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
static inline void seedPut64(uint8_t *p, uint64_t v) {
  seedPut32(p, uint32_t(v)); seedPut32(p + 4, uint32_t(v >> 32));
}

// Fast 8-slot 1MiB zero-copy pipelined copy from srcLayout -> 64GiB DSU.
// Compacts out any leading gap (> 1 MiB) and writes a clean VELOROOT v2 header on completion.
static bool veloDsuRunSeed(const RootLayout *srcLayout, uint64_t startTicks)
{
  const uint64_t effEnd = (QcomUfsInternal::gVeloDsuEnd4k > 0U && static_cast<uint64_t>(QcomUfsInternal::gVeloDsuEnd4k) <= gVeloDsu->totalBlocks4k)
                          ? static_cast<uint64_t>(QcomUfsInternal::gVeloDsuEnd4k)
                          : gVeloDsu->totalBlocks4k;

  uint8_t *srcHdr = static_cast<uint8_t *>(IOMalloc(4096));
  uint8_t *dstHdr = static_cast<uint8_t *>(IOMalloc(4096));
  if (!srcHdr || !dstHdr) {
    if (srcHdr) IOFree(srcHdr, 4096);
    if (dstHdr) IOFree(dstHdr, 4096);
    return false;
  }
  if (hostRead4k(0, srcLayout->userdataFirst, 1, srcHdr) != kIOReturnSuccess) {
    IOFree(srcHdr, 4096);
    IOFree(dstHdr, 4096);
    return false;
  }
  const uint32_t sMagic0 = seedLe32(srcHdr), sMagic1 = seedLe32(srcHdr + 4);
  const uint32_t sVer = seedLe32(srcHdr + 8), sCount = seedLe32(srcHdr + 12);
  if ((sMagic0 != 0x4f4c4556U && sMagic0 != 0x474e4853U) || sMagic1 != 0x544f4f52U ||
      sVer != 2U || sCount == 0U || sCount > 8U) {
    IOLog("VELO_DSU_SEED: unsupported source root header (m=0x%x/0x%x v=%u n=%u)\n", sMagic0, sMagic1, sVer, sCount);
    IOFree(srcHdr, 4096);
    IOFree(dstHdr, 4096);
    return false;
  }

  struct SeedCopyRun { uint64_t src4k; uint64_t dst4k; uint64_t blks; uint64_t cumEnd; };
  SeedCopyRun runs[8] = {};
  bzero(dstHdr, 4096);
  memcpy(dstHdr, "VELOROOT", 8);
  seedPut32(dstHdr + 8, 2U);
  seedPut32(dstHdr + 12, sCount);

  uint64_t dstCursor = 1048576ULL; // Compact start at 1 MiB (eliminating 32 GiB legacy gap)
  uint64_t totalCopyBlocks = 0;
  for (uint32_t i = 0; i < sCount; ++i) {
    const uint8_t *se = srcHdr + 24 + 128 * i;
    uint8_t *de = dstHdr + 24 + 128 * i;
    const uint64_t sOff = seedLe64(se + 32);
    const uint64_t sz   = seedLe64(se + 40);
    const uint32_t bs   = seedLe32(se + 48);
    const uint32_t fl   = seedLe32(se + 52);
    if ((sOff & 4095ULL) || sz == 0ULL) {
      IOFree(srcHdr, 4096);
      IOFree(dstHdr, 4096);
      return false;
    }
    memcpy(de, se, 128);
    seedPut64(de + 32, dstCursor);
    seedPut64(de + 40, sz);
    seedPut32(de + 48, bs);
    seedPut32(de + 52, fl);
    const uint64_t blks = (sz + 4095ULL) >> 12;
    runs[i].src4k = sOff >> 12;
    runs[i].dst4k = dstCursor >> 12;
    runs[i].blks  = blks;
    totalCopyBlocks += blks;
    runs[i].cumEnd = totalCopyBlocks;
    dstCursor = (dstCursor + sz + 0xFFFFFULL) & ~0xFFFFFULL;
  }
  seedPut64(dstHdr + 16, dstCursor);
  {
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dstHdr, 4064);
    SHA256_Final(dstHdr + 4064, &ctx);
  }
  IOFree(srcHdr, 4096);

  const uint64_t compactImgBlocks = (dstCursor + 4095ULL) >> 12;
  if (compactImgBlocks > effEnd - 1ULL) {
    IOLog("VELO_DSU_SEED: DSU band too small (%llu < %llu blocks)\n",
          (unsigned long long)effEnd, (unsigned long long)compactImgBlocks);
    IOFree(dstHdr, 4096);
    return false;
  }

  const uint64_t ckptLba = VeloDsu::kVirtBaseLba + effEnd - 1ULL;
  VeloSeedCheckpoint *ckpt = static_cast<VeloSeedCheckpoint *>(IOMalloc(4096));
  if (!ckpt) { IOFree(dstHdr, 4096); return false; }
  bzero(ckpt, 4096);
  uint64_t done = 0;
  if (hostRead4k(0, ckptLba, 1, ckpt) == kIOReturnSuccess &&
      ckpt->magic == 0x324445534F4C4556ULL &&
      ckpt->srcFirst == srcLayout->userdataFirst &&
      ckpt->imgBlocks == totalCopyBlocks &&
      ckpt->dsuBlocks == effEnd &&
      ckpt->doneBlocks <= totalCopyBlocks) {
    done = ckpt->doneBlocks;
  }
  if (done == totalCopyBlocks) {
    (void)hostWrite4k(0, VeloDsu::kVirtBaseLba, 1, dstHdr, true);
    IOLog("VELO_DSU_SEED: already complete (%llu copied / %llu compact blocks, %llu MiB)\n",
          (unsigned long long)totalCopyBlocks, (unsigned long long)compactImgBlocks, (unsigned long long)(dstCursor >> 20));
    IOFree(ckpt, 4096);
    IOFree(dstHdr, 4096);
    return true;
  }

  IOLog("VELO_DSU_SEED: compact start/resume at %llu / %llu blocks (out=%llu MiB)\n",
        (unsigned long long)done, (unsigned long long)totalCopyBlocks, (unsigned long long)(dstCursor >> 20));

  constexpr unsigned kMaxBatch = 8;
  constexpr uint32_t kBufBlocks = kXferMax / 4096U;  // 256 blocks = 1 MiB per slot
  const unsigned usableSlots = (gSlotCount > 1) ? (gSlotCount - 1) : 1;
  unsigned batchCap = (usableSlots < kMaxBatch) ? usableSlots : kMaxBatch;

  IOBufferMemoryDescriptor *descs[kMaxBatch] = {};
  uint8_t *bufs[kMaxBatch] = {};
  unsigned activeBufs = 0;
  const bool prevZeroCopy = gZeroCopy;
  gZeroCopy = true;
  for (unsigned s = 0; s < batchCap; ++s) {
    descs[s] = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kXferMax, 4096);
    if (!descs[s]) break;
    uint8_t *va = static_cast<uint8_t *>(descs[s]->getBytesNoCopy());
    UfsPrd testPrd[kMaxPrds];
    if (!va || hostBuildPrds(va, kXferMax, testPrd) == 0) {
      descs[s]->release();
      descs[s] = nullptr;
      break;
    }
    bufs[s] = va;
    ++activeBufs;
  }

  if (activeBufs == 0) {
    gZeroCopy = prevZeroCopy;
    IOLog("VELO_DSU_SEED: failed to allocate zero-copy DMA buffer\n");
    IOFree(ckpt, 4096);
    IOFree(dstHdr, 4096);
    return false;
  }

  gVeloDsuSeeding = true;
  bool seedOk = true;
  bool timedOutBudget = false;
  const uint64_t t0 = mach_absolute_time();
  uint64_t nextCkpt = done + 65536ULL;  // checkpoint every 256 MiB

  auto saveCkpt = [&](uint64_t d) {
    ckpt->magic = 0x324445534F4C4556ULL;
    ckpt->srcFirst = srcLayout->userdataFirst;
    ckpt->imgBlocks = totalCopyBlocks;
    ckpt->doneBlocks = d;
    ckpt->dsuBlocks = effEnd;
    (void)hostWrite4k(0, ckptLba, 1, ckpt, true);
  };

  while (done < totalCopyBlocks && seedOk) {
    const uint64_t elapsedMs = (mach_absolute_time() - startTicks) / 24000ULL;
    if (elapsedMs >= 25000ULL) {  // keep ~20s margin before 45s Guard WDT_BITE_MS
      saveCkpt(done);
      timedOutBudget = true;
      break;
    }

    unsigned n = 0;
    uint32_t blks[kMaxBatch] = {};
    uint64_t srcLbas[kMaxBatch] = {};
    uint64_t dstPhys[kMaxBatch] = {};
    uint64_t dstVirt[kMaxBatch] = {};
    for (unsigned s = 0; s < activeBufs && done < totalCopyBlocks; ++s) {
      uint32_t ri = 0;
      while (ri < sCount && done >= runs[ri].cumEnd) ++ri;
      if (ri >= sCount) break;
      const uint64_t prevCum = (ri == 0) ? 0ULL : runs[ri - 1].cumEnd;
      const uint64_t inRun   = done - prevCum;
      const uint64_t leftRun = runs[ri].blks - inRun;
      const uint32_t ask = (leftRun > kBufBlocks) ? kBufBlocks : static_cast<uint32_t>(leftRun);
      uint64_t pLba = 0;
      uint32_t chunk = 0;
      const uint64_t dVirt = VeloDsu::kVirtBaseLba + runs[ri].dst4k + inRun;
      if (!veloDsuTranslate(dVirt, ask, &pLba, &chunk)) {
        seedOk = false;
        break;
      }
      srcLbas[s] = srcLayout->userdataFirst + runs[ri].src4k + inRun;
      dstVirt[s] = dVirt;
      dstPhys[s] = pLba;
      blks[s] = chunk;
      done += chunk;
      ++n;
    }
    if (!seedOk || n == 0) break;

    UfsSlot slots[kMaxBatch];
    bool pooled[kMaxBatch] = {};
    uint64_t dl[kMaxBatch] = {};
    bool batchFallback = false;
    unsigned issued = 0;
    for (; issued < n; ++issued) {
      slots[issued] = hostSlotTake(&pooled[issued]);
      UfsPrd prd[kMaxPrds];
      const uint32_t bytes = blks[issued] * 4096U;
      const unsigned prds = hostBuildPrds(bufs[issued], bytes, prd);
      const uint64_t lba = srcLbas[issued];
      const uint8_t cdb[10] = {0x28, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                               0, uint8_t(blks[issued] >> 8), uint8_t(blks[issued]), 0};
      uint32_t dummyScsi = 0;
      if (!prds || hostScsiIssue(slots[issued], 0, cdb, 10, 2, bytes, 2000000, &dl[issued], &dummyScsi, prd, prds, bufs[issued]) != kIOReturnSuccess) {
        hostSlotGive(slots[issued], pooled[issued]);
        batchFallback = true;
        break;
      }
    }
    for (unsigned s = 0; s < issued; ++s) {
      uint32_t scsi = 0;
      const IOReturn st = hostScsiAwait(slots[s], 0, blks[s] * 4096U, dl[s], &scsi, bufs[s], 2);
      hostSlotGive(slots[s], pooled[s]);
      if (st != kIOReturnSuccess) batchFallback = true;
    }
    if (batchFallback) {
      for (unsigned s = 0; s < n; ++s) {
        if (hostRead4k(0, srcLbas[s], blks[s], bufs[s]) != kIOReturnSuccess) {
          seedOk = false;
          break;
        }
      }
      if (!seedOk) break;
    }

    batchFallback = false;
    issued = 0;
    for (; issued < n; ++issued) {
      slots[issued] = hostSlotTake(&pooled[issued]);
      UfsPrd prd[kMaxPrds];
      const uint32_t bytes = blks[issued] * 4096U;
      const unsigned prds = hostBuildPrds(bufs[issued], bytes, prd);
      const uint64_t lba = dstPhys[issued];
      const uint8_t cdb[10] = {0x2a, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                               0, uint8_t(blks[issued] >> 8), uint8_t(blks[issued]), 0};
      uint32_t dummyScsi = 0;
      if (!prds || hostScsiIssue(slots[issued], 0, cdb, 10, 1, bytes, 2000000, &dl[issued], &dummyScsi, prd, prds, bufs[issued]) != kIOReturnSuccess) {
        hostSlotGive(slots[issued], pooled[issued]);
        batchFallback = true;
        break;
      }
    }
    for (unsigned s = 0; s < issued; ++s) {
      uint32_t scsi = 0;
      const IOReturn st = hostScsiAwait(slots[s], 0, blks[s] * 4096U, dl[s], &scsi, bufs[s], 1);
      hostSlotGive(slots[s], pooled[s]);
      if (st != kIOReturnSuccess) batchFallback = true;
    }
    if (batchFallback) {
      for (unsigned s = 0; s < n; ++s) {
        if (hostWrite4k(0, dstVirt[s], blks[s], bufs[s], false) != kIOReturnSuccess) {
          seedOk = false;
          break;
        }
      }
    }

    if (done >= nextCkpt) {
      saveCkpt(done);
      nextCkpt = done + 65536ULL;
    }
  }

  if (seedOk && !timedOutBudget && done == totalCopyBlocks) {
    if (hostWrite4k(0, VeloDsu::kVirtBaseLba, 1, dstHdr, true) != kIOReturnSuccess) {
      seedOk = false;
    } else {
      saveCkpt(done);
    }
  }
  gVeloDsuSeeding = false;
  gZeroCopy = prevZeroCopy;
  for (unsigned s = 0; s < kMaxBatch; ++s) {
    if (descs[s]) descs[s]->release();
  }
  IOFree(ckpt, 4096);
  IOFree(dstHdr, 4096);

  const uint64_t ms = (mach_absolute_time() - t0) / 24000ULL;
  IOLog("VELO_DSU_SEED: %s done=%llu/%llu blocks (%llu MiB compact=%llu MiB) in %llu ms (slots=%u)\n",
        (seedOk && !timedOutBudget) ? "COMPLETE" : (timedOutBudget ? "PAUSED_BUDGET" : "FAILED"),
        (unsigned long long)done, (unsigned long long)totalCopyBlocks,
        (unsigned long long)((done * 4096ULL) >> 20), (unsigned long long)(dstCursor >> 20),
        (unsigned long long)ms, activeBufs);
  return seedOk && !timedOutBudget && (done == totalCopyBlocks);
}

static void resolveDsuSlotAndPart(const char *arg, char slotOut[32], char partOut[32])
{
  const char *colon = arg ? strchr(arg, ':') : nullptr;
  if (colon && colon > arg && (colon - arg) < 32) {
    size_t sl = static_cast<size_t>(colon - arg);
    memcpy(slotOut, arg, sl);
    slotOut[sl] = '\0';
    strlcpy(partOut, colon + 1, 32);
  } else if (arg && strcmp(arg, "system_gsi") == 0) {
    strlcpy(slotOut, "dsu", 32);
    strlcpy(partOut, "system_gsi", 32);
  } else if (arg && strcmp(arg, "userdata_gsi") == 0) {
    strlcpy(slotOut, "dsu", 32);
    strlcpy(partOut, "userdata_gsi", 32);
  } else {
    strlcpy(slotOut, (arg && arg[0]) ? arg : "dsu", 32);
    strlcpy(partOut, "userdata_gsi", 32);
  }
}

bool loadRootLayout(RootLayout *layout, const char **why, const uint8_t *approvedGuid,
                    uint64_t approvedFirst, uint64_t approvedLast)
{
  const uint64_t layoutStart = mach_absolute_time();
  unsigned veloDsu = 0, veloDsuSeed = 0;
  uint32_t veloBase4k = 0U, veloEnd4k = 0U;
  PE_parse_boot_argn("velo-dsu", &veloDsu, sizeof(veloDsu));
  PE_parse_boot_argn("velo-dsu-seed", &veloDsuSeed, sizeof(veloDsuSeed));
  PE_parse_boot_argn("velo_base4k", &veloBase4k, sizeof(veloBase4k));
  PE_parse_boot_argn("velo_end4k", &veloEnd4k, sizeof(veloEnd4k));
  gVeloDsuBase4k = veloBase4k;
  gVeloDsuEnd4k  = veloEnd4k;
  if (veloDsu != 0) {
    if (!gVeloDsu) {
      gVeloDsu = static_cast<VeloDsu::Disk *>(IOMalloc(sizeof(VeloDsu::Disk)));
      if (gVeloDsu) gVeloDsu->reset();
    }
    uint8_t *lpBuf = static_cast<uint8_t *>(IOMalloc(262144));
    VeloDsu::F2fsReader *f2fs = static_cast<VeloDsu::F2fsReader *>(IOMalloc(sizeof(VeloDsu::F2fsReader)));
    if (gVeloDsu && lpBuf && f2fs) {
      auto rawRead = [](uint64_t lba, uint8_t *dst) -> bool {
        return hostRead4k(0, lba, 1, dst) == kIOReturnSuccess;
      };
      char candidates[9][32];
      uint32_t slotCount = 0;
      char reqSlot[32] = {};
      char reqPart[32] = {};
      bool hasReqSlot = PE_parse_boot_argn("velo_dsu", reqSlot, sizeof(reqSlot)) && reqSlot[0] != 0;
      bool hasReqPart = PE_parse_boot_argn("velo_dsu_part", reqPart, sizeof(reqPart)) && reqPart[0] != 0;
      if (hasReqSlot) {
        memcpy(candidates[slotCount++], reqSlot, 32);
      }
      char slotNames[8][32];
      uint32_t scannedCount = VeloDsu::listDsuSlots(rawRead, f2fs, slotNames, 8u);
      for (uint32_t si = 0; si < scannedCount && slotCount < 9u; ++si) {
        bool dup = false;
        for (uint32_t j = 0; j < slotCount; ++j) {
          if (strcmp(candidates[j], slotNames[si]) == 0) { dup = true; break; }
        }
        if (!dup) memcpy(candidates[slotCount++], slotNames[si], 32);
      }
      if (slotCount == 0u) {
        memcpy(candidates[0], "dsu", 4u);
        slotCount = 1u;
      }
      IOLog("VELO_DSU: scanning %u DSU slot(s) under /metadata/gsi/dsu/\n", slotCount);
      bool activated = false;
      for (uint32_t si = 0; si < slotCount && !activated; ++si) {
        char slotBuf[32], partBuf[32];
        resolveDsuSlotAndPart(candidates[si], slotBuf, partBuf);
        if (hasReqPart) strlcpy(partBuf, reqPart, sizeof(partBuf));
        const char *slotName = slotBuf;
        uint32_t lpSize = 0, failStage = 0;
        uint64_t failDetail = 0;
        const bool ok = VeloDsu::discover(rawRead, slotName, partBuf, gVeloDsu, f2fs, lpBuf, 262144, &lpSize, &failStage, &failDetail);
        if (!ok) {
          IOLog("VELO_DSU: skip slot=%s part=%s stage=%u detail=0x%llx lpSize=%u\n",
                slotName, partBuf, failStage, (unsigned long long)failDetail, lpSize);
          continue;
        }
        IOLog("VELO_DSU: discovered slot=%s part=%s lp_bytes=%u extents=%u blocks=%llu (%llu MiB) meta=%llu ud=%llu..%llu\n",
              slotName, partBuf, lpSize, gVeloDsu->extentCount, (unsigned long long)gVeloDsu->totalBlocks4k,
              (unsigned long long)((gVeloDsu->totalBlocks4k * 4096ULL) >> 20),
              (unsigned long long)gVeloDsu->metadataFirst,
              (unsigned long long)gVeloDsu->userdataFirst, (unsigned long long)gVeloDsu->userdataLast);
        for (uint32_t ei = 0; ei < gVeloDsu->extentCount && ei < 16u; ++ei) {
          IOLog("VELO_DSU:   ext[%u] log=%llu phys=%llu count=%llu (%llu MiB)\n",
                ei, (unsigned long long)gVeloDsu->extents[ei].logical4k,
                (unsigned long long)gVeloDsu->extents[ei].physical4k,
                (unsigned long long)gVeloDsu->extents[ei].count4k,
                (unsigned long long)((gVeloDsu->extents[ei].count4k * 4096ULL) >> 20));
        }

        // Optional one-shot on-device data seed: pipelined 8x1MiB zero-copy DMA with Guard-safe budget & checkpoint.
        bool seedComplete = true;
        if (veloDsuSeed == 1) {
          seedComplete = false;
          RootLayout *srcLayout = static_cast<RootLayout *>(IOMalloc(sizeof(RootLayout)));
          if (srcLayout && findRootLayout(srcLayout, why, approvedGuid, approvedFirst, approvedLast) &&
              srcLayout->manifestStatus == 0) {
            seedComplete = veloDsuRunSeed(srcLayout, layoutStart);
          }
          if (srcLayout) IOFree(srcLayout, sizeof(RootLayout));
        }

        // Strict filter: only accept DSU if seed is complete and block base4k has a valid iOS root manifest!
        if (seedComplete) {
          const uint64_t effEnd = (veloEnd4k > 0U && static_cast<uint64_t>(veloEnd4k) <= gVeloDsu->totalBlocks4k)
                                  ? static_cast<uint64_t>(veloEnd4k)
                                  : gVeloDsu->totalBlocks4k;
          if (static_cast<uint64_t>(veloBase4k) < effEnd) {
            bzero(layout, sizeof(*layout));
            layout->userdataFirst = VeloDsu::kVirtBaseLba + static_cast<uint64_t>(veloBase4k);
            layout->userdataLast  = VeloDsu::kVirtBaseLba + effEnd - 1ULL;
            gRootDiagnostic.first = layout->userdataFirst;
            gRootDiagnostic.last  = layout->userdataLast;
            if (parseRootManifest(layout, why) && layout->manifestStatus == 0 && layout->magic0 == 0x4f4c4556U) {
              IOLog("VELO_DSU: ACTIVE! booting iOS from DSU slot=%s (virt=0x%llx..0x%llx, base4k=%u end4k=%llu, extents=%u, image=%llu MiB, windows=%u, objects=%u)\n",
                    slotName, (unsigned long long)layout->userdataFirst, (unsigned long long)layout->userdataLast,
                    veloBase4k, (unsigned long long)effEnd,
                    gVeloDsu->extentCount, (unsigned long long)(layout->imageBytes >> 20),
                    layout->windows, layout->objects);
              velo_fb_progress_set(620U);
              activated = true;
              break;
            }
            IOLog("VELO_DSU: filtered out slot=%s (not a valid VeloBoot/iOS image: status=%u magic=0x%08x/0x%08x)\n",
                  slotName, layout->manifestStatus, layout->magic0, layout->magic1);
          }
        }
        gVeloDsu->active = false;
      }
      IOFree(f2fs, sizeof(VeloDsu::F2fsReader));
      IOFree(lpBuf, 262144);
      if (activated) return true;
      IOLog("VELO_DSU: no valid iOS DSU found across %u candidate(s), falling back\n", slotCount);
    } else {
      if (f2fs) IOFree(f2fs, sizeof(VeloDsu::F2fsReader));
      if (lpBuf) IOFree(lpBuf, 262144);
    }
  }
  return findRootLayout(layout, why, approvedGuid, approvedFirst, approvedLast);
}

bool findPolicyTableLba(const char *window, uint64_t tableBytes, uint64_t *lba)
{
  if (!window || !tableBytes || !lba) return false;
  char name[32];
  if (snprintf(name, sizeof(name), "%s.vroot", window) >= int(sizeof(name))) return false;
  for (uint32_t i = 0; i < gRootObjectCount; ++i) {
    if (strcmp(gRootObjects[i].name, name) != 0) continue;
    if (gRootObjects[i].size != tableBytes) return false;
    *lba = (gRootObjectBase + gRootObjects[i].offset) / 4096ULL;
    return true;
  }
  return false;
}

bool readPolicyTable(const char *window, uint8_t *table, uint64_t tableBytes)
{
  uint64_t lba = 0, done = 0;
  if (!findPolicyTableLba(window, tableBytes, &lba)) return false;
  while (done < tableBytes) {
    const uint64_t left = tableBytes - done;
    const uint32_t blocks =
        static_cast<uint32_t>(left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k(0, lba, blocks, gScratch) != kIOReturnSuccess) return false;
    const uint64_t take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    memcpy(table + done, gScratch, take);
    done += take;
    lba += blocks;
  }
  return true;
}

bool hashPolicyTable(uint64_t lba, uint64_t hashBytes, uint8_t *buffer, uint8_t *pageHashes,
                     const uint8_t *header, uint8_t whole[32], uint8_t *envelope)
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (!buffer) buffer = gScratch;
  SHA256_CTX table;
  SHA384_CTX outer;
  SHA256_Init(&table);
  if (envelope) {
    SHA384_Init(&outer);
    SHA384_Update(&outer, header, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
  }
  for (uint64_t done = 0, page = 0; done < hashBytes;) {
    const uint64_t left = hashBytes - done;
    const uint32_t blocks =
        static_cast<uint32_t>(left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k(0, lba, blocks, buffer) != kIOReturnSuccess) return false;
    const uint64_t take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    SHA256_Update(&table, buffer, take);
    if (envelope) SHA384_Update(&outer, buffer, take);
    for (uint64_t at = 0; pageHashes && at < take; at += 4096, ++page) {
      const uint64_t length = take - at < 4096 ? take - at : 4096;
      if (!vr_xnu_crypto.sha256(buffer + at, static_cast<size_t>(length), pageHashes + page * 32)) {
        return false;
      }
    }
    done += take;
    lba += blocks;
  }
  SHA256_Final(whole, &table);
  if (envelope) SHA384_Final(envelope, &outer);
  return true;
#else
  (void)lba; (void)hashBytes; (void)buffer; (void)pageHashes; (void)header; (void)whole; (void)envelope;
  return false;
#endif
}

void setStoreGeometry(uint64_t first, uint64_t last, uint64_t imageBytes,
                      uint64_t entriesLba, uint32_t headerCrc, uint32_t entriesCrc, uint32_t entryCount)
{
  gStoreGeometry = {true, first, last, imageBytes, entriesLba, headerCrc, entriesCrc, entryCount};
}

void setRootObjects(uint32_t count, const RootWindow *objects, uint64_t baseOffsetBytes)
{
  gRootObjectCount = count <= 4 ? count : 4;
  for (uint32_t i = 0; i < gRootObjectCount; ++i) gRootObjects[i] = objects[i];
  gRootObjectBase = baseOffsetBytes;
}

void snapshotTransportStats(TransportStats *out)
{
  auto load = [](const volatile uint64_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); };
  out->directCommands = load(gDirectCommands);
  out->stagedCommands = load(gStagedCommands);
  out->busyRetries = load(gBusyRetries);
  out->storeMaxKind = __atomic_load_n(&gStoreMaxKind, __ATOMIC_RELAXED);
  out->storeMaxBlocks = __atomic_load_n(&gStoreMaxBlocks, __ATOMIC_RELAXED);
  out->waitPauses = load(gWaitPauses);
  out->waitPauseTicks = load(gWaitPauseTicks);
  uint64_t spins = 0, spinTicks = 0, oldest = 0;
  uint32_t oldSlot = 0;
  for (unsigned slot = 0; slot < kSlots; ++slot) {
    spins += gSlotSpin[slot].pauses;
    spinTicks += gSlotSpin[slot].ticks;
  }
  const uint64_t now = mach_absolute_time();
  for (unsigned slot = 0; slot < kSlots; ++slot) {
    const uint64_t at = __atomic_load_n(&gSlotIssuedAt[slot], __ATOMIC_RELAXED);
    if (at && at < now && now - at > oldest) {
      oldest = now - at;
      oldSlot = slot;
    }
  }
  out->spinPauses = spins;
  out->spinTicks = spinTicks;
  out->waitYields = load(gWaitYields);
  for (unsigned i = 0; i < kUfsWaitRanges; ++i) out->waitRange[i] = load(gWaitRange[i]);
  out->oldestAgeTicks = oldest;
  out->oldestOpcode = oldest ? gSlotOpcode[oldSlot] : 0U;
  out->oldestSlot = oldest ? oldSlot : 0U;
  out->waitersNow = gSlotWaitersNow;
  out->poisoned = gHost.poisoned;
  out->irqWakes = load(gIrqWakes);
  out->irqWakeTicks = load(gIrqWakeTicks);
  out->irqWakeMaxTicks = load(gIrqWakeMaxTicks);
  out->irqTimeouts = load(gIrqTimeouts);
}

}  // namespace QcomUfsInternal

extern "C" {

void native_ufs_set_zero_copy(int on) { gZeroCopy = on != 0; }
void native_ufs_set_spin(uint32_t us) { gSpinUs = us; }
unsigned native_ufs_store_mode(void) { return storeMode(); }

int native_ufs_store_open(uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!storeMode()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else {
    const uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    const uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    const uint64_t reserve = reserveBlocks();
    if (!blocks || reserve >= partition || blocks > partition - reserve) reason = "size";
    else if (partition - blocks - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      const uint64_t first = gStoreGeometry.last + 1 - reserve - blocks;
      if (storeMode() == 2 && !hostStoreOpen(first, blocks)) reason = "window refused";
      else {
        gStoreRegionFirst = first;
        gStoreRegionBlocks = blocks;
        if (firstLba) *firstLba = first;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

int native_ufs_store_read(uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) {
    return 0;
  }
  const uint64_t t0 = mach_absolute_time();
  const uint32_t asked = blocks;
  int ok = 1;
  while (blocks) {
    const uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t>(kXferMax / 4096) : blocks;
    if (hostRead4k(0, gStoreRegionFirst + rel, chunk, dst) != kIOReturnSuccess) {
      ok = 0;
      break;
    }
    dst = static_cast<uint8_t *>(dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount(&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0, 'r', asked);
  return ok;
}

int native_ufs_store_write(uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite(rel, blocks, src, true);
}

int native_ufs_store_write_cached(uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite(rel, blocks, src, false);
}

int native_ufs_store_sync(void)
{
  if (storeMode() != 2 || !gStoreRegionBlocks) return 0;
  const uint64_t t0 = mach_absolute_time();
  const int ok = hostSyncCache() == kIOReturnSuccess;
  storeAccount(&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0, 's', 0);
  return ok;
}

int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!gHost.ready || !name || !lun || !first || !blocks) return 0;
  uint8_t *buffer = static_cast<uint8_t *>(IOMalloc(4096));
  if (!buffer) return 0;
  int found = 0;
  const size_t length = strlen(name);
  for (uint32_t l = 0; l < 6 && !found; ++l) {
    if (hostRead4k(static_cast<uint8_t>(l), 1, 1, buffer) != kIOReturnSuccess || memcmp(buffer, "EFI PART", 8)) {
      continue;
    }
    uint64_t entriesLba;
    uint32_t count, size;
    memcpy(&entriesLba, buffer + 72, 8);
    memcpy(&count, buffer + 80, 4);
    memcpy(&size, buffer + 84, 4);
    if (size < 128 || size > 4096 || count > 512) continue;
    for (uint32_t i = 0; i < count && !found; ++i) {
      const uint64_t at = static_cast<uint64_t>(i) * size;
      if (i == 0 || at % 4096 < size) {
        if (hostRead4k(static_cast<uint8_t>(l), entriesLba + at / 4096, 1, buffer) != kIOReturnSuccess) break;
      }
      const uint8_t *entry = buffer + at % 4096;
      uint64_t firstLba, lastLba;
      memcpy(&firstLba, entry + 32, 8);
      memcpy(&lastLba, entry + 40, 8);
      if (!firstLba || lastLba < firstLba) continue;
      size_t n = 0;
      while (n < length && n < 36 && entry[56 + 2 * n] == static_cast<uint8_t>(name[n]) && entry[57 + 2 * n] == 0) {
        ++n;
      }
      if (n == length && (n == 36 || (entry[56 + 2 * n] == 0 && entry[57 + 2 * n] == 0))) {
        *lun = l;
        *first = firstLba;
        *blocks = lastLba - firstLba + 1;
        found = 1;
      }
    }
  }
  IOFree(buffer, 4096);
  return found;
}

int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!gHost.ready || !dst || !blocks || lun > 5) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t>(kDataMax / 4096) : blocks;
    if (hostRead4k(static_cast<uint8_t>(lun), lba, chunk, dst, false) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *>(dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

int native_ufs_log_open(uint64_t *firstLba, uint64_t *blocks, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!logMode()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gLogRegionBlocks) reason = "already open";
  else {
    const uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    const uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    if (reserveBlocks() < kLogReserveBlocks + kExportBlocks) reason = "reserve too small for the log";
    else if (partition - reserveBlocks() < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      const uint64_t first = gStoreGeometry.last + 1 - kLogReserveBlocks;
      if (!hostLogOpen(first - kExportBlocks, kExportBlocks + kLogReserveBlocks)) reason = "window refused";
      else {
        gLogRegionFirst = first;
        gLogRegionBlocks = kLogReserveBlocks;
        if (firstLba) *firstLba = first;
        if (blocks) *blocks = kLogReserveBlocks;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

int native_ufs_log_write(uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) {
    return 0;
  }
  while (blocks) {
    const uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t>(kDataMax / 4096) : blocks;
    if (hostWrite4k(0, gLogRegionFirst + rel, chunk, src, false, false) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *>(src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

uint64_t native_ufs_export_blocks(void) { return gLogRegionBlocks ? kExportBlocks : 0; }

int native_ufs_export_write(uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;
  const uint64_t base = gLogRegionFirst - kExportBlocks;
  while (blocks) {
    const uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t>(kDataMax / 4096) : blocks;
    if (hostWrite4k(0, base + rel, chunk, src, false, false) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *>(src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

int native_ufs_dme_get(uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value || gHostPanic) return 0;
  IOLockLock(gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  if (hostWaitRegister(0x30, 1U << 3, 1U << 3)) {
    hostWrite(0x20, 1U << 10);
    hostWrite(0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite(0x98, 0);
    hostWrite(0x9c, 0);
    hostWrite(0x90, 0x01);
    if (hostWaitRegister(0x20, 1U << 10, 1U << 10)) {
      const uint32_t code = read32(gHost.hc, 0x98) & 0xff;
      if (!code) {
        *value = read32(gHost.hc, 0x9c);
        ok = 1;
      } else {
        *value = 0xffff0000U | code;
      }
      hostWrite(0x20, 1U << 10);
    }
  }
  IOLockUnlock(gHost.lock);
  return ok;
}

void native_ufs_slot_stats(uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  *slots = gSlotCount;
  *peak = gSlotsPeak;
  *waits = gSlotWaits;
}

int native_ufs_log_sync(void) { return gLogRegionBlocks && hostSyncCache() == kIOReturnSuccess; }

int native_ufs_log_panic(void)
{
  gHostPanic = true;
  return gLogRegionBlocks != 0;
}

unsigned native_ufs_store_gpt_check(void)
{
  if (!gStoreGeometry.valid || !gHost.ready) return 1;
  static uint8_t block[4096];
  if (hostRead4k(0, 1, 1, block) != kIOReturnSuccess) return 2;
  const uint32_t headerBytes = le32(block + 12);
  if (headerBytes < 92 || headerBytes > 4096 ||
      rootCrc32(block, headerBytes, true) != le32(block + 16) ||
      le32(block + 16) != gStoreGeometry.headerCrc) {
    return 3;
  }
  const uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || hostRead4k(0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32(entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

static uint64_t gDsuTailBase4k = 0;
static uint64_t gDsuTailMax4k  = 0;

int native_ufs_dsu_tail_info(uint64_t *total4kOut, uint64_t *gptBase4kOut, uint64_t *maxTail4kOut)
{
  if (!gVeloDsu || !gVeloDsu->active || !gHost.ready || !gStoreGeometry.valid) return -1;
  const uint64_t imgBlocks = (gStoreGeometry.imageBytes + 4095ULL) / 4096ULL;
  const uint64_t base4k = (imgBlocks + 511ULL) & ~511ULL;
  const uint64_t effEnd = (QcomUfsInternal::gVeloDsuEnd4k > 0U && static_cast<uint64_t>(QcomUfsInternal::gVeloDsuEnd4k) <= gVeloDsu->totalBlocks4k)
                          ? static_cast<uint64_t>(QcomUfsInternal::gVeloDsuEnd4k)
                          : gVeloDsu->totalBlocks4k;
  const uint64_t topStore = gStoreRegionBlocks ? gStoreRegionBlocks : 1048576ULL;
  const uint64_t reservePlusStore = reserveBlocks() + topStore + 262144ULL;
  if (effEnd <= base4k + reservePlusStore) return -2;
  const uint64_t avail = effEnd - base4k - reservePlusStore;
  gDsuTailBase4k = base4k;
  gDsuTailMax4k  = avail < 524288ULL ? avail : 524288ULL;
  if (!hostDsuTailOpen(VeloDsu::kVirtBaseLba + gDsuTailBase4k, gDsuTailMax4k)) return -3;
  if (total4kOut)   *total4kOut   = gVeloDsu->totalBlocks4k;
  if (gptBase4kOut) *gptBase4kOut = gDsuTailBase4k;
  if (maxTail4kOut) *maxTail4kOut = gDsuTailMax4k;
  return 0;
}

int native_ufs_dsu_tail_io(int writeOp, uint64_t rel4k, uint32_t blocks4k, void *buf)
{
  if (!buf || !blocks4k || blocks4k > 256U) return -1;
  if (gDsuTailMax4k == 0 && native_ufs_dsu_tail_info(nullptr, nullptr, nullptr) != 0) return -2;
  if (rel4k >= gDsuTailMax4k || blocks4k > gDsuTailMax4k - rel4k) return -3;
  uint64_t cur = VeloDsu::kVirtBaseLba + gDsuTailBase4k + rel4k;
  uint32_t left = blocks4k;
  uint8_t *ptr = static_cast<uint8_t *>(buf);
  const uint32_t maxChunk = static_cast<uint32_t>(kXferMax / 4096U);
  while (left > 0U) {
    const uint32_t chunk = (left > maxChunk) ? maxChunk : left;
    const IOReturn st = writeOp ? hostWrite4k(0, cur, chunk, ptr, false)
                                : hostRead4k(0, cur, chunk, ptr);
    if (st != kIOReturnSuccess) return -4;
    ptr += static_cast<size_t>(chunk) * 4096U;
    cur += chunk;
    left -= chunk;
  }
  return 0;
}

int native_ufs_dsu_tail_sync(void)
{
  if (!gHost.ready) return -1;
  return (hostSyncCache() == kIOReturnSuccess) ? 0 : -4;
}

static bool gVeloTargetOpen = false;
static uint64_t gSda13FirstCache = 0;

static bool veloDsuDmaCopyBlocks(VeloDsu::Disk *dstDisk, uint64_t srcPhysStart,
                                 uint64_t dstRelStart, uint64_t countBlocks)
{
  if (!dstDisk || !dstDisk->active || !gHost.ready) return false;
  constexpr unsigned kMaxBatch = 8;
  constexpr uint32_t kBufBlocks = kXferMax / 4096U;
  const unsigned usableSlots = (gSlotCount > 1) ? (gSlotCount - 1) : 1;
  const unsigned batchCap = (usableSlots < kMaxBatch) ? usableSlots : kMaxBatch;

  IOBufferMemoryDescriptor *descs[kMaxBatch] = {};
  uint8_t *bufs[kMaxBatch] = {};
  unsigned activeBufs = 0;
  for (unsigned s = 0; s < batchCap; ++s) {
    descs[s] = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kXferMax, 4096);
    if (!descs[s]) break;
    uint8_t *va = static_cast<uint8_t *>(descs[s]->getBytesNoCopy());
    UfsPrd testPrd[kMaxPrds];
    if (!va || hostBuildPrds(va, kXferMax, testPrd) == 0) {
      descs[s]->release();
      descs[s] = nullptr;
      break;
    }
    bufs[s] = va;
    ++activeBufs;
  }
  if (activeBufs == 0) return false;

  bool ok = true;
  uint64_t off = 0;
  while (off < countBlocks && ok) {
    unsigned n = 0;
    uint32_t blks[kMaxBatch] = {};
    uint64_t srcLbas[kMaxBatch] = {};
    uint64_t dstPhys[kMaxBatch] = {};
    uint64_t remain = countBlocks - off;
    for (unsigned s = 0; s < activeBufs && remain > 0; ++s) {
      const uint32_t ask = (remain > kBufBlocks) ? kBufBlocks : static_cast<uint32_t>(remain);
      uint64_t pLba = 0;
      uint32_t chunk = 0;
      if (!dstDisk->translate(VeloDsu::kVirtBaseLba + dstRelStart + off, ask, &pLba, &chunk)) {
        ok = false;
        break;
      }
      srcLbas[s] = srcPhysStart + off;
      dstPhys[s] = pLba;
      blks[s] = chunk;
      off += chunk;
      remain -= chunk;
      ++n;
    }
    if (!ok || n == 0) break;

    UfsSlot slots[kMaxBatch];
    bool pooled[kMaxBatch] = {};
    uint64_t dl[kMaxBatch] = {};
    bool batchFallback = false;
    unsigned issued = 0;
    for (; issued < n; ++issued) {
      slots[issued] = hostSlotTake(&pooled[issued]);
      UfsPrd prd[kMaxPrds];
      const uint32_t bytes = blks[issued] * 4096U;
      const unsigned prds = hostBuildPrds(bufs[issued], bytes, prd);
      const uint64_t lba = srcLbas[issued];
      const uint8_t cdb[10] = {0x28, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                               0, uint8_t(blks[issued] >> 8), uint8_t(blks[issued]), 0};
      uint32_t dummyScsi = 0;
      if (!prds || hostScsiIssue(slots[issued], 0, cdb, 10, 2, bytes, 2000000, &dl[issued], &dummyScsi, prd, prds, bufs[issued]) != kIOReturnSuccess) {
        hostSlotGive(slots[issued], pooled[issued]);
        batchFallback = true;
        break;
      }
    }
    for (unsigned s = 0; s < issued; ++s) {
      uint32_t scsi = 0;
      const IOReturn st = hostScsiAwait(slots[s], 0, blks[s] * 4096U, dl[s], &scsi, bufs[s], 2);
      hostSlotGive(slots[s], pooled[s]);
      if (st != kIOReturnSuccess) batchFallback = true;
    }
    if (batchFallback) {
      for (unsigned s = 0; s < n; ++s) {
        if (hostRead4k(0, srcLbas[s], blks[s], bufs[s]) != kIOReturnSuccess) { ok = false; break; }
      }
      if (!ok) break;
    }

    batchFallback = false;
    issued = 0;
    for (; issued < n; ++issued) {
      slots[issued] = hostSlotTake(&pooled[issued]);
      UfsPrd prd[kMaxPrds];
      const uint32_t bytes = blks[issued] * 4096U;
      const unsigned prds = hostBuildPrds(bufs[issued], bytes, prd);
      const uint64_t lba = dstPhys[issued];
      const uint8_t cdb[10] = {0x2a, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                               0, uint8_t(blks[issued] >> 8), uint8_t(blks[issued]), 0};
      uint32_t dummyScsi = 0;
      if (!prds || hostScsiIssue(slots[issued], 0, cdb, 10, 1, bytes, 2000000, &dl[issued], &dummyScsi, prd, prds, bufs[issued]) != kIOReturnSuccess) {
        hostSlotGive(slots[issued], pooled[issued]);
        batchFallback = true;
        break;
      }
    }
    for (unsigned s = 0; s < issued; ++s) {
      uint32_t scsi = 0;
      const IOReturn st = hostScsiAwait(slots[s], 0, blks[s] * 4096U, dl[s], &scsi, bufs[s], 1);
      hostSlotGive(slots[s], pooled[s]);
      if (st != kIOReturnSuccess) batchFallback = true;
    }
    if (batchFallback) {
      for (unsigned s = 0; s < n; ++s) {
        if (hostWrite4kPhys(0, dstPhys[s], blks[s], bufs[s], false) != kIOReturnSuccess) { ok = false; break; }
      }
    }
  }

  for (unsigned s = 0; s < kMaxBatch; ++s) {
    if (descs[s]) descs[s]->release();
  }
  return ok;
}

int native_ufs_dsu_slot_open(const char *slotName, uint64_t *total4kOut)
{
  if (!gHost.ready || !slotName || !slotName[0]) return -1;
  if (!gVeloDsuTarget) {
    gVeloDsuTarget = static_cast<VeloDsu::Disk *>(IOMalloc(sizeof(VeloDsu::Disk)));
    if (!gVeloDsuTarget) return -2;
  }
  gVeloDsuTarget->reset();
  gVeloTargetOpen = false;
  uint8_t *lpBuf = static_cast<uint8_t *>(IOMalloc(262144));
  VeloDsu::F2fsReader *f2fs = static_cast<VeloDsu::F2fsReader *>(IOMalloc(sizeof(VeloDsu::F2fsReader)));
  if (!lpBuf || !f2fs) {
    if (f2fs) IOFree(f2fs, sizeof(VeloDsu::F2fsReader));
    if (lpBuf) IOFree(lpBuf, 262144);
    return -2;
  }
  auto rawRead = [](uint64_t lba, uint8_t *dst) -> bool {
    return hostRead4k(0, lba, 1, dst) == kIOReturnSuccess;
  };
  uint32_t lpSize = 0, failStage = 0;
  uint64_t failDetail = 0;
  char resolvedSlot[32], resolvedPart[32];
  QcomUfsInternal::resolveDsuSlotAndPart(slotName, resolvedSlot, resolvedPart);
  const bool ok = VeloDsu::discover(rawRead, resolvedSlot, resolvedPart, gVeloDsuTarget, f2fs, lpBuf, 262144, &lpSize, &failStage, &failDetail);
  IOFree(f2fs, sizeof(VeloDsu::F2fsReader));
  IOFree(lpBuf, 262144);
  if (!ok) {
    IOLog("VELO_TARGET: discover(%s:%s) failed stage=%u detail=0x%llx\n", resolvedSlot, resolvedPart, failStage, (unsigned long long)failDetail);
    return -3;
  }
  gVeloTargetOpen = true;
  if (total4kOut) *total4kOut = gVeloDsuTarget->totalBlocks4k;
  IOLog("VELO_TARGET: opened slot=%s part=%s blocks=%llu exts=%u\n",
        resolvedSlot, resolvedPart, (unsigned long long)gVeloDsuTarget->totalBlocks4k, gVeloDsuTarget->extentCount);
  return 0;
}

int native_ufs_dsu_slot_io(int writeOp, uint64_t rel4k, uint32_t blocks4k, void *buf)
{
  if (!gHost.ready || !gVeloTargetOpen || !gVeloDsuTarget || !gVeloDsuTarget->active || !buf || !blocks4k || blocks4k > 256U) return -1;
  if (rel4k >= gVeloDsuTarget->totalBlocks4k || blocks4k > gVeloDsuTarget->totalBlocks4k - rel4k) return -3;
  uint32_t done = 0;
  uint8_t *ptr = static_cast<uint8_t *>(buf);
  while (done < blocks4k) {
    uint64_t phys = 0;
    uint32_t chunk = 0;
    if (!gVeloDsuTarget->translate(VeloDsu::kVirtBaseLba + rel4k + done, blocks4k - done, &phys, &chunk)) return -2;
    const IOReturn st = writeOp ? hostWrite4kPhys(0, phys, chunk, ptr, false)
                                : hostRead4k(0, phys, chunk, ptr);
    if (st != kIOReturnSuccess) return -4;
    ptr += static_cast<size_t>(chunk) * 4096U;
    done += chunk;
  }
  return 0;
}

int native_ufs_dsu_slot_seed_ios18(uint64_t rel4k, uint32_t blocks4k, uint64_t *copiedOut)
{
  if (!gHost.ready || !gVeloTargetOpen || !gVeloDsuTarget || !gVeloDsuTarget->active) return -1;
  if (!gSda13FirstCache) {
    const char *why = "";
    RootLayout *src = static_cast<RootLayout *>(IOMalloc(sizeof(RootLayout)));
    if (!src) return -2;
    if (!QcomUfsInternal::loadRootLayout(src, &why, nullptr, 0, 0) && src->userdataFirst == 0) {
      // Fall back to direct GPT lookup for userdata on LUN0
      uint32_t lun = 0;
      uint64_t first = 0, blks = 0;
      if (native_ufs_part_find("userdata", &lun, &first, &blks) && lun == 0) {
        gSda13FirstCache = first;
      }
    } else if (src->userdataFirst && src->userdataFirst < VeloDsu::kVirtBaseLba) {
      gSda13FirstCache = src->userdataFirst;
    } else {
      uint32_t lun = 0;
      uint64_t first = 0, blks = 0;
      if (native_ufs_part_find("userdata", &lun, &first, &blks) && lun == 0) {
        gSda13FirstCache = first;
      }
    }
    IOFree(src, sizeof(RootLayout));
  }
  if (!gSda13FirstCache) return -3;

  if (rel4k == 0) {
    uint8_t *hdr = static_cast<uint8_t *>(IOMalloc(4096));
    if (!hdr) return -2;
    if (hostRead4k(0, gSda13FirstCache + 16777215ULL, 1, hdr) != kIOReturnSuccess) {
      IOFree(hdr, 4096);
      return -4;
    }
    if (le32(hdr) != 0x474e4853U || le32(hdr + 4) != 0x544f4f52U || le32(hdr + 8) != 2U) {
      IOLog("VELO_TARGET_SEED18: sda13+16777215 bad magic 0x%08x/0x%08x\n", le32(hdr), le32(hdr + 4));
      IOFree(hdr, 4096);
      return -10;
    }
    uint8_t dig[32];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, hdr, 4096);
    SHA256_Final(dig, &ctx);
    // Expected sda13-ipados18-manifest header_sha256 = cab36202...
    if (dig[0] != 0xca || dig[1] != 0xb3 || dig[2] != 0x62 || dig[3] != 0x02) {
      IOLog("VELO_TARGET_SEED18: sda13+16777215 sha256 mismatch %02x%02x%02x%02x\n", dig[0], dig[1], dig[2], dig[3]);
      IOFree(hdr, 4096);
      return -11;
    }
    int wrc = native_ufs_dsu_slot_io(1, 0, 1, hdr);
    IOFree(hdr, 4096);
    if (wrc != 0) return -5;
    if (copiedOut) *copiedOut = 1ULL;
    return 0;
  }

  if (rel4k + blocks4k > gVeloDsuTarget->totalBlocks4k) return -6;
  const bool ok = veloDsuDmaCopyBlocks(gVeloDsuTarget, gSda13FirstCache + rel4k, rel4k, blocks4k);
  if (ok && copiedOut) *copiedOut = blocks4k;
  return ok ? 0 : -7;
}

void velo_fb_progress_set(uint32_t permille)
{
  struct __attribute__((packed)) VeloUiProgressMeta {
    uint32_t magic, version, width, height, stride, x, y, w, h, trackPx, accentPx;
  };
  static bool sRetired = false;
  static uint32_t sLast = 0;
  static OSSharedPtr<IOMemoryMap> sFbMap;
  static OSSharedPtr<IOMemoryMap> sMetaMap;

  if (sRetired || permille <= sLast) return;
  if (permille > 1000U) permille = 1000U;

  PE_Video v = {};
  if (PE_current_console(&v) != 0 || v.v_baseAddr != 0xe3940000ULL ||
      v.v_width != 1800U || v.v_height != 2880U || v.v_rowBytes != 7200U) {
    sFbMap.reset();
    sMetaMap.reset();
    sRetired = true;
    return;
  }

  if (!sMetaMap) {
    IODeviceMemory *m = IODeviceMemory::withRange(0xe60d0000ULL, 4096ULL);
    if (m) {
      sMetaMap = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
      m->release();
    }
  }
  if (!sMetaMap || !sMetaMap->getVirtualAddress()) return;
  const volatile VeloUiProgressMeta *meta =
      reinterpret_cast<const volatile VeloUiProgressMeta *>(sMetaMap->getVirtualAddress());
  if (meta->magic != 0x56505247U || meta->version != 1U ||
      meta->x + meta->w > 1800U || meta->y + meta->h > 2880U) {
    return;
  }

  if (!sFbMap) {
    IODeviceMemory *fbMem = IODeviceMemory::withRange(0xe3940000ULL, 2880ULL * 7200ULL);
    if (fbMem) {
      sFbMap = OSSharedPtr<IOMemoryMap>(fbMem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
      fbMem->release();
    }
  }
  if (!sFbMap || !sFbMap->getVirtualAddress()) return;

  volatile uint32_t *px = reinterpret_cast<volatile uint32_t *>(sFbMap->getVirtualAddress());
  uint32_t fillW = static_cast<uint32_t>((static_cast<uint64_t>(meta->w) * permille) / 1000ULL);
  if (fillW > meta->w) fillW = meta->w;
  uint32_t stridePx = meta->stride / 4U;
  for (uint32_t row = 0; row < meta->h; ++row) {
    volatile uint32_t *line = px + static_cast<size_t>(meta->y + row) * stridePx + meta->x;
    for (uint32_t col = 0; col < fillW; ++col) {
      line[col] = meta->accentPx;
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  sLast = permille;
  if (permille >= 900U) {
    sFbMap.reset();
    sMetaMap.reset();
    sRetired = true;
  }
}

}  // extern "C"
