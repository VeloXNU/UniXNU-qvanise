// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thin IOKit block storage & Verified-Root publication layer for QcomUfs (compiled -O2, deferred init).
#include <IOKit/IOBSD.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <libkern/libkern.h>
#include <mach/mach_vm.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
}
#endif

// Must have C++ linkage to match LegacyDisplayProbe.cpp.
extern void nt01_family_attach(uint32_t);

extern "C" {
void boot_progress_poll(void);
#if !defined(NATIVE_UFS_SOURCE_API) || !NATIVE_UFS_SOURCE_API
void boot_progress_poll(void) __attribute__((weak));
#endif
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size);
}

#include "QcomUfs.h"
#include "QcomUfsInternal.h"
#include "Nt01PartitionProbe.h"
#include "Nt01VolumeProbe.h"
#include "ApprovedNt01Partition.h"
#include "RootPublication.h"
#include "RootWindowRead.h"
#include "ReadAheadCache.h"
#include "VerifiedBlockBitmap.h"
#include "VerifiedTableCache.h"
#include "../bench/QcomUfsDiskBench.inc"
extern "C" void kern_extmem_start_post_bench(void) __attribute__((weak));

using namespace QcomUfsInternal;

namespace {

static inline uint64_t timerTicks(void)
{
  uint64_t v;
  __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
  return v;
}

static bool containsText(const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) wanted++;
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) index++;
    if (index == wanted) return true;
  }
  return false;
}

static bool vrootBitmapWanted(void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t enabled = 1;
    PE_parse_boot_argn("vroot-bitmap", &enabled, sizeof(enabled));
    cached = enabled != 0 ? 1 : 0;
  }
  return cached == 1;
}

static volatile uint64_t gWindowRequests = 0, gWindowBytes = 0, gWindowTicks = 0,
                         gBounceWaits = 0, gBounceWaitTicks = 0;

static ReadAheadCache gRaCache = {};
static IOLock *gRaLocks[kRaLockStripes] = {};
static IOLock *gRaInitLock = nullptr;
static bool gRaInitDone = false;

static bool raAvailable(void)
{
  return __atomic_load_n(&gRaCache.numSets, __ATOMIC_ACQUIRE) != 0 && gRaCache.storage && gRaCache.entries;
}

static void raCacheReady(void)
{
  if (gRaInitDone) return;
  if (!gRaInitLock) gRaInitLock = IOLockAlloc();
  if (!gRaInitLock) return;
  IOLockLock(gRaInitLock);
  if (gRaInitDone) {
    IOLockUnlock(gRaInitLock);
    return;
  }
  gRaInitDone = true;
  uint32_t mib = 32;
  PE_parse_boot_argn("qcom-ufs-ra-mib", &mib, sizeof(mib));
  if (mib > 128) mib = 128;
  if (mib == 0) {
    IOLockUnlock(gRaInitLock);
    return;
  }
  for (uint32_t s = 0; s < kRaLockStripes; ++s) {
    gRaLocks[s] = IOLockAlloc();
    if (!gRaLocks[s]) {
      for (uint32_t j = 0; j < s; ++j) {
        IOLockFree(gRaLocks[j]);
        gRaLocks[j] = nullptr;
      }
      IOLockUnlock(gRaInitLock);
      return;
    }
  }
  const uint32_t targetSlabs = (mib * 1024U) / 64U;
  uint32_t sets = 1;
  while ((sets * 2U) * kRaWays <= targetSlabs) sets *= 2U;
  while (sets >= 32U) {
    const uint32_t totalSlabs = sets * kRaWays;
    const vm_size_t storageBytes = static_cast<vm_size_t>(totalSlabs) * kRaSlabBytes;
    const vm_size_t entryBytes = round_page(static_cast<vm_size_t>(totalSlabs) * sizeof(RaSlabEntry));
    vm_offset_t stor = 0, ents = 0;
    if (kmem_alloc(kernel_map, &stor, storageBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                   VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
      if (kmem_alloc(kernel_map, &ents, entryBytes,
                     static_cast<kma_flags_t>(KMA_KOBJECT | KMA_ZERO),
                     VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
        RaSlabEntry *e = reinterpret_cast<RaSlabEntry *>(ents);
        for (uint32_t i = 0; i < totalSlabs; ++i) e[i] = {};
        gRaCache.storage = reinterpret_cast<uint8_t *>(stor);
        gRaCache.entries = e;
        __atomic_store_n(&gRaCache.numSets, sets, __ATOMIC_RELEASE);
        IOLog("QcomUfs: read-ahead %u MiB (%u sets x %u ways x 64 KiB)\n",
              (totalSlabs * 64U) / 1024U, sets, kRaWays);
        break;
      }
      kmem_free(kernel_map, stor, storageBytes);
    }
    sets /= 2U;
  }
  IOLockUnlock(gRaInitLock);
}

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
static VrootTableCache gVrootCache = {};
static IOLock *gVrootLock = nullptr;
static uint32_t gVrootCacheMiB = 32;
static bool gVrootCacheParsed = false;

struct VrootKernelOps {
  void lock() { IOLockLock(gVrootLock); }
  void unlock() { IOLockUnlock(gVrootLock); }
  void sleep(void *event) { IOLockSleep(gVrootLock, event, THREAD_UNINT); }
  void wakeup(void *event) { IOLockWakeup(gVrootLock, event, false); }
  bool readPage(const VrootTable &table, uint64_t page, void *dst)
  {
    return QcomUfsInternal::read4k(0, table.firstLba + page, 1, dst) == kIOReturnSuccess;
  }
  bool sha256(const void *data, size_t bytes, uint8_t out[32])
  {
    return vr_xnu_crypto.sha256(data, bytes, out) != 0;
  }
};

static bool vrootCacheWanted(void)
{
  if (!gVrootCacheParsed) {
    uint32_t mib = 0;
    if (PE_parse_boot_argn("native-vroot-cache", &mib, sizeof(mib))) gVrootCacheMiB = mib;
    gVrootCacheParsed = true;
  }
  return gVrootCacheMiB != 0;
}

static bool vrootCacheReady(void)
{
  if (gVrootCache.count) return true;
  if (gVrootCacheMiB > UINT32_MAX / 256) return false;
  const uint32_t count = gVrootCacheMiB * 256;
  const vm_size_t pageBytes = static_cast<vm_size_t>(count) * 4096;
  const vm_size_t entryBytes = round_page(static_cast<vm_size_t>(count) * sizeof(VrootCacheEntry));
  vm_offset_t pages = 0, entries = 0;
  if (!gVrootLock && !(gVrootLock = IOLockAlloc())) return false;
  if (kmem_alloc(kernel_map, &pages, pageBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    return false;
  }
  if (kmem_alloc(kernel_map, &entries, entryBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_ZERO),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    kmem_free(kernel_map, pages, pageBytes);
    return false;
  }
  gVrootCache.pages = reinterpret_cast<uint8_t *>(pages);
  gVrootCache.entries = reinterpret_cast<VrootCacheEntry *>(entries);
  gVrootCache.count = count;
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, pageBytes + entryBytes, __ATOMIC_RELAXED);
  return true;
}
#endif

}  // namespace

extern "C" {
volatile uint32_t native_ufs_blocks_published = 0;
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_block_failures = 0;
volatile uint64_t native_ufs_verified_blocks = 0;
volatile uint64_t native_ufs_verified_hits = 0;
volatile uint64_t native_ufs_verify_ticks = 0;
volatile uint64_t native_ufs_read_ticks = 0;
volatile uint32_t native_ufs_integrity_failures = 0;
volatile uint64_t native_ufs_vroot_wired_bytes = 0;
}

class QcomUfs : public IOService {
  OSDeclareDefaultStructors(QcomUfs)
  bool startRoot(IOService *provider);
public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(QcomUfs, IOService)

class QcomUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(QcomUfsBlock)
  uint64_t absolute = 0;
  uint64_t bytes = 0;
  char label[32] = {};
  static constexpr unsigned kBounces = 16;
  static constexpr size_t kBounceBytes = 512U << 10;
  uint8_t *bounces[kBounces] = {};
  uint32_t bounceFree = 0;
  IOLock *windowLock = nullptr;
  bool online = false;

  uint8_t *takeBounce()
  {
    IOLockLock(windowLock);
    if (!bounceFree) {
      const uint64_t t0 = mach_absolute_time();
      while (!bounceFree) IOLockSleep(windowLock, &bounceFree, THREAD_UNINT);
      __atomic_fetch_add(&gBounceWaits, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&gBounceWaitTicks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
    }
    const unsigned k = static_cast<unsigned>(__builtin_ctz(bounceFree));
    bounceFree &= ~(1U << k);
    IOLockUnlock(windowLock);
    return bounces[k];
  }

  void giveBounce(uint8_t *buffer)
  {
    IOLockLock(windowLock);
    for (unsigned k = 0; k < kBounces; ++k) {
      if (bounces[k] == buffer) bounceFree |= 1U << k;
    }
    IOLockWakeup(windowLock, &bounceFree, true);
    IOLockUnlock(windowLock);
  }

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  bool verifiedReady = false;
  VrootTable table = {};
  vm_offset_t tableHashStorage = 0, tableIndexStorage = 0;
  vm_size_t tableHashBytes = 0, tableIndexBytes = 0;
  VerifiedBlockBitmap blockBitmap = {};
  vm_offset_t bitmapStorage = 0;
  vm_size_t bitmapBytes = 0;
  uint8_t envelopeDigest[48] = {};
  volatile bool envelopeDigestReady = false;
  bool cachedEnvelopeDigest(uint8_t out[48]);
  bool configureVerification();
  bool configureCachedTable(const uint8_t *manifest, uint64_t hashBytes);
  void allocateVerifiedBitmap();
#endif

public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume(const char *uuid, uint8_t *manifestDigest = nullptr);
  bool signedVolumeUuid(char out[37]) const;
#endif
  const char *windowLabel() const { return label; }
  bool configure(const char *name, uint64_t absoluteOffset, uint64_t size);
  bool start(IOService *provider) override;
  void free() override;
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("QcomUfs"); }
  char *getProductString() override { return label; }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("UFS LUN 0 userdata window, read-only"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override
  {
    *present = online;
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};

OSDefineMetaClassAndStructors(QcomUfsBlock, IOBlockStorageDevice)

bool QcomUfsBlock::configure(const char *name, uint64_t absoluteOffset, uint64_t size)
{
  if (!name || !ufsWindowGeometry(absoluteOffset, size)) return false;
  strlcpy(label, name, sizeof(label));
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc();
  if (!windowLock) return false;
  raCacheReady();
  for (unsigned k = 0; k < kBounces; ++k) {
    vm_offset_t addr = 0;
    if (kmem_alloc(kernel_map, &addr, kBounceBytes,
                   static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                   VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
      if (!k) return false;
      break;
    }
    bounces[k] = reinterpret_cast<uint8_t *>(addr);
    bounceFree |= 1U << k;
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  return configureVerification();
#else
  return true;
#endif
}

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
void QcomUfsBlock::allocateVerifiedBitmap()
{
  if (!vrootBitmapWanted() || bitmapStorage) return;
  const size_t raw = VerifiedBlockBitmap::requiredBytes(verified.block_count);
  if (!raw || raw > (64ULL << 20)) return;
  const vm_size_t rounded = round_page(static_cast<vm_size_t>(raw));
  vm_offset_t addr = 0;
  if (kmem_alloc(kernel_map, &addr, rounded,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA | KMA_ZERO),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    return;
  }
  bitmapStorage = addr;
  bitmapBytes = rounded;
  blockBitmap = {reinterpret_cast<uint64_t *>(addr), verified.block_count, verified.image_bytes, raw};
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, bitmapBytes, __ATOMIC_RELAXED);
}

bool QcomUfsBlock::configureCachedTable(const uint8_t *manifest, uint64_t hashBytes)
{
  constexpr size_t kSigned = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  static_assert(kSigned + VR_KEY_BYTES <= 4096, "header, signature and key share one page");
  gDiagnostic.stage = "policy allocation";
  verifiedStorageBytes = round_page(static_cast<vm_size_t>(4096));
  if (kmem_alloc(kernel_map, &verifiedStorage, verifiedStorageBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA | KMA_ZERO),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    verifiedStorage = 0;
    return false;
  }
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
  uint8_t *header = reinterpret_cast<uint8_t *>(verifiedStorage);
  uint8_t *key = header + 4096 - VR_KEY_BYTES;
  memcpy(header, manifest, kSigned);
  memcpy(key, verified_root_key, VR_KEY_BYTES);
  gDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect(kernel_map, verifiedStorage, verifiedStorageBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  gDiagnostic.stage = "owner signature";
  const int status = vr_open_header(header, kSigned, key, 1, &vr_xnu_crypto, &verified);
  gDiagnostic.verify = static_cast<uint32_t>(status);
  if (status != VR_OK || verified.image_bytes != bytes || verified.block_count * 32 != hashBytes) {
    return false;
  }

  gDiagnostic.stage = "policy table object";
  uint64_t lba = 0;
  if (!findPolicyTableLba(label, hashBytes, &lba)) return false;
  const uint64_t pages = (hashBytes + 4095) / 4096;
  tableHashBytes = round_page(static_cast<vm_size_t>(pages * 32));
  tableIndexBytes = round_page(static_cast<vm_size_t>(pages * sizeof(uint32_t)));
  gDiagnostic.stage = "policy page hash allocation";
  if (kmem_alloc(kernel_map, &tableHashStorage, tableHashBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    tableHashStorage = 0;
    return false;
  }
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, tableHashBytes, __ATOMIC_RELAXED);
  if (kmem_alloc(kernel_map, &tableIndexStorage, tableIndexBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA | KMA_ZERO),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    tableIndexStorage = 0;
    return false;
  }
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, tableIndexBytes, __ATOMIC_RELAXED);

  gDiagnostic.stage = "policy table object read";
  uint8_t *pageHashes = reinterpret_cast<uint8_t *>(tableHashStorage);
  uint8_t digest[32];
  if (!hashPolicyTable(lba, hashBytes, nullptr, pageHashes, nullptr, digest)) return false;
  gDiagnostic.stage = "owner signature and hash table";
  if (!vrootSame(digest, header + 88, 32)) {
    gDiagnostic.verify = VR_HASH_TABLE;
    return false;
  }
  gDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect(kernel_map, tableHashStorage, tableHashBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  gDiagnostic.stage = "policy table cache allocation";
  if (!vrootCacheReady()) return false;
  table.pageHashes = pageHashes;
  table.where = reinterpret_cast<uint32_t *>(tableIndexStorage);
  table.tableBytes = hashBytes;
  table.pages = pages;
  table.firstLba = lba;
  allocateVerifiedBitmap();
  verifiedReady = true;
  return true;
}

bool QcomUfsBlock::configureVerification()
{
  gDiagnostic.stage = "policy selection";
  gDiagnostic.windowBytes = bytes;
  gDiagnostic.policyCount = verified_root_policy_count;
  gDiagnostic.verify = 0xffffffff;
  const uint8_t *manifest = nullptr;
  uint64_t manifestBytes = 0;
  if (!verified_root_policy_count || verified_root_policy_count > 16) {
    gDiagnostic.stage = "policy count invalid";
    return false;
  }
  for (uint64_t index = 0; index < verified_root_policy_count; ++index) {
    const NativeVerifiedBlockPolicy &policy = verified_root_policies[index];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      gDiagnostic.stage = "policy envelope invalid";
      return false;
    }
    uint64_t imageBytes = 0;
    for (unsigned i = 0; i < 8; ++i) {
      imageBytes |= static_cast<uint64_t>(policy.manifest[24 + i]) << (8 * i);
    }
    if (imageBytes != bytes) continue;
    if (manifest) {
      gDiagnostic.stage = "duplicate capacity-matching policy";
      return false;
    }
    manifest = policy.manifest;
    manifestBytes = policy.manifestBytes;
  }
  if (!manifest) {
    gDiagnostic.stage = "no capacity-matching policy";
    return false;
  }
  const bool headerOnly = manifestBytes == VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  uint64_t hashBytes = 0;
  if (headerOnly) {
    uint64_t count = 0;
    for (unsigned i = 0; i < 8; ++i) count |= static_cast<uint64_t>(manifest[32 + i]) << (8 * i);
    if (!count || count > (UINT64_MAX - manifestBytes) / 32) {
      gDiagnostic.stage = "policy header block count";
      return false;
    }
    hashBytes = count * 32;
    if (vrootCacheWanted()) return configureCachedTable(manifest, hashBytes);
    manifestBytes += hashBytes;
  }
  gDiagnostic.stage = "policy storage";
  const vm_size_t tableBytes = round_page(static_cast<vm_size_t>(manifestBytes));
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - 4096) {
    gDiagnostic.stage = "policy size overflow";
    return false;
  }
  verifiedStorageBytes = tableBytes + 4096;
  gDiagnostic.stage = "policy allocation";
  if (kmem_alloc(kernel_map, &verifiedStorage, verifiedStorageBytes,
                 static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA),
                 VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    verifiedStorage = 0;
    return false;
  }
  __atomic_fetch_add(&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
  if (headerOnly) {
    memcpy(reinterpret_cast<void *>(verifiedStorage), manifest, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
    gDiagnostic.stage = "policy table object read";
    if (!readPolicyTable(label,
                         reinterpret_cast<uint8_t *>(verifiedStorage) + VR_HEADER_BYTES + VR_SIGNATURE_BYTES,
                         hashBytes)) {
      return false;
    }
  } else {
    memcpy(reinterpret_cast<void *>(verifiedStorage), manifest, manifestBytes);
  }
  uint8_t *key = reinterpret_cast<uint8_t *>(verifiedStorage + tableBytes);
  memcpy(key, verified_root_key, VR_KEY_BYTES);
  gDiagnostic.stage = "policy read-only protection";
  if (mach_vm_protect(kernel_map, verifiedStorage, verifiedStorageBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  gDiagnostic.stage = "owner signature and hash table";
  const int status = vr_open(reinterpret_cast<const uint8_t *>(verifiedStorage), manifestBytes, key, 1,
                             &vr_xnu_crypto, &verified);
  gDiagnostic.verify = static_cast<uint32_t>(status);
  verifiedReady = status == VR_OK && verified.hashes && verified.image_bytes == bytes;
  if (verifiedReady) allocateVerifiedBitmap();
  return verifiedReady;
}

bool QcomUfsBlock::cachedEnvelopeDigest(uint8_t out[48])
{
  if (!envelopeDigestReady) {
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocData(kDataMax));
    if (!buffer) return false;
    uint8_t whole[32], envelope[48];
    const uint8_t *header = reinterpret_cast<const uint8_t *>(verifiedStorage);
    const bool ok = hashPolicyTable(table.firstLba, table.tableBytes, buffer, nullptr, header, whole, envelope) &&
                    vrootSame(whole, header + 88, 32);
    IOFreeData(buffer, kDataMax);
    if (!ok) return false;
    memcpy(envelopeDigest, envelope, sizeof(envelope));
    __atomic_store_n(&envelopeDigestReady, true, __ATOMIC_RELEASE);
  }
  memcpy(out, envelopeDigest, sizeof(envelopeDigest));
  return true;
}

bool QcomUfsBlock::authenticatesVolume(const char *uuid, uint8_t *manifestDigest)
{
  if (!uuid || !online || !verifiedReady) return false;
  static const char hex[] = "0123456789ABCDEF";
  char expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) expected[at++] = '-';
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp(uuid, expected)) return false;
  if (manifestDigest && !verified.hashes) {
    if (!cachedEnvelopeDigest(manifestDigest)) return false;
  } else if (manifestDigest) {
    const uint64_t envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init(&context);
    SHA384_Update(&context, reinterpret_cast<const void *>(verifiedStorage), envelope);
    SHA384_Final(manifestDigest, &context);
  }
  return true;
}

bool QcomUfsBlock::signedVolumeUuid(char out[37]) const
{
  if (!verifiedReady) return false;
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out[at++] = '-';
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}
#endif

static void nt01RegistrationTime(const char *label, bool returned);
static volatile uint32_t gNt01WindowIo[2][2] = {};
static void nt01WindowIo(const char *label, unsigned phase)
{
  if (gNt01Mount) __atomic_fetch_add(&gNt01WindowIo[!strcmp(label, "OS") ? 0 : 1][phase], 1U, __ATOMIC_RELAXED);
}

bool QcomUfsBlock::start(IOService *provider)
{
  if (!bounceFree || !windowLock || !IOBlockStorageDevice::start(provider)) return false;
  OSDictionary *protocol = OSDictionary::withCapacity(2);
  OSString *location = OSString::withCString(kIOPropertyInternalKey);
  OSString *interconnect = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
  const bool identified = protocol && location && interconnect &&
                          protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location) &&
                          protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, interconnect) &&
                          setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
  OSSafeReleaseNULL(interconnect);
  OSSafeReleaseNULL(location);
  OSSafeReleaseNULL(protocol);
  if (!identified) return false;
  OSDictionary *characteristics = OSDictionary::withCapacity(1);
  OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
  if (characteristics && medium && characteristics->setObject(kIOPropertyMediumTypeKey, medium)) {
    setProperty(kIOPropertyDeviceCharacteristicsKey, characteristics);
  }
  OSSafeReleaseNULL(medium);
  OSSafeReleaseNULL(characteristics);
  online = true;
  registerService();
  nt01RegistrationTime(label, true);
  return true;
}

IOReturn QcomUfsBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                        IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength() < count * 512) {
    return kIOReturnBadArgument;
  }
  if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
  if (!online) return kIOReturnNotReady;
  struct Operations {
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
    const VrootTable *table;
    VerifiedBlockBitmap *bitmap;
#endif
    void lock() {}
    void unlock() {}
    IOReturn read(uint64_t lba, uint32_t blocks, void *out)
    {
      const uint64_t t0 = timerTicks();
      const IOReturn r = QcomUfsInternal::read4k(0, lba, blocks, out);
      __atomic_fetch_add(&native_ufs_read_ticks, timerTicks() - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify(uint64_t index, const void *data, size_t length)
    {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      if (bitmap && bitmap->isVerified(index, length)) {
        __atomic_fetch_add(&native_ufs_verified_hits, 1, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
      }
      const uint64_t t0 = timerTicks();
      int status;
      if (view->hashes) {
        status = vr_verify_block(view, index, data, length, &vr_xnu_crypto);
      } else {
        VrootKernelOps ops;
        status = vrootVerifyBlock(gVrootCache, ops, *table, *view, index, data, length, &vr_xnu_crypto);
      }
      __atomic_fetch_add(&native_ufs_verify_ticks, timerTicks() - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        gDiagnostic.stage = "read block integrity";
        gDiagnostic.verify = static_cast<uint32_t>(status);
        __atomic_fetch_add(&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      if (bitmap) bitmap->markVerified(index, length);
      __atomic_fetch_add(&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
#else
      (void)index;
      (void)data;
      (void)length;
#endif
      return kIOReturnSuccess;
    }
    IOReturn verifyRange(uint64_t firstBlock, uint32_t blockCount, const uint8_t *data, uint64_t windowBytes)
    {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      if (!blockCount) return kIOReturnSuccess;
      if (view->hashes || blockCount > 32U) {
        for (uint32_t idx = 0; idx < blockCount; ++idx) {
          const uint64_t wb = firstBlock + idx;
          const uint64_t off = wb * 4096ULL;
          if (off >= windowBytes) return kIOReturnBadArgument;
          const size_t len = static_cast<size_t>(windowBytes - off < 4096ULL ? windowBytes - off : 4096ULL);
          const IOReturn rc = verify(wb, data + static_cast<size_t>(idx) * 4096U, len);
          if (rc != kIOReturnSuccess) return rc;
        }
        return kIOReturnSuccess;
      }
      bool needHash[32] = {};
      bool anyUnverified = false;
      uint64_t cachedHits = 0;
      for (uint32_t idx = 0; idx < blockCount; ++idx) {
        const uint64_t wb = firstBlock + idx;
        const uint64_t off = wb * 4096ULL;
        if (off >= windowBytes) return kIOReturnBadArgument;
        const size_t len = static_cast<size_t>(windowBytes - off < 4096ULL ? windowBytes - off : 4096ULL);
        if (bitmap && bitmap->isVerified(wb, len)) {
          ++cachedHits;
        } else {
          needHash[idx] = true;
          anyUnverified = true;
        }
      }
      if (cachedHits) __atomic_fetch_add(&native_ufs_verified_hits, cachedHits, __ATOMIC_RELAXED);
      if (!anyUnverified) return kIOReturnSuccess;
      if (firstBlock >= view->block_count || blockCount > view->block_count - firstBlock) {
        gDiagnostic.stage = "read block integrity";
        gDiagnostic.verify = static_cast<uint32_t>(VR_BLOCK);
        __atomic_fetch_add(&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      const uint64_t t0 = timerTicks();
      uint8_t hashes[32 * 32];
      VrootKernelOps ops;
      if (!vrootTableEntries(gVrootCache, ops, *table, firstBlock, blockCount, hashes)) {
        __atomic_fetch_add(&native_ufs_verify_ticks, timerTicks() - t0, __ATOMIC_RELAXED);
        gDiagnostic.stage = "read block integrity";
        gDiagnostic.verify = static_cast<uint32_t>(VR_HASH_TABLE);
        __atomic_fetch_add(&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      uint64_t verifiedNow = 0;
      for (uint32_t idx = 0; idx < blockCount; ++idx) {
        if (!needHash[idx]) continue;
        const uint64_t wb = firstBlock + idx;
        const uint64_t off = wb * 4096ULL;
        const size_t len = static_cast<size_t>(windowBytes - off < 4096ULL ? windowBytes - off : 4096ULL);
        struct vr_view one = *view;
        one.hashes = &hashes[idx * 32U];
        one.image_bytes = view->image_bytes - wb * VR_BLOCK_BYTES;
        one.block_count = 1;
        const int status = vr_verify_block(&one, 0, data + static_cast<size_t>(idx) * 4096U, len, &vr_xnu_crypto);
        if (status != VR_OK) {
          __atomic_fetch_add(&native_ufs_verify_ticks, timerTicks() - t0, __ATOMIC_RELAXED);
          gDiagnostic.stage = "read block integrity";
          gDiagnostic.verify = static_cast<uint32_t>(status);
          __atomic_fetch_add(&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
          return kIOReturnNotPrivileged;
        }
        if (bitmap) bitmap->markVerified(wb, len);
        ++verifiedNow;
      }
      __atomic_fetch_add(&native_ufs_verify_ticks, timerTicks() - t0, __ATOMIC_RELAXED);
      if (verifiedNow) __atomic_fetch_add(&native_ufs_verified_blocks, verifiedNow, __ATOMIC_RELAXED);
#else
      (void)firstBlock;
      (void)blockCount;
      (void)data;
      (void)windowBytes;
#endif
      return kIOReturnSuccess;
    }
    uint64_t copy(uint64_t offset, const void *data, uint64_t length)
    {
      const uint64_t copied = buffer->writeBytes(offset, data, length);
      if (copied == length) __atomic_fetch_add(&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      return copied;
    }
  } operations = {
      buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      , &verified, &table, &blockBitmap
#endif
  };
  const uint64_t entered = mach_absolute_time();
  nt01WindowIo(label, 0);
  UfsWindowResult outcome = {kIOReturnSuccess, 0};
  if (raAvailable() && count * 512ULL <= kRaSlabBytes) {
    struct RaKernelOps {
      Operations &ops;
      void lock(uint32_t stripe) { IOLockLock(gRaLocks[stripe]); }
      void unlock(uint32_t stripe) { IOLockUnlock(gRaLocks[stripe]); }
      void sleep(uint32_t stripe, void *event) { IOLockSleep(gRaLocks[stripe], event, THREAD_UNINT); }
      void wakeup(uint32_t stripe, void *event) { IOLockWakeup(gRaLocks[stripe], event, false); }
      bool readSlab(uint64_t lba, uint32_t blocks, void *dst)
      {
        return ops.read(lba, blocks, dst) == kIOReturnSuccess;
      }
    } raOps = {operations};

    const uint64_t windowFirstLba = absolute / 4096;
    const uint64_t windowBlockCount = (bytes + 4095) / 4096;
    const uint64_t startByte = absolute + block * 512;
    uint64_t done = 0;
    uint64_t remaining = count * 512;
    IOReturn raStatus = kIOReturnSuccess;
    while (remaining) {
      const uint64_t curAbs = startByte + done;
      const uint64_t lba = curAbs / 4096;
      const uint64_t skip = curAbs % 4096;
      const uint64_t relBlock = lba - windowFirstLba;
      const uint64_t slabRel = relBlock & ~(uint64_t(kRaSlabBlocks) - 1);
      const uint64_t slabLba = windowFirstLba + slabRel;
      const uint32_t inSlab = static_cast<uint32_t>(relBlock - slabRel);
      const uint64_t leftInWin = windowBlockCount - slabRel;
      const uint32_t availBlocks = static_cast<uint32_t>(leftInWin < kRaSlabBlocks ? leftInWin : kRaSlabBlocks);
      const uint64_t wantBlocks64 = (skip + remaining + 4095) / 4096;
      const uint32_t slabAvailTail = availBlocks - inSlab;
      const uint32_t takeBlocks = wantBlocks64 < slabAvailTail ? static_cast<uint32_t>(wantBlocks64) : slabAvailTail;

      uint32_t slot = 0;
      const RaAcquireStatus acq = raAcquireSlab(gRaCache, raOps, slabLba, availBlocks, &slot);
      if (acq == RaAcquireStatus::IoError) {
        raStatus = kIOReturnIOError;
        break;
      }
      if (acq == RaAcquireStatus::Bypass) {
        uint8_t *b = takeBounce();
        raStatus = operations.read(lba, takeBlocks, b);
        if (raStatus == kIOReturnSuccess) {
          raStatus = operations.verifyRange(relBlock, takeBlocks, b, bytes);
        }
        if (raStatus == kIOReturnSuccess) {
          uint64_t usable = static_cast<uint64_t>(takeBlocks) * 4096 - skip;
          if (usable > remaining) usable = remaining;
          const uint64_t copied = operations.copy(done, b + skip, usable);
          done += copied;
          if (copied != usable) raStatus = kIOReturnIOError;
          else remaining -= usable;
        }
        giveBounce(b);
        if (raStatus != kIOReturnSuccess) break;
        continue;
      }

      const uint8_t *slabPtr = gRaCache.slabData(slot);
      raStatus = operations.verifyRange(relBlock, takeBlocks, slabPtr + static_cast<size_t>(inSlab) * 4096, bytes);
      if (raStatus == kIOReturnSuccess) {
        uint64_t usable = static_cast<uint64_t>(takeBlocks) * 4096 - skip;
        if (usable > remaining) usable = remaining;
        const uint64_t copied = operations.copy(done, slabPtr + static_cast<size_t>(inSlab) * 4096 + skip, usable);
        done += copied;
        if (copied != usable) raStatus = kIOReturnIOError;
        else remaining -= usable;
      }
      raReleaseSlab(gRaCache, raOps, slot);
      if (raStatus != kIOReturnSuccess) break;
    }
    outcome = {raStatus, done};
  } else if (!ufsWindowGeometry(absolute, bytes) || !count || block >= bytes / 512 || count > bytes / 512 - block) {
    outcome = {kIOReturnBadArgument, 0};
  } else {
    uint8_t *bounce = takeBounce();
    const uint64_t windowFirstLba = absolute / 4096;
    const uint64_t startByte = absolute + block * 512;
    uint64_t remaining = count * 512;
    while (remaining) {
      const uint64_t lba = (startByte + outcome.done) / 4096;
      const uint64_t skip = (startByte + outcome.done) % 4096;
      uint64_t blocks = (skip + remaining + 4095) / 4096;
      if (blocks > kBounceBytes / 4096) blocks = kBounceBytes / 4096;
      const uint32_t takeBlocks = static_cast<uint32_t>(blocks);
      outcome.status = operations.read(lba, takeBlocks, bounce);
      if (outcome.status != kIOReturnSuccess) break;
      for (uint32_t v = 0; v < takeBlocks; v += 32U) {
        const uint32_t batch = (takeBlocks - v > 32U) ? 32U : (takeBlocks - v);
        outcome.status = operations.verifyRange(
            lba - windowFirstLba + v, batch, bounce + static_cast<size_t>(v) * 4096U, bytes);
        if (outcome.status != kIOReturnSuccess) break;
      }
      if (outcome.status != kIOReturnSuccess) break;
      uint64_t usable = static_cast<uint64_t>(takeBlocks) * 4096 - skip;
      if (usable > remaining) usable = remaining;
      const uint64_t copied = operations.copy(outcome.done, bounce + skip, usable);
      if (copied > usable) {
        outcome.status = kIOReturnIOError;
        break;
      }
      outcome.done += copied;
      if (copied != usable) {
        outcome.status = kIOReturnIOError;
        break;
      }
      remaining -= usable;
    }
    giveBounce(bounce);
  }
  __atomic_fetch_add(&gWindowRequests, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(&gWindowBytes, outcome.done, __ATOMIC_RELAXED);
  __atomic_fetch_add(&gWindowTicks, mach_absolute_time() - entered, __ATOMIC_RELAXED);
  if (__builtin_expect(outcome.status != kIOReturnSuccess, 0)) {
    __atomic_fetch_add(&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gDiagnostic.result = static_cast<uint32_t>(outcome.status);
    recordDiagnosticFailure("root window read failed");
    static volatile uint32_t gWinErrLogs = 0;
    const uint32_t wn = __atomic_add_fetch(&gWinErrLogs, 1U, __ATOMIC_RELAXED);
    if (wn <= 16U) {
      IOLog("NT01_UFS_WIN_ERR #%u dev=%s blk=%llu cnt=%llu ra=%u rc=0x%x done=%llu/%llu\n",
            wn, label, static_cast<unsigned long long>(block), static_cast<unsigned long long>(count),
            (raAvailable() && count * 512ULL <= kRaSlabBytes) ? 1U : 0U,
            static_cast<uint32_t>(outcome.status),
            static_cast<unsigned long long>(outcome.done),
            static_cast<unsigned long long>(count * 512ULL));
    }
  }
  nt01WindowIo(label, 1);
  if (gNt01Mount) {
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
    boot_progress_poll();
#else
    if (boot_progress_poll) boot_progress_poll();
#endif
  }
  completion->action(completion->target, completion->parameter, outcome.status, outcome.done);
  return kIOReturnSuccess;
}

void QcomUfsBlock::free()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (bitmapStorage) {
    kmem_free(kernel_map, bitmapStorage, bitmapBytes);
    __atomic_fetch_sub(&native_ufs_vroot_wired_bytes, bitmapBytes, __ATOMIC_RELAXED);
    bitmapStorage = 0;
    bitmapBytes = 0;
    blockBitmap = {};
  }
  if (table.where) {
    VrootKernelOps ops;
    vrootTableDrop(gVrootCache, ops, table);
    table = {};
  }
  if (tableHashStorage) {
    kmem_free(kernel_map, tableHashStorage, tableHashBytes);
    __atomic_fetch_sub(&native_ufs_vroot_wired_bytes, tableHashBytes, __ATOMIC_RELAXED);
    tableHashStorage = 0;
  }
  if (tableIndexStorage) {
    kmem_free(kernel_map, tableIndexStorage, tableIndexBytes);
    __atomic_fetch_sub(&native_ufs_vroot_wired_bytes, tableIndexBytes, __ATOMIC_RELAXED);
    tableIndexStorage = 0;
  }
  if (verifiedStorage) {
    kmem_free(kernel_map, verifiedStorage, verifiedStorageBytes);
    __atomic_fetch_sub(&native_ufs_vroot_wired_bytes, verifiedStorageBytes, __ATOMIC_RELAXED);
    verifiedStorage = 0;
  }
  verifiedReady = false;
#endif
  for (unsigned k = 0; k < kBounces; ++k) {
    if (bounces[k]) kmem_free(kernel_map, reinterpret_cast<vm_offset_t>(bounces[k]), kBounceBytes);
    bounces[k] = nullptr;
  }
  bounceFree = 0;
  if (windowLock) {
    IOLockFree(windowLock);
    windowLock = nullptr;
  }
  IOBlockStorageDevice::free();
}

namespace {

QcomUfsBlock *gPendingDevice[4] = {};
unsigned gPending = 0;
bool gPendingAttached[4] = {};
char gPendingUuid[4][37] = {};
UfsRootPlan gPublicationPlan = {};
QcomUfs *gPendingProvider = nullptr;

static bool mediaWithUuidExists(const char *uuid, QcomUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  bool found = false;
  if (matching && properties && wanted && properties->setObject("UUID", wanted) &&
      matching->setObject("IOPropertyMatch", properties)) {
    OSIterator *iterator = IOService::getMatchingServices(matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast(IORegistryEntry, iterator->getNextObject());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver(
            media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor(*parents, window);
          parents->release();
        }
      }
      iterator->release();
    }
  }
  OSSafeReleaseNULL(wanted);
  OSSafeReleaseNULL(properties);
  OSSafeReleaseNULL(matching);
  return found;
}

static void captureMissingMedia(const char *uuid, IOService *window)
{
  int used = snprintf(gMediaText, sizeof(gMediaText), "Waiting for signed UUID %s\n", uuid);
  IORegistryIterator *children =
      window ? IORegistryIterator::iterateOver(window, gIOServicePlane, kIORegistryIterateRecursively)
             : nullptr;
  unsigned count = 0;
  while (children && used < int(sizeof(gMediaText)) - 160 && count++ < 8) {
    IOService *entry = OSDynamicCast(IOService, children->getNextObject());
    if (!entry) break;
    OSString *id = OSDynamicCast(OSString, entry->getProperty("UUID"));
    OSString *bsd = OSDynamicCast(OSString, entry->getProperty(kIOBSDNameKey));
    used += snprintf(gMediaText + used, sizeof(gMediaText) - used,
                     "%.32s %.12s busy=%u matched=%u uuid=%.36s\n",
                     entry->getMetaClass()->getClassName(), bsd ? bsd->getCStringNoCopy() : "-",
                     entry->getBusyState(),
                     entry->isInactive() ? 2u : (entry->getState() & kIOServiceMatchedState) ? 1u : 0u,
                     id ? id->getCStringNoCopy() : "-");
  }
  OSSafeReleaseNULL(children);
}

static void discardPendingWindow(unsigned index)
{
  QcomUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach(gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release();
}

}  // namespace

static UfsRootDiagnostics &gRootDiagnostic = QcomUfsInternal::gDiagnostic;
#define NativeUfsBlock QcomUfsBlock
#include "Nt01MediaObservation.h"
#include "Nt01MountedIdentity.h"
#undef NativeUfsBlock

static void publishThread(void *, wait_result_t)
{
  struct Operations {
    bool start(unsigned index)
    {
      QcomUfsBlock *device = gPendingDevice[index];
      gDiagnostic.stage = "root window service start";
      gDiagnostic.publicationPhase = static_cast<unsigned>(UfsRootPhase::Start);
      gDiagnostic.publicationWindow = index;
      if (!device->start(gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      if (gNt01Mount) {
        gNt01Record[30] |= 1U << index;
        nt01Progress(15);
      }
      IOLog("QcomUfs: published %s\n", device->windowLabel());
      return true;
    }
    bool wait(unsigned index)
    {
      QcomUfsBlock *device = gPendingDevice[index];
      const char *uuid = gPendingUuid[index];
      gDiagnostic.stage = "media publication";
      gDiagnostic.publicationPhase = static_cast<unsigned>(UfsRootPhase::Media);
      gDiagnostic.publicationWindow = index;
      bool ready = false;
      for (unsigned tick = 0; tick <= 300; ++tick) {
        ready = mediaWithUuidExists(uuid, device);
        if (ready || tick == 300) break;
        if (tick && tick % 50 == 0) {
          captureMissingMedia(uuid, device);
          IOLog("QcomUfs: %s volume %s still missing after %u s, window busy %u\n%s",
                device->windowLabel(), uuid, tick / 10, device->getBusyState(), gMediaText);
        }
        IOSleep(100);
      }
      IOLog("QcomUfs: %s volume %s %s\n", device->windowLabel(), uuid, ready ? "ready" : "not ready");
      if (!ready) {
        captureMissingMedia(uuid, device);
        IOLog("QcomUfs: media at timeout, window busy %u\n%s", device->getBusyState(), gMediaText);
      }
      if (gNt01Mount && ready) {
        gNt01Record[31] |= 1U << index;
        nt01Progress(15);
      }
      return ready;
    }
    void discard(unsigned index) { discardPendingWindow(index); }
  } operations;
  if (gNt01Mount && gPending == 2) {
    nt01RecordMedia(0);
    for (unsigned pos = 0; pos < gPublicationPlan.count; ++pos) {
      const unsigned index = gPublicationPlan.order[pos];
      if (!operations.start(index)) {
        for (unsigned k = gPublicationPlan.count; k > pos; --k) {
          operations.discard(gPublicationPlan.order[k - 1]);
        }
        nt01RecordMedia(0);
        recordDiagnosticFailure("read-only window failed to register");
        gPendingProvider->release();
        return;
      }
      nt01RecordMedia(0);
    }
    for (unsigned tick = 0; tick <= 300; ++tick) {
      unsigned matched = 0;
      for (unsigned i = 0; i < gPending; ++i) {
        if (mediaWithUuidExists(gPendingUuid[i], gPendingDevice[i])) matched |= 1U << i;
      }
      if (gNt01Record[31] != matched) {
        gNt01Record[31] = matched;
        nt01Progress(15);
      }
      if (!(tick % 5) || matched == 3) nt01RecordMedia(tick);
      if (matched == 3) {
        nt01Progress(16);
        break;
      }
      if (tick == 300) {
        recordDiagnosticFailure("read-only window media timeout");
        break;
      }
      IOSleep(100);
    }
    gPendingProvider->release();
    return;
  }
  const UfsRootPublicationResult result = ufsPublishRootWindows(operations, gPublicationPlan);
  if (gNt01Mount && result.phase == UfsRootPhase::Complete) nt01Progress(16);
  if (result.phase != UfsRootPhase::Complete) {
    gDiagnostic.result = result.phase == UfsRootPhase::Start ? kIOReturnIOError : kIOReturnTimeout;
    const char *reason =
        result.phase == UfsRootPhase::Start
            ? "root window service start failed"
            : (!strcmp(gPendingDevice[result.index]->windowLabel(), "SystemOS")
                   ? "SystemOS signed volume not found"
                   : "signed root window volume not found");
    IOLog("QcomUfs: root publisher stopped at window %u; published=%u\n", result.index, result.published);
    recordDiagnosticFailure(reason);
  }
  gPendingProvider->release();
}

extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
    vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

static void statsThread(void *argument, wait_result_t)
{
  const unsigned delay = static_cast<unsigned>(reinterpret_cast<uintptr_t>(argument));
  IOSleep(delay * 1000);
  panic("QCOM_UFS memory snapshot after %u s\n"
        "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
        "available=%u max_mem=%llx procs=%d blocks=%llu\n",
        delay, vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
        vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
        memorystatus_available_pages, max_mem, nprocs, native_ufs_block_reads);
}

static char gMediaReport[3000];
static void mediaReportThread(void *, wait_result_t)
{
  unsigned count = 0;
  for (unsigned tick = 0; tick < 200; tick++) {
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    count = 0;
    if (iterator) {
      while (iterator->getNextObject()) count++;
      iterator->release();
    }
    if (matching) matching->release();
    if (count >= 4) break;
    IOSleep(100);
  }
  IOSleep(500);
  int used = snprintf(gMediaReport, sizeof(gMediaReport),
                      "QCOM_UFS media report: published=%u reads=%llu failures=%llu media=%u\n",
                      native_ufs_blocks_published, native_ufs_block_reads, native_ufs_block_failures, count);
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
  while (iterator && used < int(sizeof(gMediaReport)) - 200) {
    IOService *media = OSDynamicCast(IOService, iterator->getNextObject());
    if (!media) break;
    OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *bsd = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSString *content = OSDynamicCast(OSString, media->getProperty("Content"));
    OSNumber *size = OSDynamicCast(OSNumber, media->getProperty("Size"));
    used += snprintf(gMediaReport + used, sizeof(gMediaReport) - used, "%s %s size=%llx uuid=%s\n",
                     bsd ? bsd->getCStringNoCopy() : "-", content ? content->getCStringNoCopy() : "-",
                     size ? size->unsigned64BitValue() : 0ULL, uuid ? uuid->getCStringNoCopy() : "-");
  }
  if (iterator) iterator->release();
  if (matching) matching->release();
  panic("%s", gMediaReport);
}

IOService *QcomUfs::probe(IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast(IOPlatformExpertDevice, provider)) {
    native_ufs_matched = 1;
    if (score) *score = 500;
    return this;
  }
  OSObject *property = provider->getProperty("compatible");
  OSData *data = OSDynamicCast(OSData, property);
  OSString *string = OSDynamicCast(OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *>(data->getBytesNoCopy());
    match = text && containsText(text, data->getLength(), "qcom,sm8550-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy();
    match = text && containsText(text, string->getLength(), "qcom,sm8550-ufshc");
  }
  if (!match) return nullptr;
  native_ufs_matched = 1;
  if (score) *score = 1000;
  return this;
}

bool QcomUfs::start(IOService *provider)
{
  unsigned probe = 0, rootMode = 0;
  PE_parse_boot_argn("native-ufs-probe", &probe, sizeof(probe));
  PE_parse_boot_argn("native-ufs-root", &rootMode, sizeof(rootMode));
  native_ufs_probe_requested = probe != 0;
  if ((!probe && !rootMode) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return false;

  unsigned diagnostic = 0;
  PE_parse_boot_argn("native-ufs-diagnostics", &diagnostic, sizeof(diagnostic));
  gDiagnosticEnabled = diagnostic == 1;
  gNt01Mount = rootMode == 1 && !probe;
  if (gNt01Mount) gNt01MountStart = timerTicks();
  if (probe == 15 || probe == 16 || gNt01Mount) {
    auto page = reinterpret_cast<volatile uint32_t *>(ml_io_map_wcomb(0xD7F80000ULL, 0x1000));
    if (!page) panic("NT01 LUN0 evidence map");
    gNt01Record = page + 0xf80 / 4;
    for (unsigned i = 0; i < 32; i++) gNt01Record[i] = 0;
    const uint32_t tag = page[0x1f0 / 4];
    gNt01Record[1] = tag;
    gNt01Record[2] = ~tag;
    nt01_family_attach(tag);
    nt01Progress(1);
    const char *why = "";
    if (!QcomUfsInternal::bringUp(&why, true)) {
      nt01Progress(gNt01Stage, why);
      panic("NT01 LUN0 transport: %s", why);
    }
    nt01Progress(6);
    const uint8_t cdb[10] = {0x25};
    uint32_t status = 0;
    if (QcomUfsInternal::scsiReadOnly(0, cdb, 10, true, 8, 200000, &status) != kIOReturnSuccess) {
      nt01Progress(6, "READ CAPACITY");
      panic("NT01 LUN0 capacity");
    }
    const uint8_t *data = QcomUfsInternal::slot0Data();
    const uint32_t last = QcomUfsInternal::readBe32(data), size = QcomUfsInternal::readBe32(data + 4);
    gNt01Record[5] = last;
    gNt01Record[6] = size;
    if (size != 4096 || last != 124002303U) {
      nt01Progress(6, "LUN geometry");
      panic("NT01 LUN0 geometry");
    }
    nt01Progress(7);
    Nt01PartitionEvidence obs = {};
    uint8_t *pair = static_cast<uint8_t *>(IOMalloc(8192));
    if (!pair) {
      nt01Progress(7, "scratch allocation");
      panic("NT01 GPT memory");
    }
    auto readFn = [](uint64_t lba, uint8_t *dst) {
      return QcomUfsInternal::read4k(0, lba, 1, dst) == kIOReturnSuccess;
    };
    const unsigned code = nt01IdentifyPartition(readFn, last, pair, pair + 4096, obs);
    gNt01Record[7] = code;
    const uint32_t *fields = reinterpret_cast<const uint32_t *>(&obs);
    for (unsigned i = 0; i < sizeof(obs) / 4; i++) gNt01Record[8 + i] = fields[i];
    if ((probe == 16 || gNt01Mount) && code == 0) {
      Nt01VolumeIdentity actual = {obs.first, obs.last, {}};
      memcpy(actual.partGuid, obs.guid, 16);
      Nt01VolumeEvidence volumes = {};
      nt01Progress(9);
      auto sha = [](const uint8_t *p, size_t n, uint8_t *digest) {
        SHA256_CTX context;
        SHA256_Init(&context);
        SHA256_Update(&context, p, n);
        SHA256_Final(digest, &context);
      };
      const unsigned verification =
          nt01VerifyVolumes(readFn, sha, actual, kApprovedNt01Partition, pair, volumes);
      gNt01Record[17] = verification;
      gNt01Record[18] = volumes.pagesRead;
      gNt01Record[19] = volumes.apsbLba[0];
      gNt01Record[20] = volumes.apsbLba[1];
      for (unsigned i = 0; i < 8; i++) {
        uint32_t word;
        memcpy(&word, reinterpret_cast<const uint8_t *>(volumes.uuid) + i * 4, 4);
        gNt01Record[21 + i] = word;
      }
      nt01Progress(10);
      IOFree(pair, 8192);
      if (gNt01Mount && verification == 0) {
        gNt01Record[29] = 0;
        gNt01Record[30] = 0;
        gNt01Record[31] = 0;
        nt01Progress(11);
        return startRoot(provider);
      }
      panic("NT01 partition identity result %u", verification);
    }
    IOFree(pair, 8192);
    nt01Progress(8);
    panic("NT01 LUN0 GPT survey %u", code);
  }
  if ((probe >= 2 && probe <= 9)) {
    QcomUfsInternal::probeAction(probe);
    return false;
  }
  if (probe == 10 || probe == 11) {
    const char *why = "";
    if (!QcomUfsInternal::bringUp(&why, false)) panic("QCOM_UFS probe%u: %s", probe, why);
    RootLayout *layout = static_cast<RootLayout *>(IOMalloc(sizeof(RootLayout)));
    if (!layout || !QcomUfsInternal::loadRootLayout(layout, &why, nullptr, 0, 0)) {
      panic("QCOM_UFS probe%u: %s", probe, why);
    }
    panic("QCOM_UFS probe%u userdata=%llx..%llx manifest=%u windows=%u",
          probe, layout->userdataFirst, layout->userdataLast, layout->manifestStatus, layout->windows);
  }
  if (probe == 14) {
    panic("QCOM_UFS early memory snapshot\n"
          "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
          "available=%u max_mem=%llx procs=%d",
          vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
          vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
          memorystatus_available_pages, max_mem, nprocs);
  }
  if (probe == 13) {
    unsigned delay = 12;
    PE_parse_boot_argn("native-ufs-stats-delay", &delay, sizeof(delay));
    if (!startRoot(provider)) panic("QCOM_UFS memory snapshot: root start failed");
    thread_t thread = nullptr;
    if (kernel_thread_start(statsThread, reinterpret_cast<void *>(static_cast<uintptr_t>(delay)), &thread) !=
        KERN_SUCCESS) {
      panic("QCOM_UFS memory snapshot: cannot start the thread");
    }
    thread_deallocate(thread);
    return true;
  }
  if (probe == 12) {
    if (!startRoot(provider)) {
      panic("QCOM_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(mediaReportThread, nullptr, &thread) != KERN_SUCCESS) {
      panic("QCOM_UFS media report: cannot start the report thread");
    }
    thread_deallocate(thread);
    return true;
  }
  if (rootMode && !probe) return startRoot(provider);
  return false;
}

bool QcomUfs::startRoot(IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  QcomUfsInternal::nt01Stage11Mark(0x1101u);
  if (!QcomUfsInternal::bringUp(&why, false)) {
    if (gNt01Mount) nt01Progress(11, why);
    recordDiagnosticFailure(why);
    IOLog("QcomUfs: root bring-up failed: %s\n", why);
    return false;
  }
  QcomUfsInternal::nt01Stage11Mark(0x1102u);
  if (!QcomUfsInternal::upgradeTransport(&why)) {
    if (gNt01Mount) nt01Progress(11, why);
    recordDiagnosticFailure(why);
    IOLog("QcomUfs: root transport upgrade failed: %s\n", why);
    return false;
  }
  QcomUfsInternal::nt01Stage11Mark(0x1113u);
  QcomUfsInternal::enableInterrupt();
  native_ufs_root_step = 2;
  QcomUfsInternal::nt01Stage11Mark(0x1117u);
  RootLayout *layout = static_cast<RootLayout *>(IOMalloc(sizeof(RootLayout)));
  if (!layout || !QcomUfsInternal::loadRootLayout(layout, &why,
                                                   gNt01Mount ? kApprovedNt01Partition.partGuid : nullptr,
                                                   gNt01Mount ? kApprovedNt01Partition.first : 0,
                                                   gNt01Mount ? kApprovedNt01Partition.last : 0)) {
    const char *reason = layout ? why : "root layout allocation failed";
    if (gNt01Mount) nt01Progress(11, reason);
    recordDiagnosticFailure(reason);
    IOLog("QcomUfs: root layout failed: %s\n", why);
    if (layout) IOFree(layout, sizeof(RootLayout));
    return false;
  }
  native_ufs_root_step = 3;
  if (layout->manifestStatus != 0) {
    if (gNt01Mount) nt01Progress(11, "root manifest rejected");
    recordDiagnosticFailure("root manifest rejected");
    IOLog("QcomUfs: no valid root manifest in userdata (status %u, magic %08x %08x)\n",
          layout->manifestStatus, layout->magic0, layout->magic1);
    IOFree(layout, sizeof(RootLayout));
    return false;
  }
  if (gNt01Mount) nt01Progress(12);
  QcomUfsInternal::setStoreGeometry(layout->userdataFirst, layout->userdataLast, layout->imageBytes,
                                    layout->gptEntriesLba, layout->gptHeaderCrc, layout->gptEntriesCrc,
                                    layout->gptEntryCount);
  QcomUfsInternal::setRootObjects(layout->objects, layout->object, layout->userdataFirst * 4096ULL);
  const char *names[4] = {};
  for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
  if (!ufsBuildRootPlan(names, layout->windows, gPublicationPlan)) {
    recordDiagnosticFailure("root windows require distinct OS and SystemOS");
    IOFree(layout, sizeof(RootLayout));
    return false;
  }
  if (!IOService::start(provider)) {
    recordDiagnosticFailure("root IOService start failed");
    IOFree(layout, sizeof(RootLayout));
    return false;
  }
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    QcomUfs *owner;
    RootLayout *layout;
    bool prepare(unsigned index)
    {
      gDiagnostic.stage = "root window allocation/configuration";
      gDiagnostic.publicationPhase = static_cast<unsigned>(UfsRootPhase::Prepare);
      gDiagnostic.publicationWindow = index;
      gDiagnostic.windowBytes = layout->window[index].size;
      QcomUfsBlock *device = OSTypeAlloc(QcomUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      const uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init(static_cast<OSDictionary *>(nullptr)) ||
          !device->configure(layout->window[index].name, absolute, layout->window[index].size)) {
        return false;
      }
      gDiagnostic.stage = "root window attachment";
      if (!device->attach(owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gDiagnostic.prepared = gPending;
      return true;
    }
    bool validate()
    {
      gDiagnostic.stage = "signed window identities";
      gDiagnostic.publicationPhase = static_cast<unsigned>(UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid(gPendingUuid[i])) return false;
        if (gNt01Mount) {
          gNt01Record[29] |= 1U << i;
          nt01Progress(13);
        }
        for (unsigned j = 0; j < i; ++j) {
          if (!strcmp(gPendingUuid[i], gPendingUuid[j])) return false;
        }
      }
      return true;
#else
      return false;
#endif
    }
    bool schedule()
    {
      gDiagnostic.stage = "root publisher thread";
      gDiagnostic.publicationPhase = static_cast<unsigned>(UfsRootPhase::Schedule);
      gDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain();
      if (gNt01Mount) nt01Progress(14);
      if (kernel_thread_start(publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release();
        return false;
      }
      thread_deallocate(thread);
      return true;
    }
    void discard(unsigned index) { discardPendingWindow(index); }
  } operations = {this, layout};
  const UfsRootPublicationResult result = ufsPrepareRootWindows(operations, layout->windows);
  IOFree(layout, sizeof(RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gDiagnostic.result = result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged
                         : result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources
                                                                  : kIOReturnError;
    IOLog("QcomUfs: root preparation failed phase=%u window=%u; nothing published\n",
          static_cast<unsigned>(result.phase), result.index);
    IOService::stop(provider);
    recordDiagnosticFailure(result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed"
                            : result.phase == UfsRootPhase::Identity ? "signed window identities rejected"
                                                                     : "root window preparation failed");
    return false;
  }
  nt01DiskBenchStart();
  if (kern_extmem_start_post_bench) kern_extmem_start_post_bench();
  return true;
}

void QcomUfs::stop(IOService *provider) { IOService::stop(provider); }

extern "C" {

#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
IOService *native_ufs_source_create(void) { return new QcomUfs; }
#endif

int native_ufs_block_authenticates(IOService *provider, const char *uuid, uint8_t *digest)
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  QcomUfsBlock *block = OSDynamicCast(QcomUfsBlock, provider);
  if (!block) return -1;
  return block->authenticatesVolume(uuid, digest) ? 1 : 0;
#else
  (void)provider; (void)uuid; (void)digest;
  return -1;
#endif
}

void native_ufs_progress_text(char *out, size_t size)
{
  if (!out || !size) return;
  UfsRootDiagnostics sample = gDiagnostic;
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics(out, size, sample,
                           native_ufs_root_failure ? native_ufs_root_failure : "waiting for root media",
                           "UFS ROOT PROGRESS");
  out[size - 1] = 0;
}

void nt01_ufs_pid1_snapshot(uint32_t out[16])
{
  auto load = [](const volatile uint64_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); };
  auto ms = [](uint64_t t) {
    uint64_t ns;
    absolutetime_to_nanoseconds(t, &ns);
    return static_cast<uint32_t>(ns / 1000000);
  };
  TransportStats st = {};
  snapshotTransportStats(&st);
  uint64_t freq = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  const uint64_t bytes = load(gWindowBytes);
  out[0] = 0x55465331;
  out[1] = static_cast<uint32_t>(load(gWindowRequests));
  out[2] = static_cast<uint32_t>(bytes);
  out[3] = static_cast<uint32_t>(bytes >> 32);
  out[4] = ms(load(gWindowTicks));
  out[5] = freq ? static_cast<uint32_t>(load(native_ufs_read_ticks) * 1000 / freq) : 0;
  out[6] = freq ? static_cast<uint32_t>(load(native_ufs_verify_ticks) * 1000 / freq) : 0;
  out[7] = ms(load(gBounceWaitTicks));
  for (unsigned i = 0; i < 5; ++i) out[8 + i] = static_cast<uint32_t>(st.waitRange[i]);
  out[13] = static_cast<uint32_t>(st.directCommands);
  out[14] = static_cast<uint32_t>(st.stagedCommands);
  out[15] = static_cast<uint32_t>(st.busyRetries);
}

void native_ufs_stats_text(char *out, size_t size)
{
  if (!out || !size) return;
  const auto us = [](uint64_t ticks) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return static_cast<unsigned long long>(ns / 1000);
  };
  const auto count = [](const volatile uint64_t &value) {
    return static_cast<unsigned long long>(__atomic_load_n(&value, __ATOMIC_RELAXED));
  };
  TransportStats st = {};
  snapshotTransportStats(&st);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  const unsigned long long verified = count(native_ufs_verified_blocks);
  const unsigned long long vbh = count(native_ufs_verified_hits);
  const VrootCacheStats &vt = gVrootCache.stats;
  const unsigned long long vtHits = count(vt.hits), vtMisses = count(vt.misses),
                           vtReads = count(vt.reads), vtEvictions = count(vt.evictions),
                           vtWaits = count(vt.waits), vtFailures = count(vt.failures),
                           vtPages = gVrootCache.count,
                           vtWiredKiB = count(native_ufs_vroot_wired_bytes) >> 10;
#else
  const unsigned long long verified = 0, vbh = 0, vtHits = 0, vtMisses = 0, vtReads = 0,
                           vtEvictions = 0, vtWaits = 0, vtFailures = 0, vtPages = 0, vtWiredKiB = 0;
#endif
  snprintf(out, size,
           "UFS direct=%llu staged=%llu busy=%llu long=%c/%u pauses=%llu/%lluus spins=%llu/%lluus yields=%llu "
           "done=%llu/%llu/%llu/%llu/%llu old=%llu/%x/%u takers=%u poison=%u/%x/%x irqs=%llu sleeps=%llu wakes=%llu/%lluus "
           "max=%lluus timeouts=%llu win=%llu/%lluM/%llums wait=%llu/%llums vb=%llu vt=%llu/%llu/%llu/%llu/%llu/%llu vtc=%llu/%llu vbh=%llu ra=%llu/%llu rd=%llums vf=%llums",
           static_cast<unsigned long long>(st.directCommands),
           static_cast<unsigned long long>(st.stagedCommands),
           static_cast<unsigned long long>(st.busyRetries),
           st.storeMaxKind ? static_cast<char>(st.storeMaxKind) : '-', st.storeMaxBlocks,
           static_cast<unsigned long long>(st.waitPauses), us(st.waitPauseTicks),
           static_cast<unsigned long long>(st.spinPauses), us(st.spinTicks),
           static_cast<unsigned long long>(st.waitYields),
           static_cast<unsigned long long>(st.waitRange[0]),
           static_cast<unsigned long long>(st.waitRange[1]),
           static_cast<unsigned long long>(st.waitRange[2]),
           static_cast<unsigned long long>(st.waitRange[3]),
           static_cast<unsigned long long>(st.waitRange[4]),
           us(st.oldestAgeTicks) / 1000, st.oldestOpcode, st.oldestSlot, st.waitersNow,
           st.poisoned ? 1U : 0U, st.poisoned ? gDiagnostic.result : 0U,
           st.poisoned ? gDiagnostic.opcode : 0U,
           count(native_ufs_irqs), count(native_ufs_irq_sleeps),
           static_cast<unsigned long long>(st.irqWakes), us(st.irqWakeTicks),
           us(st.irqWakeMaxTicks), static_cast<unsigned long long>(st.irqTimeouts),
           count(gWindowRequests), count(gWindowBytes) >> 20,
           us(count(gWindowTicks)) / 1000, count(gBounceWaits), us(count(gBounceWaitTicks)) / 1000,
           verified, vtHits, vtMisses, vtReads, vtEvictions, vtWaits, vtFailures, vtPages, vtWiredKiB, vbh,
           count(gRaCache.hits), count(gRaCache.misses),
           us(count(native_ufs_read_ticks)) / 1000, us(count(native_ufs_verify_ticks)) / 1000);
}

}  // extern "C"
