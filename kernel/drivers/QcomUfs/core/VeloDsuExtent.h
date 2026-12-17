// SPDX-License-Identifier: BSD-2-Clause-Patent
// VeloBoot generic DSU virtual-disk discovery & O(log N) extent LBA translator.
// Shared between VeloBoot Mini-UEFI and VeloXNU QcomUfs (zero hardcoded LBAs or partition indices).
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace VeloDsu {

static constexpr uint64_t kVirtBaseLba = 0x80000000ULL;  // Virtual 4KB LBA aperture (< 0xFFFFFFFF, disjoint from physical LUN0)
static constexpr uint32_t kMaxExtents  = 4096u;
static constexpr uint32_t kBlockBytes  = 4096u;

struct Extent {
  uint64_t logical4k;   // Logical 4KB LBA inside virtual disk (0-based)
  uint64_t physical4k;  // Physical 4KB LBA on UFS LUN0
  uint64_t count4k;     // Contiguous 4KB blocks
};

struct Disk {
  bool active;
  uint32_t extentCount;
  uint64_t totalBlocks4k;
  uint64_t metadataFirst;
  uint64_t userdataFirst;
  uint64_t userdataLast;
  Extent extents[kMaxExtents];

  void reset() {
    active = false;
    extentCount = 0;
    totalBlocks4k = 0;
    metadataFirst = 0;
    userdataFirst = 0;
    userdataLast = 0;
  }

  // O(log N) binary search mapping [virtLba, virtLba + blocks) -> physical LUN0 LBA + contiguous chunk.
  bool translate(uint64_t virtLba, uint32_t blocks, uint64_t *physLbaOut, uint32_t *chunkOut) const {
    if (!active || extentCount == 0 || virtLba < kVirtBaseLba || blocks == 0) return false;
    const uint64_t rel = virtLba - kVirtBaseLba;
    if (rel >= totalBlocks4k) return false;
    uint32_t lo = 0, hi = extentCount;
    while (lo < hi) {
      const uint32_t mid = lo + ((hi - lo) >> 1);
      const Extent &e = extents[mid];
      if (rel < e.logical4k) {
        hi = mid;
      } else if (rel >= e.logical4k + e.count4k) {
        lo = mid + 1;
      } else {
        const uint64_t off = rel - e.logical4k;
        const uint64_t avail = e.count4k - off;
        *physLbaOut = e.physical4k + off;
        *chunkOut = (avail < blocks) ? static_cast<uint32_t>(avail) : blocks;
        return true;
      }
    }
    return false;
  }
};

static inline uint16_t rd16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
static inline uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
static inline uint64_t rd64(const uint8_t *p) {
  return static_cast<uint64_t>(rd32(p)) | (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

// Dynamic GPT partition lookup by ASCII name on LUN0 (4096-byte sectors).
template <typename Read4kFn>
static bool findGptPart(Read4kFn read4k, const char *name, uint64_t *firstOut, uint64_t *lastOut,
                        uint8_t scratch[4096]) {
  if (!read4k(1ULL, scratch)) return false;
  if (memcmp(scratch, "EFI PART", 8) != 0) return false;
  const uint64_t entriesLba = rd64(scratch + 72);
  const uint32_t numEntries = rd32(scratch + 80);
  const uint32_t entrySize  = rd32(scratch + 84);
  if (entrySize != 128u || numEntries == 0 || numEntries > 256u) return false;

  const size_t nameLen = strlen(name);
  const uint32_t entriesPerBlk = 4096u / 128u;
  const uint32_t numBlks = (numEntries + entriesPerBlk - 1u) / entriesPerBlk;
  for (uint32_t b = 0; b < numBlks; ++b) {
    if (!read4k(entriesLba + b, scratch)) return false;
    for (uint32_t i = 0; i < entriesPerBlk; ++i) {
      const uint32_t idx = b * entriesPerBlk + i;
      if (idx >= numEntries) break;
      const uint8_t *e = scratch + i * 128u;
      bool used = false;
      for (int k = 0; k < 16; ++k) if (e[k] != 0) { used = true; break; }
      if (!used) continue;
      bool match = true;
      for (size_t c = 0; c <= nameLen; ++c) {
        const uint8_t want = (c < nameLen) ? static_cast<uint8_t>(name[c]) : 0u;
        if (e[56 + 2 * c] != want || e[57 + 2 * c] != 0u) {
          match = false;
          break;
        }
      }
      if (match) {
        *firstOut = rd64(e + 32);
        *lastOut  = rd64(e + 40);
        return true;
      }
    }
  }
  return false;
}

// Read-only F2FS single-path file reader (for unencrypted /metadata/gsi/dsu/<slot>/lp_metadata).
struct F2fsReader {
  uint64_t partFirst;
  uint32_t blocksPerSeg;
  uint32_t cpBlkAddr;
  uint32_t natBlkAddr;
  uint32_t rootIno;
  uint8_t  natBitmap[4096];
  uint32_t natBitmapBytes;
  uint8_t  blk[4096];
  uint8_t  tmp[4096];
  uint8_t  cp0[4096];
  uint8_t  cp1[4096];

  template <typename Read4kFn>
  bool mount(Read4kFn read4k, uint64_t partFirstLba) {
    partFirst = partFirstLba;
    if (!read4k(partFirst, blk)) return false;
    const uint8_t *sb = blk + 1024;  // F2FS_SUPER_OFFSET = 1024
    if (rd32(sb + 0) != 0xF2F52010U) return false;
    const uint32_t logBlkSeg = rd32(sb + 20);
    if (logBlkSeg > 16u) return false;
    blocksPerSeg = 1u << logBlkSeg;
    cpBlkAddr    = rd32(sb + 76);
    natBlkAddr   = rd32(sb + 84);
    rootIno      = rd32(sb + 96);

    // Pick latest valid checkpoint pack (CP0 vs CP1).
    const bool ok0 = read4k(partFirst + cpBlkAddr, cp0);
    const bool ok1 = read4k(partFirst + cpBlkAddr + blocksPerSeg, cp1);
    if (!ok0 && !ok1) return false;
    const uint64_t v0 = ok0 ? rd64(cp0 + 0) : 0ULL;
    const uint64_t v1 = ok1 ? rd64(cp1 + 0) : 0ULL;
    const uint8_t *cp = (ok1 && (!ok0 || v1 > v0)) ? cp1 : cp0;

    const uint32_t flags    = rd32(cp + 132);
    const uint32_t sitBmSz  = rd32(cp + 156);
    const uint32_t natBmSz  = rd32(cp + 160);
    uint32_t natOff = 192u;
    if (flags & 0x400u) {  // CP_LARGE_NAT_BITMAP_FLAG
      natOff = 192u + 4u;  // skip 4-byte nat_bitmap_checksum
    } else {
      natOff = 192u + sitBmSz;
    }
    if (natOff >= 4096u || natBmSz == 0) return false;
    const uint32_t copyLen = (natOff + natBmSz <= 4096u) ? natBmSz : (4096u - natOff);
    memset(natBitmap, 0, sizeof(natBitmap));
    memcpy(natBitmap, cp + natOff, copyLen);
    natBitmapBytes = copyLen;
    return true;
  }

  template <typename Read4kFn>
  uint32_t nidToBlkAddr(Read4kFn read4k, uint32_t nid, uint8_t blk[4096]) const {
    const uint32_t natBlk = nid / 455u;
    const uint32_t natIdx = nid % 455u;
    const uint32_t byteIdx = natBlk >> 3;
    const uint32_t bitMask = 1u << (7u - (natBlk & 7u));  // F2FS uses big-endian bit order in nat_bitmap!
    const uint32_t set = (byteIdx < natBitmapBytes && (natBitmap[byteIdx] & bitMask)) ? 1u : 0u;
    const uint32_t segOff = (natBlk / blocksPerSeg) * 2u + set;
    const uint32_t blkAddr = natBlkAddr + segOff * blocksPerSeg + (natBlk % blocksPerSeg);
    if (!read4k(partFirst + blkAddr, blk)) return 0u;
    // struct f2fs_nat_entry: u8 version, le32 ino, le32 block_addr (9 bytes)
    return rd32(blk + natIdx * 9u + 5u);
  }

  template <typename Fn>
  static bool forEachDentryInBlock(const uint8_t *bitmap, const uint8_t *dentries, const uint8_t *fnames,
                                   uint32_t nrSlots, Fn &&fn) {
    for (uint32_t i = 0; i < nrSlots; ) {
      if (!(bitmap[i >> 3] & (1u << (i & 7u)))) {
        ++i;
        continue;
      }
      const uint8_t *de = dentries + i * 11u;
      const uint32_t ino = rd32(de + 4);
      const uint16_t nlen = rd16(de + 8);
      const uint8_t ftype = de[10];
      const uint32_t slots = (nlen + 7u) / 8u;
      if (slots == 0 || i + slots > nrSlots) break;
      if (fn(ino, ftype, reinterpret_cast<const char *>(fnames + i * 8u), nlen)) return true;
      i += slots;
    }
    return false;
  }

  template <typename Read4kFn, typename Fn>
  bool forEachChild(Read4kFn read4k, uint32_t dirIno, Fn &&fn,
                    uint8_t blk[4096], uint8_t tmp[4096]) const {
    const uint32_t blkAddr = nidToBlkAddr(read4k, dirIno, tmp);
    if (blkAddr == 0u || !read4k(partFirst + blkAddr, blk)) return false;

    const uint8_t iInline = blk[3];
    const uint32_t extraBytes = (iInline & 0x20u) ? static_cast<uint32_t>(rd16(blk + 360)) : 0u;

    if (iInline & 0x04u) {  // F2FS_INLINE_DENTRY
      uint32_t xattrBytes = 0u;
      if (iInline & 0x01u) {  // F2FS_INLINE_XATTR
        const uint16_t xsz = (iInline & 0x20u) ? rd16(blk + 362) : 50u;
        xattrBytes = static_cast<uint32_t>(xsz ? xsz : 50u) * 4u;
      }
      // Inline dentry region starts at 360 + extraBytes + 4 (1 reserved le32), ends at 360 + 923*4 - xattrBytes
      const uint32_t areaStart = 360u + extraBytes + 4u;
      const uint32_t areaEnd   = 360u + 923u * 4u - xattrBytes;
      if (areaEnd <= areaStart + 32u) return false;
      const uint32_t areaBytes = areaEnd - areaStart;
      const uint32_t nrSlots = (areaBytes * 8u) / (19u * 8u + 1u);
      const uint8_t *area = blk + areaStart;
      const uint8_t *fnames   = area + areaBytes - nrSlots * 8u;
      const uint8_t *dentries = fnames - nrSlots * 11u;
      forEachDentryInBlock(area, dentries, fnames, nrSlots, fn);
      return true;
    }

    // Regular directory: scan direct i_addr[] blocks
    const uint32_t addrStart = 360u + extraBytes;
    const uint32_t maxAddrs = (360u + 923u * 4u - addrStart) / 4u;
    for (uint32_t a = 0; a < maxAddrs && a < 64u; ++a) {
      const uint32_t dBlk = rd32(blk + addrStart + a * 4u);
      if (dBlk == 0u || dBlk == 0xFFFFFFFFU) continue;
      if (!read4k(partFirst + dBlk, tmp)) continue;
      if (forEachDentryInBlock(tmp, tmp + 30u, tmp + 2384u, 214u, fn)) return true;
    }
    return true;
  }

  template <typename Read4kFn>
  bool lookupChild(Read4kFn read4k, uint32_t dirIno, const char *name, uint32_t *childInoOut,
                   uint8_t blk[4096], uint8_t tmp[4096]) const {
    const size_t nameLen = strlen(name);
    bool found = false;
    forEachChild(read4k, dirIno, [&](uint32_t ino, uint8_t /*ftype*/, const char *fn, uint16_t nlen) -> bool {
      if (nlen == nameLen && memcmp(fn, name, nameLen) == 0) {
        *childInoOut = ino;
        found = true;
        return true;
      }
      return false;
    }, blk, tmp);
    return found;
  }

  template <typename Read4kFn>
  uint32_t listSubdirs(Read4kFn read4k, uint32_t dirIno, char namesOut[][32], uint32_t maxNames,
                       uint8_t blk[4096], uint8_t tmp[4096]) const {
    uint32_t count = 0;
    forEachChild(read4k, dirIno, [&](uint32_t /*ino*/, uint8_t ftype, const char *fn, uint16_t nlen) -> bool {
      if (ftype != 2u /* F2FS_FT_DIR */ || nlen == 0 || nlen >= 32u) return false;
      if ((nlen == 1u && fn[0] == '.') || (nlen == 2u && fn[0] == '.' && fn[1] == '.')) return false;
      memcpy(namesOut[count], fn, nlen);
      namesOut[count][nlen] = '\0';
      ++count;
      return count >= maxNames;
    }, blk, tmp);
    return count;
  }

  template <typename Read4kFn>
  bool readFileByPath(Read4kFn read4k, const char *path, uint8_t *outBuf, uint32_t maxBytes,
                      uint32_t *outSize, uint8_t blk[4096], uint8_t tmp[4096]) const {
    uint32_t curIno = rootIno;
    const char *p = path;
    while (*p == '/') ++p;
    while (*p) {
      char comp[128];
      size_t n = 0;
      while (*p && *p != '/' && n + 1 < sizeof(comp)) comp[n++] = *p++;
      comp[n] = '\0';
      while (*p == '/') ++p;
      uint32_t nextIno = 0;
      if (!lookupChild(read4k, curIno, comp, &nextIno, blk, tmp)) return false;
      curIno = nextIno;
    }

    const uint32_t blkAddr = nidToBlkAddr(read4k, curIno, tmp);
    if (blkAddr == 0u || !read4k(partFirst + blkAddr, blk)) return false;
    const uint64_t fsize = rd64(blk + 16);
    if (fsize == 0 || fsize > maxBytes) return false;
    const uint8_t iInline = blk[3];
    const uint32_t extraBytes = (iInline & 0x20u) ? static_cast<uint32_t>(rd16(blk + 360)) : 0u;

    if (iInline & 0x02u) {  // F2FS_INLINE_DATA
      const uint32_t dataStart = 360u + extraBytes + 4u;
      if (dataStart + fsize > 4096u) return false;
      memcpy(outBuf, blk + dataStart, static_cast<size_t>(fsize));
      *outSize = static_cast<uint32_t>(fsize);
      return true;
    }

    const uint32_t addrStart = 360u + extraBytes;
    const uint32_t maxAddrs = (360u + 923u * 4u - addrStart) / 4u;
    uint32_t done = 0;
    for (uint32_t a = 0; done < fsize && a < maxAddrs; ++a) {
      const uint32_t dBlk = rd32(blk + addrStart + a * 4u);
      const uint32_t take = (fsize - done < 4096u) ? static_cast<uint32_t>(fsize - done) : 4096u;
      if (dBlk == 0u || dBlk == 0xFFFFFFFFU) {
        memset(outBuf + done, 0, take);
      } else {
        if (!read4k(partFirst + dBlk, tmp)) return false;
        memcpy(outBuf + done, tmp, take);
      }
      done += take;
    }
    *outSize = done;
    return done == fsize;
  }
};

// Parse Android liblp (lp_metadata) for targetPartName (e.g. "userdata_gsi") and populate Disk.
static bool parseLpMetadata(const uint8_t *buf, uint32_t len, uint64_t userdataFirst4k,
                            uint64_t userdataLast4k, const char *targetPartName, Disk *disk,
                            uint32_t *failSubOut = nullptr, uint64_t *failValOut = nullptr) {
  auto subFail = [&](uint32_t sub, uint64_t val) -> bool {
    if (failSubOut) *failSubOut = sub;
    if (failValOut) *failValOut = val;
    return false;
  };
  // Locate LpMetadataHeader (magic 0x414C5030 "0PLA" little-endian), typically at offset 8192 or 12288.
  uint32_t hdrOff = 0xFFFFFFFFU;
  for (uint32_t off = 0; off + 128u <= len; off += 512u) {
    if (rd32(buf + off) == 0x414C5030U) {
      hdrOff = off;
      break;
    }
  }
  if (hdrOff == 0xFFFFFFFFU) return subFail(31, len);
  const uint8_t *hdr = buf + hdrOff;
  const uint32_t hdrSize    = rd32(hdr + 8);
  const uint32_t tablesSize = rd32(hdr + 44);
  if (hdrSize < 128u || hdrOff + hdrSize + tablesSize > len) {
    return subFail(32, (static_cast<uint64_t>(hdrOff) << 32) | ((hdrSize & 0xFFFFu) << 16) | (tablesSize & 0xFFFFu));
  }
  const uint8_t *tables = hdr + hdrSize;

  const uint32_t partOff   = rd32(hdr + 80);
  const uint32_t partCount = rd32(hdr + 84);
  const uint32_t partEntSz = rd32(hdr + 88);
  const uint32_t extOff    = rd32(hdr + 92);
  const uint32_t extCount  = rd32(hdr + 96);
  const uint32_t extEntSz  = rd32(hdr + 100);
  if (partEntSz < 52u || extEntSz < 24u) return subFail(33, (uint64_t(partEntSz) << 16) | extEntSz);
  if (partOff + partCount * partEntSz > tablesSize) return subFail(34, partCount);
  if (extOff + extCount * extEntSz > tablesSize) return subFail(35, extCount);

  const size_t wantLen = strlen(targetPartName);
  uint32_t firstExt = 0, numExt = 0;
  bool found = false;
  for (uint32_t i = 0; i < partCount; ++i) {
    const uint8_t *pe = tables + partOff + i * partEntSz;
    if (wantLen < 36u && memcmp(pe, targetPartName, wantLen) == 0 && pe[wantLen] == '\0') {
      firstExt = rd32(pe + 40);
      numExt   = rd32(pe + 44);
      found = true;
      break;
    }
  }
  if (!found || numExt == 0 || firstExt + numExt > extCount) return subFail(36, (uint64_t(partCount) << 32) | (uint64_t(found ? 1 : 0) << 16) | numExt);

  disk->extentCount = 0;
  disk->totalBlocks4k = 0;
  for (uint32_t i = 0; i < numExt; ++i) {
    const uint8_t *ee = tables + extOff + (firstExt + i) * extEntSz;
    const uint64_t numSectors512 = rd64(ee + 0);
    const uint32_t targetType    = rd32(ee + 8);
    const uint64_t targetData512 = rd64(ee + 12);
    if (targetType != 0u) return subFail(37, targetType);  // LP_TARGET_TYPE_LINEAR == 0 in AOSP liblp
    if ((numSectors512 & 7ULL) != 0ULL || (targetData512 & 7ULL) != 0ULL) return subFail(38, (numSectors512 << 32) | (targetData512 & 7ULL));
    const uint64_t count4k = numSectors512 >> 3;
    const uint64_t phys4k  = userdataFirst4k + (targetData512 >> 3);
    if (phys4k < userdataFirst4k || phys4k + count4k - 1ULL > userdataLast4k) return subFail(39, targetData512 >> 3);

    // Coalesce contiguous extents automatically
    if (disk->extentCount > 0) {
      Extent &prev = disk->extents[disk->extentCount - 1u];
      if (prev.physical4k + prev.count4k == phys4k) {
        prev.count4k += count4k;
        disk->totalBlocks4k += count4k;
        continue;
      }
    }
    if (disk->extentCount >= kMaxExtents) return subFail(40, (uint64_t(i) << 32) | numExt);
    Extent &cur = disk->extents[disk->extentCount++];
    cur.logical4k  = disk->totalBlocks4k;
    cur.physical4k = phys4k;
    cur.count4k    = count4k;
    disk->totalBlocks4k += count4k;
  }
  return disk->extentCount > 0 && disk->totalBlocks4k > 0;
}

// Enumerate all DSU slot directories under /metadata/gsi/dsu (no hardcoded slot names).
template <typename Read4kFn>
static uint32_t listDsuSlots(Read4kFn read4k, F2fsReader *f2fs, char slotsOut[][32], uint32_t maxSlots) {
  uint64_t metaFirst = 0, metaLast = 0;
  if (!findGptPart(read4k, "metadata", &metaFirst, &metaLast, f2fs->blk)) return 0u;
  if (!f2fs->mount(read4k, metaFirst)) return 0u;
  uint32_t gsiIno = 0, dsuDirIno = 0;
  if (!f2fs->lookupChild(read4k, f2fs->rootIno, "gsi", &gsiIno, f2fs->blk, f2fs->tmp)) return 0u;
  if (!f2fs->lookupChild(read4k, gsiIno, "dsu", &dsuDirIno, f2fs->blk, f2fs->tmp)) return 0u;
  return f2fs->listSubdirs(read4k, dsuDirIno, slotsOut, maxSlots, f2fs->blk, f2fs->tmp);
}

// Full dynamic discovery: GPT("metadata") -> F2FS("/gsi/dsu/<slot>/lp_metadata") -> liblp("userdata_gsi") -> Disk.
// Caller supplies heap-allocated F2fsReader *f2fs so kernel stack usage stays < 256 bytes!
template <typename Read4kFn>
static bool discover(Read4kFn read4k, const char *slotName, const char *partName, Disk *disk,
                     F2fsReader *f2fs, uint8_t *lpBuf, uint32_t lpBufCap, uint32_t *lpSizeOut = nullptr,
                     uint32_t *failStageOut = nullptr, uint64_t *failDetailOut = nullptr) {
  auto fail = [&](uint32_t st, uint64_t det) -> bool {
    if (failStageOut) *failStageOut = st;
    if (failDetailOut) *failDetailOut = det;
    return false;
  };
  disk->reset();
  uint64_t metaFirst = 0, metaLast = 0, udFirst = 0, udLast = 0;
  if (!findGptPart(read4k, "metadata", &metaFirst, &metaLast, f2fs->blk)) return fail(1, 0);
  if (!findGptPart(read4k, "userdata", &udFirst, &udLast, f2fs->blk)) return fail(2, 0);
  disk->metadataFirst = metaFirst;
  disk->userdataFirst = udFirst;
  disk->userdataLast  = udLast;

  if (!f2fs->mount(read4k, metaFirst)) return fail(3, rd32(f2fs->blk + 1024));
  // Walk path components one by one so we know exact stage if any lookup fails
  const char *comps[4] = {"gsi", "dsu", slotName, "lp_metadata"};
  uint32_t curIno = f2fs->rootIno;
  for (unsigned c = 0; c < 4u; ++c) {
    uint32_t nextIno = 0;
    if (!f2fs->lookupChild(read4k, curIno, comps[c], &nextIno, f2fs->blk, f2fs->tmp)) {
      const uint32_t blkAddr = f2fs->nidToBlkAddr(read4k, curIno, f2fs->tmp);
      return fail(10u + c, (blkAddr << 8) | f2fs->blk[3]);
    }
    curIno = nextIno;
  }

  const uint32_t blkAddr = f2fs->nidToBlkAddr(read4k, curIno, f2fs->tmp);
  if (blkAddr == 0u || !read4k(metaFirst + blkAddr, f2fs->blk)) return fail(20, curIno);
  const uint64_t fsize = rd64(f2fs->blk + 16);
  if (fsize == 0 || fsize > lpBufCap) return fail(21, fsize);
  const uint8_t iInline = f2fs->blk[3];
  const uint32_t extraBytes = (iInline & 0x20u) ? static_cast<uint32_t>(rd16(f2fs->blk + 360)) : 0u;
  uint32_t lpSize = 0;
  if (iInline & 0x02u) {
    const uint32_t dataStart = 360u + extraBytes + 4u;
    if (dataStart + fsize > 4096u) return fail(22, dataStart);
    memcpy(lpBuf, f2fs->blk + dataStart, static_cast<size_t>(fsize));
    lpSize = static_cast<uint32_t>(fsize);
  } else {
    const uint32_t addrStart = 360u + extraBytes;
    const uint32_t maxAddrs = (360u + 923u * 4u - addrStart) / 4u;
    uint32_t done = 0;
    for (uint32_t a = 0; done < fsize && a < maxAddrs; ++a) {
      const uint32_t dBlk = rd32(f2fs->blk + addrStart + a * 4u);
      const uint32_t take = (fsize - done < 4096u) ? static_cast<uint32_t>(fsize - done) : 4096u;
      if (dBlk == 0u || dBlk == 0xFFFFFFFFU) {
        memset(lpBuf + done, 0, take);
      } else {
        if (!read4k(metaFirst + dBlk, f2fs->tmp)) return fail(23, dBlk);
        memcpy(lpBuf + done, f2fs->tmp, take);
      }
      done += take;
    }
    lpSize = done;
  }
  if (lpSizeOut) *lpSizeOut = lpSize;
  uint32_t lpSub = 0;
  uint64_t lpVal = 0;
  if (!parseLpMetadata(lpBuf, lpSize, udFirst, udLast, partName, disk, &lpSub, &lpVal)) {
    return fail(lpSub, lpVal);
  }
  disk->active = true;
  return true;
}

}  // namespace VeloDsu
