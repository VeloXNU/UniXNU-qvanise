#include "Nt01UsbTouch.h"

namespace {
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
    uint64_t startAbiSubWait;
    uint64_t startAbiAllocWait;
    uint64_t startAbiFreeWait;
    uint64_t startAbiMapWait;
    uint64_t startAbiWfCnt;
    uint64_t startAbiWfUs;
    uint32_t startEdgeSteal[2];
    uint32_t startEdgeExcess[2];
    uint32_t startEdgeQueuedP[6];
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
    }
    gUsbPhase.active = false;
    gUsbBench.phases++;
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
    if (!PE_parse_boot_argn("nt01-live-touch", &enabled, sizeof enabled) || enabled != 1)
        return;

    unsigned autoSwipe = 1, scriptedSwipe = 0;
    PE_parse_boot_argn("nt01-auto-swipe", &autoSwipe, sizeof autoSwipe);
    PE_parse_boot_argn("swipe", &scriptedSwipe, sizeof scriptedSwipe);
    if (scriptedSwipe)
        return;

    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&liveTouchInit, &idle, 1u,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    thread_t worker = nullptr;
    if (kernel_thread_start(liveTouchThread,
                            autoSwipe ? &autoSwipeOutcome : nullptr, &worker) != KERN_SUCCESS) {
        __atomic_store_n(&liveTouchInit, 0u, __ATOMIC_RELEASE);
        return;
    }
    thread_deallocate(worker);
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
