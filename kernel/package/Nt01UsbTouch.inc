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
};

struct UsbBenchTotals {
    bool active;
    uint64_t startAbs;
    uint32_t startRet;
    uint32_t phases;
};

UsbPhaseWindow gUsbPhase;
UsbBenchTotals gUsbBench;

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

static void flushUsbPhase(uint64_t nowAbs, uint32_t sub, uint32_t ret, uint32_t vsync, uint32_t fsr)
{
    if (!gUsbPhase.active) return;
    const uint32_t durMs = elapsedMsSince(gUsbPhase.startAbs, nowAbs);
    const uint32_t dSub = sub - gUsbPhase.startSub;
    const uint32_t dRet = ret - gUsbPhase.startRet;
    const uint32_t dVs = vsync - gUsbPhase.startVsync;
    const uint32_t fps10 = durMs ? (uint32_t)(((uint64_t)dRet * 10000ULL) / durMs) : 0u;
    IOLog("NT01_PHASE_FPS phase=%s dur_ms=%u sw_sub=%u sw_ret=%u fps=%u.%u vsync=%u fsr=0x%x\n",
          gUsbPhase.name, durMs, dSub, dRet, fps10 / 10u, fps10 % 10u, dVs, fsr);
    gUsbPhase.active = false;
    gUsbBench.phases++;
}

static void handleUsbPhase(const char *name)
{
    const uint64_t nowAbs = mach_absolute_time();
    const uint32_t sub = usbSwapSubNow();
    const uint32_t ret = usbSwapRetNow();
    const uint32_t vsync = usbVsyncNow();
    const uint32_t fsr = usbFsrNow();

    flushUsbPhase(nowAbs, sub, ret, vsync, fsr);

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
    gUsbPhase.active = true;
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
            strokeHuman(contact, event.x0, event.y0, event.x1, event.y1, event.frames, 8000);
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
