// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable 4-way set-associative 64 KiB slab read-ahead cache for UFS block reads.
// Zero IOKit/XNU dependencies so it compiles and tests identically on Linux/macOS host.
#pragma once

#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t kRaSlabBlocks = 16;  // 64 KiB = 4 ARM64 16 KiB VM pages
static constexpr size_t kRaSlabBytes = static_cast<size_t>(kRaSlabBlocks) * 4096U;
static constexpr uint32_t kRaWays = 4;
static constexpr uint32_t kRaLockStripes = 16;

struct RaSlabEntry {
  uint64_t slabLba = UINT64_MAX;
  uint32_t validBlocks = 0;
  uint32_t readers = 0;
  uint64_t lruTick = 0;
  bool filling = false;
  bool failed = false;
};

enum class RaAcquireStatus { Hit, Filled, Bypass, IoError };

struct ReadAheadCache {
  uint8_t *storage = nullptr;
  RaSlabEntry *entries = nullptr;
  uint32_t numSets = 0;  // must be a power of 2
  uint64_t stripeTicks[kRaLockStripes] = {};
  volatile uint64_t hits = 0;
  volatile uint64_t misses = 0;
  volatile uint64_t bypasses = 0;

  bool ready() const { return storage && entries && numSets; }
  const uint8_t *slabData(uint32_t slot) const
  {
    return storage + static_cast<size_t>(slot) * kRaSlabBytes;
  }
};

template <class Ops>
static RaAcquireStatus raAcquireSlab(ReadAheadCache &cache, Ops &ops, uint64_t slabLba,
                                     uint32_t fillBlocks, uint32_t *slotOut)
{
  if (!cache.ready() || !fillBlocks || fillBlocks > kRaSlabBlocks) return RaAcquireStatus::Bypass;
  const uint32_t set = static_cast<uint32_t>((slabLba / kRaSlabBlocks) & (cache.numSets - 1));
  const uint32_t stripe = set & (kRaLockStripes - 1);
  const uint32_t base = set * kRaWays;
  uint32_t slot = UINT32_MAX;

  ops.lock(stripe);
  for (;;) {
    int match = -1;
    for (uint32_t w = 0; w < kRaWays; ++w) {
      if (cache.entries[base + w].slabLba == slabLba) {
        match = static_cast<int>(w);
        break;
      }
    }
    if (match >= 0) {
      RaSlabEntry &e = cache.entries[base + static_cast<uint32_t>(match)];
      if (e.filling) {
        ops.sleep(stripe, &e);
        continue;
      }
      if (!e.failed && e.validBlocks >= fillBlocks) {
        ++e.readers;
        e.lruTick = ++cache.stripeTicks[stripe];
        ops.unlock(stripe);
        __atomic_fetch_add(&cache.hits, 1, __ATOMIC_RELAXED);
        *slotOut = base + static_cast<uint32_t>(match);
        return RaAcquireStatus::Hit;
      }
      if (e.readers == 0) {
        e.filling = true;
        e.failed = false;
        e.validBlocks = 0;
        e.lruTick = ++cache.stripeTicks[stripe];
        slot = base + static_cast<uint32_t>(match);
        ops.unlock(stripe);
        break;
      }
      ops.unlock(stripe);
      __atomic_fetch_add(&cache.bypasses, 1, __ATOMIC_RELAXED);
      return RaAcquireStatus::Bypass;
    }

    int victim = -1;
    for (uint32_t w = 0; w < kRaWays; ++w) {
      const RaSlabEntry &e = cache.entries[base + w];
      if (e.readers != 0 || e.filling) continue;
      if (e.slabLba == UINT64_MAX) {
        victim = static_cast<int>(w);
        break;
      }
      if (victim < 0 || e.lruTick < cache.entries[base + static_cast<uint32_t>(victim)].lruTick) {
        victim = static_cast<int>(w);
      }
    }
    if (victim < 0) {
      ops.unlock(stripe);
      __atomic_fetch_add(&cache.bypasses, 1, __ATOMIC_RELAXED);
      return RaAcquireStatus::Bypass;
    }
    slot = base + static_cast<uint32_t>(victim);
    RaSlabEntry &v = cache.entries[slot];
    v.slabLba = slabLba;
    v.validBlocks = 0;
    v.filling = true;
    v.failed = false;
    v.lruTick = ++cache.stripeTicks[stripe];
    ops.unlock(stripe);
    break;
  }

  const bool ok = ops.readSlab(slabLba, fillBlocks, cache.storage + static_cast<size_t>(slot) * kRaSlabBytes);
  ops.lock(stripe);
  RaSlabEntry &v = cache.entries[slot];
  v.filling = false;
  if (ok) {
    v.validBlocks = fillBlocks;
    v.readers = 1;
    v.failed = false;
  } else {
    v.slabLba = UINT64_MAX;
    v.validBlocks = 0;
    v.failed = true;
  }
  ops.wakeup(stripe, &v);
  ops.unlock(stripe);

  if (ok) {
    __atomic_fetch_add(&cache.misses, 1, __ATOMIC_RELAXED);
    *slotOut = slot;
    return RaAcquireStatus::Filled;
  }
  return RaAcquireStatus::IoError;
}

template <class Ops>
static void raReleaseSlab(ReadAheadCache &cache, Ops &ops, uint32_t slot)
{
  const uint32_t stripe = (slot / kRaWays) & (kRaLockStripes - 1);
  ops.lock(stripe);
  if (cache.entries[slot].readers > 0) --cache.entries[slot].readers;
  ops.unlock(stripe);
}
