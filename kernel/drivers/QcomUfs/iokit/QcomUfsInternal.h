// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal bridge between QcomUfsTransport.cpp (UFSHCI engine, DMA, slots, IRQ,
// GPT/store/log/part) and QcomUfsIOKit.cpp (IOService/IOBlockStorageDevice +
// Verified-Root block authentication & publication). No public symbol conflicts.
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>
#include <stddef.h>

#include "RootDiagnostics.h"
#include "RootLayoutTypes.h"
#include "UfsTransportLayout.h"

namespace QcomUfsInternal {

// Bring-up / IRQ / upgrade
bool bringUp(const char **why, bool observationOnly);
bool upgradeTransport(const char **why);
void enableInterrupt(void);
void probeAction(unsigned probe);

// Core UFS I/O operations
IOReturn read4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *dst);
IOReturn write4k(uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false);
IOReturn scsiReadOnly(uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost,
                      uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus);

// Host state accessors (no raw MMIO details exposed to IOKit layer)
bool isReady(void);
bool isPoisoned(void);
const uint8_t *slot0Data(void);
uint32_t readBe32(const uint8_t *at);
uint64_t dmaPhys(void);
uint32_t dmaSize(void);

// Layout, policy table, and store geometry
bool loadRootLayout(RootLayout *layout, const char **why, const uint8_t *approvedGuid,
                    uint64_t approvedFirst, uint64_t approvedLast);
bool readPolicyTable(const char *window, uint8_t *table, uint64_t tableBytes);
bool hashPolicyTable(uint64_t lba, uint64_t hashBytes, uint8_t *buffer, uint8_t *pageHashes,
                     const uint8_t *header, uint8_t whole[32], uint8_t *envelope = nullptr);
void setStoreGeometry(uint64_t first, uint64_t last, uint64_t imageBytes,
                      uint64_t entriesLba, uint32_t headerCrc, uint32_t entriesCrc, uint32_t entryCount);
void setRootObjects(uint32_t count, const RootWindow *objects, uint64_t baseOffsetBytes);
bool findPolicyTableLba(const char *window, uint64_t tableBytes, uint64_t *lba);
void formatPolicyBufferAndVerify(void);  // placeholder sentinel unused

// Shared diagnostic & progress state
extern UfsRootDiagnostics gDiagnostic;
extern bool gDiagnosticEnabled;
extern volatile uint32_t *gNt01Record;
extern bool gNt01Mount;
extern uint64_t gNt01MountStart;
extern uint32_t gNt01Stage;
extern char gDiagnosticText[2500];
extern char gMediaText[1000];
void recordDiagnosticFailure(const char *reason);
void nt01Progress(uint32_t stage, const char *why = nullptr);
void nt01Stage11Mark(uint32_t sub, uint64_t detail = 0);

// Snapshot transport counters for native_ufs_stats_text / nt01_ufs_pid1_snapshot
struct TransportStats {
  uint64_t directCommands;
  uint64_t stagedCommands;
  uint64_t busyRetries;
  uint32_t storeMaxKind;
  uint32_t storeMaxBlocks;
  uint64_t waitPauses;
  uint64_t waitPauseTicks;
  uint64_t spinPauses;
  uint64_t spinTicks;
  uint64_t waitYields;
  uint64_t waitRange[5];
  uint64_t oldestAgeTicks;
  uint32_t oldestOpcode;
  uint32_t oldestSlot;
  uint32_t waitersNow;
  bool poisoned;
  uint64_t irqWakes;
  uint64_t irqWakeTicks;
  uint64_t irqWakeMaxTicks;
  uint64_t irqTimeouts;
};
void snapshotTransportStats(TransportStats *out);

}  // namespace QcomUfsInternal
