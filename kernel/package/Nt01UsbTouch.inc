#include "Nt01UsbTouch.h"

struct Nt01CpuSnapSlot {
    int32_t pid;
    int16_t pri;
    uint8_t isIdle;
    uint8_t uValid;
    uint32_t userUs;
    uint32_t sysUs;
    uint32_t runUs;
    uint32_t esr;
    uint64_t tid;
    uint64_t upc;
    uint64_t ulr;
    char pname[16];
};
extern "C" void nt01_cpufreq_sample_cpus(Nt01CpuSnapSlot *out, unsigned maxCpus) __attribute__((weak_import));
extern "C" uint16_t nt01_cpufreq_domain_mhz(unsigned dom) __attribute__((weak_import));
extern "C" volatile uint64_t nt01_vmf_calls __attribute__((weak_import));
extern "C" volatile uint64_t nt01_vmf_ticks __attribute__((weak_import));
extern "C" volatile uint64_t nt01_srp_calls __attribute__((weak_import));
extern "C" volatile uint64_t nt01_srp_pages __attribute__((weak_import));
extern "C" volatile uint64_t nt01_srp_ticks __attribute__((weak_import));
extern "C" volatile uint64_t nt01_vn_calls __attribute__((weak_import));
extern "C" volatile uint64_t nt01_vn_pages __attribute__((weak_import));
extern "C" volatile uint64_t nt01_vn_ticks __attribute__((weak_import));
extern "C" volatile uint64_t nt01_cs_val_calls __attribute__((weak_import));
extern "C" volatile uint64_t nt01_cs_val_ticks __attribute__((weak_import));
extern "C" volatile uint64_t nt01_csr_calls __attribute__((weak_import));
extern "C" volatile uint64_t nt01_csr_ticks __attribute__((weak_import));
extern "C" volatile uint64_t nt01_launch_iso_demotes __attribute__((weak_import));
extern "C" volatile uint64_t nt01_sb_preempts __attribute__((weak_import));
extern "C" volatile uint64_t native_ufs_read_ticks __attribute__((weak_import));
extern "C" volatile uint64_t native_ufs_verify_ticks __attribute__((weak_import));
extern "C" volatile uint64_t native_ufs_store_rd_ticks __attribute__((weak_import));
extern "C" volatile uint64_t native_ufs_store_wr_ticks __attribute__((weak_import));
extern "C" volatile uint64_t native_ufs_store_sync_ticks __attribute__((weak_import));
extern "C" void *find_user_regs(thread_t thread) __attribute__((weak_import));
extern "C" void *get_bsdtask_info(task_t t) __attribute__((weak_import));
extern "C" void proc_name(int pid, char *buf, int size) __attribute__((weak_import));
extern "C" const char *proc_name_address(void *p) __attribute__((weak_import));
extern "C" uint64_t thread_tid(thread_t thread) __attribute__((weak_import));
extern "C" void nt01_cpufreq_kick_prof_cpus(void) __attribute__((weak_import));
extern "C" void nt01_dump_kb_cache(const char *tag) __attribute__((weak_import));
extern "C" volatile uint32_t nt01_dprof_active = 0u;
extern "C" volatile uint32_t nt01_kb_trace = 0u;

static inline uint64_t ticksToUs(uint64_t ticks)
{
    if (!ticks) return 0ULL;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}

namespace {
constexpr unsigned kHitchProfCap = 2400u;
struct HitchProfSample {
    uint64_t tsUs;
    uint16_t d2Mhz;
    uint16_t d3Mhz;
    uint16_t d1Mhz;
    uint16_t pad;
    Nt01CpuSnapSlot cpu[8];
};
HitchProfSample *gHitchProfRing = nullptr;
volatile uint32_t gHitchProfActive = 0u;
volatile uint32_t gHitchProfWriteIdx = 0u;
unsigned gHitchProfEnabled = 0u;

constexpr unsigned kDprofMaxStk = 1600u;
constexpr unsigned kDprofMaxSc = 128u;
constexpr unsigned kDprofMaxSlowSc = 128u;
constexpr unsigned kDprofMaxFiles = 256u;
constexpr unsigned kDprofMaxIpc = 256u;
constexpr unsigned kDprofMaxInflight = 32u;
constexpr unsigned kDprofMaxPaths = 80u;

struct DprofStk {
    uint32_t tMs;
    uint8_t cpu;
    uint8_t who;
    uint8_t isMain;
    uint8_t depth;
    uint64_t tid;
    uint64_t pcs[8];
};

struct DprofScStat {
    int32_t code;
    uint8_t who;
    uint8_t pad[3];
    uint32_t calls;
    uint32_t totalUs;
    uint32_t maxUs;
};

struct DprofSlowSc {
    uint32_t tMs;
    uint8_t who;
    uint8_t isMain;
    int16_t code;
    int32_t err;
    uint32_t durUs;
    uint64_t a0;
    uint64_t a1;
    uint64_t pc;
    uint64_t lr;
};

struct DprofFileStat {
    uint8_t who;
    uint8_t pad[3];
    uint32_t calls;
    uint32_t pages;
    uint32_t totalUs;
    uint32_t maxUs;
    char parent[24];
    char name[48];
};

struct DprofIpcRec {
    uint32_t tMs;
    uint8_t who;
    uint8_t isMain;
    uint8_t kind;
    uint8_t depth;
    int32_t peerPid;
    uint32_t msgId;
    uint32_t durUs;
    int32_t mr;
    char peerName[16];
    uint64_t pcs[4];
};

struct DprofIpcInflight {
    uint64_t tid;
    uint64_t t0;
    int32_t peerPid;
    uint32_t msgId;
    uint8_t kind;
    uint8_t who;
    uint8_t pad[2];
};

struct DprofPathRec {
    uint32_t tMs;
    uint8_t who;
    uint8_t isMain;
    int16_t code;
    int32_t err;
    uint32_t durUs;
    char p0[112];
    char p1[112];
};

struct Nt01DeepProf {
    IOSimpleLock *lock;
    uint64_t startUs;
    uint32_t windowLimitMs;
    uint8_t capturePaths;
    uint8_t pad0[3];
    uint64_t lastStkUs[4];
    DprofStk stk[kDprofMaxStk];
    uint32_t stkCount;
    DprofScStat sc[kDprofMaxSc];
    uint32_t scCount;
    DprofSlowSc slowSc[kDprofMaxSlowSc];
    uint32_t slowScCount;
    DprofFileStat files[kDprofMaxFiles];
    uint32_t fileCount;
    DprofIpcRec ipc[kDprofMaxIpc];
    uint32_t ipcCount;
    DprofIpcInflight inflight[kDprofMaxInflight];
    DprofPathRec paths[kDprofMaxPaths];
    uint32_t pathCount;
};

Nt01DeepProf *gDprof = nullptr;
uint32_t gDprofBootEnabled = 0u;

static inline uint64_t dprofNowUs(void)
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static inline uint64_t dprofStripPac(uint64_t p)
{
    return p & 0x0000007fffffffffULL;
}

static inline bool dprofStrEq(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool dprofContainsStr(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    for (const char *h = hay; *h; ++h) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && *a == *b) {
            ++a;
            ++b;
        }
        if (*b == '\0') return true;
    }
    return false;
}

static inline void dprofCopyUserStr(uint64_t uaddr, char *dst, size_t dstLen)
{
    if (!dst || dstLen == 0u) return;
    dst[0] = '\0';
    if (uaddr < 0x100000ULL) return;
    size_t n = dstLen - 1u;
    if (copyin(uaddr, dst, n) != 0) {
        const size_t pageLeft = 4096u - static_cast<size_t>(uaddr & 4095ULL);
        n = (pageLeft < n) ? pageLeft : 0u;
        if (n == 0u || copyin(uaddr, dst, n) != 0) {
            dst[0] = '\0';
            return;
        }
    }
    dst[n] = '\0';
    for (size_t i = 0u; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(dst[i]);
        if (c == 0u) break;
        if (c < 0x20u || c >= 0x7fu || c == ' ') dst[i] = '_';
    }
}

static inline uint8_t dprofWhoProc(void *bsd)
{
    if (!bsd || &proc_name_address == nullptr) return 0u;
    const char *nm = proc_name_address(bsd);
    if (!nm) return 0u;
    if (dprofStrEq(nm, "SpringBoard")) return 1u;
    if (dprofStrEq(nm, "Preferences")) return 2u;
    return 0u;
}

static inline uint8_t dprofWhoTask(task_t task)
{
    if (task == TASK_NULL || &get_bsdtask_info == nullptr) return 0u;
    return dprofWhoProc(get_bsdtask_info(task));
}

static inline unsigned dprofWalkUserStack(thread_t th, uint64_t *outPcs, unsigned maxDepth, uint64_t *outLr)
{
    if (!th || !outPcs || maxDepth == 0u || &find_user_regs == nullptr) return 0u;
    const void *regs = find_user_regs(th);
    const uintptr_t r = reinterpret_cast<uintptr_t>(regs);
    if (r < 0xfffffe0000000000ULL || (r & 0x7ULL) != 0ULL) return 0u;
    const uint32_t flavor = *reinterpret_cast<const uint32_t *>(r);
    if (flavor != 21u) return 0u;

    const uint64_t pc = dprofStripPac(*reinterpret_cast<const uint64_t *>(r + 0x108u));
    const uint64_t lr = dprofStripPac(*reinterpret_cast<const uint64_t *>(r + 0xf8u));
    uint64_t fp = dprofStripPac(*reinterpret_cast<const uint64_t *>(r + 0xf0u));
    if (outLr) *outLr = lr;

    unsigned n = 0u;
    if (pc >= 0x100000ULL) outPcs[n++] = pc;
    if (n < maxDepth && lr >= 0x100000ULL && lr != pc) outPcs[n++] = lr;

    if (fp >= 0x100000ULL && (fp & 0x7ULL) == 0ULL) {
        while (n < maxDepth) {
            uint64_t pair[2] = {0ULL, 0ULL};
            if (copyin(fp, pair, sizeof(pair)) != 0) break;
            const uint64_t nextFp = dprofStripPac(pair[0]);
            const uint64_t retPc = dprofStripPac(pair[1]);
            if (retPc >= 0x100000ULL) {
                outPcs[n++] = retPc;
            }
            if (nextFp <= fp || (nextFp - fp) > 0x100000ULL || (nextFp & 0x7ULL) != 0ULL) {
                break;
            }
            fp = nextFp;
        }
    }
    return n;
}

extern "C" void nt01_dprof_on_ast(thread_t th, task_t task, int is_main, int cpu)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) || !gDprof || !gDprof->lock) return;
    const uint8_t who = dprofWhoTask(task);
    if (who == 0u) return;
    const uint8_t isMain = is_main ? 1u : 0u;
    if (!isMain && cpu >= 0 && cpu < 2) return;
    const uint64_t nowUs = dprofNowUs();
    const unsigned bucket = (unsigned)((who - 1u) * 2u + (isMain ? 0u : 1u));
    if (nowUs >= __atomic_load_n(&gDprof->lastStkUs[bucket], __ATOMIC_RELAXED) &&
        (nowUs - __atomic_load_n(&gDprof->lastStkUs[bucket], __ATOMIC_RELAXED)) < 1500ULL) {
        return;
    }

    uint64_t pcs[8] = {};
    const unsigned depth = dprofWalkUserStack(th, pcs, 8u, nullptr);
    if (depth == 0u) return;
    const uint64_t tid = (&thread_tid != nullptr) ? thread_tid(th) : 0ULL;

    IOSimpleLockLock(gDprof->lock);
    if (__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED) &&
        nowUs >= gDprof->lastStkUs[bucket] &&
        (nowUs - gDprof->lastStkUs[bucket]) >= 1500ULL &&
        gDprof->stkCount < kDprofMaxStk) {
        gDprof->lastStkUs[bucket] = nowUs;
        DprofStk &rec = gDprof->stk[gDprof->stkCount++];
        rec.tMs = (nowUs >= gDprof->startUs) ? static_cast<uint32_t>((nowUs - gDprof->startUs) / 1000ULL) : 0u;
        rec.cpu = static_cast<uint8_t>((cpu >= 0 && cpu < 8) ? cpu : 255);
        rec.who = who;
        rec.isMain = isMain;
        rec.depth = static_cast<uint8_t>(depth);
        rec.tid = tid;
        for (unsigned i = 0u; i < 8u; ++i) rec.pcs[i] = pcs[i];
    }
    IOSimpleLockUnlock(gDprof->lock);
}

extern "C" void nt01_dprof_on_syscall(void *proc, int code, uint64_t dur_ticks, uint64_t a0, uint64_t a1, int err, int is_main)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) || !gDprof || !gDprof->lock) return;
    const uint8_t who = dprofWhoProc(proc);
    if (who == 0u) return;
    const uint64_t dur64 = ticksToUs(dur_ticks);
    const uint32_t durUs = (dur64 > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(dur64);
    uint64_t pc = 0ULL, lr = 0ULL;
    uint32_t tMs = 0u;
    if (durUs >= 500u) {
        const uint64_t nowUs = dprofNowUs();
        tMs = (nowUs >= gDprof->startUs) ? static_cast<uint32_t>((nowUs - gDprof->startUs) / 1000ULL) : 0u;
        if (&find_user_regs != nullptr) {
            const void *regs = find_user_regs(current_thread());
            const uintptr_t r = reinterpret_cast<uintptr_t>(regs);
            if (r >= 0xfffffe0000000000ULL && (r & 0x7ULL) == 0ULL &&
                *reinterpret_cast<const uint32_t *>(r) == 21u) {
                pc = dprofStripPac(*reinterpret_cast<const uint64_t *>(r + 0x108u));
                lr = dprofStripPac(*reinterpret_cast<const uint64_t *>(r + 0xf8u));
            }
        }
    }

    char p0[112];
    char p1[112];
    p0[0] = '\0';
    p1[0] = '\0';
    const bool wantPath = (__atomic_load_n(&gDprof->capturePaths, __ATOMIC_RELAXED) != 0u &&
                           who == 1u &&
                           (code == 5 || code == 10 || code == 128 || code == 136 || code == 137 ||
                            code == 398 || code == 463 || code == 464 || code == 472 || code == 338 || code == 340) &&
                           (err != 0 || code == 10 || code == 128 || code == 136 || code == 137 || code == 472 || durUs >= 120u));
    if (wantPath) {
        if (code == 463 || code == 464 || code == 472) {
            dprofCopyUserStr(a1, p0, sizeof(p0));
        } else if (code == 128) {
            dprofCopyUserStr(a0, p0, sizeof(p0));
            dprofCopyUserStr(a1, p1, sizeof(p1));
        } else {
            dprofCopyUserStr(a0, p0, sizeof(p0));
        }
    }

    IOSimpleLockLock(gDprof->lock);
    if (__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED)) {
        int slot = -1;
        for (uint32_t i = 0u; i < gDprof->scCount; ++i) {
            if (gDprof->sc[i].who == who && gDprof->sc[i].code == code) {
                slot = static_cast<int>(i);
                break;
            }
        }
        if (slot < 0 && gDprof->scCount < kDprofMaxSc) {
            slot = static_cast<int>(gDprof->scCount++);
            gDprof->sc[slot].code = code;
            gDprof->sc[slot].who = who;
            gDprof->sc[slot].calls = 0u;
            gDprof->sc[slot].totalUs = 0u;
            gDprof->sc[slot].maxUs = 0u;
        }
        if (slot >= 0) {
            DprofScStat &st = gDprof->sc[slot];
            st.calls++;
            st.totalUs += durUs;
            if (durUs > st.maxUs) st.maxUs = durUs;
        }
        if (durUs >= 500u && gDprof->slowScCount < kDprofMaxSlowSc) {
            DprofSlowSc &sr = gDprof->slowSc[gDprof->slowScCount++];
            sr.tMs = tMs;
            sr.who = who;
            sr.isMain = is_main ? 1u : 0u;
            sr.code = static_cast<int16_t>(code);
            sr.err = err;
            sr.durUs = durUs;
            sr.a0 = a0;
            sr.a1 = a1;
            sr.pc = pc;
            sr.lr = lr;
        }
        if (wantPath && gDprof->pathCount < kDprofMaxPaths) {
            DprofPathRec &pr = gDprof->paths[gDprof->pathCount++];
            pr.tMs = tMs ? tMs : static_cast<uint32_t>((dprofNowUs() >= gDprof->startUs) ? ((dprofNowUs() - gDprof->startUs) / 1000ULL) : 0ULL);
            pr.who = who;
            pr.isMain = is_main ? 1u : 0u;
            pr.code = static_cast<int16_t>(code);
            pr.err = err;
            pr.durUs = durUs;
            strlcpy(pr.p0, p0, sizeof(pr.p0));
            strlcpy(pr.p1, p1, sizeof(pr.p1));
        }
    }
    IOSimpleLockUnlock(gDprof->lock);
}

static inline void kbTraceLogBt(const char *tag, const char *pnm, int code, int err)
{
    uint64_t pcs[14] = {};
    const unsigned depth = dprofWalkUserStack(current_thread(), pcs, 14u, nullptr);
    IOLog("NT01_KB_BT tag=%s proc=%s code=%d err=%d depth=%u f0=0x%llx f1=0x%llx f2=0x%llx f3=0x%llx f4=0x%llx f5=0x%llx f6=0x%llx\n",
          tag, pnm, code, err, depth,
          pcs[0], pcs[1], pcs[2], pcs[3], pcs[4], pcs[5], pcs[6]);
    IOLog("NT01_KB_BT2 tag=%s f7=0x%llx f8=0x%llx f9=0x%llx f10=0x%llx f11=0x%llx f12=0x%llx f13=0x%llx\n",
          tag,
          pcs[7], pcs[8], pcs[9], pcs[10], pcs[11], pcs[12], pcs[13]);
}

extern "C" void nt01_kb_trace_syscall(void *proc, int code, uint64_t a0, uint64_t a1, int err)
{
    if (!__atomic_load_n(&nt01_kb_trace, __ATOMIC_RELAXED)) return;
    static volatile uint32_t gKbTraceCnt = 0u;
    if (__atomic_load_n(&gKbTraceCnt, __ATOMIC_RELAXED) >= 220u) return;

    char p0[112];
    char p1[112];
    p0[0] = '\0';
    p1[0] = '\0';
    if (code == 463 || code == 464 || code == 472) {
        dprofCopyUserStr(a1, p0, sizeof(p0));
    } else if (code == 128) {
        dprofCopyUserStr(a0, p0, sizeof(p0));
        dprofCopyUserStr(a1, p1, sizeof(p1));
    } else {
        dprofCopyUserStr(a0, p0, sizeof(p0));
    }
    if (!dprofContainsStr(p0, "com.apple.keyboards") && !dprofContainsStr(p1, "com.apple.keyboards")) return;

    static volatile uint32_t gKbImgUnlinkCnt = 0u;
    static volatile uint32_t gKbImgOpenCnt = 0u;
    static volatile uint32_t gKbVerOpenBtCnt = 0u;
    static volatile uint32_t gKbPurgeBtCnt = 0u;
    static volatile uint32_t gKbVerWriteBtCnt = 0u;

    const bool isImagesP0 = dprofContainsStr(p0, "/images/");
    if ((code == 10 || code == 472) && isImagesP0) {
        if (__atomic_fetch_add(&gKbImgUnlinkCnt, 1u, __ATOMIC_RELAXED) >= 5u) return;
    } else if ((code == 5 || code == 398 || code == 463) && isImagesP0) {
        if (__atomic_fetch_add(&gKbImgOpenCnt, 1u, __ATOMIC_RELAXED) >= 10u) return;
    }

    const uint32_t idx = __atomic_fetch_add(&gKbTraceCnt, 1u, __ATOMIC_RELAXED);
    if (idx >= 220u) return;
    const char *pnm = (proc && &proc_name_address != nullptr) ? proc_name_address(proc) : nullptr;
    if (!pnm || !pnm[0]) pnm = "?";

    if ((code == 5 || code == 398 || code == 463) && dprofContainsStr(p0, "com.apple.keyboards/version")) {
        const uint32_t verOpenIdx = __atomic_fetch_add(&gKbVerOpenBtCnt, 1u, __ATOMIC_RELAXED);
        if (verOpenIdx == 0u && &nt01_dump_kb_cache != nullptr) {
            nt01_dump_kb_cache("on_first_ver_open");
        }
        if (verOpenIdx < 3u) {
            kbTraceLogBt("ver_open", pnm, code, err);
        }
    } else if ((code == 10 || code == 137 || code == 472) && !isImagesP0) {
        if (__atomic_fetch_add(&gKbPurgeBtCnt, 1u, __ATOMIC_RELAXED) < 3u) {
            kbTraceLogBt("purge", pnm, code, err);
        }
    } else if ((code == 128 && dprofContainsStr(p1, "com.apple.keyboards/version")) ||
               (code == 136 && dprofContainsStr(p0, "com.apple.keyboards"))) {
        const uint32_t vwIdx = __atomic_fetch_add(&gKbVerWriteBtCnt, 1u, __ATOMIC_RELAXED);
        if (vwIdx < 3u) {
            kbTraceLogBt((code == 136) ? "mkdir" : "ver_write", pnm, code, err);
        }
        if (code == 128 && &nt01_dump_kb_cache != nullptr) {
            nt01_dump_kb_cache("on_ver_rename");
        }
    }

    IOLog("NT01_KB_SC t_ms=%u proc=%s code=%d err=%d p0=%s p1=%s\n",
          static_cast<unsigned>(dprofNowUs() / 1000ULL),
          pnm, code, err, p0[0] ? p0 : "-", p1[0] ? p1 : "-");
}

extern "C" void nt01_dprof_on_pagein(const char *parent, const char *name, uint32_t pages, uint64_t dur_ticks)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) || !gDprof || !gDprof->lock) return;
    if (!name || !name[0]) name = "(anon)";
    if (!parent) parent = "";
    const uint8_t who = dprofWhoTask(current_task());
    const uint64_t dur64 = ticksToUs(dur_ticks);
    const uint32_t durUs = (dur64 > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(dur64);

    IOSimpleLockLock(gDprof->lock);
    if (__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED)) {
        int slot = -1;
        for (uint32_t i = 0u; i < gDprof->fileCount; ++i) {
            if (gDprof->files[i].who == who &&
                dprofStrEq(gDprof->files[i].name, name) &&
                dprofStrEq(gDprof->files[i].parent, parent)) {
                slot = static_cast<int>(i);
                break;
            }
        }
        if (slot < 0 && gDprof->fileCount < kDprofMaxFiles) {
            slot = static_cast<int>(gDprof->fileCount++);
            DprofFileStat &fs = gDprof->files[slot];
            fs.who = who;
            fs.calls = 0u;
            fs.pages = 0u;
            fs.totalUs = 0u;
            fs.maxUs = 0u;
            strlcpy(fs.parent, parent, sizeof(fs.parent));
            strlcpy(fs.name, name, sizeof(fs.name));
        }
        if (slot >= 0) {
            DprofFileStat &fs = gDprof->files[slot];
            fs.calls++;
            fs.pages += pages;
            fs.totalUs += durUs;
            if (durUs > fs.maxUs) fs.maxUs = durUs;
        }
    }
    IOSimpleLockUnlock(gDprof->lock);
}

extern "C" int nt01_dprof_ipc_wanted(void)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE)) return 0;
    return (dprofWhoTask(current_task()) != 0u) ? 1 : 0;
}

extern "C" void nt01_dprof_ipc_enter(uint64_t tid, int peer_pid, uint32_t msg_id, uint32_t kind)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) || !gDprof || !gDprof->lock || !tid) return;
    const uint8_t who = dprofWhoTask(current_task());
    if (who == 0u) return;
    const uint64_t t0 = mach_absolute_time();

    IOSimpleLockLock(gDprof->lock);
    if (__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED)) {
        int empty = -1;
        int match = -1;
        for (uint32_t i = 0u; i < kDprofMaxInflight; ++i) {
            if (gDprof->inflight[i].tid == tid) {
                match = static_cast<int>(i);
                break;
            }
            if (empty < 0 && gDprof->inflight[i].tid == 0ULL) empty = static_cast<int>(i);
        }
        const int idx = (match >= 0) ? match : empty;
        if (idx >= 0) {
            DprofIpcInflight &slot = gDprof->inflight[idx];
            slot.tid = tid;
            slot.t0 = t0;
            slot.peerPid = peer_pid;
            slot.msgId = msg_id;
            slot.kind = static_cast<uint8_t>(kind);
            slot.who = who;
        }
    }
    IOSimpleLockUnlock(gDprof->lock);
}

extern "C" void nt01_dprof_ipc_exit(uint64_t tid, int mr, int is_main)
{
    if (!__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) || !gDprof || !gDprof->lock || !tid) return;
    uint64_t t0 = 0ULL;
    int32_t peer_pid = -1;
    uint32_t msg_id = 0u;
    uint8_t kind = 0u;
    uint8_t who = 0u;

    IOSimpleLockLock(gDprof->lock);
    for (uint32_t i = 0u; i < kDprofMaxInflight; ++i) {
        if (gDprof->inflight[i].tid == tid) {
            t0 = gDprof->inflight[i].t0;
            peer_pid = gDprof->inflight[i].peerPid;
            msg_id = gDprof->inflight[i].msgId;
            kind = gDprof->inflight[i].kind;
            who = gDprof->inflight[i].who;
            gDprof->inflight[i].tid = 0ULL;
            break;
        }
    }
    IOSimpleLockUnlock(gDprof->lock);

    if (!t0 || who == 0u) return;
    const uint64_t nowTicks = mach_absolute_time();
    const uint64_t dur64 = (nowTicks >= t0) ? ticksToUs(nowTicks - t0) : 0ULL;
    if (dur64 < 500ULL) return;

    const uint64_t nowUs = dprofNowUs();
    const uint32_t tMs = (nowUs >= gDprof->startUs) ? static_cast<uint32_t>((nowUs - gDprof->startUs) / 1000ULL) : 0u;
    char pnm[16];
    if (peer_pid == 0) {
        strlcpy(pnm, "kern", sizeof(pnm));
    } else if (peer_pid > 0 && &proc_name != nullptr) {
        pnm[0] = '\0';
        proc_name(peer_pid, pnm, sizeof(pnm));
        if (!pnm[0]) strlcpy(pnm, "?", sizeof(pnm));
    } else {
        strlcpy(pnm, "?", sizeof(pnm));
    }

    uint64_t pcs[4] = {};
    const unsigned depth = dprofWalkUserStack(current_thread(), pcs, 4u, nullptr);

    IOSimpleLockLock(gDprof->lock);
    if (__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED) && gDprof->ipcCount < kDprofMaxIpc) {
        DprofIpcRec &ir = gDprof->ipc[gDprof->ipcCount++];
        ir.tMs = tMs;
        ir.who = who;
        ir.isMain = is_main ? 1u : 0u;
        ir.kind = kind;
        ir.depth = static_cast<uint8_t>(depth);
        ir.peerPid = peer_pid;
        ir.msgId = msg_id;
        ir.durUs = (dur64 > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(dur64);
        ir.mr = mr;
        strlcpy(ir.peerName, pnm, sizeof(ir.peerName));
        for (unsigned i = 0u; i < 4u; ++i) ir.pcs[i] = pcs[i];
    }
    IOSimpleLockUnlock(gDprof->lock);
}

static inline const char *dprofWhoStr(uint8_t who)
{
    if (who == 1u) return "SB";
    if (who == 2u) return "PREF";
    return "OTH";
}

void hitchProfThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "nt01-hitch-prof");
    unsigned dprofTick = 0u;
    for (;;) {
        const bool dpActive = (__atomic_load_n(&nt01_dprof_active, __ATOMIC_ACQUIRE) != 0u && gDprof != nullptr);
        if (dpActive) {
            const uint64_t nowUs = dprofNowUs();
            if (gDprof->windowLimitMs > 0u && nowUs >= gDprof->startUs &&
                (nowUs - gDprof->startUs) >= static_cast<uint64_t>(gDprof->windowLimitMs) * 1000ULL) {
                __atomic_store_n(&nt01_dprof_active, 0u, __ATOMIC_RELEASE);
            } else if (&nt01_cpufreq_kick_prof_cpus != nullptr) {
                nt01_cpufreq_kick_prof_cpus();
            }
        }
        const bool hpActive = (__atomic_load_n(&gHitchProfActive, __ATOMIC_ACQUIRE) != 0u &&
                               gHitchProfRing != nullptr && &nt01_cpufreq_sample_cpus != nullptr);
        if (hpActive && (!dpActive || (dprofTick & 1u) == 0u)) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            const uint32_t idx = __atomic_load_n(&gHitchProfWriteIdx, __ATOMIC_RELAXED);
            HitchProfSample &slot = gHitchProfRing[idx % kHitchProfCap];
            slot.tsUs = ns / 1000ULL;
            if (&nt01_cpufreq_domain_mhz != nullptr) {
                slot.d2Mhz = nt01_cpufreq_domain_mhz(2u);
                slot.d3Mhz = nt01_cpufreq_domain_mhz(3u);
                slot.d1Mhz = nt01_cpufreq_domain_mhz(1u);
            } else {
                slot.d2Mhz = slot.d3Mhz = slot.d1Mhz = 0u;
            }
            slot.pad = 0u;
            nt01_cpufreq_sample_cpus(slot.cpu, 8u);
            __atomic_store_n(&gHitchProfWriteIdx, idx + 1u, __ATOMIC_RELEASE);
        }
        dprofTick++;
        if (dpActive) {
            IOSleep(2);
        } else if (hpActive) {
            IOSleep(4);
        } else {
            IOSleep(20);
        }
    }
}
enum LiveTouchState : unsigned {
    TouchIdle = 0,
    TouchReserved = 1,
    TouchQueued = 2,
    PhaseReserved = 3,
    PhaseQueued = 4
};

unsigned liveTouchState, liveTouchInit;
bool liveTouchStarted;
int autoSwipeOutcome;
Nt01UsbTouch liveTouchEvent;
char livePhaseReq[NT01_USB_PHASE_MAX];

struct UsbPhaseWindow {
    bool active;
    char name[NT01_USB_PHASE_MAX];
    uint64_t startAbs;
    uint32_t startSub;
    uint32_t startRet;
    uint32_t startVsync;
    uint32_t startSw;
    uint32_t startBfd;
    uint32_t startDirFlips;
    uint32_t startDirLatUs;
    uint32_t startDirFwCnt;
    uint32_t startDirFwUs;
    uint32_t startDirFw8;
    uint32_t startFeHit;
    uint32_t startFeFb;
    uint64_t startHwJobs;
    uint64_t startHwDurUs;
    uint64_t startHwRetUs;
    uint64_t startHwAcqUs;
    uint64_t startHwSubUs;
    uint64_t startHwPubUs;
    uint64_t startHwSendUs;
    uint32_t startPaceCnt;
    uint32_t startPaceUs;
    uint32_t startPaceCap;
    uint64_t startSrvJobs;
    uint64_t startSrvUs;
    uint64_t startSrvGe6;
    uint64_t startBgJobs;
    uint64_t startBgUs;
    uint64_t startBgGe6;
    uint64_t startPreempt[6];
    uint64_t startAbiSubWait;
    uint64_t startAbiAllocWait;
    uint64_t startAbiFreeWait;
    uint64_t startAbiMapWait;
    uint64_t startAbiWfCnt;
    uint64_t startAbiWfUs;
    uint32_t startEdgeSteal[2];
    uint32_t startEdgeExcess[2];
    uint32_t startEdgeQueuedP[6];
    uint64_t startVmfCalls;
    uint64_t startVmfTicks;
    uint64_t startSrpCalls;
    uint64_t startSrpPages;
    uint64_t startSrpTicks;
    uint64_t startVnCalls;
    uint64_t startVnPages;
    uint64_t startVnTicks;
    uint64_t startCsCalls;
    uint64_t startCsTicks;
    uint64_t startCsrCalls;
    uint64_t startCsrTicks;
    uint64_t startIsoDem;
    uint64_t startSbPre;
    uint64_t startUfsRdTicks;
    uint64_t startUfsVfTicks;
    uint64_t startStRdTicks;
    uint64_t startStWrTicks;
    uint64_t startStSyTicks;
};

struct UsbBenchTotals {
    bool active;
    uint64_t startAbs;
    uint32_t startRet;
    uint32_t phases;
};

UsbPhaseWindow *gUsbPhasePtr = nullptr;
static inline UsbPhaseWindow *usbPhaseGet(bool create)
{
    if (!gUsbPhasePtr && create) {
        gUsbPhasePtr = static_cast<UsbPhaseWindow *>(IOMallocData(sizeof(UsbPhaseWindow)));
        if (gUsbPhasePtr) bzero(gUsbPhasePtr, sizeof(UsbPhaseWindow));
    }
    return gUsbPhasePtr;
}
UsbBenchTotals gUsbBench;

static inline uint32_t usbDirectSwNow()
{
    return &native_legacy_transfer_calls ? native_legacy_transfer_calls : 0u;
}

static inline uint32_t usbBfdNow()
{
    return &nt01_bofree_drains ? nt01_bofree_drains : 0u;
}

static inline uint32_t usbSwapSubNow()
{
    return &native_legacy_swapstat ? native_legacy_swapstat[0] : 0u;
}

static inline uint32_t usbSwapRetNow()
{
    if (&native_legacy_swapstat) {
        return native_legacy_swapstat[11];
    }
    return native_legacy_retirement_calls;
}

static inline uint32_t usbVsyncNow()
{
    return &native_legacy_vsync_count ? native_legacy_vsync_count : 0u;
}

static inline uint32_t usbFsrNow()
{
    return &nt01_gpu_smmu_fsr_read ? nt01_gpu_smmu_fsr_read() : 0u;
}

static inline uint32_t elapsedMsSince(uint64_t startAbs, uint64_t endAbs)
{
    if (endAbs <= startAbs) return 0u;
    uint64_t dNs = 0;
    absolutetime_to_nanoseconds(endAbs - startAbs, &dNs);
    return (uint32_t)(dNs / 1000000ULL);
}

static inline void copyPhaseStr(char *dst, const char *src, size_t cap)
{
    size_t i = 0;
    for (; i + 1u < cap && src[i] != '\0'; ++i)
        dst[i] = src[i];
    dst[i] = '\0';
}

static inline bool phaseStrEq(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] != '\0' && a[i] == b[i]) ++i;
    return a[i] == b[i];
}

static void strokeHuman(int id, int x0, int uiY0, int x1, int uiY1, unsigned frames, uint32_t stepUs)
{
    nvt_contact c = {};
    c.tracking_id = id;
    c.peak = 100;
    c.area = 10;
    c.weight = 100;
    gScriptedDown = true;
    uint64_t nextDeadline = mach_absolute_time();
    uint64_t stepAbs = 0;
    nanoseconds_to_absolutetime((uint64_t)stepUs * 1000ULL, &stepAbs);
    const int64_t nn = (int64_t)frames;
    const int64_t den = (frames > 12u) ? (nn * nn * nn) : nn;
    for (unsigned f = 0; f <= frames; ++f) {
        const int64_t ff = (int64_t)f;
        const int64_t num = (frames > 12u) ? (ff * ff * (3LL * nn - 2LL * ff)) : ff;
        c.x = x0 + (int)(((int64_t)(x1 - x0) * num) / den);
        const int uiY = uiY0 + (int)(((int64_t)(uiY1 - uiY0) * num) / den);
        c.y = 20319 - uiY;
        publish(1, &c);
        native_swipe_stats[3] = native_swipe_stats[3] + 1;
        nextDeadline += stepAbs;
        clock_delay_until(nextDeadline);
    }
    gScriptedDown = false;
    publish(0, &c);
    native_swipe_stats[2] = touchMs();
}

static inline void shellSortU32(uint32_t *arr, unsigned count)
{
    if (!arr || count < 2u) return;
    for (unsigned gap = count / 2u; gap > 0u; gap /= 2u) {
        for (unsigned i = gap; i < count; ++i) {
            const uint32_t key = arr[i];
            unsigned j = i;
            while (j >= gap && arr[j - gap] > key) {
                arr[j] = arr[j - gap];
                j -= gap;
            }
            arr[j] = key;
        }
    }
}

static void flushUsbPhase(uint64_t nowAbs, uint32_t sub, uint32_t ret, uint32_t vsync, uint32_t sw, uint32_t bfd, uint32_t fsr)
{
    UsbPhaseWindow *phasePtr = usbPhaseGet(false);
    if (!phasePtr) return;
    UsbPhaseWindow &gUsbPhase = *phasePtr;
    if (!gUsbPhase.active) return;
    const uint32_t prevActive = __atomic_exchange_n(&gHitchProfActive, 0u, __ATOMIC_ACQ_REL);
    if (prevActive && gHitchProfEnabled && gHitchProfRing != nullptr) {
        IOSleep(5);
    }
    const uint32_t durMs = elapsedMsSince(gUsbPhase.startAbs, nowAbs);
    const uint32_t dSub = sub - gUsbPhase.startSub;
    const uint32_t dRet = ret - gUsbPhase.startRet;
    const uint32_t dVs = vsync - gUsbPhase.startVsync;
    const uint32_t dSw = sw - gUsbPhase.startSw;
    const uint32_t dBfd = bfd - gUsbPhase.startBfd;
    const uint32_t fps10 = durMs ? (uint32_t)(((uint64_t)dRet * 10000ULL) / durMs) : 0u;

    uint64_t ns0 = 0, ns1 = 0;
    absolutetime_to_nanoseconds(gUsbPhase.startAbs, &ns0);
    absolutetime_to_nanoseconds(nowAbs, &ns1);
    const uint64_t startUs = ns0 / 1000ULL;
    const uint64_t endUs = ns1 / 1000ULL;

    unsigned ev7Count = 0, dtCount = 0, actCount = 0;
    uint64_t actUs = 0;
    unsigned b144 = 0, b120 = 0, b60 = 0, bSlow = 0;
    unsigned sb1 = 0, sb2 = 0, sb3 = 0, sb4 = 0, sb5 = 0;
    unsigned lActCount = 0, lAct40Count = 0;
    uint64_t lActUs = 0, lAct40Us = 0;
    unsigned lb144 = 0, lb120 = 0, lb60 = 0, lbSlow = 0;
    unsigned d40Cpu = 0, d40Gpu = 0, d40Gpu5 = 0, d40Disp = 0, d40Unk = 0, d120Stall = 0, d120Idle = 0;
    unsigned d40GpuEnc = 0, d40GpuExec = 0, allFwCnt = 0;
    uint64_t d40DispFwSum = 0, d40DispLatSum = 0;
    uint64_t allEncSum = 0, allGpuSum = 0, allFenceSum = 0;
    uint64_t d40GpuEncSum = 0, d40GpuExecSum = 0;
    struct DropTop { uint32_t dt, gap, fw, enc, gpu, lat; } top[4] = {};
    struct HitchRec { uint32_t tMs, dt, gap, fw, enc, gpu, lat; uint8_t inFlight; };
    constexpr unsigned kHitchCap = 12u;
    HitchRec hitches[kHitchCap] = {};
    unsigned hitchCount = 0u, h16 = 0u, h33 = 0u, h50 = 0u;
    uint32_t spWarmN = 0u, spWarmDrop = 0u, spWarmMax = 0u;
    uint64_t spWarmUs = 0ULL;
    uint32_t spGpuMiss = 0u, spColdDrop = 0u, spIdleDrop = 0u;
    const bool spHasColdWin = (strncmp(gUsbPhase.name, "BOOT_UNLOCK", 11) != 0);
    struct TagRec { uint32_t tag; uint8_t inFlight; uint64_t t1; uint64_t t2; uint64_t t3; uint64_t t4; };
    constexpr unsigned kTagCap = 16u;
    TagRec tags[kTagCap] = {};
    unsigned tagHead = 0u;
    constexpr unsigned kMaxSamples = 4096u;
    uint32_t *sDtUs = static_cast<uint32_t *>(IOMallocData(kMaxSamples * sizeof(uint32_t)));
    unsigned lDtCount = 0u;
    uint32_t *lDtUs = static_cast<uint32_t *>(IOMallocData(kMaxSamples * sizeof(uint32_t)));
    if (sDtUs && &native_legacy_ring && &native_legacy_ring_cap && &native_legacy_ring_count &&
        native_legacy_ring != nullptr && native_legacy_ring_cap > 0) {
        const uint32_t cap = native_legacy_ring_cap;
        const uint32_t endIdx = native_legacy_ring_count;
        const uint32_t scan = endIdx < cap ? endIdx : cap;
        const uint32_t startIdx = endIdx - scan;
        uint64_t prevUs = 0, prevLatUs = 0, prevLatT1 = 0;
        for (uint32_t k = startIdx; k < endIdx; ++k) {
            const uint64_t tsUs = native_legacy_ring[k & (cap - 1u)][0];
            const uint64_t meta = native_legacy_ring[k & (cap - 1u)][1];
            const unsigned ev = (unsigned)(meta >> 56);
            if (tsUs > endUs || tsUs + 200000ULL < startUs) continue;
            const uint32_t tag = (uint32_t)(meta & 0xffffffu);
            if (ev == 1u) {
                tags[tagHead & (kTagCap - 1u)] = {tag, (uint8_t)((meta >> 40) & 0xffu), tsUs, 0ULL, 0ULL, 0ULL};
                ++tagHead;
                continue;
            }
            if (ev == 2u) {
                for (unsigned s = 0; s < kTagCap && s < tagHead; ++s) {
                    TagRec &r = tags[(tagHead - 1u - s) & (kTagCap - 1u)];
                    if (r.t1 != 0 && r.tag == tag && r.t2 == 0 && r.t4 == 0) {
                        r.t2 = tsUs;
                        break;
                    }
                }
            }
            if (ev == 3u) {
                for (unsigned s = 0; s < kTagCap && s < tagHead; ++s) {
                    TagRec &r = tags[(tagHead - 1u - s) & (kTagCap - 1u)];
                    if (r.t1 != 0 && r.tag == tag && r.t3 == 0 && r.t4 == 0) {
                        r.t3 = tsUs;
                        break;
                    }
                }
            }
            if (ev == 4u) {
                for (unsigned s = 0; s < kTagCap && s < tagHead; ++s) {
                    TagRec &r = tags[(tagHead - 1u - s) & (kTagCap - 1u)];
                    if (r.t1 != 0 && r.tag == tag && r.t4 == 0) {
                        r.t4 = tsUs;
                        break;
                    }
                }
            }
            if (tsUs < startUs) continue;
            if (ev == 5u) {
                TagRec cur = {};
                bool valid = false;
                for (unsigned s = 0; s < kTagCap && s < tagHead; ++s) {
                    const TagRec &r = tags[(tagHead - 1u - s) & (kTagCap - 1u)];
                    if (r.t1 != 0 && r.tag == tag) {
                        cur = r;
                        valid = true;
                        break;
                    }
                }
                if (prevLatUs != 0 && tsUs >= prevLatUs) {
                    const uint32_t ldt = (uint32_t)(tsUs - prevLatUs);
                    if (ldt <= 7800u) ++lb144;
                    else if (ldt <= 10500u) ++lb120;
                    else if (ldt <= 18000u) ++lb60;
                    else ++lbSlow;
                    if (ldt <= 120000u) { ++lActCount; lActUs += ldt; }
                    if (ldt <= 40000u) { ++lAct40Count; lAct40Us += ldt; }
                    const uint32_t gapUs = (valid && prevLatT1 && cur.t1 >= prevLatT1) ? (uint32_t)(cur.t1 - prevLatT1) : 0u;
                    const uint32_t fwUs = (valid && cur.t4 >= cur.t1) ? (uint32_t)(cur.t4 - cur.t1) : 0u;
                    const bool hasT2 = (valid && cur.t2 != 0ULL && cur.t2 >= cur.t1 && (!cur.t4 || cur.t2 <= cur.t4));
                    const uint32_t encWaitUs = hasT2 ? (uint32_t)(cur.t2 - cur.t1) : fwUs;
                    const uint32_t gpuWaitUs = (hasT2 && cur.t4 >= cur.t2) ? (uint32_t)(cur.t4 - cur.t2) : 0u;
                    const uint32_t fenceWaitUs = (hasT2 && cur.t3 >= cur.t2) ? (uint32_t)(cur.t3 - cur.t2) : 0u;
                    const uint32_t latUs = (valid && cur.t4 && tsUs >= cur.t4) ? (uint32_t)(tsUs - cur.t4) : 0u;
                    if (valid && cur.t4 >= cur.t1) {
                        ++allFwCnt;
                        allEncSum += encWaitUs;
                        allGpuSum += gpuWaitUs;
                        allFenceSum += fenceWaitUs;
                    }
                    if (ldt > 10500u && ldt <= 40000u) {
                        if (valid && fwUs >= 5000u && fwUs < 7500u) ++d40Gpu5;
                        if (!valid) {
                            ++d40Unk;
                        } else if (fwUs >= 7500u) {
                            ++d40Gpu;
                            if (encWaitUs > gpuWaitUs) ++d40GpuEnc;
                            else ++d40GpuExec;
                            d40GpuEncSum += encWaitUs;
                            d40GpuExecSum += gpuWaitUs;
                        } else if (gapUs >= 10500u) {
                            ++d40Cpu;
                        } else {
                            ++d40Disp;
                            d40DispFwSum += fwUs;
                            d40DispLatSum += latUs;
                        }
                        DropTop cand{ldt, gapUs, fwUs, encWaitUs, gpuWaitUs, latUs};
                        for (unsigned i = 0; i < 4u; ++i) {
                            if (cand.dt > top[i].dt) {
                                DropTop tmp = top[i];
                                top[i] = cand;
                                cand = tmp;
                            }
                        }
                    } else if (ldt > 40000u && ldt <= 120000u) {
                        if (fwUs >= 7500u || (valid && cur.inFlight >= 2u)) ++d120Stall;
                        else ++d120Idle;
                    }
                    if (ldt <= 250000u) {
                        const uint32_t fMs = (uint32_t)((tsUs - startUs) / 1000ULL);
                        const uint32_t fMissed = (ldt > 12500u) ? (((ldt + 4166u) / 8333u) - 1u) : 0u;
                        const bool fCold = spHasColdWin && (fMs < 1000u);
                        const bool fIdle = (ldt > 12500u && ldt <= 35000u && valid && fwUs < 3000u && latUs < 7500u);
                        const bool fGpu = (ldt > 12500u && valid && (fwUs >= 4500u || latUs >= 7500u));
                        if (fGpu) ++spGpuMiss;
                        if (fIdle) {
                            spIdleDrop += fMissed;
                        } else if (fCold) {
                            spColdDrop += fMissed;
                        } else if (ldt <= 120000u) {
                            ++spWarmN;
                            spWarmUs += ldt;
                            spWarmDrop += fMissed;
                            if (ldt > spWarmMax) spWarmMax = ldt;
                        }
                        if (lDtUs && lDtCount < kMaxSamples) lDtUs[lDtCount++] = ldt;
                        if (ldt > 16500u) {
                            ++h16;
                            if (ldt > 33000u) ++h33;
                            if (ldt > 50000u) ++h50;
                            const uint32_t tMs = (uint32_t)((tsUs - startUs) / 1000ULL);
                            if (hitchCount < kHitchCap) ++hitchCount;
                            HitchRec hcand{tMs, ldt, gapUs, fwUs, encWaitUs, gpuWaitUs, latUs,
                                           valid ? cur.inFlight : (uint8_t)0xffu};
                            for (unsigned i = 0u; i < hitchCount; ++i) {
                                if (hcand.dt > hitches[i].dt) {
                                    HitchRec htmp = hitches[i];
                                    hitches[i] = hcand;
                                    hcand = htmp;
                                }
                            }
                        }
                    }
                }
                prevLatUs = tsUs;
                prevLatT1 = valid ? cur.t1 : 0ULL;
                continue;
            }
            if (ev != 7u && ev != 4u) continue;
            ++ev7Count;
            if (prevUs != 0 && tsUs >= prevUs) {
                const uint32_t dt = (uint32_t)(tsUs - prevUs);
                if (dt <= 7800u) ++b144;
                else if (dt <= 10500u) ++b120;
                else if (dt <= 18000u) ++b60;
                else {
                    ++bSlow;
                    if (dt <= 25000u) ++sb1;
                    else if (dt <= 40000u) ++sb2;
                    else if (dt <= 80000u) ++sb3;
                    else if (dt <= 120000u) ++sb4;
                    else ++sb5;
                }
                if (dt <= 120000u) { ++actCount; actUs += dt; }
                if (dtCount < kMaxSamples) sDtUs[dtCount++] = dt;
            }
            prevUs = tsUs;
        }
        shellSortU32(sDtUs, dtCount);
        shellSortU32(lDtUs, lDtCount);
    }
    const uint32_t lp50 = (lDtUs && lDtCount) ? lDtUs[lDtCount / 2u] : 0u;
    const uint32_t lp95 = (lDtUs && lDtCount) ? lDtUs[(lDtCount * 95u) / 100u] : 0u;
    const uint32_t lp99 = (lDtUs && lDtCount) ? lDtUs[(lDtCount * 99u) / 100u] : 0u;
    const unsigned low1N = (lDtUs && lDtCount) ? ((lDtCount >= 100u) ? (lDtCount / 100u) : 1u) : 0u;
    uint64_t low1Sum = 0ULL;
    for (unsigned i = lDtCount - low1N; i < lDtCount; ++i) {
        low1Sum += lDtUs[i];
    }
    const uint32_t low1Us = low1N ? (uint32_t)(low1Sum / low1N) : 0u;
    const uint32_t low1Fps10 = low1Us ? (10000000u / low1Us) : 0u;
    const uint32_t minUs = (lDtUs && lDtCount) ? lDtUs[0] : 0u;
    const uint32_t maxUs = (lDtUs && lDtCount) ? lDtUs[lDtCount - 1u] : 0u;
    uint64_t dtSum = 0ULL;
    uint32_t dropTotal = 0u, dropAct = 0u;
    if (lDtUs) {
        for (unsigned i = 0u; i < lDtCount; ++i) {
            const uint32_t d = lDtUs[i];
            dtSum += d;
            if (d > 12500u) {
                const uint32_t missed = ((d + 4166u) / 8333u) - 1u;
                dropTotal += missed;
                if (d <= 40000u) dropAct += missed;
            }
        }
    }
    const uint32_t avgUs = lDtCount ? (uint32_t)(dtSum / lDtCount) : 0u;
    if (lDtUs) IOFreeData(lDtUs, kMaxSamples * sizeof(uint32_t));
    const uint32_t p50Us = (sDtUs && dtCount) ? sDtUs[dtCount / 2u] : 0u;
    const uint32_t p99Us = (sDtUs && dtCount) ? sDtUs[(dtCount * 99u) / 100u] : 0u;
    const uint32_t afps10 = actUs ? (uint32_t)(((uint64_t)actCount * 10000000ULL) / actUs) : 0u;
    if (sDtUs) IOFreeData(sDtUs, kMaxSamples * sizeof(uint32_t));

    IOLog("NT01_PHASE_FPS phase=%s dur_ms=%u sw_sub=%u sw_ret=%u fps=%u.%u afps=%u.%u p50=%u p99=%u h=[%u,%u,%u,%u] d_sw_present=%u d_bfd=%u vsync=%u e7=%u fsr=0x%x\n",
          gUsbPhase.name, durMs, dSub, dRet, fps10 / 10u, fps10 % 10u,
          afps10 / 10u, afps10 % 10u, p50Us, p99Us, b144, b120, b60, bSlow,
          dSw, dBfd, dVs, ev7Count, fsr);
    const uint32_t dFlips = (&native_legacy_direct ? native_legacy_direct[0] : 0u) - gUsbPhase.startDirFlips;
    const uint32_t dLatUs = (&native_legacy_direct ? native_legacy_direct[5] : 0u) - gUsbPhase.startDirLatUs;
    const uint32_t dFwCnt = (&native_legacy_direct ? native_legacy_direct[9] : 0u) - gUsbPhase.startDirFwCnt;
    const uint32_t dFwUs = (&native_legacy_direct ? native_legacy_direct[10] : 0u) - gUsbPhase.startDirFwUs;
    const uint32_t dFw8 = (&native_legacy_direct ? native_legacy_direct[13] : 0u) - gUsbPhase.startDirFw8;
    const uint32_t dFeHit = (&native_legacy_fence_exact ? native_legacy_fence_exact[0] : 0u) - gUsbPhase.startFeHit;
    const uint32_t dFeFb = (&native_legacy_fence_exact ? native_legacy_fence_exact[1] : 0u) - gUsbPhase.startFeFb;
    const uint32_t fwAvgUs = dFwCnt ? (dFwUs / dFwCnt) : 0u;
    const uint32_t latAvgUs = dFlips ? (dLatUs / dFlips) : 0u;
    const uint64_t dHwJobs = (&nt01_hw_prof ? nt01_hw_prof[6] : 0ULL) - gUsbPhase.startHwJobs;
    const uint64_t dHwDurUs = (&nt01_hw_prof ? nt01_hw_prof[7] : 0ULL) - gUsbPhase.startHwDurUs;
    const uint64_t dHwRetUs = (&nt01_hw_prof ? nt01_hw_prof[5] : 0ULL) - gUsbPhase.startHwRetUs;
    const uint64_t dHwAcqUs = (&nt01_hw_prof ? nt01_hw_prof[10] : 0ULL) - gUsbPhase.startHwAcqUs;
    const uint64_t dHwSubUs = (&nt01_hw_prof ? nt01_hw_prof[1] : 0ULL) - gUsbPhase.startHwSubUs;
    const uint64_t dHwPubUs = (&nt01_hw_prof ? nt01_hw_prof[2] : 0ULL) - gUsbPhase.startHwPubUs;
    const uint64_t dHwSendUs = (&nt01_hw_prof ? nt01_hw_prof[4] : 0ULL) - gUsbPhase.startHwSendUs;
    const uint32_t dPaceCnt = (&nt01_hw_pace_stats ? nt01_hw_pace_stats[0] : 0u) - gUsbPhase.startPaceCnt;
    const uint32_t dPaceUs = (&nt01_hw_pace_stats ? nt01_hw_pace_stats[1] : 0u) - gUsbPhase.startPaceUs;
    const uint32_t dPaceCap = (&nt01_hw_pace_stats ? nt01_hw_pace_stats[2] : 0u) - gUsbPhase.startPaceCap;
    const uint64_t dSrvJobs = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[0] : 0ULL) - gUsbPhase.startSrvJobs;
    const uint64_t dSrvUs = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[1] : 0ULL) - gUsbPhase.startSrvUs;
    const uint64_t dSrvGe6 = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[2] : 0ULL) - gUsbPhase.startSrvGe6;
    const uint64_t dBgJobs = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[3] : 0ULL) - gUsbPhase.startBgJobs;
    const uint64_t dBgUs = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[4] : 0ULL) - gUsbPhase.startBgUs;
    const uint64_t dBgGe6 = (&nt01_hw_split_gpu ? nt01_hw_split_gpu[5] : 0ULL) - gUsbPhase.startBgGe6;
    const uint64_t srvAvgUs = dSrvJobs ? (dSrvUs / dSrvJobs) : 0ULL;
    const uint64_t bgAvgUs = dBgJobs ? (dBgUs / dBgJobs) : 0ULL;
    const uint64_t hwAvgUs = dHwJobs ? (dHwDurUs / dHwJobs) : 0ULL;
    const uint32_t lAfps10 = lActUs ? (uint32_t)(((uint64_t)lActCount * 10000000ULL) / lActUs) : 0u;
    IOLog("NT01_PHASE_XRAY phase=%s fw=%u/%u/%u fe=%u/%u lat=%u gpu=%llu/%llu ret_us=%llu acq_us=%llu sb=[%u,%u,%u,%u,%u]\n",
          gUsbPhase.name, dFwCnt, fwAvgUs, dFw8, dFeHit, dFeFb, latAvgUs,
          (unsigned long long)dHwJobs, (unsigned long long)hwAvgUs,
          (unsigned long long)dHwRetUs, (unsigned long long)dHwAcqUs,
          sb1, sb2, sb3, sb4, sb5);
    IOLog("NT01_PHASE_XRAY2 phase=%s lafps=%u.%u lh=[%u,%u,%u,%u] sub_us=%llu pub_us=%llu snd_us=%llu pace=%u/%u/%u sg=%llu/%llu/%llu bg=%llu/%llu/%llu\n",
          gUsbPhase.name, lAfps10 / 10u, lAfps10 % 10u, lb144, lb120, lb60, lbSlow,
          (unsigned long long)dHwSubUs, (unsigned long long)dHwPubUs,
          (unsigned long long)dHwSendUs, dPaceCnt, dPaceUs, dPaceCap,
          (unsigned long long)dSrvJobs, (unsigned long long)srvAvgUs, (unsigned long long)dSrvGe6,
          (unsigned long long)dBgJobs, (unsigned long long)bgAvgUs, (unsigned long long)dBgGe6);
    const uint32_t lAfps40 = lAct40Us ? (uint32_t)(((uint64_t)lAct40Count * 10000000ULL) / lAct40Us) : 0u;
    const uint32_t dispFwAvg = d40Disp ? (uint32_t)(d40DispFwSum / d40Disp) : 0u;
    const uint32_t dispLatAvg = d40Disp ? (uint32_t)(d40DispLatSum / d40Disp) : 0u;
    const uint32_t qMax = (&native_legacy_swapstat ? native_legacy_swapstat[15] : 0u);
    IOLog("NT01_PHASE_XRAY3 phase=%s afps40=%u.%u d40=%u/%u/%u/%u dfw=%u/%u d120=%u/%u qm=%u top=%u:%u/%u/%u,%u:%u/%u/%u,%u:%u/%u/%u,%u:%u/%u/%u\n",
          gUsbPhase.name, lAfps40 / 10u, lAfps40 % 10u,
          d40Cpu, d40Gpu, d40Disp, d40Unk, dispFwAvg, dispLatAvg,
          d120Stall, d120Idle, qMax,
          top[0].dt / 100u, top[0].gap / 100u, top[0].fw / 100u, top[0].lat / 100u,
          top[1].dt / 100u, top[1].gap / 100u, top[1].fw / 100u, top[1].lat / 100u,
          top[2].dt / 100u, top[2].gap / 100u, top[2].fw / 100u, top[2].lat / 100u,
          top[3].dt / 100u, top[3].gap / 100u, top[3].fw / 100u, top[3].lat / 100u);
    const uint64_t dAbiSubWait = (&nt01_abi_prof ? nt01_abi_prof[2] : 0ULL) - gUsbPhase.startAbiSubWait;
    const uint64_t dAbiAllocWait = (&nt01_abi_prof ? nt01_abi_prof[8] : 0ULL) - gUsbPhase.startAbiAllocWait;
    const uint64_t dAbiFreeWait = (&nt01_abi_prof ? nt01_abi_prof[11] : 0ULL) - gUsbPhase.startAbiFreeWait;
    const uint64_t dAbiMapWait = (&nt01_abi_prof ? nt01_abi_prof[14] : 0ULL) - gUsbPhase.startAbiMapWait;
    const uint64_t dAbiWfCnt = (&nt01_abi_prof ? nt01_abi_prof[3] : 0ULL) - gUsbPhase.startAbiWfCnt;
    const uint64_t dAbiWfUs = (&nt01_abi_prof ? nt01_abi_prof[4] : 0ULL) - gUsbPhase.startAbiWfUs;
    const uint64_t abiWfAvg = dAbiWfCnt ? (dAbiWfUs / dAbiWfCnt) : 0ULL;
    const uint32_t dEdgeSteal0 = (&sheng_edge_cross_type_steals ? sheng_edge_cross_type_steals[0] : 0u) - gUsbPhase.startEdgeSteal[0];
    const uint32_t dEdgeSteal1 = (&sheng_edge_cross_type_steals ? sheng_edge_cross_type_steals[1] : 0u) - gUsbPhase.startEdgeSteal[1];
    const uint32_t dEdgeExc0 = (&sheng_edge_idle_beside_excess ? sheng_edge_idle_beside_excess[0] : 0u) - gUsbPhase.startEdgeExcess[0];
    const uint32_t dEdgeExc1 = (&sheng_edge_idle_beside_excess ? sheng_edge_idle_beside_excess[1] : 0u) - gUsbPhase.startEdgeExcess[1];
    uint32_t dEdgeQP[6] = {};
    for (unsigned qi = 0u; qi < 6u; ++qi) {
        dEdgeQP[qi] = (&sheng_edge_idle_beside_queued ? sheng_edge_idle_beside_queued[0][qi] : 0u) - gUsbPhase.startEdgeQueuedP[qi];
    }
    IOLog("NT01_PHASE_XRAY4 phase=%s g5=%u lw=%llu/%llu/%llu/%llu wf=%llu/%llu est=%u/%u eex=%u/%u eqp=%u/%u/%u/%u/%u/%u\n",
          gUsbPhase.name, d40Gpu5,
          (unsigned long long)dAbiSubWait, (unsigned long long)dAbiAllocWait,
          (unsigned long long)dAbiFreeWait, (unsigned long long)dAbiMapWait,
          (unsigned long long)dAbiWfCnt, (unsigned long long)abiWfAvg,
          dEdgeSteal0, dEdgeSteal1, dEdgeExc0, dEdgeExc1,
          dEdgeQP[0], dEdgeQP[1], dEdgeQP[2], dEdgeQP[3], dEdgeQP[4], dEdgeQP[5]);
    const uint32_t fwEncAvg = allFwCnt ? (uint32_t)(allEncSum / allFwCnt) : 0u;
    const uint32_t fwGpuAvg = allFwCnt ? (uint32_t)(allGpuSum / allFwCnt) : 0u;
    const uint32_t fwFenceAvg = allFwCnt ? (uint32_t)(allFenceSum / allFwCnt) : 0u;
    const uint32_t d40GpuEncAvg = d40Gpu ? (uint32_t)(d40GpuEncSum / d40Gpu) : 0u;
    const uint32_t d40GpuExecAvg = d40Gpu ? (uint32_t)(d40GpuExecSum / d40Gpu) : 0u;
    IOLog("NT01_PHASE_XRAY5 phase=%s d40_g=%u/%u fw_sp=%u/%u/%u g_sp=%u/%u top_sp=%u/%u,%u/%u,%u/%u,%u/%u\n",
          gUsbPhase.name, d40GpuEnc, d40GpuExec,
          fwEncAvg, fwGpuAvg, fwFenceAvg,
          d40GpuEncAvg, d40GpuExecAvg,
          top[0].enc / 100u, top[0].gpu / 100u,
          top[1].enc / 100u, top[1].gpu / 100u,
          top[2].enc / 100u, top[2].gpu / 100u,
          top[3].enc / 100u, top[3].gpu / 100u);
    IOLog("NT01_PHASE_LOW1 phase=%s n=%u min_us=%u max_us=%u avg_us=%u drop=%u/%u lp50=%u lp95=%u lp99=%u low1_us=%u low1_fps=%u.%u h16=%u h33=%u h50=%u\n",
          gUsbPhase.name, lDtCount, minUs, maxUs, avgUs, dropAct, dropTotal,
          lp50, lp95, lp99, low1Us,
          low1Fps10 / 10u, low1Fps10 % 10u, h16, h33, h50);
    {
        const uint32_t spWarmAfps10 = spWarmUs ? (uint32_t)(((uint64_t)spWarmN * 10000000ULL) / spWarmUs) : 0u;
        const uint64_t dPreOpp = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[0] : 0ULL) - gUsbPhase.startPreempt[0];
        const uint64_t dPreWin = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[1] : 0ULL) - gUsbPhase.startPreempt[1];
        const uint64_t dSrvBgN = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[2] : 0ULL) - gUsbPhase.startPreempt[2];
        const uint64_t dSrvBgU = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[3] : 0ULL) - gUsbPhase.startPreempt[3];
        const uint64_t dSrvSoN = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[4] : 0ULL) - gUsbPhase.startPreempt[4];
        const uint64_t dSrvSoU = (&nt01_hw_preempt_stats ? nt01_hw_preempt_stats[5] : 0ULL) - gUsbPhase.startPreempt[5];
        IOLog("NT01_PHASE_SPLIT phase=%s warm_n=%u warm_afps=%u.%u warm_drop=%u warm_max=%u gpu_miss=%u cold_drop=%u idle_drop=%u pre_opp=%llu pre_win=%llu srv_bg=%llu/%llu srv_solo=%llu/%llu\n",
              gUsbPhase.name, spWarmN, spWarmAfps10 / 10u, spWarmAfps10 % 10u, spWarmDrop, spWarmMax,
              spGpuMiss, spColdDrop, spIdleDrop,
              (unsigned long long)dPreOpp, (unsigned long long)dPreWin,
              (unsigned long long)dSrvBgN, (unsigned long long)(dSrvBgN ? (dSrvBgU / dSrvBgN) : 0ULL),
              (unsigned long long)dSrvSoN, (unsigned long long)(dSrvSoN ? (dSrvSoU / dSrvSoN) : 0ULL));
    }
    {
        const uint64_t cVmfC = (&nt01_vmf_calls ? __atomic_load_n(&nt01_vmf_calls, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startVmfCalls;
        const uint64_t cVmfU = ticksToUs((&nt01_vmf_ticks ? __atomic_load_n(&nt01_vmf_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startVmfTicks);
        const uint64_t cSrpC = (&nt01_srp_calls ? __atomic_load_n(&nt01_srp_calls, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startSrpCalls;
        const uint64_t cSrpP = (&nt01_srp_pages ? __atomic_load_n(&nt01_srp_pages, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startSrpPages;
        const uint64_t cSrpU = ticksToUs((&nt01_srp_ticks ? __atomic_load_n(&nt01_srp_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startSrpTicks);
        const uint64_t cVnC  = (&nt01_vn_calls ? __atomic_load_n(&nt01_vn_calls, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startVnCalls;
        const uint64_t cVnP  = (&nt01_vn_pages ? __atomic_load_n(&nt01_vn_pages, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startVnPages;
        const uint64_t cVnU  = ticksToUs((&nt01_vn_ticks ? __atomic_load_n(&nt01_vn_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startVnTicks);
        const uint64_t cCsC  = (&nt01_cs_val_calls ? __atomic_load_n(&nt01_cs_val_calls, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startCsCalls;
        const uint64_t cCsU  = ticksToUs((&nt01_cs_val_ticks ? __atomic_load_n(&nt01_cs_val_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startCsTicks);
        const uint64_t cCsrC = (&nt01_csr_calls ? __atomic_load_n(&nt01_csr_calls, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startCsrCalls;
        const uint64_t cCsrU = ticksToUs((&nt01_csr_ticks ? __atomic_load_n(&nt01_csr_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startCsrTicks);
        const uint64_t cIsoD = (&nt01_launch_iso_demotes ? __atomic_load_n(&nt01_launch_iso_demotes, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startIsoDem;
        const uint64_t cSbP  = (&nt01_sb_preempts ? __atomic_load_n(&nt01_sb_preempts, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startSbPre;
        const uint64_t cUfsR = ticksToUs((&native_ufs_read_ticks ? __atomic_load_n(&native_ufs_read_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startUfsRdTicks);
        const uint64_t cUfsV = ticksToUs((&native_ufs_verify_ticks ? __atomic_load_n(&native_ufs_verify_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startUfsVfTicks);
        const uint64_t cStR  = ticksToUs((&native_ufs_store_rd_ticks ? __atomic_load_n(&native_ufs_store_rd_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startStRdTicks);
        const uint64_t cStW  = ticksToUs((&native_ufs_store_wr_ticks ? __atomic_load_n(&native_ufs_store_wr_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startStWrTicks);
        const uint64_t cStS  = ticksToUs((&native_ufs_store_sync_ticks ? __atomic_load_n(&native_ufs_store_sync_ticks, __ATOMIC_RELAXED) : 0ULL) - gUsbPhase.startStSyTicks);
        IOLog("NT01_PHASE_EL1 phase=%s vmf=%llu/%llu srp=%llu/%llu/%llu vn=%llu/%llu/%llu cs=%llu/%llu csr=%llu/%llu iso=%llu/%llu ur=%llu/%llu us=%llu/%llu/%llu\n",
              gUsbPhase.name,
              (unsigned long long)cVmfC, (unsigned long long)cVmfU,
              (unsigned long long)cSrpC, (unsigned long long)cSrpP, (unsigned long long)cSrpU,
              (unsigned long long)cVnC, (unsigned long long)cVnP, (unsigned long long)cVnU,
              (unsigned long long)cCsC, (unsigned long long)cCsU,
              (unsigned long long)cCsrC, (unsigned long long)cCsrU,
              (unsigned long long)cIsoD, (unsigned long long)cSbP,
              (unsigned long long)cUfsR, (unsigned long long)cUfsV,
              (unsigned long long)cStR, (unsigned long long)cStW, (unsigned long long)cStS);
    }
    for (unsigned i = 1u; i < hitchCount; ++i) {
        const HitchRec key = hitches[i];
        unsigned j = i;
        while (j > 0u && hitches[j - 1u].tMs > key.tMs) {
            hitches[j] = hitches[j - 1u];
            --j;
        }
        hitches[j] = key;
    }
    for (unsigned i = 0u; i < hitchCount; ++i) {
        IOLog("NT01_PHASE_HITCH phase=%s t_ms=%u dt=%u gap=%u fw=%u enc=%u gpu=%u lat=%u if=%u\n",
              gUsbPhase.name, hitches[i].tMs, hitches[i].dt, hitches[i].gap,
              hitches[i].fw, hitches[i].enc, hitches[i].gpu, hitches[i].lat,
              (unsigned)hitches[i].inFlight);
        if ((i & 3u) == 3u) IOSleep(1);
    }
    if (gHitchProfEnabled && gHitchProfRing != nullptr && hitchCount > 0u) {
        const uint32_t totalWr = __atomic_load_n(&gHitchProfWriteIdx, __ATOMIC_ACQUIRE);
        const uint32_t stored = (totalWr < kHitchProfCap) ? totalWr : kHitchProfCap;
        const uint32_t startSeq = totalWr - stored;
        bool usedH[kHitchCap] = {};
        for (unsigned pick = 0u; pick < 4u; ++pick) {
            int bestIdx = -1;
            if (pick < 3u) {
                uint32_t bestDt = 34999u;
                for (unsigned i = 0u; i < hitchCount; ++i) {
                    if (!usedH[i] && hitches[i].dt > bestDt) {
                        bestDt = hitches[i].dt;
                        bestIdx = (int)i;
                    }
                }
            }
            if (bestIdx < 0) {
                uint32_t earliestT = 0xffffffffu;
                for (unsigned i = 0u; i < hitchCount; ++i) {
                    if (!usedH[i] && hitches[i].dt >= 15500u && hitches[i].tMs < earliestT) {
                        earliestT = hitches[i].tMs;
                        bestIdx = (int)i;
                    }
                }
            }
            if (bestIdx < 0) break;
            usedH[bestIdx] = true;
            const HitchRec &h = hitches[bestIdx];
            const uint64_t winEndUs = startUs + uint64_t(h.tMs) * 1000ULL + 4000ULL;
            const uint64_t winStartUs = (winEndUs > uint64_t(h.dt) + 8000ULL) ? (winEndUs - uint64_t(h.dt) - 8000ULL) : startUs;

            constexpr unsigned kTidTrack = 16u;
            uint64_t trTid[kTidTrack] = {};
            uint32_t trCnt[kTidTrack] = {}, trC7[kTidTrack] = {}, trOth[kTidTrack] = {};
            Nt01CpuSnapSlot trFirst[kTidTrack] = {}, trLast[kTidTrack] = {};
            unsigned trUsed = 0u;
            uint32_t matchCount = 0u, c7Idle = 0u;
            uint16_t d2Min = 0xffffu, d2Max = 0u, d3Min = 0xffffu, d3Max = 0u;

            for (uint32_t seq = startSeq; seq < totalWr; ++seq) {
                const HitchProfSample &s = gHitchProfRing[seq % kHitchProfCap];
                if (s.tsUs < winStartUs || s.tsUs > winEndUs) continue;
                ++matchCount;
                if (s.cpu[7].isIdle) ++c7Idle;
                if (s.d2Mhz && s.d2Mhz < d2Min) d2Min = s.d2Mhz;
                if (s.d2Mhz > d2Max) d2Max = s.d2Mhz;
                if (s.d3Mhz && s.d3Mhz < d3Min) d3Min = s.d3Mhz;
                if (s.d3Mhz > d3Max) d3Max = s.d3Mhz;
                for (unsigned c = 0u; c < 8u; ++c) {
                    const Nt01CpuSnapSlot &cs = s.cpu[c];
                    if (cs.isIdle || cs.pid <= 0 || cs.tid == 0ULL) continue;
                    unsigned slot = kTidTrack;
                    for (unsigned t = 0u; t < trUsed; ++t) {
                        if (trTid[t] == cs.tid) { slot = t; break; }
                    }
                    if (slot == kTidTrack && trUsed < kTidTrack) {
                        slot = trUsed++;
                        trTid[slot] = cs.tid;
                        trFirst[slot] = cs;
                    }
                    if (slot < kTidTrack) {
                        ++trCnt[slot];
                        if (c == 7u) ++trC7[slot];
                        else ++trOth[slot];
                        trLast[slot] = cs;
                    }
                }
            }
            if (d2Min == 0xffffu) d2Min = 0u;
            if (d3Min == 0xffffu) d3Min = 0u;
            unsigned topIdx = 0u;
            for (unsigned t = 1u; t < trUsed; ++t) {
                if (trCnt[t] > trCnt[topIdx]) topIdx = t;
            }
            if (trUsed > 0u) {
                const uint32_t du = trLast[topIdx].userUs - trFirst[topIdx].userUs;
                const uint32_t ds = trLast[topIdx].sysUs - trFirst[topIdx].sysUs;
                const uint32_t dr = trLast[topIdx].runUs - trFirst[topIdx].runUs;
                IOLog("NT01_HITCH_SUM phase=%s ht=%u dt=%u n=%u c7_idle=%u d2=%u-%u d3=%u-%u top=%s:%d(tid=0x%llx) c7=%u oth=%u du=%u ds=%u dr=%u\n",
                      gUsbPhase.name, h.tMs, h.dt, matchCount, c7Idle,
                      (unsigned)d2Min, (unsigned)d2Max, (unsigned)d3Min, (unsigned)d3Max,
                      trLast[topIdx].pname, (int)trLast[topIdx].pri,
                      (unsigned long long)trTid[topIdx],
                      trC7[topIdx], trOth[topIdx], du, ds, dr);
            } else {
                IOLog("NT01_HITCH_SUM phase=%s ht=%u dt=%u n=%u c7_idle=%u d2=%u-%u d3=%u-%u top=-:0(tid=0x0) c7=0 oth=0 du=0 ds=0 dr=0\n",
                      gUsbPhase.name, h.tMs, h.dt, matchCount, c7Idle,
                      (unsigned)d2Min, (unsigned)d2Max, (unsigned)d3Min, (unsigned)d3Max);
            }
            const uint32_t stride = (matchCount > 16u) ? ((matchCount + 15u) / 16u) : 1u;
            uint32_t seen = 0u, printed = 0u;
            for (uint32_t seq = startSeq; seq < totalWr; ++seq) {
                const HitchProfSample &s = gHitchProfRing[seq % kHitchProfCap];
                if (s.tsUs < winStartUs || s.tsUs > winEndUs) continue;
                if ((seen++ % stride) != 0u) continue;
                const Nt01CpuSnapSlot *focus = nullptr;
                if (!s.cpu[7].isIdle && s.cpu[7].pid > 0) {
                    focus = &s.cpu[7];
                } else {
                    for (int c = 6; c >= 2; --c) {
                        if (!s.cpu[c].isIdle && s.cpu[c].pid > 0 && s.cpu[c].pri >= 37) {
                            focus = &s.cpu[c];
                            break;
                        }
                    }
                }
                IOLog("NT01_HITCH_CPU phase=%s ht=%u dt=%u t=%u d2=%u c7=%s:%d c6=%s:%d c5=%s:%d c4=%s:%d c3=%s:%d c2=%s:%d c0=%s c1=%s u=%u s=%u pc=0x%llx lr=0x%llx esr=0x%x\n",
                      gUsbPhase.name, h.tMs, h.dt,
                      (uint32_t)((s.tsUs >= startUs) ? ((s.tsUs - startUs) / 1000ULL) : 0ULL),
                      (unsigned)s.d2Mhz,
                      s.cpu[7].isIdle ? "-" : s.cpu[7].pname, s.cpu[7].isIdle ? 0 : (int)s.cpu[7].pri,
                      s.cpu[6].isIdle ? "-" : s.cpu[6].pname, s.cpu[6].isIdle ? 0 : (int)s.cpu[6].pri,
                      s.cpu[5].isIdle ? "-" : s.cpu[5].pname, s.cpu[5].isIdle ? 0 : (int)s.cpu[5].pri,
                      s.cpu[4].isIdle ? "-" : s.cpu[4].pname, s.cpu[4].isIdle ? 0 : (int)s.cpu[4].pri,
                      s.cpu[3].isIdle ? "-" : s.cpu[3].pname, s.cpu[3].isIdle ? 0 : (int)s.cpu[3].pri,
                      s.cpu[2].isIdle ? "-" : s.cpu[2].pname, s.cpu[2].isIdle ? 0 : (int)s.cpu[2].pri,
                      s.cpu[0].isIdle ? "-" : s.cpu[0].pname,
                      s.cpu[1].isIdle ? "-" : s.cpu[1].pname,
                      focus ? focus->userUs : 0u,
                      focus ? focus->sysUs : 0u,
                      focus ? (unsigned long long)focus->upc : 0ULL,
                      focus ? (unsigned long long)focus->ulr : 0ULL,
                      focus ? focus->esr : 0u);
                if ((++printed % 3u) == 0u) IOSleep(1);
            }
        }
    }
    if (gDprofBootEnabled && gDprof != nullptr &&
        (phaseStrEq(gUsbPhase.name, "SPOTLIGHT_PULL") ||
         phaseStrEq(gUsbPhase.name, "APP_LIB") ||
         phaseStrEq(gUsbPhase.name, "APPLIB_SEARCH") ||
         phaseStrEq(gUsbPhase.name, "CC_DRAG") ||
         phaseStrEq(gUsbPhase.name, "APP_OPEN_3"))) {
        __atomic_store_n(&nt01_dprof_active, 0u, __ATOMIC_RELEASE);
        IOSleep(5);
        uint32_t linesOut = 0u;
        const uint32_t nStk = (gDprof->stkCount <= kDprofMaxStk) ? gDprof->stkCount : kDprofMaxStk;
        const uint32_t nSc = (gDprof->scCount <= kDprofMaxSc) ? gDprof->scCount : kDprofMaxSc;
        const uint32_t nSlowSc = (gDprof->slowScCount <= kDprofMaxSlowSc) ? gDprof->slowScCount : kDprofMaxSlowSc;
        const uint32_t nFiles = (gDprof->fileCount <= kDprofMaxFiles) ? gDprof->fileCount : kDprofMaxFiles;
        const uint32_t nIpc = (gDprof->ipcCount <= kDprofMaxIpc) ? gDprof->ipcCount : kDprofMaxIpc;
        const uint32_t nPaths = (gDprof->pathCount <= kDprofMaxPaths) ? gDprof->pathCount : kDprofMaxPaths;
        IOLog("NT01_DPROF_META phase=%s stk=%u sc=%u slowsc=%u files=%u ipc=%u paths=%u\n",
              gUsbPhase.name, nStk, nSc, nSlowSc, nFiles, nIpc, nPaths);
        uint16_t ord[256];
        for (uint32_t i = 0u; i < nSc; ++i) ord[i] = static_cast<uint16_t>(i);
        for (uint32_t i = 1u; i < nSc; ++i) {
            const uint16_t key = ord[i];
            int j = static_cast<int>(i) - 1;
            while (j >= 0 && gDprof->sc[ord[j]].totalUs < gDprof->sc[key].totalUs) {
                ord[j + 1] = ord[j];
                --j;
            }
            ord[j + 1] = key;
        }
        const uint32_t topSc = (nSc < 25u) ? nSc : 25u;
        for (uint32_t i = 0u; i < topSc; ++i) {
            const DprofScStat &s = gDprof->sc[ord[i]];
            IOLog("NT01_DPROF_SC phase=%s who=%s code=%d calls=%u total_us=%u max_us=%u\n",
                  gUsbPhase.name, dprofWhoStr(s.who), s.code, s.calls, s.totalUs, s.maxUs);
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
        for (uint32_t i = 0u; i < nSlowSc; ++i) ord[i] = static_cast<uint16_t>(i);
        for (uint32_t i = 1u; i < nSlowSc; ++i) {
            const uint16_t key = ord[i];
            int j = static_cast<int>(i) - 1;
            while (j >= 0 && gDprof->slowSc[ord[j]].durUs < gDprof->slowSc[key].durUs) {
                ord[j + 1] = ord[j];
                --j;
            }
            ord[j + 1] = key;
        }
        const uint32_t topSlow = (nSlowSc < 64u) ? nSlowSc : 64u;
        for (uint32_t i = 0u; i < topSlow; ++i) {
            const DprofSlowSc &sr = gDprof->slowSc[ord[i]];
            IOLog("NT01_DPROF_SLOWSC phase=%s t=%u who=%s m=%u code=%d err=%d dur_us=%u a0=0x%llx a1=0x%llx pc=0x%llx lr=0x%llx\n",
                  gUsbPhase.name, sr.tMs, dprofWhoStr(sr.who), (unsigned)sr.isMain,
                  (int)sr.code, sr.err, sr.durUs,
                  (unsigned long long)sr.a0, (unsigned long long)sr.a1,
                  (unsigned long long)sr.pc, (unsigned long long)sr.lr);
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
        for (uint32_t i = 0u; i < nFiles; ++i) ord[i] = static_cast<uint16_t>(i);
        for (uint32_t i = 1u; i < nFiles; ++i) {
            const uint16_t key = ord[i];
            int j = static_cast<int>(i) - 1;
            while (j >= 0 && gDprof->files[ord[j]].totalUs < gDprof->files[key].totalUs) {
                ord[j + 1] = ord[j];
                --j;
            }
            ord[j + 1] = key;
        }
        const uint32_t topFiles = (nFiles < 40u) ? nFiles : 40u;
        for (uint32_t i = 0u; i < topFiles; ++i) {
            const DprofFileStat &fs = gDprof->files[ord[i]];
            IOLog("NT01_DPROF_FILE phase=%s who=%s calls=%u pages=%u total_us=%u max_us=%u path=%s/%s\n",
                  gUsbPhase.name, dprofWhoStr(fs.who), fs.calls, fs.pages, fs.totalUs, fs.maxUs,
                  fs.parent[0] ? fs.parent : ".", fs.name);
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
        for (uint32_t i = 0u; i < nIpc; ++i) ord[i] = static_cast<uint16_t>(i);
        for (uint32_t i = 1u; i < nIpc; ++i) {
            const uint16_t key = ord[i];
            int j = static_cast<int>(i) - 1;
            while (j >= 0 && gDprof->ipc[ord[j]].durUs < gDprof->ipc[key].durUs) {
                ord[j + 1] = ord[j];
                --j;
            }
            ord[j + 1] = key;
        }
        const uint32_t topIpc = (nIpc < 64u) ? nIpc : 64u;
        for (uint32_t i = 0u; i < topIpc; ++i) {
            const DprofIpcRec &ir = gDprof->ipc[ord[i]];
            IOLog("NT01_DPROF_IPC phase=%s t=%u who=%s m=%u kind=%u peer=%s(%d) msgid=0x%x dur_us=%u mr=0x%x pcs=%llx,%llx,%llx,%llx\n",
                  gUsbPhase.name, ir.tMs, dprofWhoStr(ir.who), (unsigned)ir.isMain, (unsigned)ir.kind,
                  ir.peerName, ir.peerPid, ir.msgId, ir.durUs, (unsigned)ir.mr,
                  (unsigned long long)ir.pcs[0], (unsigned long long)ir.pcs[1],
                  (unsigned long long)ir.pcs[2], (unsigned long long)ir.pcs[3]);
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
        for (uint32_t i = 0u; i < nPaths; ++i) {
            const DprofPathRec &pr = gDprof->paths[i];
            IOLog("NT01_DPROF_PATH phase=%s t=%u who=%s m=%u code=%d err=%d dur_us=%u p0=%s p1=%s\n",
                  gUsbPhase.name, pr.tMs, dprofWhoStr(pr.who), (unsigned)pr.isMain,
                  (int)pr.code, pr.err, pr.durUs,
                  pr.p0[0] ? pr.p0 : "-", pr.p1[0] ? pr.p1 : "-");
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
        const uint32_t stkStride = (nStk > 240u) ? ((nStk + 239u) / 240u) : 1u;
        for (uint32_t i = 0u; i < nStk; i += stkStride) {
            const DprofStk &st = gDprof->stk[i];
            IOLog("NT01_DPROF_STK phase=%s t=%u cpu=%u who=%s m=%u tid=0x%llx d=%u pcs=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",
                  gUsbPhase.name, st.tMs, (unsigned)st.cpu, dprofWhoStr(st.who), (unsigned)st.isMain,
                  (unsigned long long)st.tid, (unsigned)st.depth,
                  (unsigned long long)st.pcs[0], (unsigned long long)st.pcs[1],
                  (unsigned long long)st.pcs[2], (unsigned long long)st.pcs[3],
                  (unsigned long long)st.pcs[4], (unsigned long long)st.pcs[5],
                  (unsigned long long)st.pcs[6], (unsigned long long)st.pcs[7]);
            if ((++linesOut % 3u) == 0u) IOSleep(1);
        }
    }
    gUsbPhase.active = false;
    gUsbBench.phases++;
    if (__atomic_load_n(&nt01_kb_trace, __ATOMIC_RELAXED) != 0u && &nt01_dump_kb_cache != nullptr) {
        if (phaseStrEq(gUsbPhase.name, "APPLIB_SEARCH")) {
            nt01_dump_kb_cache("post_applib_search");
        } else if (phaseStrEq(gUsbPhase.name, "APP_OPEN_3")) {
            nt01_dump_kb_cache("post_app_open3");
        }
    }
}

static void handleUsbPhase(const char *name)
{
    UsbPhaseWindow *phasePtr = usbPhaseGet(true);
    if (!phasePtr) return;
    UsbPhaseWindow &gUsbPhase = *phasePtr;
    const uint64_t nowAbs = mach_absolute_time();
    const uint32_t sub = usbSwapSubNow();
    const uint32_t ret = usbSwapRetNow();
    const uint32_t vsync = usbVsyncNow();
    const uint32_t sw = usbDirectSwNow();
    const uint32_t bfd = usbBfdNow();
    const uint32_t fsr = usbFsrNow();

    flushUsbPhase(nowAbs, sub, ret, vsync, sw, bfd, fsr);

    if (phaseStrEq(name, "END")) {
        return;
    }
    if (phaseStrEq(name, "DONE")) {
        if (gUsbBench.active) {
            const uint32_t totMs = elapsedMsSince(gUsbBench.startAbs, nowAbs);
            const uint32_t totRet = ret - gUsbBench.startRet;
            const uint32_t avg10 = totMs ? (uint32_t)(((uint64_t)totRet * 10000ULL) / totMs) : 0u;
            IOLog("NT01_BENCH_2M_DONE total_ms=%u sw_ret=%u avg_fps=%u.%u phases=%u fsr=0x%x\n",
                  totMs, totRet, avg10 / 10u, avg10 % 10u, gUsbBench.phases, fsr);
            gUsbBench.active = false;
        } else {
            IOLog("NT01_BENCH_2M_DONE total_ms=0 sw_ret=0 avg_fps=0.0 phases=%u fsr=0x%x\n",
                  gUsbBench.phases, fsr);
        }
        return;
    }

    if (!gUsbBench.active) {
        gUsbBench.active = true;
        gUsbBench.startAbs = nowAbs;
        gUsbBench.startRet = ret;
        gUsbBench.phases = 0;
    }
    copyPhaseStr(gUsbPhase.name, name, sizeof(gUsbPhase.name));
    gUsbPhase.startAbs = nowAbs;
    gUsbPhase.startSub = sub;
    gUsbPhase.startRet = ret;
    gUsbPhase.startVsync = vsync;
    gUsbPhase.startSw = sw;
    gUsbPhase.startBfd = bfd;
    gUsbPhase.startDirFlips = &native_legacy_direct ? native_legacy_direct[0] : 0u;
    gUsbPhase.startDirLatUs = &native_legacy_direct ? native_legacy_direct[5] : 0u;
    gUsbPhase.startDirFwCnt = &native_legacy_direct ? native_legacy_direct[9] : 0u;
    gUsbPhase.startDirFwUs = &native_legacy_direct ? native_legacy_direct[10] : 0u;
    gUsbPhase.startDirFw8 = &native_legacy_direct ? native_legacy_direct[13] : 0u;
    gUsbPhase.startFeHit = &native_legacy_fence_exact ? native_legacy_fence_exact[0] : 0u;
    gUsbPhase.startFeFb = &native_legacy_fence_exact ? native_legacy_fence_exact[1] : 0u;
    gUsbPhase.startHwJobs = &nt01_hw_prof ? nt01_hw_prof[6] : 0ULL;
    gUsbPhase.startHwDurUs = &nt01_hw_prof ? nt01_hw_prof[7] : 0ULL;
    gUsbPhase.startHwRetUs = &nt01_hw_prof ? nt01_hw_prof[5] : 0ULL;
    gUsbPhase.startHwAcqUs = &nt01_hw_prof ? nt01_hw_prof[10] : 0ULL;
    gUsbPhase.startHwSubUs = &nt01_hw_prof ? nt01_hw_prof[1] : 0ULL;
    gUsbPhase.startHwPubUs = &nt01_hw_prof ? nt01_hw_prof[2] : 0ULL;
    gUsbPhase.startHwSendUs = &nt01_hw_prof ? nt01_hw_prof[4] : 0ULL;
    gUsbPhase.startPaceCnt = &nt01_hw_pace_stats ? nt01_hw_pace_stats[0] : 0u;
    gUsbPhase.startPaceUs = &nt01_hw_pace_stats ? nt01_hw_pace_stats[1] : 0u;
    gUsbPhase.startPaceCap = &nt01_hw_pace_stats ? nt01_hw_pace_stats[2] : 0u;
    gUsbPhase.startSrvJobs = &nt01_hw_split_gpu ? nt01_hw_split_gpu[0] : 0ULL;
    gUsbPhase.startSrvUs = &nt01_hw_split_gpu ? nt01_hw_split_gpu[1] : 0ULL;
    gUsbPhase.startSrvGe6 = &nt01_hw_split_gpu ? nt01_hw_split_gpu[2] : 0ULL;
    gUsbPhase.startBgJobs = &nt01_hw_split_gpu ? nt01_hw_split_gpu[3] : 0ULL;
    gUsbPhase.startBgUs = &nt01_hw_split_gpu ? nt01_hw_split_gpu[4] : 0ULL;
    gUsbPhase.startBgGe6 = &nt01_hw_split_gpu ? nt01_hw_split_gpu[5] : 0ULL;
    for (unsigned pi = 0u; pi < 6u; ++pi) {
        gUsbPhase.startPreempt[pi] = &nt01_hw_preempt_stats ? nt01_hw_preempt_stats[pi] : 0ULL;
    }
    gUsbPhase.startAbiSubWait = &nt01_abi_prof ? nt01_abi_prof[2] : 0ULL;
    gUsbPhase.startAbiAllocWait = &nt01_abi_prof ? nt01_abi_prof[8] : 0ULL;
    gUsbPhase.startAbiFreeWait = &nt01_abi_prof ? nt01_abi_prof[11] : 0ULL;
    gUsbPhase.startAbiMapWait = &nt01_abi_prof ? nt01_abi_prof[14] : 0ULL;
    gUsbPhase.startAbiWfCnt = &nt01_abi_prof ? nt01_abi_prof[3] : 0ULL;
    gUsbPhase.startAbiWfUs = &nt01_abi_prof ? nt01_abi_prof[4] : 0ULL;
    gUsbPhase.startEdgeSteal[0] = &sheng_edge_cross_type_steals ? sheng_edge_cross_type_steals[0] : 0u;
    gUsbPhase.startEdgeSteal[1] = &sheng_edge_cross_type_steals ? sheng_edge_cross_type_steals[1] : 0u;
    gUsbPhase.startEdgeExcess[0] = &sheng_edge_idle_beside_excess ? sheng_edge_idle_beside_excess[0] : 0u;
    gUsbPhase.startEdgeExcess[1] = &sheng_edge_idle_beside_excess ? sheng_edge_idle_beside_excess[1] : 0u;
    for (unsigned qi = 0u; qi < 6u; ++qi) {
        gUsbPhase.startEdgeQueuedP[qi] = &sheng_edge_idle_beside_queued ? sheng_edge_idle_beside_queued[0][qi] : 0u;
    }
    gUsbPhase.startVmfCalls = (&nt01_vmf_calls ? __atomic_load_n(&nt01_vmf_calls, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startVmfTicks = (&nt01_vmf_ticks ? __atomic_load_n(&nt01_vmf_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startSrpCalls = (&nt01_srp_calls ? __atomic_load_n(&nt01_srp_calls, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startSrpPages = (&nt01_srp_pages ? __atomic_load_n(&nt01_srp_pages, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startSrpTicks = (&nt01_srp_ticks ? __atomic_load_n(&nt01_srp_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startVnCalls  = (&nt01_vn_calls ? __atomic_load_n(&nt01_vn_calls, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startVnPages  = (&nt01_vn_pages ? __atomic_load_n(&nt01_vn_pages, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startVnTicks  = (&nt01_vn_ticks ? __atomic_load_n(&nt01_vn_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startCsCalls  = (&nt01_cs_val_calls ? __atomic_load_n(&nt01_cs_val_calls, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startCsTicks  = (&nt01_cs_val_ticks ? __atomic_load_n(&nt01_cs_val_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startCsrCalls = (&nt01_csr_calls ? __atomic_load_n(&nt01_csr_calls, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startCsrTicks = (&nt01_csr_ticks ? __atomic_load_n(&nt01_csr_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startIsoDem   = (&nt01_launch_iso_demotes ? __atomic_load_n(&nt01_launch_iso_demotes, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startSbPre    = (&nt01_sb_preempts ? __atomic_load_n(&nt01_sb_preempts, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startUfsRdTicks = (&native_ufs_read_ticks ? __atomic_load_n(&native_ufs_read_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startUfsVfTicks = (&native_ufs_verify_ticks ? __atomic_load_n(&native_ufs_verify_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startStRdTicks  = (&native_ufs_store_rd_ticks ? __atomic_load_n(&native_ufs_store_rd_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startStWrTicks  = (&native_ufs_store_wr_ticks ? __atomic_load_n(&native_ufs_store_wr_ticks, __ATOMIC_RELAXED) : 0ULL);
    gUsbPhase.startStSyTicks  = (&native_ufs_store_sync_ticks ? __atomic_load_n(&native_ufs_store_sync_ticks, __ATOMIC_RELAXED) : 0ULL);
    if (gHitchProfEnabled && gHitchProfRing != nullptr) {
        __atomic_store_n(&gHitchProfWriteIdx, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gHitchProfActive, 1u, __ATOMIC_RELEASE);
    }
    if (gDprofBootEnabled && gDprof != nullptr &&
        (phaseStrEq(name, "SPOTLIGHT_PULL") ||
         phaseStrEq(name, "APP_LIB") ||
         phaseStrEq(name, "APPLIB_SEARCH") ||
         phaseStrEq(name, "CC_DRAG") ||
         phaseStrEq(name, "APP_OPEN_3"))) {
        __atomic_store_n(&nt01_dprof_active, 0u, __ATOMIC_RELEASE);
        IOSimpleLockLock(gDprof->lock);
        gDprof->startUs = dprofNowUs();
        gDprof->windowLimitMs = phaseStrEq(name, "SPOTLIGHT_PULL") ? 2000u :
                                phaseStrEq(name, "APP_LIB")        ? 1500u :
                                phaseStrEq(name, "APPLIB_SEARCH")  ?  650u :
                                phaseStrEq(name, "CC_DRAG")        ?  400u : 1500u;
        gDprof->capturePaths = phaseStrEq(name, "APPLIB_SEARCH") ? 1u : 0u;
        for (unsigned k = 0u; k < 4u; ++k) gDprof->lastStkUs[k] = 0ULL;
        for (unsigned k = 0u; k < kDprofMaxInflight; ++k) gDprof->inflight[k].tid = 0ULL;
        gDprof->stkCount = 0u;
        gDprof->scCount = 0u;
        gDprof->slowScCount = 0u;
        gDprof->fileCount = 0u;
        gDprof->ipcCount = 0u;
        gDprof->pathCount = 0u;
        IOSimpleLockUnlock(gDprof->lock);
        __atomic_store_n(&nt01_dprof_active, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&nt01_dprof_active, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&nt01_kb_trace, __ATOMIC_RELAXED) != 0u && &nt01_dump_kb_cache != nullptr) {
        if (phaseStrEq(name, "NOTIF_DRAG")) {
            nt01_dump_kb_cache("pre_notif");
        } else if (phaseStrEq(name, "SPOTLIGHT_PULL")) {
            nt01_dump_kb_cache("pre_spotlight");
        } else if (phaseStrEq(name, "APPLIB_SEARCH")) {
            nt01_dump_kb_cache("pre_applib_search");
        }
    }
    gUsbPhase.active = true;
}

static void handleStandalonePhase(const char *name, bool start)
{
    if (start) {
        handleUsbPhase(name);
    } else {
        handleUsbPhase("END");
        gUsbBench.active = false;
        gUsbBench.phases = 0;
    }
}

void liveTouchThread(void *waitForAutoSwipe, wait_result_t)
{
    thread_set_thread_name(current_thread(), "nt01-usb-touch");
    while (!__atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) ||
           (waitForAutoSwipe && __atomic_load_n(&autoSwipeOutcome, __ATOMIC_ACQUIRE) == 0))
        IOSleep(25);
    if (waitForAutoSwipe && __atomic_load_n(&autoSwipeOutcome, __ATOMIC_ACQUIRE) < 0) {
        IOLog("NT01_USB_TOUCH: aborted\n");
        return;
    }
    __atomic_store_n(&liveTouchStarted, true, __ATOMIC_RELEASE);
    IOLog("NT01_USB_TOUCH: ready\n");
    unsigned contact = 1;
    for (;;) {
        const unsigned st = __atomic_load_n(&liveTouchState, __ATOMIC_ACQUIRE);
        if (st == TouchQueued) {
            const auto event = liveTouchEvent;
            const auto before = native_touch_hid_reports;
            uint32_t stepUs = 8000u;
            PE_parse_boot_argn("nt01-usb-step-us", &stepUs, sizeof stepUs);
            if (stepUs < 1000u || stepUs > 20000u) stepUs = 8000u;
            strokeHuman(contact, event.x0, event.y0, event.x1, event.y1, event.frames, stepUs);
            contact = contact % 8 + 1;
            IOLog("NT01_USB_TOUCH: done frames=%u reports=%u\n",
                  event.frames, native_touch_hid_reports - before);
            __atomic_store_n(&liveTouchState, TouchIdle, __ATOMIC_RELEASE);
        } else if (st == PhaseQueued) {
            char name[NT01_USB_PHASE_MAX];
            copyPhaseStr(name, livePhaseReq, sizeof(name));
            handleUsbPhase(name);
            __atomic_store_n(&liveTouchState, TouchIdle, __ATOMIC_RELEASE);
        } else {
            IOSleep(5);
        }
    }
}

void nt01LiveTouchStart()
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("nt01-live-touch", &enabled, sizeof enabled) || enabled != 1) {
        IOLog("NT01_USB_TOUCH: skip en=%u\n", enabled);
        return;
    }

    unsigned autoSwipe = 1, scriptedSwipe = 0;
    PE_parse_boot_argn("nt01-auto-swipe", &autoSwipe, sizeof autoSwipe);
    PE_parse_boot_argn("swipe", &scriptedSwipe, sizeof scriptedSwipe);
    if (scriptedSwipe) {
        IOLog("NT01_USB_TOUCH: skip sw=%u\n", scriptedSwipe);
        return;
    }

    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&liveTouchInit, &idle, 1u,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    thread_t worker = nullptr;
    const kern_return_t kr = kernel_thread_start(liveTouchThread,
                                                 autoSwipe ? &autoSwipeOutcome : nullptr, &worker);
    if (kr != KERN_SUCCESS) {
        __atomic_store_n(&liveTouchInit, 0u, __ATOMIC_RELEASE);
        IOLog("NT01_USB_TOUCH: start_err kr=%d\n", (int)kr);
        return;
    }
    thread_deallocate(worker);
    unsigned hp = 0u, dp = 0u, kt = 0u;
    bool hpThreadStarted = false;
    PE_parse_boot_argn("nt01-hitch-prof", &hp, sizeof(hp));
    PE_parse_boot_argn("nt01-deep-prof", &dp, sizeof(dp));
    PE_parse_boot_argn("nt01-kb-trace", &kt, sizeof(kt));
    if (kt == 1u) {
        __atomic_store_n(&nt01_kb_trace, 1u, __ATOMIC_RELEASE);
    }
    if (hp == 1u && &nt01_cpufreq_sample_cpus != nullptr) {
        gHitchProfRing = static_cast<HitchProfSample *>(IOMallocData(kHitchProfCap * sizeof(HitchProfSample)));
        if (gHitchProfRing != nullptr) {
            gHitchProfEnabled = 1u;
            thread_t hpWorker = nullptr;
            if (kernel_thread_start(hitchProfThread, nullptr, &hpWorker) == KERN_SUCCESS) {
                thread_deallocate(hpWorker);
                hpThreadStarted = true;
            }
        }
    }
    if (dp == 1u) {
        gDprof = static_cast<Nt01DeepProf *>(IOMallocData(sizeof(Nt01DeepProf)));
        if (gDprof != nullptr) {
            memset(gDprof, 0, sizeof(Nt01DeepProf));
            gDprof->lock = IOSimpleLockAlloc();
            if (gDprof->lock != nullptr) {
                gDprofBootEnabled = 1u;
                if (!hpThreadStarted) {
                    thread_t dpWorker = nullptr;
                    if (kernel_thread_start(hitchProfThread, nullptr, &dpWorker) == KERN_SUCCESS) {
                        thread_deallocate(dpWorker);
                    }
                }
            }
        }
    }
}

void nt01LiveTouchAutoSwipeFinished()
{
    __atomic_store_n(&autoSwipeOutcome, 1, __ATOMIC_RELEASE);
}

void nt01LiveTouchAutoSwipeAborted()
{
    __atomic_store_n(&autoSwipeOutcome, -1, __ATOMIC_RELEASE);
}
}

extern "C" int nt01_usb_touch_reserve(const Nt01UsbTouch *event)
{
    if (!nt01_usb_touch_valid(event) ||
        !__atomic_load_n(&liveTouchStarted, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    unsigned idle = TouchIdle;
    if (!__atomic_compare_exchange_n(&liveTouchState, &idle, TouchReserved,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    liveTouchEvent = *event;
    return 1;
}

extern "C" void nt01_usb_touch_finish(int committed)
{
    __atomic_store_n(&liveTouchState, committed ? TouchQueued : TouchIdle, __ATOMIC_RELEASE);
}

extern "C" int nt01_usb_phase_reserve(const char *name)
{
    if (!name || !name[0] || !__atomic_load_n(&liveTouchStarted, __ATOMIC_ACQUIRE))
        return -1;
    unsigned idle = TouchIdle;
    if (!__atomic_compare_exchange_n(&liveTouchState, &idle, PhaseReserved,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    copyPhaseStr(livePhaseReq, name, sizeof(livePhaseReq));
    return 1;
}

extern "C" void nt01_usb_phase_finish(int committed)
{
    __atomic_store_n(&liveTouchState, committed ? PhaseQueued : TouchIdle, __ATOMIC_RELEASE);
}
