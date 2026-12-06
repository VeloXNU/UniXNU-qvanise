// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for VerifiedBlockBitmap.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "../core/VerifiedBlockBitmap.h"

int main()
{
  // Empty / null bitmap never reports verified hits.
  VerifiedBlockBitmap empty{};
  assert(!empty.isVerified(0, 4096));
  empty.markVerified(0, 4096);
  assert(!empty.isVerified(0, 4096));

  // Partial tail image: 130 blocks + 1000-byte tail = 131 blocks.
  const uint64_t imageBytes = 130ULL * 4096ULL + 1000ULL;
  const uint64_t count = (imageBytes + 4095ULL) / 4096ULL;
  const size_t bytes = VerifiedBlockBitmap::requiredBytes(count);
  assert(bytes == 3 * sizeof(uint64_t));  // ceil(131/64) = 3 words

  std::vector<uint64_t> words(bytes / sizeof(uint64_t), 0);
  VerifiedBlockBitmap bm{words.data(), count, imageBytes, bytes};

  assert(bm.expectedLength(0) == 4096);
  assert(bm.expectedLength(129) == 4096);
  assert(bm.expectedLength(130) == 1000);
  assert(bm.expectedLength(131) == 0);

  // Word boundary transitions: 0, 63, 64, 65, 127, 128, 130.
  for (uint64_t idx : {0ULL, 63ULL, 64ULL, 65ULL, 127ULL, 128ULL}) {
    assert(!bm.isVerified(idx, 4096));
    bm.markVerified(idx, 4096);
    assert(bm.isVerified(idx, 4096));
    // Wrong length must never match.
    assert(!bm.isVerified(idx, 512));
    assert(!bm.isVerified(idx, 4095));
  }
  // Neighbour bits stay unverified.
  assert(!bm.isVerified(1, 4096));
  assert(!bm.isVerified(62, 4096));
  assert(!bm.isVerified(129, 4096));

  // Partial tail block must only match exact tail size 1000.
  bm.markVerified(130, 4096);
  assert(!bm.isVerified(130, 1000));
  bm.markVerified(130, 1000);
  assert(bm.isVerified(130, 1000));
  assert(!bm.isVerified(130, 4096));

  // Out-of-range block cannot mark or match.
  bm.markVerified(count, 4096);
  assert(!bm.isVerified(count, 4096));

  puts("PASS: VerifiedBlockBitmap boundaries, word spans, tail lengths, and out-of-range checks");
}
