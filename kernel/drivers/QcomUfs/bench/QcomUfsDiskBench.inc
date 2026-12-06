/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel-side VFS disk speed benchmark for NT01 iOS (gated by boot-arg nt01-disk-bench=1). */
#pragma once

extern "C" {
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/vnode.h>
int vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx);
int vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx);
int vnode_isreg(vnode_t vp);
}

#include "diskbench_spec.h"

namespace {

static uint64_t dbTicksToNs(uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(ticks, &ns);
  return ns;
}

static uint64_t dbTicksToMs(uint64_t ticks)
{
  return dbTicksToNs(ticks) / 1000000ULL;
}

struct DbIoSnap {
  uint64_t rdOps, rdTicks;
  uint64_t wrOps, wrTicks;
  uint64_t syncOps, syncTicks;
  uint64_t direct, staged, spinTicks, irqWakes;
};

static DbIoSnap dbIoSnap(void)
{
  QcomUfsInternal::TransportStats st = {};
  QcomUfsInternal::snapshotTransportStats(&st);
  DbIoSnap s = {};
  s.rdOps = __atomic_load_n(&native_ufs_store_rd_ops, __ATOMIC_RELAXED);
  s.rdTicks = __atomic_load_n(&native_ufs_store_rd_ticks, __ATOMIC_RELAXED);
  s.wrOps = __atomic_load_n(&native_ufs_store_wr_ops, __ATOMIC_RELAXED);
  s.wrTicks = __atomic_load_n(&native_ufs_store_wr_ticks, __ATOMIC_RELAXED);
  s.syncOps = __atomic_load_n(&native_ufs_store_sync_ops, __ATOMIC_RELAXED);
  s.syncTicks = __atomic_load_n(&native_ufs_store_sync_ticks, __ATOMIC_RELAXED);
  s.direct = st.directCommands;
  s.staged = st.stagedCommands;
  s.spinTicks = st.spinTicks;
  s.irqWakes = st.irqWakes;
  return s;
}

static void dbEmitIoDelta(const char *test, const DbIoSnap &before)
{
  const DbIoSnap after = dbIoSnap();
  IOLog("NT01_DISKBENCH_IO test=%s r=%llu/%llums w=%llu/%llums s=%llu/%llums "
        "direct=%llu staged=%llu spin=%llums wakes=%llu\n",
        test,
        static_cast<unsigned long long>(after.rdOps - before.rdOps),
        static_cast<unsigned long long>(dbTicksToMs(after.rdTicks - before.rdTicks)),
        static_cast<unsigned long long>(after.wrOps - before.wrOps),
        static_cast<unsigned long long>(dbTicksToMs(after.wrTicks - before.wrTicks)),
        static_cast<unsigned long long>(after.syncOps - before.syncOps),
        static_cast<unsigned long long>(dbTicksToMs(after.syncTicks - before.syncTicks)),
        static_cast<unsigned long long>(after.direct - before.direct),
        static_cast<unsigned long long>(after.staged - before.staged),
        static_cast<unsigned long long>(dbTicksToMs(after.spinTicks - before.spinTicks)),
        static_cast<unsigned long long>(after.irqWakes - before.irqWakes));
}

static void dbLogDmeLink(uint8_t *scratch4k)
{
  /* Trigger one 4 KiB read so the link is awake from any auto-hibernate state. */
  (void)QcomUfsInternal::read4k(0, 1, 1, scratch4k);
  uint32_t txLanes = 0, rxLanes = 0, txGear = 0, rxGear = 0;
  uint32_t hsSeries = 0, pwrMode = 0, maxGear = 0, connTx = 0, connRx = 0;
  (void)native_ufs_dme_get(0x1560, 0, &txLanes);
  (void)native_ufs_dme_get(0x1580, 0, &rxLanes);
  (void)native_ufs_dme_get(0x1568, 0, &txGear);
  (void)native_ufs_dme_get(0x1583, 0, &rxGear);
  (void)native_ufs_dme_get(0x156a, 0, &hsSeries);
  (void)native_ufs_dme_get(0x1571, 0, &pwrMode);
  (void)native_ufs_dme_get(0x1587, 0, &maxGear);
  (void)native_ufs_dme_get(0x1561, 0, &connTx);
  (void)native_ufs_dme_get(0x1581, 0, &connRx);
  IOLog("NT01_DISKBENCH_DME tx_l=0x%x rx_l=0x%x tx_g=0x%x rx_g=0x%x hs=0x%x "
        "pwr=0x%x max_g=0x%x conn=0x%x/0x%x\n",
        txLanes, rxLanes, txGear, rxGear, hsSeries, pwrMode, maxGear, connTx, connRx);
}

static void dbEmit(const char *test, uint32_t files, uint64_t bytes, uint32_t chunk,
                   uint64_t ops, uint64_t elapsedNs, const char *mode, uint32_t errors)
{
  if (!elapsedNs) elapsedNs = 1;
  if (!ops) ops = 1;
  const uint64_t ms = (elapsedNs + 500000ULL) / 1000000ULL;
  const __uint128_t num = static_cast<__uint128_t>(bytes) * 100ULL * 1000000000ULL;
  const __uint128_t den = static_cast<__uint128_t>(1024ULL * 1024ULL) * elapsedNs;
  const uint64_t mbps100 = static_cast<uint64_t>(num / den);
  const uint64_t iops = static_cast<uint64_t>((static_cast<__uint128_t>(ops) * 1000000000ULL) / elapsedNs);
  const uint64_t avgUs = (elapsedNs / 1000ULL) / ops;
  IOLog("NT01_DISKBENCH os=ios test=%s files=%u bytes=%llu chunk=%u ms=%llu mbps=%llu.%02llu "
        "iops=%llu avg_us=%llu mode=%s err=%u\n",
        test, files, static_cast<unsigned long long>(bytes), chunk,
        static_cast<unsigned long long>(ms),
        static_cast<unsigned long long>(mbps100 / 100ULL),
        static_cast<unsigned long long>(mbps100 % 100ULL),
        static_cast<unsigned long long>(iops),
        static_cast<unsigned long long>(avgUs),
        mode, errors);
}

static int dbWriteAll(vnode_t vp, vfs_context_t ctx, off_t offset, uint8_t *buf, int len, int ioflag)
{
  int resid = len;
  int err = vn_rdwr(UIO_WRITE, vp, reinterpret_cast<caddr_t>(buf), len, offset,
                    UIO_SYSSPACE, ioflag, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
  if (err) return err;
  return resid ? EIO : 0;
}

static int dbReadAll(vnode_t vp, vfs_context_t ctx, off_t offset, uint8_t *buf, int len, int ioflag)
{
  int resid = len;
  int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf), len, offset,
                    UIO_SYSSPACE, ioflag, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
  if (err) return err;
  return resid ? EIO : 0;
}

static void nt01DiskBenchThread(void *, wait_result_t)
{
  /* Wait 15s first so root (/), /System/Cryptexes/OS, /private/var mount and boot storm settles. */
  IOSleep(15000);
  IOLog("NT01_DISKBENCH os=ios test=start\n");

  vfs_context_t ctx = vfs_context_kernel();
  vnode_t probe = NULLVP;
  int lastErr = 0;
  bool tmpReady = false;
  for (unsigned waited = 0; waited < 30; ++waited) {
    lastErr = vnode_open("/private/var/tmp/nt01_db_probe.tmp",
                         O_CREAT | O_TRUNC | FREAD | FWRITE | O_NOFOLLOW,
                         0644, 0, &probe, ctx);
    if (lastErr == 0 && probe != NULLVP) {
      vnode_setsize(probe, 0, 0, ctx);
      vnode_close(probe, FREAD | FWRITE, ctx);
      probe = NULLVP;
      tmpReady = true;
      break;
    }
    IOSleep(500);
  }
  if (!tmpReady) {
    IOLog("NT01_DISKBENCH os=ios test=probe err=%d\n", lastErr);
  }

  uint8_t *smallBuf = static_cast<uint8_t *>(IOMallocAligned(DISKBENCH_SMALL_BYTES, 4096));
  uint8_t *largeBuf = static_cast<uint8_t *>(IOMallocAligned(DISKBENCH_LARGE_CHUNK, 4096));
  if (!smallBuf || !largeBuf) {
    IOLog("NT01_DISKBENCH os=ios test=init err=1\n");
    if (smallBuf) IOFreeAligned(smallBuf, DISKBENCH_SMALL_BYTES);
    if (largeBuf) IOFreeAligned(largeBuf, DISKBENCH_LARGE_CHUNK);
    return;
  }

  dbLogDmeLink(smallBuf);

  char path[96];

  if (tmpReady) {
    /* 1. write_small: 500 x 4 KiB files + fsync on last file */
    {
      const DbIoSnap snap = dbIoSnap();
      uint32_t errors = 0;
      vnode_t lastVp = NULLVP;
      const uint64_t t0 = mach_absolute_time();
      for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
        snprintf(path, sizeof(path), "/private/var/tmp/nt01_db_s%03u.bin", i);
        diskbench_fill_buffer(smallBuf, DISKBENCH_SMALL_BYTES, i, 0);
        vnode_t vp = NULLVP;
        if (vnode_open(path, O_CREAT | O_TRUNC | FREAD | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx) != 0 || !vp) {
          ++errors;
          continue;
        }
        vnode_setsize(vp, 0, 0, ctx);
        if (dbWriteAll(vp, ctx, 0, smallBuf, DISKBENCH_SMALL_BYTES, IO_NOAUTH) != 0) ++errors;
        if (i + 1 == DISKBENCH_SMALL_COUNT) {
          lastVp = vp;
        } else {
          vnode_close(vp, FREAD | FWRITE, ctx);
        }
      }
      if (lastVp) {
        if (VNOP_FSYNC(lastVp, MNT_WAIT, ctx) != 0) ++errors;
        vnode_close(lastVp, FREAD | FWRITE, ctx);
      }
      dbEmit("write_small", DISKBENCH_SMALL_COUNT,
             static_cast<uint64_t>(DISKBENCH_SMALL_COUNT) * DISKBENCH_SMALL_BYTES,
             DISKBENCH_SMALL_BYTES, DISKBENCH_SMALL_COUNT, dbTicksToNs(mach_absolute_time() - t0),
             "fsync_end", errors);
      dbEmitIoDelta("write_small", snap);
    }

    /* 2. write_small_sync: 100 x 4 KiB files with per-file VNOP_FSYNC */
    {
      const DbIoSnap snap = dbIoSnap();
      uint32_t errors = 0;
      const uint64_t t0 = mach_absolute_time();
      for (uint32_t i = 0; i < DISKBENCH_SMALL_SYNC_COUNT; ++i) {
        snprintf(path, sizeof(path), "/private/var/tmp/nt01_db_ss%03u.bin", i);
        diskbench_fill_buffer(smallBuf, DISKBENCH_SMALL_BYTES, 1000U + i, 0);
        vnode_t vp = NULLVP;
        if (vnode_open(path, O_CREAT | O_TRUNC | FREAD | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx) != 0 || !vp) {
          ++errors;
          continue;
        }
        vnode_setsize(vp, 0, 0, ctx);
        if (dbWriteAll(vp, ctx, 0, smallBuf, DISKBENCH_SMALL_BYTES, IO_NOAUTH) != 0 ||
            VNOP_FSYNC(vp, MNT_WAIT, ctx) != 0) {
          ++errors;
        }
        vnode_setsize(vp, 0, 0, ctx);
        vnode_close(vp, FREAD | FWRITE, ctx);
      }
      dbEmit("write_small_sync", DISKBENCH_SMALL_SYNC_COUNT,
             static_cast<uint64_t>(DISKBENCH_SMALL_SYNC_COUNT) * DISKBENCH_SMALL_BYTES,
             DISKBENCH_SMALL_BYTES, DISKBENCH_SMALL_SYNC_COUNT, dbTicksToNs(mach_absolute_time() - t0),
             "fsync", errors);
      dbEmitIoDelta("write_small_sync", snap);
    }

    /* 3. write_large: 64 MiB @ 128 KiB chunks (IO_NOCACHE) + VNOP_FSYNC */
    {
      const DbIoSnap snap = dbIoSnap();
      uint32_t errors = 0;
      vnode_t vp = NULLVP;
      const uint64_t t0 = mach_absolute_time();
      if (vnode_open("/private/var/tmp/nt01_db_big.bin",
                     O_CREAT | O_TRUNC | FREAD | FWRITE | O_NOFOLLOW,
                     0644, 0, &vp, ctx) != 0 || !vp) {
        ++errors;
      } else {
        vnode_setsize(vp, 0, 0, ctx);
        for (uint64_t off = 0; off < DISKBENCH_LARGE_BYTES; off += DISKBENCH_LARGE_CHUNK) {
          diskbench_fill_buffer(largeBuf, DISKBENCH_LARGE_CHUNK, 777U, off);
          if (dbWriteAll(vp, ctx, static_cast<off_t>(off), largeBuf, DISKBENCH_LARGE_CHUNK,
                         IO_NOAUTH | IO_NOCACHE) != 0) {
            ++errors;
            break;
          }
        }
        if (VNOP_FSYNC(vp, MNT_WAIT, ctx) != 0) ++errors;
        vnode_close(vp, FREAD | FWRITE, ctx);
      }
      dbEmit("write_large", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK,
             DISKBENCH_LARGE_BYTES / DISKBENCH_LARGE_CHUNK,
             dbTicksToNs(mach_absolute_time() - t0), "nocache_fsync", errors);
      dbEmitIoDelta("write_large", snap);
    }

    /* 4. read_small: 500 x 4 KiB files (IO_NOCACHE) */
    {
      const DbIoSnap snap = dbIoSnap();
      uint32_t errors = 0;
      const uint64_t t0 = mach_absolute_time();
      for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
        snprintf(path, sizeof(path), "/private/var/tmp/nt01_db_s%03u.bin", i);
        vnode_t vp = NULLVP;
        if (vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx) != 0 || !vp) {
          ++errors;
          continue;
        }
        if (dbReadAll(vp, ctx, 0, smallBuf, DISKBENCH_SMALL_BYTES, IO_NOAUTH | IO_NOCACHE) != 0 ||
            smallBuf[0] != diskbench_pattern_byte(i, 0)) {
          ++errors;
        }
        vnode_setsize(vp, 0, 0, ctx);
        vnode_close(vp, FREAD, ctx);
      }
      dbEmit("read_small", DISKBENCH_SMALL_COUNT,
             static_cast<uint64_t>(DISKBENCH_SMALL_COUNT) * DISKBENCH_SMALL_BYTES,
             DISKBENCH_SMALL_BYTES, DISKBENCH_SMALL_COUNT, dbTicksToNs(mach_absolute_time() - t0),
             "nocache", errors);
      dbEmitIoDelta("read_small", snap);
    }

    /* 5. read_large: 64 MiB @ 128 KiB chunks (IO_NOCACHE) from /private/var/tmp */
    {
      const DbIoSnap snap = dbIoSnap();
      uint32_t errors = 0;
      vnode_t vp = NULLVP;
      const uint64_t t0 = mach_absolute_time();
      if (vnode_open("/private/var/tmp/nt01_db_big.bin", FREAD | O_NOFOLLOW, 0, 0, &vp, ctx) != 0 || !vp) {
        ++errors;
      } else {
        for (uint64_t off = 0; off < DISKBENCH_LARGE_BYTES; off += DISKBENCH_LARGE_CHUNK) {
          if (dbReadAll(vp, ctx, static_cast<off_t>(off), largeBuf, DISKBENCH_LARGE_CHUNK,
                        IO_NOAUTH | IO_NOCACHE) != 0 ||
              largeBuf[0] != diskbench_pattern_byte(777U, off)) {
            ++errors;
            break;
          }
        }
        vnode_setsize(vp, 0, 0, ctx);
        vnode_close(vp, FREAD, ctx);
      }
      dbEmit("read_large", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK,
             DISKBENCH_LARGE_BYTES / DISKBENCH_LARGE_CHUNK,
             dbTicksToNs(mach_absolute_time() - t0), "nocache", errors);
      dbEmitIoDelta("read_large", snap);
    }
  }

  /* 6 & 7. Verified-Root QcomUfsBlock UFS reads (dyld_shared_cache_arm64e subcaches) */
  {
    static const char *const kSysPaths[] = {
        "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.01",
        "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.02",
        "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e",
        "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e.01",
        "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e",
    };
    vnode_t sysVp = NULLVP;
    off_t sysSize = 0;
    int sysErr = 0;
    for (const char *p : kSysPaths) {
      vnode_t cand = NULLVP;
      const int openErr = vnode_open(p, FREAD, 0, 0, &cand, ctx);
      int reg = 0;
      off_t sz = 0;
      if (openErr == 0 && cand != NULLVP) {
        reg = vnode_isreg(cand);
        (void)vnode_size(cand, &sz, ctx);
      } else {
        sysErr = openErr;
      }
      IOLog("NT01_DISKBENCH_SYS path=%s open_err=%d reg=%d size=%lld\n",
            p, openErr, reg, static_cast<long long>(sz));
      if (openErr == 0 && cand != NULLVP) {
        if (reg && sz >= static_cast<off_t>(DISKBENCH_LARGE_BYTES)) {
          sysVp = cand;
          sysSize = sz;
          break;
        }
        vnode_close(cand, FREAD, ctx);
      }
    }
    if (sysVp) {
      /* read_small_sys: 500 strided 4 KiB cold reads */
      {
        const DbIoSnap snap = dbIoSnap();
        off_t stride = (sysSize >= 132LL * 1024 * 1024)
                           ? 262144LL
                           : (((sysSize - DISKBENCH_SMALL_BYTES) / DISKBENCH_SMALL_COUNT) & ~4095LL);
        if (stride < 4096) stride = 4096;
        uint32_t errors = 0;
        const uint64_t t0 = mach_absolute_time();
        for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
          const off_t off = static_cast<off_t>(i) * stride;
          const int err = dbReadAll(sysVp, ctx, off, smallBuf, DISKBENCH_SMALL_BYTES, IO_NOAUTH | IO_NOCACHE);
          if (err != 0) {
            IOLog("NT01_DISKBENCH_SYS_ERR test=read_small_sys i=%u off=%lld err=%d\n",
                  i, static_cast<long long>(off), err);
            ++errors;
            break;
          }
        }
        dbEmit("read_small_sys", DISKBENCH_SMALL_COUNT,
               static_cast<uint64_t>(DISKBENCH_SMALL_COUNT) * DISKBENCH_SMALL_BYTES,
               DISKBENCH_SMALL_BYTES, DISKBENCH_SMALL_COUNT, dbTicksToNs(mach_absolute_time() - t0),
               "vroot_nocache", errors);
        dbEmitIoDelta("read_small_sys", snap);
      }

      /* read_large_sys: 64 MiB sequential @ 128 KiB */
      {
        const DbIoSnap snap = dbIoSnap();
        uint32_t errors = 0;
        const uint64_t baseOff = (sysSize >= 192LL * 1024 * 1024) ? (128ULL * 1024ULL * 1024ULL) : 0ULL;
        const uint64_t t1 = mach_absolute_time();
        for (uint64_t off = 0; off < DISKBENCH_LARGE_BYTES; off += DISKBENCH_LARGE_CHUNK) {
          const int err = dbReadAll(sysVp, ctx, static_cast<off_t>(baseOff + off), largeBuf,
                                    DISKBENCH_LARGE_CHUNK, IO_NOAUTH | IO_NOCACHE);
          if (err != 0) {
            IOLog("NT01_DISKBENCH_SYS_ERR test=read_large_sys off=%lld err=%d\n",
                  static_cast<long long>(baseOff + off), err);
            ++errors;
            break;
          }
        }
        dbEmit("read_large_sys", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK,
               DISKBENCH_LARGE_BYTES / DISKBENCH_LARGE_CHUNK,
               dbTicksToNs(mach_absolute_time() - t1), "vroot_nocache", errors);
        dbEmitIoDelta("read_large_sys", snap);
      }

      vnode_close(sysVp, FREAD, ctx);
    } else {
      IOLog("NT01_DISKBENCH os=ios test=sys_open err=%d\n", sysErr);
    }
  }

  /* 8-10. Raw read-only UFS transport benchmarks (zero APFS / zero NativeRamBlock / zero SHA-256) */
  {
    uint32_t lun = 0;
    uint64_t part = 0, partBlocks = 0;
    if (native_ufs_part_find("userdata", &lun, &part, &partBlocks) &&
        partBlocks > (256ULL << 20) / 4096ULL) {
      const uint64_t baseLba = part + 256ULL;
      uint8_t *raw1m = static_cast<uint8_t *>(IOMallocAligned(1048576, 4096));

      /* raw_read_small: 500 x 4 KiB strided 64 blocks (256 KiB stride) */
      {
        const DbIoSnap snap = dbIoSnap();
        uint32_t errors = 0;
        const uint64_t t0 = mach_absolute_time();
        for (uint32_t i = 0; i < DISKBENCH_SMALL_COUNT; ++i) {
          if (QcomUfsInternal::read4k(static_cast<uint8_t>(lun), baseLba + static_cast<uint64_t>(i) * 64ULL,
                                      1, smallBuf) != kIOReturnSuccess) {
            ++errors;
            break;
          }
        }
        dbEmit("raw_read_small", DISKBENCH_SMALL_COUNT,
               static_cast<uint64_t>(DISKBENCH_SMALL_COUNT) * DISKBENCH_SMALL_BYTES,
               DISKBENCH_SMALL_BYTES, DISKBENCH_SMALL_COUNT, dbTicksToNs(mach_absolute_time() - t0),
               "raw_direct", errors);
        dbEmitIoDelta("raw_read_small", snap);
      }

      /* raw_read_large: 64 MiB sequential @ 128 KiB (512 x 32 blocks) */
      {
        const DbIoSnap snap = dbIoSnap();
        uint32_t errors = 0;
        const uint32_t totalBlocks = static_cast<uint32_t>(DISKBENCH_LARGE_BYTES / 4096ULL);
        const uint32_t chunkBlocks = DISKBENCH_LARGE_CHUNK / 4096U;
        const uint64_t t0 = mach_absolute_time();
        for (uint32_t offBlocks = 0; offBlocks < totalBlocks; offBlocks += chunkBlocks) {
          if (QcomUfsInternal::read4k(static_cast<uint8_t>(lun), baseLba + offBlocks, chunkBlocks,
                                      largeBuf) != kIOReturnSuccess) {
            ++errors;
            break;
          }
        }
        dbEmit("raw_read_large", 1, DISKBENCH_LARGE_BYTES, DISKBENCH_LARGE_CHUNK,
               DISKBENCH_LARGE_BYTES / DISKBENCH_LARGE_CHUNK,
               dbTicksToNs(mach_absolute_time() - t0), "raw_direct", errors);
        dbEmitIoDelta("raw_read_large", snap);
      }

      /* raw_read_1m: 64 MiB sequential @ 1 MiB (64 x 256 blocks) */
      if (raw1m) {
        const DbIoSnap snap = dbIoSnap();
        uint32_t errors = 0;
        const uint32_t totalBlocks = static_cast<uint32_t>(DISKBENCH_LARGE_BYTES / 4096ULL);
        const uint32_t chunkBlocks = 256U;
        const uint64_t t0 = mach_absolute_time();
        for (uint32_t offBlocks = 0; offBlocks < totalBlocks; offBlocks += chunkBlocks) {
          if (QcomUfsInternal::read4k(static_cast<uint8_t>(lun), baseLba + offBlocks, chunkBlocks,
                                      raw1m) != kIOReturnSuccess) {
            ++errors;
            break;
          }
        }
        dbEmit("raw_read_1m", 1, DISKBENCH_LARGE_BYTES, 1048576U,
               DISKBENCH_LARGE_BYTES / 1048576ULL,
               dbTicksToNs(mach_absolute_time() - t0), "raw_direct", errors);
        dbEmitIoDelta("raw_read_1m", snap);
        IOFreeAligned(raw1m, 1048576);
      } else {
        IOLog("NT01_DISKBENCH os=ios test=raw_read_1m alloc_err=1\n");
      }
    } else {
      IOLog("NT01_DISKBENCH os=ios test=raw_find err=1\n");
    }
  }

  IOFreeAligned(smallBuf, DISKBENCH_SMALL_BYTES);
  IOFreeAligned(largeBuf, DISKBENCH_LARGE_CHUNK);
}

static void nt01DiskBenchStart(void)
{
  uint32_t enabled = 0;
  if (!PE_parse_boot_argn("nt01-disk-bench", &enabled, sizeof(enabled)) || enabled != 1) return;
  thread_t th = nullptr;
  if (kernel_thread_start(nt01DiskBenchThread, nullptr, &th) == KERN_SUCCESS) {
    thread_deallocate(th);
  }
}

}  // namespace
