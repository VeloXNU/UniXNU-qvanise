// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "ReadAheadCache.h"

namespace {

struct MockOps {
  std::mutex mu[kRaLockStripes];
  std::condition_variable cv[kRaLockStripes];
  std::vector<uint8_t> backing;
  uint64_t backingBlocks = 0;
  bool failNext = false;
  uint64_t ioCalls = 0;

  void lock(uint32_t s) { mu[s].lock(); }
  void unlock(uint32_t s) { mu[s].unlock(); }
  void sleep(uint32_t s, void *)
  {
    std::unique_lock<std::mutex> lk(mu[s], std::adopt_lock);
    cv[s].wait(lk);
    lk.release();
  }
  void wakeup(uint32_t s, void *) { cv[s].notify_all(); }
  bool readSlab(uint64_t lba, uint32_t blocks, void *dst)
  {
    __atomic_fetch_add(&ioCalls, 1, __ATOMIC_RELAXED);
    if (failNext) {
      failNext = false;
      return false;
    }
    if (lba + blocks > backingBlocks) return false;
    std::memcpy(dst, backing.data() + static_cast<size_t>(lba) * 4096U, static_cast<size_t>(blocks) * 4096U);
    return true;
  }
};

}  // namespace

int main()
{
  constexpr uint32_t kSets = 8;
  constexpr uint32_t kTotalSlabs = kSets * kRaWays;
  std::vector<uint8_t> storage(static_cast<size_t>(kTotalSlabs) * kRaSlabBytes, 0);
  std::vector<RaSlabEntry> entries(kTotalSlabs);
  ReadAheadCache cache = {storage.data(), entries.data(), kSets};

  MockOps ops;
  ops.backingBlocks = 1024;
  ops.backing.resize(static_cast<size_t>(ops.backingBlocks) * 4096U);
  for (size_t i = 0; i < ops.backing.size(); ++i) ops.backing[i] = static_cast<uint8_t>((i * 131U) ^ (i >> 9));

  // 1. Cold miss fills 64 KiB slab, second read hits with 0 extra I/O
  uint32_t slot = 0;
  assert(raAcquireSlab(cache, ops, 0, kRaSlabBlocks, &slot) == RaAcquireStatus::Filled);
  assert(std::memcmp(cache.slabData(slot), ops.backing.data(), kRaSlabBytes) == 0);
  raReleaseSlab(cache, ops, slot);

  assert(raAcquireSlab(cache, ops, 0, kRaSlabBlocks, &slot) == RaAcquireStatus::Hit);
  raReleaseSlab(cache, ops, slot);
  assert(ops.ioCalls == 1);
  assert(cache.hits == 1 && cache.misses == 1);

  // 2. Window-end partial slab followed by full-slab request re-fills cleanly
  assert(raAcquireSlab(cache, ops, 1008, 4, &slot) == RaAcquireStatus::Filled);
  raReleaseSlab(cache, ops, slot);
  assert(raAcquireSlab(cache, ops, 1008, 8, &slot) == RaAcquireStatus::Filled);
  assert(std::memcmp(cache.slabData(slot), ops.backing.data() + 1008ULL * 4096U, 8U * 4096U) == 0);
  raReleaseSlab(cache, ops, slot);

  // 3. Pin all 4 ways of a set -> 5th way returns Bypass cleanly
  uint32_t pinned[kRaWays] = {};
  for (uint32_t w = 0; w < kRaWays; ++w) {
    const uint64_t lba = static_cast<uint64_t>(w) * kSets * kRaSlabBlocks + 16;
    assert(raAcquireSlab(cache, ops, lba, kRaSlabBlocks, &pinned[w]) == RaAcquireStatus::Filled);
  }
  uint32_t extra = 0;
  const uint64_t overflowLba = static_cast<uint64_t>(kRaWays) * kSets * kRaSlabBlocks + 16;
  assert(raAcquireSlab(cache, ops, overflowLba, kRaSlabBlocks, &extra) == RaAcquireStatus::Bypass);
  assert(cache.bypasses == 1);
  // Release way 0 -> now eviction succeeds
  raReleaseSlab(cache, ops, pinned[0]);
  assert(raAcquireSlab(cache, ops, overflowLba, kRaSlabBlocks, &extra) == RaAcquireStatus::Filled);
  raReleaseSlab(cache, ops, extra);
  for (uint32_t w = 1; w < kRaWays; ++w) raReleaseSlab(cache, ops, pinned[w]);

  // 4. I/O error leaves slot clean and recoverable
  ops.failNext = true;
  assert(raAcquireSlab(cache, ops, 512, kRaSlabBlocks, &slot) == RaAcquireStatus::IoError);
  assert(raAcquireSlab(cache, ops, 512, kRaSlabBlocks, &slot) == RaAcquireStatus::Filled);
  raReleaseSlab(cache, ops, slot);

  // 5. Concurrent fill coalescing across 8 threads
  const uint64_t callsBefore = ops.ioCalls;
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      uint32_t s = 0;
      const RaAcquireStatus st = raAcquireSlab(cache, ops, 256, kRaSlabBlocks, &s);
      assert(st == RaAcquireStatus::Filled || st == RaAcquireStatus::Hit);
      assert(std::memcmp(cache.slabData(s), ops.backing.data() + 256ULL * 4096U, kRaSlabBytes) == 0);
      raReleaseSlab(cache, ops, s);
    });
  }
  for (auto &th : threads) th.join();
  assert(ops.ioCalls == callsBefore + 1);

  std::printf("ReadAheadCache test passed (hits=%llu misses=%llu bypasses=%llu)\n",
              static_cast<unsigned long long>(cache.hits),
              static_cast<unsigned long long>(cache.misses),
              static_cast<unsigned long long>(cache.bypasses));
  return 0;
}
