// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lock-free per-window verified 4 KiB block bitmap.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Every QcomUfsBlock window is read-only and immutable. Once a 4 KiB block has
// passed SHA-256 verification against the owner-signed root table with its
// exact expected byte length, subsequent reads after page-cache eviction avoid
// redundant SHA-256 hashing.
struct VerifiedBlockBitmap {
  uint64_t *words = nullptr;
  uint64_t blockCount = 0;
  uint64_t imageBytes = 0;
  size_t byteCount = 0;

  static size_t requiredBytes(uint64_t count)
  {
    if (!count) return 0;
    const uint64_t wordsNeeded = (count + 63ULL) / 64ULL;
    if (wordsNeeded > SIZE_MAX / sizeof(uint64_t)) return 0;
    return static_cast<size_t>(wordsNeeded * sizeof(uint64_t));
  }

  size_t expectedLength(uint64_t index) const
  {
    if (index >= blockCount) return 0;
    const uint64_t off = index * 4096ULL;
    if (off >= imageBytes) return 0;
    const uint64_t rem = imageBytes - off;
    return static_cast<size_t>(rem < 4096ULL ? rem : 4096ULL);
  }

  bool isVerified(uint64_t index, size_t length) const
  {
    if (!words || index >= blockCount || length != expectedLength(index)) return false;
    const uint64_t word = __atomic_load_n(&words[index >> 6], __ATOMIC_ACQUIRE);
    return (word & (1ULL << (index & 63U))) != 0;
  }

  void markVerified(uint64_t index, size_t length)
  {
    if (!words || index >= blockCount || length != expectedLength(index)) return;
    __atomic_fetch_or(&words[index >> 6], 1ULL << (index & 63U), __ATOMIC_RELEASE);
  }
};
