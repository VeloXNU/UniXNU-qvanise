// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm APPS SMMU (0x15000000) Stage-1 & stream-bypass takeover module.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/debug.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "FirmwareAttributes.h"
#include "QcomAppsSmmu.h"
#include "SmmuTakeover.h"

namespace {

constexpr uint32_t kDpuWindow = QCOM_APPS_SMMU_DPU_WINDOW;
constexpr uint32_t kDpuSlots = QCOM_APPS_SMMU_DPU_SLOTS;
constexpr uint32_t kDpuSlotBytes = QCOM_APPS_SMMU_DPU_SLOT_BYTES;
constexpr uint32_t kDpuSlotTables = kDpuSlotBytes >> 21;
// FSR fault bits (TF .. UUT, SS, MULTI); 0x600 is the format field.
constexpr uint32_t kDpuFaults = 0xc00001feU;

static inline uint32_t smmuRead32(uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<const volatile uint32_t *>(base + offset);
}

static inline void smmuWrite32(uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
}

static IOMemoryMap *gSmmuPrimaryMap = nullptr;
static uintptr_t gSmmuPrimaryVa = 0;

static uint64_t *gDpuTables = nullptr;
static uintptr_t gDpuCb = 0;
static IOLock *gDpuLock = nullptr;
static uintptr_t gDpuLiveCb = 0;
static bool gDpuSetupDone = false;

static uintptr_t gExtraSmmu = 0;
static uintptr_t gExtraCb = 0;
static unsigned gExtraBank = 0;
static IOMemoryMap *gExtraSmmuMap = nullptr;
static bool gExtraSetupDone = false;

static uintptr_t mapSmmuRegion(IOMemoryMap **keepOut)
{
  IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
      QCOM_APPS_SMMU_PHYS, QCOM_APPS_SMMU_SIZE, kIODirectionInOut);
  if (!desc) return 0;
  IOMemoryMap *map = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
  desc->release();
  if (!map) return 0;
  if (keepOut) *keepOut = map;
  return static_cast<uintptr_t>(map->getVirtualAddress());
}

static void dpuClean(const void *start, size_t length)
{
  for (size_t off = 0; off < length; off += 64) {
    __asm__ volatile("dc civac, %0" :: "r"(static_cast<const uint8_t *>(start) + off) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static bool dpuTlbFlush(uintptr_t cb)
{
  smmuWrite32(cb, 0x618, 0);
  smmuWrite32(cb, 0x7f0, 0);
  __asm__ volatile("dsb sy" ::: "memory");
  for (unsigned spin = 0; spin < 100000; ++spin) {
    if (!(smmuRead32(cb, 0x7f4) & 1U)) return true;
  }
  return false;
}

static void dpuEnable(uintptr_t smmu, uintptr_t cb, uint32_t bank, uint32_t oldSctlr)
{
  (void)smmu;
  const size_t bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
          static_cast<IOOptionBits>(kIOMemoryMapperNone),
      bytes, 4096);
  gDpuLock = IOLockAlloc();
  if (!tables || !gDpuLock) {
    native_ufs_dpu_state = 0xdead0002U;
    return;
  }
  uint64_t *l1 = static_cast<uint64_t *>(tables->getBytesNoCopy());
  const uint64_t pa = tables->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  bzero(l1, bytes);
  // Normal non-cacheable (attribute 0 = 0x44), non-shareable, AF, R/W.
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  l1[0] = pa | 3;
  l1[2] = 0x80000000ULL | attrs | 1;
  l1[3] = 0xc0000000ULL | attrs | 1;
  for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t) {
    l1[(kDpuWindow >> 21) + t] = (pa + (2 + t) * 4096ULL) | 3;
  }
  dpuClean(l1, bytes);
  const uint32_t old[5] = {
      smmuRead32(cb, 0x20), smmuRead32(cb, 0x24), smmuRead32(cb, 0x10),
      smmuRead32(cb, 0x30), smmuRead32(cb, 0x38),
  };
  gDpuLiveCb = cb;
  smmuWrite32(cb, 0x20, static_cast<uint32_t>(pa));
  smmuWrite32(cb, 0x24, static_cast<uint32_t>(pa >> 32));
  // TCR2: 48-bit PA, SEP=7 so IOVAs with bit 31 set do not sign-extend and fault.
  smmuWrite32(cb, 0x10, 5U | (7U << 15));
  smmuWrite32(cb, 0x30, 32U | (1U << 23));
  smmuWrite32(cb, 0x38, 0x44);
  __asm__ volatile("dsb sy" ::: "memory");
  volatile uint32_t *c = native_ufs_dpu_check;
  c[0] = smmuRead32(cb, 0x20);
  c[1] = smmuRead32(cb, 0x30);
  c[2] = smmuRead32(cb, 0x58);
  const auto undo = [&](uint32_t why) {
    smmuWrite32(cb, 0x0, oldSctlr);
    __asm__ volatile("dsb sy; isb" ::: "memory");
    smmuWrite32(cb, 0x20, old[0]);
    smmuWrite32(cb, 0x24, old[1]);
    smmuWrite32(cb, 0x10, old[2]);
    smmuWrite32(cb, 0x30, old[3]);
    smmuWrite32(cb, 0x38, old[4]);
    const uint32_t fsr = smmuRead32(cb, 0x58);
    if (fsr & (1U << 30)) smmuWrite32(cb, 0x8, 1);
    if (fsr & kDpuFaults) smmuWrite32(cb, 0x58, fsr);
    dpuTlbFlush(cb);
    native_ufs_dpu_state = why;
  };
  if (c[0] != static_cast<uint32_t>(pa) || c[1] != (32U | (1U << 23))) {
    undo(0xdead0003U);
    return;
  }
  if (!dpuTlbFlush(cb)) {
    undo(0xdead0004U);
    return;
  }
  smmuWrite32(cb, 0x0, 1U | (1U << 5) | (1U << 6));
  __asm__ volatile("dsb sy; isb" ::: "memory");
  // Watch active bootloader scanout fetches for 50 ms (no ATOS support on this block).
  uint32_t fsr = 0, us = 0;
  for (; us < 50000; us += 500) {
    fsr = smmuRead32(cb, 0x58);
    if (fsr & kDpuFaults) break;
    IODelay(500);
  }
  c[3] = fsr;
  c[7] = us;
  if (fsr & kDpuFaults) {
    c[4] = smmuRead32(cb, 0x60);
    c[5] = smmuRead32(cb, 0x64);
    c[6] = smmuRead32(cb, 0x68);
    undo(0xdead0005U);
    return;
  }
  gDpuTables = l1;
  gDpuCb = cb;
  native_ufs_dpu_state = 0x80000000U | bank;
}

}  // namespace

extern "C" {

volatile uint32_t native_ufs_extra_stream = 0;
uint8_t *native_ufs_extra_va = nullptr;
volatile uint32_t native_ufs_extra_uncached = 0;
volatile uint32_t native_ufs_extra_iova = 0;
volatile uint32_t native_ufs_extra_bytes = 0;
volatile uint32_t native_ufs_extra_atos[8] = {0, 0, 0, 0};
volatile uint32_t native_ufs_dpu_smmu[24] = {};
volatile uint32_t native_ufs_dpu_state = 0;
volatile uint32_t native_ufs_dpu_check[8] = {};

uintptr_t qcom_apps_smmu_map(void)
{
  if (!gSmmuPrimaryVa) {
    gSmmuPrimaryVa = mapSmmuRegion(&gSmmuPrimaryMap);
  }
  return gSmmuPrimaryVa;
}

uint64_t qcom_apps_smmu_dma_limit(uintptr_t smmu, bool wide)
{
  uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
  if (!smmu) return 0;
  const uint32_t idr2 = smmuRead32(smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = qcomSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits) return 0;
    const uint64_t width = bits >= 64 ? ~0ULL : (1ULL << bits);
    if (width < limit) limit = width;
  }
  return limit;
}

bool qcom_apps_smmu_host_reachable(uintptr_t smmu, uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!smmu) return false;
  const uint32_t idr2 = smmuRead32(smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = qcomSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}

bool qcom_apps_smmu_verify_stream_firmware(uintptr_t smmu, uint16_t stream_id, bool wide,
                                           uint64_t dma_phys, uint64_t dma_bytes,
                                           volatile uint32_t *record_out, uintptr_t *cb_va_out,
                                           uint64_t *dma_limit_out, const char **why_out)
{
  if (!smmu) {
    if (why_out) *why_out = "firmware SMMU map";
    return false;
  }
  const uint32_t id0 = smmuRead32(smmu, 0x20);
  const uint32_t id1 = smmuRead32(smmu, 0x24);
  const uint32_t id2 = smmuRead32(smmu, 0x28);
  const unsigned groups = id0 & 255;
  const unsigned banks = id1 & 255;
  const unsigned pages = 1U << (((id1 >> 28) & 7) + 1);
  if (!(id0 & (1U << 30)) || !(id2 & (1U << 12)) || (id1 >> 31) ||
      !groups || groups > 128 || !banks || (pages + banks) * 4096 > QCOM_APPS_SMMU_SIZE) {
    if (why_out) *why_out = "firmware SMMU geometry";
    return false;
  }
  unsigned matches = 0, users = 0;
  for (unsigned i = 0; i < groups; ++i) {
    const uint32_t smr = smmuRead32(smmu, 0x800 + 4 * i);
    if (!(smr & 0x80000000U)) continue;
    const uint32_t route = smmuRead32(smmu, 0xc00 + 4 * i);
    if (((smr ^ stream_id) & 0xffff & ~((smr >> 16) & 0x7fff)) == 0) {
      if (smr != (0x80000000U | stream_id) || route != 0) {
        if (why_out) *why_out = "firmware UFS routing";
        return false;
      }
      ++matches;
    }
    if ((route & 0x300ffU) == 0) ++users;
  }
  if (matches != 1 || !users) {
    if (why_out) *why_out = "firmware UFS match count";
    return false;
  }
  const uintptr_t cb = smmu + pages * 4096;
  const uint32_t sctlr = smmuRead32(cb, 0);
  const uint32_t cbar = smmuRead32(smmu, 0x1000);
  const uint32_t cba2r = smmuRead32(smmu, 0x1800);
  if (record_out) {
    record_out[23] = sctlr;
    record_out[24] = cbar;
    record_out[25] = cba2r;
  }
  if (!qcomSmmuFirmwareAttributesOk(sctlr, cbar, cba2r)) {
    if (why_out) *why_out = "firmware UFS translation";
    return false;
  }
  const uint64_t limit = qcom_apps_smmu_dma_limit(smmu, wide);
  if (!limit) {
    if (why_out) *why_out = "firmware UFS address width";
    return false;
  }
  if (!dma_phys || dma_phys >= limit || dma_bytes > limit - dma_phys) {
    if (why_out) *why_out = "firmware DMA range";
    return false;
  }
  if (record_out) {
    record_out[26] = static_cast<uint32_t>(dma_phys);
    record_out[27] = static_cast<uint32_t>(dma_phys >> 32);
    record_out[28] = static_cast<uint32_t>(dma_bytes);
  }
  if (cb_va_out) *cb_va_out = cb;
  if (dma_limit_out) *dma_limit_out = limit;
  return true;
}

bool qcom_apps_smmu_bypass_stream(uintptr_t smmu, uint16_t stream_id, uint32_t report[3],
                                  uint64_t dma_phys, uint64_t dma_bytes, QcomAppsSmmuDiag *diag_out)
{
  QcomAppsSmmuDiag local = {};
  if (!smmu) smmu = qcom_apps_smmu_map();
  if (!smmu) {
    local.stage = "SMMU mapping";
    local.error = "map failed";
    if (diag_out) *diag_out = local;
    return false;
  }
  QcomSmmuPlan plan = planQcomSmmu(stream_id, dma_phys, dma_bytes,
                                   [smmu](unsigned offset) { return smmuRead32(smmu, offset); });
  local.id1 = smmuRead32(smmu, 0x24);
  local.id2 = smmuRead32(smmu, 0x28);
  local.slot = plan.slot;
  local.bank = plan.bank;
  local.pages = plan.pages;
  if (plan.error) {
    local.stage = "SMMU planning";
    local.smr = plan.smr;
    local.s2cr = plan.s2cr;
    local.error = plan.error;
    if (diag_out) *diag_out = local;
    return false;
  }
  const unsigned bank = plan.bank, index = plan.slot;
  const uintptr_t cb = smmu + (plan.pages + bank) * 4096;
  const char *failure = configureQcomSmmu(
      plan, stream_id,
      [smmu](unsigned offset) { return smmuRead32(smmu, offset); },
      [smmu](unsigned offset, uint32_t value) {
        smmuWrite32(smmu, offset, value);
        __asm__ volatile("dsb sy" ::: "memory");
      });
  local.smr = smmuRead32(smmu, 0x800 + 4 * index);
  local.s2cr = smmuRead32(smmu, 0xc00 + 4 * index);
  local.cbar = smmuRead32(smmu, 0x1000 + 4 * bank);
  local.sctlr = smmuRead32(cb, 0x0);
  local.cba2r = smmuRead32(smmu, 0x1800 + 4 * bank);
  local.gfsr = smmuRead32(smmu, 0x48);
  local.fsr = smmuRead32(cb, 0x58);
  if (failure) {
    local.stage = "SMMU readback";
    local.error = failure;
    if (diag_out) *diag_out = local;
    return false;
  }
  if (report) {
    report[0] = index | (bank << 16);
    report[1] = local.cbar;
    report[2] = local.sctlr;
  }
  if (diag_out) *diag_out = local;
  return true;
}

void qcom_apps_smmu_setup_dpu(uintptr_t smmu)
{
  if (gDpuSetupDone) return;
  uint32_t dpu = 0, scanout = 0;
  PE_parse_boot_argn("dpu", &dpu, sizeof(dpu));
  PE_parse_boot_argn("dpu-scanout", &scanout, sizeof(scanout));
  if (!dpu && !scanout) return;
  if (dpu < 2 && !scanout) return;
  if (!smmu) smmu = qcom_apps_smmu_map();
  if (!smmu) {
    if (scanout) native_ufs_dpu_state = 0xdead0001U;
    return;
  }
  gDpuSetupDone = true;
  const uint32_t idr0 = smmuRead32(smmu, 0x20), idr1 = smmuRead32(smmu, 0x24);
  const unsigned groups = (idr0 & 255) > 128 ? 128 : (idr0 & 255), banks = idr1 & 255;
  const unsigned pages = 1U << (((idr1 >> 28) & 7) + 1);
  native_ufs_dpu_smmu[1] = smmuRead32(smmu, 0x0);
  native_ufs_dpu_smmu[2] = idr0;
  native_ufs_dpu_smmu[3] = idr1;
  unsigned valid = 0;
  for (unsigned k = 0; k < 2; ++k) native_ufs_dpu_smmu[4 + 9 * k] = 0xffffffffU;
  for (unsigned i = 0; i < groups; ++i) {
    const uint32_t smr = smmuRead32(smmu, 0x800 + 4 * i);
    if (!(smr & 0x80000000U)) continue;
    ++valid;
    const uint32_t mask = (smr >> 16) & 0x7fff;
    for (unsigned k = 0; k < 2; ++k) {
      volatile uint32_t *r = &native_ufs_dpu_smmu[4 + 9 * k];
      if (r[0] != 0xffffffffU || ((smr ^ (0x1c00U + 2 * k)) & 0x7fff & ~mask)) continue;
      const uint32_t s2cr = smmuRead32(smmu, 0xc00 + 4 * i), bank = s2cr & 255;
      r[0] = i | (bank << 16);
      r[1] = smr;
      r[2] = s2cr;
      if (((s2cr >> 16) & 3) == 0 && bank < banks && (pages + banks) * 4096 <= QCOM_APPS_SMMU_SIZE) {
        const uintptr_t cb = smmu + (pages + bank) * 4096;
        r[3] = smmuRead32(smmu, 0x1000 + 4 * bank);
        r[4] = smmuRead32(smmu, 0x1800 + 4 * bank);
        r[5] = smmuRead32(cb, 0x0);
        r[6] = smmuRead32(cb, 0x20);
        r[7] = smmuRead32(cb, 0x24);
        r[8] = smmuRead32(cb, 0x30);
        native_ufs_dpu_smmu[22 + k] = smmuRead32(cb, 0x58);
      }
    }
  }
  native_ufs_dpu_smmu[0] = 0x80000000U | groups | (valid << 8) | (banks << 16);
  const uint32_t found = native_ufs_dpu_smmu[4], bank = found >> 16;
  if (scanout && found != 0xffffffffU && bank < banks &&
      ((native_ufs_dpu_smmu[6] >> 16) & 3) == 0 &&
      !(native_ufs_dpu_smmu[9] & 1) &&
      ((native_ufs_dpu_smmu[7] >> 16) & 3) == 1) {
    dpuEnable(smmu, smmu + (pages + bank) * 4096, bank, native_ufs_dpu_smmu[9]);
  } else if (scanout) {
    native_ufs_dpu_state = 0xdead0001U;
  }
  if (scanout) {
    IOLog("NT01_DPU st=0x%x s0=0x%x smr=0x%x s2=0x%x cb=0x%x sc=0x%x\n",
          native_ufs_dpu_state, native_ufs_dpu_smmu[0], native_ufs_dpu_smmu[5],
          native_ufs_dpu_smmu[6], native_ufs_dpu_smmu[7], native_ufs_dpu_smmu[9]);
  }
}

void qcom_apps_smmu_setup_extra(uintptr_t smmu, uint32_t reserved_bank)
{
  if (gExtraSetupDone) return;
  uint32_t wifi = 0;
  if (!PE_parse_boot_argn("wifi", &wifi, sizeof(wifi)) || wifi < 2) return;
  if (!smmu) smmu = qcom_apps_smmu_map();
  if (!smmu) return;
  gExtraSetupDone = true;

  uint32_t extraReport[3] = {0, 0, 0};
  QcomAppsSmmuDiag diag = {};
  if (!qcom_apps_smmu_bypass_stream(smmu, 0x1401, extraReport, 0x9c900000ULL, 8ULL << 20, &diag)) {
    panic("QCOM_APPS_SMMU extra: %s slot=%u smr=%x s2cr=%x",
          diag.error ? diag.error : "unknown", diag.slot, diag.smr, diag.s2cr);
  }
  if (!gExtraSmmuMap) {
    mapSmmuRegion(&gExtraSmmuMap);
  }
  constexpr uint32_t kExtraIova = 0x10000000U, kExtraBlocks = 64, kBlock = 2U << 20;
  IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
          static_cast<IOOptionBits>(kIOMemoryMapperNone),
      (kExtraBlocks + 1) * kBlock, kBlock);
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) |
          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
          static_cast<IOOptionBits>(kIOMemoryMapperNone),
      8192, 4096);
  const uint32_t extraBank = extraReport[0] >> 16;
  if (buffer && tables && extraBank != reserved_bank) {
    uint8_t *bva = static_cast<uint8_t *>(buffer->getBytesNoCopy());
    uint64_t bpa = buffer->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    const uint64_t shift = (kBlock - (bpa & (kBlock - 1))) & (kBlock - 1);
    bva += shift;
    bpa += shift;
    bzero(buffer->getBytesNoCopy(), (kExtraBlocks + 1) * kBlock);
    uint64_t *l1 = static_cast<uint64_t *>(tables->getBytesNoCopy());
    uint64_t *l2 = l1 + 512;
    bzero(l1, 8192);
    const uint64_t tablesPa = tables->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    l1[0] = (tablesPa + 4096) | 3;
    uint32_t attr = 0;
    PE_parse_boot_argn("wifi-attr", &attr, sizeof(attr));
    const uint64_t share = attr == 1 ? 0 : (3ULL << 8);
    for (uint32_t i = 0; i < kExtraBlocks; ++i) {
      l2[(kExtraIova >> 21) + i] =
          (bpa + i * kBlock) | (1ULL << 11) | (1ULL << 10) | share | (1ULL << 6) | 1;
    }
    dpuClean(l1, 8192);
    const unsigned pages = 1U << (((smmuRead32(smmu, 0x24) >> 28) & 7) + 1);
    const uintptr_t cb = smmu + (pages + extraBank) * 4096;
    smmuWrite32(cb, 0x0, 0);
    smmuWrite32(cb, 0x20, static_cast<uint32_t>(tablesPa));
    smmuWrite32(cb, 0x24, static_cast<uint32_t>(tablesPa >> 32));
    smmuWrite32(cb, 0x10, 5);
    smmuWrite32(cb, 0x30, 32U | (1U << 23));
    smmuWrite32(cb, 0x38, attr == 1 ? 0x44 : 0xff);
    smmuWrite32(cb, 0x618, 0);
    smmuWrite32(cb, 0x7f0, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    smmuWrite32(cb, 0x0, 1U | (1U << 5) | (1U << 6));
    __asm__ volatile("dsb sy; isb" ::: "memory");
    gExtraSmmu = smmu;
    gExtraCb = cb;
    gExtraBank = extraBank;
    {
      uint32_t tested = 0, faults = 0, wrong = 0, first = 0;
      for (uint64_t iova = kExtraIova;
           iova < kExtraIova + static_cast<uint64_t>(kExtraBlocks) * kBlock;
           iova += 4096) {
        smmuWrite32(cb, 0x800, static_cast<uint32_t>(iova));
        smmuWrite32(cb, 0x804, 0);
        uint32_t spin = 0;
        while ((smmuRead32(cb, 0x8f0) & 1U) && ++spin < 100000) {}
        if (spin >= 100000) {
          native_ufs_extra_atos[3] = 0xdead0000U | tested;
          break;
        }
        const uint32_t parLo = smmuRead32(cb, 0x50), parHi = smmuRead32(cb, 0x54);
        ++tested;
        if (tested == 1) {
          native_ufs_extra_atos[4] = parLo;
          native_ufs_extra_atos[5] = parHi;
          native_ufs_extra_atos[6] = static_cast<uint32_t>(bpa);
          native_ufs_extra_atos[7] = static_cast<uint32_t>(bpa >> 32);
        }
        if (parLo & 1U) {
          if (!faults++) first = static_cast<uint32_t>(iova);
          continue;
        }
        const uint64_t pa = ((static_cast<uint64_t>(parHi) << 32) | parLo) & 0x0000fffffffff000ULL;
        if (pa != ((bpa + (iova - kExtraIova)) & ~0xfffULL)) {
          if (!wrong++ && !first) first = static_cast<uint32_t>(iova);
        }
      }
      native_ufs_extra_atos[0] = tested;
      native_ufs_extra_atos[1] = faults;
      native_ufs_extra_atos[2] = wrong;
      if (native_ufs_extra_atos[3] == 0) native_ufs_extra_atos[3] = first;
    }
    dpuClean(buffer->getBytesNoCopy(), (kExtraBlocks + 1) * static_cast<size_t>(kBlock));
    IOMemoryMap *wc = buffer->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    native_ufs_extra_va =
        wc ? reinterpret_cast<uint8_t *>(wc->getVirtualAddress()) +
                 (bva - static_cast<uint8_t *>(buffer->getBytesNoCopy()))
           : bva;
    native_ufs_extra_uncached = wc != nullptr;
    native_ufs_extra_bytes = kExtraBlocks * kBlock;
    native_ufs_extra_iova = kExtraIova;
  }
  native_ufs_extra_stream = 0x80000000U | extraReport[0];
}

uint32_t native_ufs_dpu_live(unsigned reg)
{
  return gDpuLiveCb ? smmuRead32(gDpuLiveCb, reg ? 0x58 : 0x0) : 0xffffffffU;
}

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096) return 0;
  uint64_t *l3 = gDpuTables + 1024 + static_cast<size_t>(slot) * kDpuSlotTables * 512;
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfff)) return 0;
    l3[i] = i < count ? (pages[i] | attrs | 3) : 0;
  }
  dpuClean(l3, kDpuSlotTables * 4096);
  IOLockLock(gDpuLock);
  const bool synced = dpuTlbFlush(gDpuCb);
  IOLockUnlock(gDpuLock);
  return synced ? kDpuWindow + slot * kDpuSlotBytes : 0;
}

int native_ufs_extra_fault(uint32_t *out)
{
  if (!gExtraSmmu || !gExtraCb) return 0;
  out[0] = smmuRead32(gExtraSmmu, 0x48);
  out[1] = smmuRead32(gExtraSmmu, 0x50);
  out[2] = smmuRead32(gExtraCb, 0x58);
  out[3] = smmuRead32(gExtraCb, 0x60);
  out[4] = smmuRead32(gExtraCb, 0x64);
  out[5] = smmuRead32(gExtraCb, 0x68);
  out[6] = smmuRead32(gExtraCb, 0x0);
  out[7] = smmuRead32(gExtraCb, 0x30);
  out[8] = smmuRead32(gExtraCb, 0x20);
  out[9] = smmuRead32(gExtraSmmu, 0x1000 + 4 * gExtraBank);
  return 1;
}

}  // extern "C"
