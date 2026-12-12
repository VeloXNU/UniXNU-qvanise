#include "../../package/Nt01SensorOptions.h"
extern "C" struct processor *cpu_to_processor(int cpu) __attribute__((weak_import));
extern "C" struct processor *thread_bind(struct processor *processor) __attribute__((weak_import));
extern "C" void proc_selfname(char *buf, int size) __attribute__((weak_import));
extern "C" volatile uint64_t native_adreno_vm_phase_us[2][8];
extern "C" volatile uint64_t native_adreno_vm_kind_us[5][3];
extern "C" volatile uint32_t native_adreno_vm_preflight_fast[3];
extern "C" volatile uint32_t native_adreno_pool_stats_uncached[2];
extern "C" volatile uint32_t native_touch_hid_reports __attribute__((weak_import));
#include "Nt01PanelBrightness.inc"
#include "Nt01HallInputs.inc"
class Nt01VirtualBacklight : public IOService {
    OSDeclareDefaultStructors(Nt01VirtualBacklight)
public:
    static constexpr uint32_t kMaxLevel = 2047u;
    static constexpr uint32_t kMinNits = 2u;
    static constexpr uint32_t kMidNits = 140u;
    static constexpr uint32_t kMaxNits = 500u;
    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static inline volatile uint32_t gReqCount = 0u;
    static inline volatile uint32_t gLastLevel = 1024u;

    IOLock *panelLock = nullptr;
    uint64_t lastDcsLog = 0;
    uint32_t skippedDcsLogs = 0;
    uint32_t lastAppliedDbv = 0xffffffffu;
    IOReturn lastLoggedResult = kIOReturnSuccess;
    vm_offset_t panelPage = 0;
    vm_offset_t intfPage = 0;
    bool applied = false;
    bool physical = false;
    bool useLpDcs = false;

    void preparePanel() {
        physical = nt01SensorOption("panel-dcs") == 1;
        if (!physical) return;
        unsigned lpArg = 0;
        useLpDcs = PE_parse_boot_argn("panel-dcs-lp", &lpArg, sizeof(lpArg)) && lpArg == 1u;
        panelLock = IOLockAlloc();
        if (panelLock) {
            panelPage = ml_io_map_unmappable(0xae94000u, 0x1000u, 0x7u);
            intfPage = ml_io_map_unmappable(0xae36000u, 0x1000u, 0x7u);
            if (panelPage) Nt01PanelBrightness::logConfig(reinterpret_cast<volatile uint32_t *>(panelPage), useLpDcs);
        }
    }

    void free() override {
        if (intfPage) ml_io_unmap(intfPage, 0x1000u);
        if (panelPage) ml_io_unmap(panelPage, 0x1000u);
        if (panelLock) IOLockFree(panelLock);
        IOService::free();
    }

    static const OSMetaClass *appleMetaClass(const OSMetaClassBase *) { return gAppleClass; }

    static uint32_t levelForNits(int32_t fixed) {
        if (fixed <= 0) return 0u;
        const uint64_t scale = static_cast<uint64_t>(kMaxNits) << 16;
        const uint64_t scaled = (static_cast<uint64_t>(fixed) * kMaxLevel + scale / 2u) / scale;
        return scaled < 1u ? 1u : (scaled > kMaxLevel ? kMaxLevel : static_cast<uint32_t>(scaled));
    }

    void publish(uint32_t value) {
        OSDictionary *brightness = OSDictionary::withCapacity(3);
        OSDictionary *milliNits = OSDictionary::withCapacity(3);
        OSDictionary *parameters = OSDictionary::withCapacity(2);
        OSNumber *min = OSNumber::withNumber(0ULL, 32);
        OSNumber *max = OSNumber::withNumber(kMaxLevel, 32);
        OSNumber *current = OSNumber::withNumber(value, 32);
        OSNumber *minMilli = OSNumber::withNumber(static_cast<uint64_t>(kMinNits) * 1000ULL, 32);
        OSNumber *maxMilli = OSNumber::withNumber(static_cast<uint64_t>(kMaxNits) * 1000ULL, 32);
        OSNumber *currentMilli = OSNumber::withNumber(static_cast<uint64_t>(value) * kMaxNits * 1000ULL / kMaxLevel, 32);
        if (brightness && milliNits && parameters && min && max && current && minMilli && maxMilli && currentMilli) {
            brightness->setObject("min", min);
            brightness->setObject("max", max);
            brightness->setObject("value", current);
            milliNits->setObject("min", minMilli);
            milliNits->setObject("max", maxMilli);
            milliNits->setObject("value", currentMilli);
            parameters->setObject("brightness", brightness);
            parameters->setObject("BrightnessMilliNits", milliNits);
            setProperty("IODisplayParameters", parameters);
        }
        OSSafeReleaseNULL(min); OSSafeReleaseNULL(max); OSSafeReleaseNULL(current);
        OSSafeReleaseNULL(minMilli); OSSafeReleaseNULL(maxMilli); OSSafeReleaseNULL(currentMilli);
        OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(parameters);
    }

    void publishCalibration() {
        const int32_t table[3] = {
            static_cast<int32_t>(kMinNits << 16),
            static_cast<int32_t>(kMidNits << 16),
            static_cast<int32_t>(kMaxNits << 16)
        };
        if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", marketing);
            marketing->release();
        }
        if (OSData *value = OSData::withBytes(&table[2], sizeof(table[2]))) {
            setProperty("LmaxProduct", value);
            value->release();
        }
        const struct { const char *key; uint32_t nits; } products[] = {
            {"LminProduct", kMinNits}, {"LmidProduct", kMidNits}
        };
        for (const auto &product : products) {
            if (OSNumber *value = OSNumber::withNumber(product.nits, 32)) {
                setProperty(product.key, value);
                value->release();
            }
        }
        OSDictionary *calibration = OSDictionary::withCapacity(10);
        if (!calibration) return;
        const struct { const char *key; uint32_t value; } fields[] = {
            {"current-for-max-backlight", 20u},
            {"current-for-mid-backlight", 10u},
            {"hardware-max-current-limit", 25u},
            {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
            {"lMinPanel", kMinNits},   {"lMidPanel", kMidNits},   {"lMaxPanel", kMaxNits},
            {"milliAmps2NitsScaleFactor", 25u}
        };
        for (const auto &field : fields) {
            if (OSNumber *number = OSNumber::withNumber(static_cast<uint64_t>(field.value) << 16, 32)) {
                calibration->setObject(field.key, number);
                number->release();
            }
        }
        setProperty("backlight-calibration-parameters", calibration);
        calibration->release();
    }

    bool impersonate() {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        if (!gAppleClass && name) {
            (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMPlatform");
            gAppleClass = OSMetaClass::getMetaClassWithName(name);
        }
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#else
        enum { kSlots = 320, kGetMetaClass = 7 };
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy) return false;
        memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kSlots * sizeof(uintptr_t));
        copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClass);
        __asm__ volatile("dmb ish" ::: "memory");
        *reinterpret_cast<uintptr_t **>(this) = copy;
        return true;
#endif
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) return kIOReturnBadArgument;
        uint32_t goal = __atomic_load_n(&gLastLevel, __ATOMIC_RELAXED);
        uint32_t raw;
        bool usedNits = false;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"))) {
            raw = nits->unsigned32BitValue();
            usedNits = true;
            goal = levelForNits(static_cast<int32_t>(raw));
        } else if (OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
            raw = brightness->unsigned32BitValue();
            const int32_t requested = static_cast<int32_t>(raw);
            goal = requested < 0 ? 0u : (static_cast<uint32_t>(requested) > kMaxLevel ? kMaxLevel : static_cast<uint32_t>(requested));
        } else {
            return kIOReturnSuccess;
        }
        const uint32_t cnt = __atomic_add_fetch(&gReqCount, 1u, __ATOMIC_ACQ_REL);
        if (physical) {
            if (!panelPage || !panelLock) return kIOReturnNotReady;
            const uint32_t targetDbv = Nt01PanelBrightness::dbvForLevel(goal);
            IOLockLock(panelLock);
            if (!applied || targetDbv != lastAppliedDbv) {
                Nt01PanelBrightness::TransferDiag diag{};
                IOReturn rc = Nt01PanelBrightness::setLevel(
                    reinterpret_cast<volatile uint32_t *>(panelPage),
                    reinterpret_cast<volatile uint32_t *>(intfPage),
                    goal, useLpDcs, &diag);
                uint64_t now=mach_absolute_time(), elapsed=0;
                absolutetime_to_nanoseconds(now-lastDcsLog,&elapsed);
                if (!lastDcsLog || rc!=lastLoggedResult || elapsed>=250000000) {
                    static const char dcsFormat[] __attribute__((section("__DATA_CONST,__const"))) =
                        "NT01_BL_DCS req=%u source=system cause=unspecified level=%u dbv=%u rc=0x%x skipped=%u vb=%u l0=%u l1=%u us=%u\n";
                    IOLog(dcsFormat, cnt, goal, targetDbv, unsigned(rc), skippedDcsLogs,
                          unsigned(diag.usedVblank), diag.lineBefore, diag.lineAfter, diag.xferUs);
                    lastDcsLog=now;lastLoggedResult=rc;skippedDcsLogs=0;
                } else ++skippedDcsLogs;
                if (rc != kIOReturnSuccess) {
                    applied = false;
                    IOLockUnlock(panelLock);
                    return rc;
                }
                lastAppliedDbv = targetDbv;
                applied = true;
            }
        }
        __atomic_store_n(&gLastLevel, goal, __ATOMIC_RELEASE);
        publish(goal);
        if (physical) IOLockUnlock(panelLock);
        if (cnt <= 12u) {
            static const char fmt[] __attribute__((section("__DATA_CONST,__const"))) =
                "NT01_BL_INPUT req=%u nits=%u raw=%u goal=%u\n";
            IOLog(fmt, cnt, unsigned(usedNits), raw, goal);
        }
        return kIOReturnSuccess;
    }
};
#if __has_feature(ptrauth_calls)
Nt01VirtualBacklight::MetaClass Nt01VirtualBacklight::gMetaClass;
const OSMetaClass * const Nt01VirtualBacklight::metaClass = &Nt01VirtualBacklight::gMetaClass;
const OSMetaClass * const Nt01VirtualBacklight::superClass = &IOService::gMetaClass;
Nt01VirtualBacklight::Nt01VirtualBacklight(const OSMetaClass *meta) : IOService(meta) {}
Nt01VirtualBacklight::~Nt01VirtualBacklight() {}
const OSMetaClass *Nt01VirtualBacklight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(Nt01VirtualBacklight, IOService, )
OSDefineDefaultStructors(Nt01VirtualBacklight, IOService)
#else
OSDefineMetaClassAndStructors(Nt01VirtualBacklight, IOService)
#endif

// The inherited DSI scanout and Hall GPIOs are available even if GMU startup
// is delayed. Both callers are on IOKit threads; publish only once per boot.
extern "C" void nt01_start_panel_services() {
    static unsigned started;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) return;
    Nt01HallInputs::start(IOService::getPlatform());
    Nt01VirtualBacklight *bl = OSTypeAlloc(Nt01VirtualBacklight);
    if (bl && bl->init() && bl->attach(IOService::getPlatform())) {
        bl->preparePanel();
        bl->publishCalibration();
        bl->publish(1024u);
        const bool imp = bl->impersonate();
        if (imp) {
            bl->setProperty("NativeSandboxGrantProcess", "backboardd");
            bl->setProperty("backlight-control", true);
        }
        bl->registerService();
        IOLog("NT01_BL_PUBLISH ok=1 imp=%u\n", unsigned(imp));
        bl->release();
    } else {
        if (bl) bl->release();
        IOLog("NT01_BL_PUBLISH ok=0 imp=0\n");
    }
}

// Persistent Adreno 750 HWSCHED runtime + NativeAdrenoGpu / IOAcceleratorES (Metal) publisher
extern "C" volatile uint32_t nt01_hw_split_stats[4] = {};
extern "C" volatile uint64_t nt01_hw_prof[12] = {};
extern "C" volatile uint32_t nt01_hw_pace_stats[3] = {};
extern "C" volatile uint64_t nt01_hw_split_gpu[6] = {};
extern "C" volatile uint64_t nt01_hw_preempt_stats[6] = {};
extern "C" {
    extern int (*native_adreno_cached_read32)(uint64_t physical, uint32_t *value);
    void native_adreno_hwsched_wake(void) __attribute__((weak_import));
    void native_adreno_gpu_interrupt(uint32_t status) __attribute__((weak_import));
    extern volatile uint64_t native_adreno_fence_wake[8] __attribute__((weak_import));
    void native_legacy_dpu_irq_stats(uint32_t out[8]) __attribute__((weak_import));
    boolean_t pmap_valid_address(uint64_t physical);
    uintptr_t phystokv(uint64_t physical);
    extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
    extern volatile uint32_t native_ufs_dpu_smmu[24] __attribute__((weak_import));
    extern volatile uint32_t native_ufs_dpu_check[8] __attribute__((weak_import));
    extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
    extern volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
    void native_ufs_stats_text(char *, size_t) __attribute__((weak_import));
    extern volatile uint32_t native_ufs_irq_mode __attribute__((weak_import));
    extern volatile uint32_t native_ufs_list_mode __attribute__((weak_import));
    void nt01_cpufreq_log(const char *) __attribute__((weak_import));
}

namespace Nt01Hwsched {

static int hwCachedRead32(uint64_t physical, uint32_t *out) {
    if (!out || (physical & 3ULL) || !pmap_valid_address(physical)) return -1;
    const uintptr_t kv = phystokv(physical);
    if (!kv) return -1;
    const uintptr_t line = kv & ~uintptr_t(63);
    __asm__ volatile("dc civac, %0\n\tdsb sy" :: "r"(line) : "memory");
    *out = *reinterpret_cast<const volatile uint32_t *>(kv);
    __asm__ volatile("dc civac, %0\n\tdsb sy" :: "r"(line) : "memory");
    return 0;
}

static constexpr unsigned kMaxCtx = 64u;
static constexpr unsigned kMaxJobs = 256u;
static constexpr uint32_t kCtxqGmuBase = 0x64010000u;

struct HwCtx {
    NativeAdrenoVm *vm = nullptr;
    uint32_t ctxId = 0, asid = 0, ctxqGmuVa = 0, rbIdx = 0, nextTs = 0, retiredTs = 0, badTs = 0;
    uint64_t ptRoot = 0, sop = 0, eop = 0, ctxqHandle = 0;
    uint64_t lastIb0Va = 0;
    uint32_t lastIb0Bytes = 0, lastIbCount = 0;
    uint64_t lastIb1Va = 0;
    uint32_t lastIb1Bytes = 0;
    NativeAdrenoMemory ctxqMem{};
    volatile uint32_t *ctxqHdr = nullptr;
    uint32_t ctxqWr = 0, ctxqCachedRd = 0;
    bool active = false, bad = false;
    bool procNamed = false, isSpringBoard = false;
    char procName[24]{};
    uint32_t avgDurUs = 0;
    uint32_t peakDurUs = 0;
    uint64_t lastRetireUs = 0;
};

struct HwJob {
    uint32_t globalFence = 0, ctxTs = 0;
    uint16_t ctxSlot = 0, handleCount = 0;
    uint64_t queue = 0, submitUs = 0;
    NativeAdrenoVm *vm = nullptr;
    uint64_t handles[NativeAdrenoSubmitMaxBuffers]{};
    bool active = false, isServer = false, isBg = false, bgInFlightAtSub = false;
    uint32_t bgFenceAtSub = 0;
};

static HandshakeIO gIo{};
static volatile uint32_t *gGpu = nullptr;
static volatile uint32_t *gAo = nullptr;
static uint32_t gSeq = 0;
static uint32_t gNextCtxId = 2u;
static uint32_t gNextCtxqPage = 0;
static bool gHwPreemptActive = false;
struct SubmitScratch {
    uint64_t handles[NativeAdrenoSubmitMaxBuffers];
    uint32_t pkt[8 + 3 * 80];
};
static HwCtx *gCtxs = nullptr;
static HwJob *gJobs = nullptr;
static SubmitScratch *gSubmitScratch = nullptr;
static volatile uint32_t gLastSubmitted = 0;
static volatile uint32_t gLastRetired = 0;
static volatile uint32_t gActiveJobs = 0;
static volatile uint64_t gActiveCtxMask = 0;
static uint64_t gActiveJobMask[4] = {};
static volatile uint32_t *gJobActiveFence = nullptr;
static uint32_t gTotalCtxReg = 0, gTotalSubmits = 0, gTotalRetires = 0, gTotalTimeouts = 0, gTotalErrs = 0;
static uint32_t gF2hLogs = 0, gToLogs = 0;
static IOLock *gHwLock = nullptr;
static IOLock *gPaceLock = nullptr;
static volatile uint32_t gPaceWaiters = 0u;
static volatile uint32_t gHwIrqEnabled = 0u;
static void onMsgqIrq(void) {
    if (native_adreno_gpu_interrupt) native_adreno_gpu_interrupt(1u << 20);
}
static bool gProbeRawSnoop = false;
static NativeAdrenoVm *volatile gServerVm = nullptr;
static volatile uint32_t gServerInFlight = 0u;
static volatile uint32_t gBgInFlight = 0u;
static volatile uint64_t gLastServerSubmitUs = 0;
static volatile uint64_t gLastFastServerSubmitUs = 0;
static volatile uint32_t gFastServerStreak = 0u;
static volatile uint64_t gLastServerRetireUs = 0;
static volatile uint64_t gLastHeavyBgRetireUs = 0;
static volatile uint64_t gLastHeavyBgSubmitUs = 0;
static volatile uint32_t gServerAvgDurUs = 0;
static bool gpuPaceEnabled() {
    static int sMode = -1;
    if (sMode < 0) {
        unsigned v = 1u;
        PE_parse_boot_argn("nt01-gpu-pace", &v, sizeof(v));
        sMode = (v == 0u) ? 0 : 1;
    }
    return sMode == 1;
}

static bool gpuHwPrioEnabled() {
    static int sMode = -1;
    if (sMode < 0) {
        unsigned v = 1u;
        PE_parse_boot_argn("nt01-gpu-hwprio", &v, sizeof(v));
        sMode = (v == 0u) ? 0 : 1;
    }
    return sMode == 1;
}

static uint32_t gpuPreemptStyle() {
    static int sStyle = -1;
    if (sStyle < 0) {
        unsigned v = 2u; // 0=DEFAULT, 1=RINGBUFFER, 2=FINEGRAIN (KGSL_CONTEXT_PREEMPT_STYLE_FINEGRAIN)
        PE_parse_boot_argn("nt01-gpu-preempt", &v, sizeof(v));
        if (v > 2u) v = 2u;
        sStyle = int(v);
    }
    return uint32_t(sStyle);
}

static bool gpuSbNoPace() {
    static int sVal = -1;
    if (sVal < 0) {
        unsigned v = 1u;
        PE_parse_boot_argn("nt01-sb-nopace", &v, sizeof(v));
        sVal = (v != 0u) ? 1 : 0;
    }
    return sVal != 0;
}

static uint32_t gpuBgHeavyDurUs() {
    static int sDur = -1;
    if (sDur < 0) {
        unsigned v = 1500u; // 0 disables heavy-BG classification
        PE_parse_boot_argn("nt01-bg-heavy-dur-us", &v, sizeof(v));
        if (v != 0u) {
            if (v < 500u) v = 500u;
            if (v > 10000u) v = 10000u;
        }
        sDur = int(v);
    }
    return uint32_t(sDur);
}

static uint32_t gpuBgHeavyIntervalUs() {
    static int sInt = -1;
    if (sInt < 0) {
        unsigned v = 30000u; // 30Hz heavy-bg pacing (25ms < 30ms < 33.33ms -> pure 30.0 FPS)
        PE_parse_boot_argn("nt01-bg-heavy-interval-us", &v, sizeof(v));
        if (v > 250000u) v = 250000u;
        sInt = int(v);
    }
    return uint32_t(sInt);
}

static uint32_t gpuBgBurstHoldUs() {
    static int sHold = -1;
    if (sHold < 0) {
        unsigned v = 0u;
        PE_parse_boot_argn("nt01-bg-burst-hold-ms", &v, sizeof(v));
        if (v > 30000u) v = 30000u;
        sHold = int(v * 1000u);
    }
    return uint32_t(sHold);
}

static uint32_t effectiveHeavyBgIntervalUs() {
    const uint32_t base = gpuBgHeavyIntervalUs();
    if (!base) return 0u;
    const uint32_t srvAvg = __atomic_load_n(&gServerAvgDurUs, __ATOMIC_RELAXED);
    if (srvAvg >= 6000u) {
        uint32_t scaled = base * 4u;
        if (scaled > 250000u) scaled = 250000u;
        return scaled;
    }
    if (srvAvg >= 4000u) {
        uint32_t scaled = base * 2u;
        if (scaled > 125000u) scaled = 125000u;
        return scaled;
    }
    return base;
}

static uint32_t ctxAvgDurUs(void *vmPtr) {
    if (!vmPtr || !gCtxs) return 0u;
    for (unsigned i = 0; i < kMaxCtx; ++i) {
        if (gCtxs[i].active && gCtxs[i].vm == vmPtr) {
            return __atomic_load_n(&gCtxs[i].avgDurUs, __ATOMIC_RELAXED);
        }
    }
    return 0u;
}

static bool ctxIsSpringBoard(void *vmPtr) {
    if (!vmPtr || !gCtxs) return false;
    for (unsigned i = 0; i < kMaxCtx; ++i) {
        if (gCtxs[i].active && gCtxs[i].vm == vmPtr) {
            if (__atomic_load_n(&gCtxs[i].isSpringBoard, __ATOMIC_RELAXED)) return true;
        }
    }
    return false;
}

static unsigned bbPinCpu() {
    static int sCpu = -1;
    if (sCpu < 0) {
        unsigned v = 0u;
        PE_parse_boot_argn("nt01-bb-pin-cpu", &v, sizeof(v));
        sCpu = (v <= 7u) ? int(v) : 0;
    }
    return unsigned(sCpu);
}

static bool ctxIsHeavyBg(void *vmPtr, uint32_t heavyDur) {
    if (!vmPtr || !gCtxs || heavyDur == 0u) return false;
    for (unsigned i = 0; i < kMaxCtx; ++i) {
        if (gCtxs[i].active && gCtxs[i].vm == vmPtr) {
            if (__atomic_load_n(&gCtxs[i].avgDurUs, __ATOMIC_RELAXED) >= heavyDur ||
                __atomic_load_n(&gCtxs[i].peakDurUs, __ATOMIC_RELAXED) >= 3000u) {
                return true;
            }
        }
    }
    return false;
}

static uint32_t gLastTouchHidSeen = 0u;
static uint64_t gLastTouchActivityUs = 0ULL;
static bool touchBurstActive(uint64_t nowUs) {
    if (&native_touch_hid_reports != nullptr) {
        const uint32_t cur = __atomic_load_n(&native_touch_hid_reports, __ATOMIC_RELAXED);
        const uint32_t prev = __atomic_load_n(&gLastTouchHidSeen, __ATOMIC_RELAXED);
        if (cur != prev) {
            __atomic_store_n(&gLastTouchHidSeen, cur, __ATOMIC_RELAXED);
            __atomic_store_n(&gLastTouchActivityUs, nowUs, __ATOMIC_RELEASE);
            return true;
        }
    }
    const uint64_t lastT = __atomic_load_n(&gLastTouchActivityUs, __ATOMIC_ACQUIRE);
    return (lastT != 0ULL && nowUs >= lastT && (nowUs - lastT) < 250000ULL);
}

static uint32_t bgPaceWaitUs(void *vmPtr, uint64_t nowUs, bool &isHeavyOut, uint32_t *effIntervalOut = nullptr) {
    isHeavyOut = false;
    const bool srvBusy = (__atomic_load_n(&gServerInFlight, __ATOMIC_ACQUIRE) > 0u);
    const bool bgBusy = (__atomic_load_n(&gBgInFlight, __ATOMIC_ACQUIRE) >= 1u);
    const bool isSb = ctxIsSpringBoard(vmPtr);
    if (isSb && gpuSbNoPace()) return 0u;
    const uint32_t heavyDur = gpuBgHeavyDurUs();
    const uint32_t rawEffInt = effectiveHeavyBgIntervalUs();
    const uint32_t effInt = (isSb && rawEffInt > 16666u) ? 16666u : rawEffInt;
    const uint32_t holdUs = isSb ? 0u : gpuBgBurstHoldUs();
    if (effIntervalOut) *effIntervalOut = effInt;
    const uint64_t burstWinUs = (holdUs > 0u) ? 150000ULL : 30000ULL;
    const uint64_t lastSrvSub = __atomic_load_n(&gLastServerSubmitUs, __ATOMIC_ACQUIRE);
    const uint64_t burstRefUs = (holdUs > 0u) ? __atomic_load_n(&gLastFastServerSubmitUs, __ATOMIC_ACQUIRE) : lastSrvSub;
    const bool touchActive = (holdUs > 0u) && touchBurstActive(nowUs);
    const bool serverBurst = touchActive || (burstRefUs != 0ULL && nowUs >= burstRefUs && (nowUs - burstRefUs) < burstWinUs);
    const bool heavyCtx = (heavyDur > 0u && ctxIsHeavyBg(vmPtr, heavyDur));
    const bool isHeavy = (heavyCtx && effInt > 0u && serverBurst);
    isHeavyOut = isHeavy;
    if (!isHeavy) {
        if (heavyCtx && !isSb) {
            const uint32_t targetInt = gpuBgHeavyIntervalUs();
            if (targetInt > 0u) {
                const uint64_t lastSub = __atomic_load_n(&gLastHeavyBgSubmitUs, __ATOMIC_ACQUIRE);
                if (lastSub != 0ULL && nowUs >= lastSub && (nowUs - lastSub) < targetInt) {
                    uint32_t waitUs = uint32_t(targetInt - (nowUs - lastSub));
                    if (effIntervalOut) *effIntervalOut = targetInt;
                    isHeavyOut = true;
                    return waitUs;
                }
            }
        }
        return (srvBusy || bgBusy) ? 1u : 0u;
    }
    if (holdUs > 0u) {
        if (effIntervalOut) *effIntervalOut = holdUs;
        uint64_t holdRefUs = burstRefUs;
        if (touchActive) {
            const uint64_t tUs = __atomic_load_n(&gLastTouchActivityUs, __ATOMIC_ACQUIRE);
            if (tUs > holdRefUs) holdRefUs = tUs;
        }
        const uint64_t sinceSub = (nowUs >= holdRefUs) ? (nowUs - holdRefUs) : 0ULL;
        uint32_t waitUs = (sinceSub < burstWinUs) ? uint32_t(burstWinUs - sinceSub) : 1000u;
        if (waitUs > 25000u) waitUs = 25000u;
        if ((srvBusy || bgBusy) && waitUs < 1000u) waitUs = 1000u;
        return waitUs;
    }
    uint64_t lastHeavy = __atomic_load_n(&gLastHeavyBgSubmitUs, __ATOMIC_ACQUIRE);
    const uint64_t lastHeavyRet = __atomic_load_n(&gLastHeavyBgRetireUs, __ATOMIC_ACQUIRE);
    if (lastHeavyRet > lastHeavy) lastHeavy = lastHeavyRet;
    uint32_t waitUs = 0u;
    if (lastHeavy != 0ULL && nowUs >= lastHeavy && (nowUs - lastHeavy) < effInt) {
        waitUs = uint32_t(effInt - (nowUs - lastHeavy));
    }
    if (srvBusy || bgBusy) {
        if (waitUs < 1000u) waitUs = 1000u;
    } else if (nowUs >= lastSrvSub) {
        const uint64_t lastSrvRet = __atomic_load_n(&gLastServerRetireUs, __ATOMIC_ACQUIRE);
        const bool justRetired = (lastSrvRet != 0ULL && nowUs >= lastSrvRet && (nowUs - lastSrvRet) < 1500ULL);
        if (!justRetired) {
            const uint64_t sinceSub = nowUs - lastSrvSub;
            if (sinceSub >= 7200ULL && sinceSub < 9000ULL) {
                const uint32_t guardRem = uint32_t(9000ULL - sinceSub);
                if (guardRem > waitUs) waitUs = guardRem;
            }
        }
    }
    return waitUs;
}

static uint32_t gpuPaceCapUs() {
    static uint32_t sCap = 0u;
    if (!sCap) {
        unsigned v = 7000u;
        PE_parse_boot_argn("nt01-gpu-pace-cap", &v, sizeof(v));
        if (v < 1000u) v = 1000u;
        if (v > 30000u) v = 30000u;
        sCap = v;
    }
    return sCap;
}

struct HwLockGuard {
    IOLock *l;
    explicit HwLockGuard(IOLock *lk) : l(lk) { if (l) IOLockLock(l); }
    ~HwLockGuard() { if (l) IOLockUnlock(l); }
};

extern "C" boolean_t ml_get_interrupts_enabled(void);
extern "C" boolean_t ml_at_interrupt_context(void);
extern "C" int get_preemption_level(void);
static IOReturn retireCompletedLocked();

static uint64_t clockNowUs(void *) {
    return (boardTicks() * 1000ULL) / 19200ULL;
}

static __attribute__((noinline)) void spinHwUs(uint32_t us) {
    const uint64_t start = boardTicks();
    const uint64_t ticks = (uint64_t(us) * 192ULL) / 10ULL + 1ULL;
    while (boardTicks() - start < ticks) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static int clockIdle(void *) {
    spinHwUs(10u);
    if (gHwLock) {
        HwLockGuard guard(gHwLock);
        (void)retireCompletedLocked();
    }
    return 0;
}

static int timerRead32(void *, uint32_t address, uint32_t *value) {
    if (!value || !gIo.core) return -1;
    if (address == NativeAdrenoTimer::gmuLowOffset()) {
        *value = loadGpuClock(gIo.core + 0x80);
        return 0;
    }
    if (address == NativeAdrenoTimer::gmuHighOffset()) {
        *value = loadGpuClock(gIo.core + 0x81);
        return 0;
    }
    return -1;
}

static void handleF2hPacket(volatile uint32_t *mr, unsigned rd, unsigned n, uint32_t hdr) {
    const unsigned id = hdr & 255u;
    const unsigned type = (hdr >> 16) & 15u;
    auto mw = [&](unsigned k) { return k < n ? mr[(rd + k) & 1023u] : 0u; };
    if (!(type == 0u && id == 133u) && gF2hLogs < 16u) {
        ++gF2hLogs;
        IOLog("NT01_HW_F2H hdr=0x%x n=%u w1..8=%x,%x,%x,%x,%x,%x,%x,%x\n",
              hdr, n, mw(1), mw(2), mw(3), mw(4), mw(5), mw(6), mw(7), mw(8));
        if (n > 9u) {
            IOLog("NT01_HW_F2H_EX w9..16=%x,%x,%x,%x,%x,%x,%x,%x\n",
                  mw(9), mw(10), mw(11), mw(12), mw(13), mw(14), mw(15), mw(16));
        }
        if (n > 17u) {
            IOLog("NT01_HW_F2H_EX2 w17..28=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x\n",
                  mw(17), mw(18), mw(19), mw(20), mw(21), mw(22),
                  mw(23), mw(24), mw(25), mw(26), mw(27), mw(28));
        }
    }
    if (id == 0x96u && n >= 5u && gCtxs) {
        const uint32_t badCtxId = mw(2);
        const uint32_t badTs = mw(4);
        const uint32_t badErr = mw(1);
        bool found = false;
        for (unsigned s = 0u; s < kMaxCtx; ++s) {
            if (gCtxs[s].active && gCtxs[s].ctxId == badCtxId) {
                found = true;
                if (!gCtxs[s].bad) {
                    gCtxs[s].bad = true;
                    gCtxs[s].badTs = badTs;
                    IOLog("NT01_HW_CTX_BAD slot=%u id=%u err=0x%x ts=%u\n",
                          s, badCtxId, badErr, badTs);
                    const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;
                    const uint32_t st3 = gGpu ? loadGpuClock(gGpu + 0x213) : 0u;
                    const uint32_t int0 = gGpu ? loadGpuClock(gGpu + 0x201) : 0u;
                    const uint32_t sqe = gGpu ? loadGpuClock(gGpu + 0x808) : 0u;
                    const uint32_t flt = gGpu ? loadGpuClock(gGpu + 0x821) : 0u;
                    const uint32_t cpint = gGpu ? loadGpuClock(gGpu + 0x823) : 0u;
                    IOLog("NT01_HW_FAULT_REGS rbbm=0x%x st3=0x%x int0=0x%x sqe=0x%x flt=0x%x cpint=0x%x ib0=0x%llx sz=%u cnt=%u\n",
                          rbbm, st3, int0, sqe, flt, cpint,
                          static_cast<unsigned long long>(gCtxs[s].lastIb0Va),
                          gCtxs[s].lastIb0Bytes, gCtxs[s].lastIbCount);
                    volatile uint32_t *smmu = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
                    if (smmu) {
                        const uint32_t sctlr = loadGpuClock(smmu + 0x20000 / 4);
                        const uint32_t t0Lo = loadGpuClock(smmu + (0x20000 + 0x20) / 4);
                        const uint32_t t0Hi = loadGpuClock(smmu + (0x20000 + 0x24) / 4);
                        const uint32_t fsr = loadGpuClock(smmu + (0x20000 + 0x58) / 4);
                        const uint32_t fLo = loadGpuClock(smmu + (0x20000 + 0x60) / 4);
                        const uint32_t fHi = loadGpuClock(smmu + (0x20000 + 0x64) / 4);
                        const uint32_t syn0 = loadGpuClock(smmu + (0x20000 + 0x68) / 4);
                        const uint64_t cbTtbr0 = (static_cast<uint64_t>(t0Hi) << 32) | t0Lo;
                        const uint64_t far = (static_cast<uint64_t>(fHi) << 32) | fLo;
                        IOLog("NT01_HW_FAULT_SMMU ctx_ttbr=0x%llx asid=%u cb_ttbr0=0x%llx sctlr=0x%x fsr=0x%x far=0x%llx syn0=0x%x ib1=0x%llx sz1=%u\n",
                              static_cast<unsigned long long>(gCtxs[s].ptRoot), gCtxs[s].asid,
                              static_cast<unsigned long long>(cbTtbr0), sctlr, fsr,
                              static_cast<unsigned long long>(far), syn0,
                              static_cast<unsigned long long>(gCtxs[s].lastIb1Va), gCtxs[s].lastIb1Bytes);
                    }
                }
                break;
            }
        }
        if (!found) {
            IOLog("NT01_HW_CTX_BAD slot=999 id=%u err=0x%x ts=%u\n",
                  badCtxId, badErr, badTs);
            const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;
            const uint32_t st3 = gGpu ? loadGpuClock(gGpu + 0x213) : 0u;
            const uint32_t int0 = gGpu ? loadGpuClock(gGpu + 0x201) : 0u;
            const uint32_t sqe = gGpu ? loadGpuClock(gGpu + 0x808) : 0u;
            const uint32_t flt = gGpu ? loadGpuClock(gGpu + 0x821) : 0u;
            const uint32_t cpint = gGpu ? loadGpuClock(gGpu + 0x823) : 0u;
            IOLog("NT01_HW_FAULT_REGS rbbm=0x%x st3=0x%x int0=0x%x sqe=0x%x flt=0x%x cpint=0x%x ib0=0x0 sz=0 cnt=0\n",
                  rbbm, st3, int0, sqe, flt, cpint);
        }
    }
}

static void drainHfiMsgqQuiet(bool forceMmio = false) {
    auto mem = activeHfiQueue;
    if (!mem) return;
    if (mem->writeCombined()) __asm__ volatile("dmb ishld" ::: "memory");
    else if (mem->acquireDeviceWrites(0, 12288)) return;
    auto w = static_cast<volatile uint32_t *>(mem->descriptor()->getBytesNoCopy());
    if (!w) return;
    auto msg = w + 18;
    volatile uint32_t *mr = w + 848 / 4 + 1024;
    unsigned rd = msg[10], wr = msg[11];
    if ((rd | wr) & 3u || rd >= 1024u || wr >= 1024u) return;
    if (rd == wr && !forceMmio) return;
    bool drained = false;
    while (rd != wr) {
        const uint32_t hdr = mr[rd];
        const unsigned n = (hdr >> 8) & 255u;
        if (!n || n > 255u) break;
        const unsigned adv = (n + 3u) & ~3u;
        handleF2hPacket(mr, rd, n, hdr);
        rd = (rd + adv) & 1023u;
        drained = true;
    }
    if (loadGpuClock(gIo.core + 0x192) & 1u) write(gIo.core + 0x191, 1u);
    if (drained) {
        __asm__ volatile("dmb oshst" ::: "memory");
        msg[10] = rd;
        __asm__ volatile("dsb sy" ::: "memory");
        (void)mem->publishForDevice(0, 4096, true);
    }
}

static bool hasUnreadHfiMsgqLockless() {
    auto mem = activeHfiQueue;
    if (!mem || !mem->writeCombined()) return false;
    __asm__ volatile("dmb ishld" ::: "memory");
    auto w = static_cast<const volatile uint32_t *>(mem->descriptor()->getBytesNoCopy());
    if (!w) return false;
    const volatile uint32_t *msg = w + 18;
    const unsigned rd = msg[10], wr = msg[11];
    return ((rd | wr) & 3u) == 0u && rd < 1024u && wr < 1024u && rd != wr;
}

static bool anyCtxCompletedLockless() {
    if (!gCtxs || !startStore) return false;
    uint64_t mask = __atomic_load_n(&gActiveCtxMask, __ATOMIC_ACQUIRE);
    while (mask) {
        const unsigned s = unsigned(__builtin_ctzll(mask));
        mask &= mask - 1ULL;
        const uint32_t cid = __atomic_load_n(&gCtxs[s].ctxId, __ATOMIC_ACQUIRE);
        if (!cid) continue;
        uint32_t rts = 0;
        if (startStore->retired(cid, rts) &&
            rts != __atomic_load_n(&gCtxs[s].retiredTs, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}

static bool sendHfiCmdLocked(const uint32_t *packet, unsigned count, uint32_t &ackErrOut, uint32_t &failStageOut) {
    ackErrOut = 0u;
    failStageOut = 0u;
    auto mem = activeHfiQueue;
    if (!mem || !packet || !count || count > 160u || (packet[0] >> 8) != count) {
        failStageOut = 10u;
        return false;
    }
    drainHfiMsgqQuiet(true);
    if (mem->acquireDeviceWrites(0, 12288)) {
        failStageOut = 11u;
        return false;
    }
    auto w = static_cast<volatile uint32_t *>(mem->descriptor()->getBytesNoCopy());
    if (!w) {
        failStageOut = 12u;
        return false;
    }
    auto cmd = w + 6;
    auto msg = w + 18;
    volatile uint32_t *cr = w + 848 / 4;
    volatile uint32_t *mr = cr + 1024;

    auto logFail = [&](uint32_t st) {
        failStageOut = st;
        IOLog("NT01_HW_HFI_FAIL st=%u id=0x%x cmd=%u/%u msg=%u/%u intr=0x%x fw=0x%x hfi=0x%x gx=0x%x irq0=0x%x irq1=0x%x ack=0x%x\n",
              failStageOut, packet[0] & 255u, cmd[10], cmd[11], msg[10], msg[11],
              gIo.core ? loadGpuClock(gIo.core + 0x192) : 0u,
              gIo.core ? loadGpuClock(gIo.core + 0x1c) : 0u,
              gIo.core ? loadGpuClock(gIo.core + 0x180) : 0u,
              gIo.core ? loadGpuClock(gIo.core + 0xd0) : 0u,
              __atomic_load_n(&gmuInterrupts[0].seen, __ATOMIC_ACQUIRE),
              __atomic_load_n(&gmuInterrupts[1].seen, __ATOMIC_ACQUIRE), ackErrOut);
    };

    const uint64_t cmdWaitStart = boardTicks();
    bool cmdIdle = false;
    do {
        (void)mem->acquireDeviceWrites(0, 4096);
        const unsigned crd = cmd[10], cwr = cmd[11];
        if (((crd | cwr) & 3u) || crd >= 1024u || cwr >= 1024u) {
            logFail(1u);
            return false;
        }
        if (crd == cwr) { cmdIdle = true; break; }
        IODelay(10);
    } while (boardTicks() - cmdWaitStart < 3840000ULL);
    if (!cmdIdle) {
        logFail(1u);
        return false;
    }

    const unsigned wr = cmd[11];
    const unsigned padded = (count + 3u) & ~3u;
    const unsigned end = (wr + padded) & 1023u;
    const uint32_t seq = (gSeq++) & 0xfffu;
    const uint32_t sent = packet[0] | (seq << 20);
    const uint32_t wire = ((packet[0] & 255u) == 12u) ? sent : (sent | (1u << 19));
    for (unsigned i = 0u; i < padded; ++i) {
        cr[(wr + i) & 1023u] = (i == 0u) ? wire : ((i < count) ? packet[i] : 0xfafafafau);
    }
    __asm__ volatile("dmb oshst" ::: "memory");
    cmd[11] = end;
    __asm__ volatile("dsb sy" ::: "memory");
    (void)mem->publishForDevice(0, 8192, true);
    __asm__ volatile("dsb sy" ::: "memory");
    write(gIo.core + 0x194, 1u);

    const uint64_t waitStart = boardTicks();
    do {
        if (loadGpuClock(gIo.core + 0x192) & 1u) write(gIo.core + 0x191, 1u);
        (void)mem->acquireDeviceWrites(0, 12288);
        unsigned rd = msg[10];
        const unsigned mwr = msg[11];
        if (((rd | mwr) & 3u) || rd >= 1024u || mwr >= 1024u) {
            logFail(2u);
            return false;
        }
        while (rd != mwr) {
            const uint32_t hdr = mr[rd];
            const unsigned n = (hdr >> 8) & 255u;
            const unsigned type = (hdr >> 16) & 15u;
            if (!n || n > 255u) {
                logFail(3u);
                return false;
            }
            const unsigned adv = (n + 3u) & ~3u;
            const unsigned nextRd = (rd + adv) & 1023u;
            if (type == 1u && n >= 3u && ((mr[(rd + 1u) & 1023u] & ~(1u << 19)) == sent)) {
                ackErrOut = mr[(rd + 2u) & 1023u];
                __asm__ volatile("dmb oshst" ::: "memory");
                msg[10] = nextRd;
                __asm__ volatile("dsb sy" ::: "memory");
                (void)mem->publishForDevice(0, 4096, true);
                if (ackErrOut != 0u) {
                    logFail(4u);
                    return false;
                }
                return true;
            }
            handleF2hPacket(mr, rd, n, hdr);
            rd = nextRd;
            __asm__ volatile("dmb oshst" ::: "memory");
            msg[10] = rd;
            __asm__ volatile("dsb sy" ::: "memory");
            (void)mem->publishForDevice(0, 4096, true);
        }
        if (gIo.fatal()) {
            logFail(5u);
            return false;
        }
        IODelay(10);
    } while (boardTicks() - waitStart < 19200000ULL);

    logFail(6u);
    return false;
}

static bool sendCtxqWrap(HwCtx &ctx, const uint32_t *packet, unsigned count) {
    if (!packet || !count || count > 250u || (packet[0] >> 8) != count) return false;
    volatile uint32_t *hdr = ctx.ctxqHdr;
    if (!hdr) return false;
    constexpr uint32_t kSz = 1012u;
    const uint32_t padded = (count + 3u) & ~3u;
    const uint32_t wr = ctx.ctxqWr;
    if (wr >= kSz) return false;
    uint32_t rd = ctx.ctxqCachedRd;
    uint32_t freeWords = (rd > wr) ? (rd - wr) : (kSz - wr + rd);
    bool room = (freeWords > padded);
    if (!room) {
        for (unsigned wait = 0; wait < 10000u; ++wait) {
            rd = hdr[5];
            if (rd >= kSz) return false;
            ctx.ctxqCachedRd = rd;
            freeWords = (rd > wr) ? (rd - wr) : (kSz - wr + rd);
            if (freeWords > padded) { room = true; break; }
            IODelay(50);
        }
    }
    if (!room) return false;
    volatile uint32_t *ring = hdr + 12u;
    const uint32_t seq = (gSeq++) & 0xfffu;
    const uint32_t wire = packet[0] | (seq << 20);
    uint32_t idx = wr;
    for (uint32_t i = 0; i < padded; ++i) {
        ring[idx] = (i == 0u) ? wire : ((i < count) ? packet[i] : 0xfafafafau);
        if (++idx == kSz) idx = 0u;
    }
    __asm__ volatile("dmb oshst" ::: "memory");
    hdr[6] = idx;
    ctx.ctxqWr = idx;
    __asm__ volatile("dsb sy" ::: "memory");
    write(gIo.core + 0x194, 1u << (2u + (ctx.rbIdx & 3u)));
    return true;
}

static IOReturn ensureCtx(NativeAdrenoVm *vm, bool isServer, uint16_t &slotOut) {
    for (unsigned s = 0; s < kMaxCtx; ++s) {
        if (gCtxs[s].active && gCtxs[s].vm == vm) {
            slotOut = uint16_t(s);
            return kIOReturnSuccess;
        }
    }
    unsigned freeSlot = kMaxCtx;
    for (unsigned s = 0; s < kMaxCtx; ++s) {
        if (!gCtxs[s].active) { freeSlot = s; break; }
    }
    if (freeSlot >= kMaxCtx || !startStore) return kIOReturnNoResources;

    HwCtx &c = gCtxs[freeSlot];
    c.vm = vm;
    c.ctxId = 0;
    for (unsigned tries = 0; tries < 790u; ++tries) {
        uint32_t cand = gNextCtxId++;
        if (gNextCtxId > 800u) gNextCtxId = 2u;
        bool inUse = false;
        for (unsigned s = 0; s < kMaxCtx; ++s) {
            if (gCtxs[s].active && gCtxs[s].ctxId == cand) { inUse = true; break; }
        }
        if (!inUse) { c.ctxId = cand; break; }
    }
    if (!c.ctxId) return kIOReturnNoResources;

    static constexpr uint64_t kMask49 = (1ULL << 49) - 1ULL;
    uint64_t sop = 0, eop = 0;
    if (!startStore->slots(c.ctxId, sop, eop)) return kIOReturnNoResources;
    c.sop = sop & kMask49;
    c.eop = eop & kMask49;
    c.ptRoot = vm->ttbr0();
    c.asid = vm->asid();
    c.ctxqGmuVa = kCtxqGmuBase + ((gNextCtxqPage++) & 0xffu) * 4096u;
    c.rbIdx = 0u;
    c.nextTs = 0;
    __atomic_store_n(&c.retiredTs, 0u, __ATOMIC_RELEASE);
    c.badTs = 0;
    c.bad = false;
    c.lastIb0Va = 0;
    c.lastIb0Bytes = 0;
    c.lastIbCount = 0;
    c.lastIb1Va = 0;
    c.lastIb1Bytes = 0;
    c.ctxqHandle = 0;
    c.ctxqHdr = nullptr;
    c.ctxqWr = 0;
    c.ctxqCachedRd = 0;
    __atomic_store_n(&c.avgDurUs, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&c.peakDurUs, 0u, __ATOMIC_RELAXED);
    c.lastRetireUs = 0;
    c.procNamed = false;
    c.isSpringBoard = false;
    bzero(c.procName, sizeof(c.procName));
    if (proc_selfname) proc_selfname(c.procName, sizeof(c.procName));
    c.procName[sizeof(c.procName) - 1] = '\0';
    const bool sb = (strncmp(c.procName, "SpringBoard", 11) == 0);
    __atomic_store_n(&c.isSpringBoard, sb, __ATOMIC_RELEASE);
    c.procNamed = true;

    IOReturn rc = c.ctxqMem.allocate(4096u, 36, false, 4096u);
    if (rc) return rc;
    auto *cqPtr = reinterpret_cast<uint32_t *>(c.ctxqMem.descriptor()->getBytesNoCopy());
    if (!cqPtr) { (void)c.ctxqMem.release(); return kIOReturnNoMemory; }
    bzero(cqPtr, 4096u);
    cqPtr[1] = c.ctxqGmuVa + 0x30u;
    cqPtr[2] = (4096u - 0x30u) / 4u;
    rc = c.ctxqMem.makeWriteCombined();
    __asm__ volatile("dsb sy" ::: "memory");
    if (!rc) {
        constexpr unsigned gmuPerm = ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KPrivileged;
        rc = Nt01GmuMapping::vm.map(&c.ctxqMem, 0, c.ctxqGmuVa, gmuPerm, 0, 2, &c.ctxqHandle);
    }
    if (rc || !c.ctxqHandle) {
        if (c.ctxqHandle) { (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0; }
        (void)c.ctxqMem.release();
        return rc ? rc : kIOReturnNoMemory;
    }

    const bool hwPrio = gpuHwPrioEnabled();
    const uint32_t prio = isServer ? 1u : (sb ? 6u : 12u);
    const uint32_t pStyle = hwPrio ? gpuPreemptStyle() : 0u;
    uint32_t ctxFlags = (1u << 5) |
                        (hwPrio ? ((prio & 0xfu) << 12) : 0u) |
                        ((pStyle & 0x7u) << 25);
    uint32_t regCtx[7] = {
        0x780u, c.ctxId, ctxFlags, uint32_t(c.ptRoot), uint32_t(c.ptRoot >> 32), c.asid, startStore->bank()
    };
    uint32_t regErr = 0u, regSt = 0u;
    bool regOk = sendHfiCmdLocked(regCtx, 7u, regErr, regSt);
    if (pStyle != 0u && (!regOk || regErr != 0u)) {
        IOLog("NT01_HW_CTX_PREEMPT_FB slot=%u id=%u flags=0x%x ok=%u err=0x%x st=%u proc=%s\n",
              freeSlot, c.ctxId, ctxFlags, unsigned(regOk), regErr, regSt,
              c.procName[0] ? c.procName : "?");
        ctxFlags = (1u << 5) | (hwPrio ? ((prio & 0xfu) << 12) : 0u);
        regCtx[2] = ctxFlags;
        regErr = 0u;
        regSt = 0u;
        regOk = sendHfiCmdLocked(regCtx, 7u, regErr, regSt);
    }
    if (hwPrio && (!regOk || regErr != 0u)) {
        IOLog("NT01_HW_CTX_PRIO_FB slot=%u id=%u flags=0x%x ok=%u err=0x%x st=%u proc=%s\n",
              freeSlot, c.ctxId, ctxFlags, unsigned(regOk), regErr, regSt,
              c.procName[0] ? c.procName : "?");
        ctxFlags = 1u << 5;
        regCtx[2] = ctxFlags;
        regErr = 0u;
        regSt = 0u;
        regOk = sendHfiCmdLocked(regCtx, 7u, regErr, regSt);
    }
    bool ptrOk = false;
    uint32_t ptrErr = 0u, ptrSt = 0u;
    if (regOk) {
        c.rbIdx = gHwPreemptActive ? (((ctxFlags >> 12) & 0xfu) >> 2) : 0u;
        if (c.rbIdx > 3u) c.rbIdx = 3u;
        const uint32_t ptrCtx[10] = {
            0xa86u, c.ctxId, uint32_t(c.sop), uint32_t(c.sop >> 32),
            uint32_t(c.eop), uint32_t(c.eop >> 32), 0u, 0u, 0u, c.ctxqGmuVa
        };
        ptrOk = sendHfiCmdLocked(ptrCtx, 10u, ptrErr, ptrSt);
    }
    if (!regOk || !ptrOk) {
        ++gTotalErrs;
        IOLog("NT01_HW_CTX_FAIL slot=%u id=%u asid=%u ok=%u/%u err=0x%x/0x%x st=%u/%u\n",
              freeSlot, c.ctxId, c.asid, unsigned(regOk), unsigned(ptrOk), regErr, ptrErr, regSt, ptrSt);
        (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0;
        (void)c.ctxqMem.release();
        return kIOReturnIOError;
    }
    c.ctxqHdr = reinterpret_cast<volatile uint32_t *>(cqPtr);
    c.active = true;
    ++gTotalCtxReg;
    if (gTotalCtxReg <= 12u) {
        IOLog("NT01_HW_CTX slot=%u id=%u asid=%u rb=%u flags=0x%x prio=%u srv=%u sb=%u proc=%s ttbr=0x%llx\n",
              freeSlot, c.ctxId, c.asid, c.rbIdx, ctxFlags, hwPrio ? prio : 0u,
              unsigned(isServer), unsigned(sb), c.procName[0] ? c.procName : "?",
              static_cast<unsigned long long>(c.ptRoot));
    }
    slotOut = uint16_t(freeSlot);
    return kIOReturnSuccess;
}

static IOReturn retireCompletedLocked() {
    if (!gCtxs || !gJobs || !startStore) return kIOReturnNotReady;
    const uint64_t r0 = clockNowUs(nullptr);
    drainHfiMsgqQuiet(false);
    const uint32_t activeCount = __atomic_load_n(&gActiveJobs, __ATOMIC_ACQUIRE);
    if (activeCount == 0u) {
        nt01_hw_prof[5] += clockNowUs(nullptr) - r0;
        return kIOReturnSuccess;
    }
    uint64_t ctxMask = __atomic_load_n(&gActiveCtxMask, __ATOMIC_ACQUIRE);
    while (ctxMask) {
        const unsigned s = unsigned(__builtin_ctzll(ctxMask));
        ctxMask &= ctxMask - 1ULL;
        HwCtx &c = gCtxs[s];
        if (!c.active) {
            __atomic_fetch_and(&gActiveCtxMask, ~(1ULL << s), __ATOMIC_RELEASE);
            continue;
        }
        uint32_t rts = __atomic_load_n(&c.retiredTs, __ATOMIC_RELAXED);
        if (rts != c.nextTs) {
            uint32_t cur = 0;
            if (startStore->retired(c.ctxId, cur)) {
                rts = cur;
                __atomic_store_n(&c.retiredTs, rts, __ATOMIC_RELEASE);
            }
        }
        if (rts == c.nextTs) {
            __atomic_fetch_and(&gActiveCtxMask, ~(1ULL << s), __ATOMIC_RELEASE);
        }
    }
    const uint64_t nowUs = clockNowUs(nullptr);
    uint64_t acqUs = 0;
    bool retiredAny = false;
    for (unsigned w = 0; w < 4u; ++w) {
        uint64_t m = gActiveJobMask[w];
        while (m) {
            const unsigned b = unsigned(__builtin_ctzll(m));
            m &= m - 1ULL;
            const unsigned j = (w << 6) | b;
            HwJob &job = gJobs[j];
            if (!job.active) {
                gActiveJobMask[w] &= ~(1ULL << b);
                continue;
            }
            HwCtx &jc = gCtxs[job.ctxSlot];
            const bool badJob = jc.bad && int32_t(job.ctxTs - jc.badTs) >= 0;
            if (badJob || int32_t(jc.retiredTs - job.ctxTs) >= 0) {
                if (!badJob && job.submitUs && nowUs >= job.submitUs) {
                    const uint64_t dur = nowUs - job.submitUs;
                    const uint32_t prevAvg = __atomic_load_n(&jc.avgDurUs, __ATOMIC_RELAXED);
                    const uint32_t nextAvg = prevAvg ? uint32_t((uint64_t(prevAvg) * 3ULL + dur) / 4ULL) : uint32_t(dur);
                    __atomic_store_n(&jc.avgDurUs, nextAvg, __ATOMIC_RELAXED);
                    const uint32_t prevPeak = __atomic_load_n(&jc.peakDurUs, __ATOMIC_RELAXED);
                    const uint32_t nextPeak = (dur > prevPeak) ? uint32_t(dur) : uint32_t((uint64_t(prevPeak) * 15ULL) / 16ULL);
                    __atomic_store_n(&jc.peakDurUs, nextPeak, __ATOMIC_RELAXED);
                    jc.lastRetireUs = nowUs;
                    nt01_hw_prof[6] += 1u;
                    nt01_hw_prof[7] += dur;
                    if (dur > nt01_hw_prof[8]) nt01_hw_prof[8] = dur;
                    if (job.isServer) {
                        __atomic_store_n(&gLastServerRetireUs, nowUs, __ATOMIC_RELEASE);
                        const uint32_t prevSrv = __atomic_load_n(&gServerAvgDurUs, __ATOMIC_RELAXED);
                        const uint32_t nextSrv = prevSrv ? uint32_t((uint64_t(prevSrv) * 3ULL + dur) / 4ULL) : uint32_t(dur);
                        __atomic_store_n(&gServerAvgDurUs, nextSrv, __ATOMIC_RELAXED);
                        nt01_hw_split_gpu[0] += 1u;
                        nt01_hw_split_gpu[1] += dur;
                        if (dur >= 6000u) nt01_hw_split_gpu[2] += 1u;
                        if (job.bgInFlightAtSub) {
                            nt01_hw_preempt_stats[2] += 1u;
                            nt01_hw_preempt_stats[3] += dur;
                            bool overtookBg = false;
                            for (unsigned bw = 0u; bw < 4u && !overtookBg; ++bw) {
                                uint64_t bm = gActiveJobMask[bw];
                                while (bm) {
                                    const unsigned bb = unsigned(__builtin_ctzll(bm));
                                    bm &= bm - 1ULL;
                                    const unsigned bj = (bw << 6) | bb;
                                    const HwJob &bjob = gJobs[bj];
                                    if (!bjob.active || !bjob.isBg) continue;
                                    if (int32_t(bjob.globalFence - job.bgFenceAtSub) > 0) continue;
                                    const HwCtx &bc = gCtxs[bjob.ctxSlot];
                                    const bool bBad = bc.bad && int32_t(bjob.ctxTs - bc.badTs) >= 0;
                                    if (!bBad && int32_t(bc.retiredTs - bjob.ctxTs) < 0) {
                                        overtookBg = true;
                                        break;
                                    }
                                }
                            }
                            if (overtookBg) nt01_hw_preempt_stats[1] += 1u;
                        } else {
                            nt01_hw_preempt_stats[4] += 1u;
                            nt01_hw_preempt_stats[5] += dur;
                        }
                    } else if (job.isBg) {
                        const uint32_t hDur = gpuBgHeavyDurUs();
                        if (hDur > 0u && (nextAvg >= hDur || nextPeak >= 3000u)) {
                            __atomic_store_n(&gLastHeavyBgRetireUs, nowUs, __ATOMIC_RELEASE);
                        }
                        nt01_hw_split_gpu[3] += 1u;
                        nt01_hw_split_gpu[4] += dur;
                        if (dur >= 6000u) nt01_hw_split_gpu[5] += 1u;
                    }
                }
                for (uint16_t i = 0; i < job.handleCount; ++i) {
                    (void)job.vm->retireJobAfterCompletion(job.handles[i]);
                }
                const uint64_t a0 = clockNowUs(nullptr);
                (void)job.vm->acquireImported();
                acqUs += clockNowUs(nullptr) - a0;
                job.active = false;
                if (job.isServer) { __atomic_sub_fetch(&gServerInFlight, 1u, __ATOMIC_RELEASE); job.isServer = false; }
                if (job.isBg) { __atomic_sub_fetch(&gBgInFlight, 1u, __ATOMIC_RELEASE); job.isBg = false; }
                job.bgInFlightAtSub = false;
                job.bgFenceAtSub = 0u;
                job.handleCount = 0;
                job.vm = nullptr;
                gActiveJobMask[w] &= ~(1ULL << b);
                if (gJobActiveFence) __atomic_store_n(&gJobActiveFence[j], 0u, __ATOMIC_RELEASE);
                __atomic_sub_fetch(&gActiveJobs, 1u, __ATOMIC_RELEASE);
                retiredAny = true;
                if (badJob) ++gTotalErrs;
                else ++gTotalRetires;
            }
        }
    }
    if (retiredAny) {
        const uint32_t sub = __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE);
        uint32_t prefix = sub;
        if (__atomic_load_n(&gActiveJobs, __ATOMIC_ACQUIRE) > 0u) {
            for (unsigned w = 0; w < 4u; ++w) {
                uint64_t m = gActiveJobMask[w];
                while (m) {
                    const unsigned b = unsigned(__builtin_ctzll(m));
                    m &= m - 1ULL;
                    const unsigned j = (w << 6) | b;
                    if (!gJobs[j].active) continue;
                    const uint32_t before = gJobs[j].globalFence - 1u;
                    if (int32_t(before - prefix) < 0) prefix = before;
                }
            }
        }
        __atomic_store_n(&gLastRetired, prefix, __ATOMIC_RELEASE);
        if (native_adreno_hwsched_wake) native_adreno_hwsched_wake();
        if (__atomic_load_n(&gPaceWaiters, __ATOMIC_ACQUIRE) > 0u && gPaceLock) {
            IOLockLock(gPaceLock);
            IOLockWakeup(gPaceLock, const_cast<uint32_t *>(&gPaceWaiters), false);
            IOLockUnlock(gPaceLock);
        }
    }
    nt01_hw_prof[5] += clockNowUs(nullptr) - r0;
    nt01_hw_prof[10] += acqUs;
    return kIOReturnSuccess;
}

static IOReturn opRetireCompleted(void *) {
    HwLockGuard guard(gHwLock);
    return retireCompletedLocked();
}

static bool fenceDone(uint32_t fence) {
    const uint32_t ret = __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE);
    if (int32_t(ret - fence) >= 0) return true;
    for (unsigned j = 0; j < kMaxJobs; ++j) {
        if (gJobs[j].active && gJobs[j].globalFence == fence) return false;
    }
    return true;
}

static IOReturn opWait(void *cookie, uint32_t fence, const NativeAdrenoRingClock *, uint32_t timeout_us) {
    const uint32_t sub = __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE);
    if (!fence || int32_t(fence - sub) > 0) return kIOReturnBadArgument;
    const uint64_t began = clockNowUs(nullptr);
    for (;;) {
        {
            HwLockGuard guard(gHwLock);
            (void)retireCompletedLocked();
            if (fenceDone(fence)) return kIOReturnSuccess;
        }
        if (!timeout_us) return kIOReturnTimeout;
        const uint64_t elapsed = clockNowUs(nullptr) - began;
        if (elapsed >= timeout_us) {
            ++gTotalTimeouts;
            if (gToLogs < 12u) {
                ++gToLogs;
                const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;
                volatile uint32_t *smmu = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
                const uint32_t fsr = smmu ? loadGpuClock(smmu + (0x20000 + 0x58) / 4) : 0u;
                IOLog("NT01_HW_TO f=%u sub=%u ret=%u rbbm=0x%x fsr=0x%x\n",
                      fence, __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE),
                      __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE), rbbm, fsr);
            }
            return kIOReturnTimeout;
        }
        if (elapsed < 4000u) spinHwUs(15u);
        else IOSleep(1);
    }
}

static IOReturn opWaitAll(void *cookie, const NativeAdrenoRingClock *clock, uint32_t timeout_us) {
    const uint64_t began = clockNowUs(nullptr);
    for (;;) {
        uint32_t newest = 0;
        bool any = false;
        {
            HwLockGuard guard(gHwLock);
            (void)retireCompletedLocked();
            for (unsigned j = 0; j < kMaxJobs; ++j) {
                if (gJobs[j].active) { any = true; newest = gJobs[j].globalFence; break; }
            }
        }
        if (!any) return kIOReturnSuccess;
        const uint64_t elapsed = clockNowUs(nullptr) - began;
        const uint32_t rem = (timeout_us > elapsed) ? uint32_t(timeout_us - elapsed) : 0u;
        IOReturn rc = opWait(cookie, newest, clock, rem);
        if (rc) return rc;
    }
}

static IOReturn opWaitRange(void *cookie, uint64_t first, uint64_t count,
                            const NativeAdrenoRingClock *clock, uint32_t timeout_us) {
    const uint64_t began = clockNowUs(nullptr);
    for (;;) {
        uint32_t match = 0;
        {
            HwLockGuard guard(gHwLock);
            (void)retireCompletedLocked();
            for (unsigned j = 0; j < kMaxJobs; ++j) {
                if (gJobs[j].active && (gJobs[j].queue - first) < count) {
                    match = gJobs[j].globalFence;
                    break;
                }
            }
        }
        if (!match) return kIOReturnSuccess;
        const uint64_t elapsed = clockNowUs(nullptr) - began;
        const uint32_t rem = (timeout_us > elapsed) ? uint32_t(timeout_us - elapsed) : 0u;
        IOReturn rc = opWait(cookie, match, clock, rem);
        if (rc) return rc;
    }
}

static IOReturn opSubmit(void *cookie, NativeAdrenoVm *vm, const NativeAdrenoSubmitBuffer *buffers,
                         size_t count, uint64_t queue, uint32_t *fence, const NativeAdrenoRingClock *) {
    if (!fence) return kIOReturnBadArgument;
    *fence = 0;
    if (!vm || !gCtxs || !gJobs || !gSubmitScratch) return kIOReturnNotReady;
    if (vm->unusable()) return kIOReturnNotPermitted;
    if (!buffers || !count || count > NativeAdrenoSubmitMaxBuffers) return kIOReturnBadArgument;

    NativeAdrenoVm *srv = __atomic_load_n(&gServerVm, __ATOMIC_ACQUIRE);
    const bool isServer = (srv != nullptr && vm == srv);
    const bool isBg = (srv != nullptr && !isServer && vm->asid() != 0u);
    if (isServer) {
        const unsigned pinCpu = bbPinCpu();
        if (pinCpu >= 1u && cpu_to_processor && thread_bind) {
            thread_t cur = current_thread();
            static thread_t sPinnedBbThread = nullptr;
            if (cur != __atomic_load_n(&sPinnedBbThread, __ATOMIC_RELAXED)) {
                struct processor *target = cpu_to_processor(int(pinCpu));
                if (target) {
                    (void)thread_bind(target);
                    __atomic_store_n(&sPinnedBbThread, cur, __ATOMIC_RELEASE);
                    static uint32_t sPinLogs = 0u;
                    if (sPinLogs < 8u) {
                        ++sPinLogs;
                        IOLog("NT01_BB_PIN cpu=%u th=%p\n", pinCpu, static_cast<void *>(cur));
                    }
                }
            }
        }
    }

    HwLockGuard guard(gHwLock);
    const uint64_t subT0 = clockNowUs(nullptr);
    uint64_t *handles = gSubmitScratch->handles;
    size_t handleCount = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto &b = buffers[i];
        if (!b.handle || !b.bytes || (b.bytes & 3u) || b.bytes > 0x7fffffffULL) return kIOReturnBadArgument;
        uint64_t iova = 0; size_t bytes = 0; unsigned perms = 0;
        IOReturn rc = vm->describe(b.handle, &iova, &bytes, &perms);
        if (rc) return rc;
        if (!(perms & ArmSmmu4KRead) || b.iova < iova || b.iova - iova > bytes || b.bytes > bytes - (b.iova - iova))
            return kIOReturnBadArgument;
        bool known = false;
        for (size_t k = 0; k < handleCount; ++k) if (handles[k] == b.handle) { known = true; break; }
        if (!known) handles[handleCount++] = b.handle;
    }

    (void)retireCompletedLocked();

    unsigned jobSlot = kMaxJobs;
    for (unsigned w = 0; w < 4u; ++w) {
        const uint64_t avail = ~gActiveJobMask[w];
        if (avail) {
            jobSlot = (w << 6) + unsigned(__builtin_ctzll(avail));
            break;
        }
    }
    if (jobSlot >= kMaxJobs) return kIOReturnBusy;

    for (size_t i = 0; i < handleCount; ++i) {
        IOReturn rc = vm->holdJob(handles[i]);
        if (rc) {
            while (i) (void)vm->retireJobAfterCompletion(handles[--i]);
            return rc;
        }
    }

    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t pubT0 = clockNowUs(nullptr);
    if (vm->writeCombinedTrusted()) {
        uint32_t reset = 0;
        (void)vm->reassertWriteCombined(&reset);
    }
    IOReturn pubRc = gProbeRawSnoop ? kIOReturnSuccess : vm->publishMapped();
    nt01_hw_prof[2] += clockNowUs(nullptr) - pubT0;
    if (pubRc) {
        for (size_t i = handleCount; i > 0;) (void)vm->retireJobAfterCompletion(handles[--i]);
        return pubRc;
    }

    uint16_t ctxSlot = 0;
    IOReturn ctxRc = ensureCtx(vm, isServer, ctxSlot);
    if (ctxRc) {
        for (size_t i = handleCount; i > 0;) (void)vm->retireJobAfterCompletion(handles[--i]);
        return ctxRc;
    }

    HwCtx &ctx = gCtxs[ctxSlot];
    if (!ctx.procNamed) {
        if (proc_selfname) proc_selfname(ctx.procName, sizeof(ctx.procName));
        ctx.procName[sizeof(ctx.procName) - 1] = '\0';
        const bool sb = (strncmp(ctx.procName, "SpringBoard", 11) == 0);
        __atomic_store_n(&ctx.isSpringBoard, sb, __ATOMIC_RELEASE);
        ctx.procNamed = true;
        static uint32_t sProcLogs = 0u;
        if (sProcLogs < 32u) {
            ++sProcLogs;
            IOLog("NT01_HWSCHED_PROC slot=%u ctx=%u asid=%u srv=%u sb=%u proc=%s\n",
                  unsigned(ctxSlot), ctx.ctxId, ctx.asid, unsigned(isServer),
                  unsigned(sb), ctx.procName[0] ? ctx.procName : "?");
        }
    }
    if (ctx.bad) {
        for (size_t i = handleCount; i > 0;) (void)vm->retireJobAfterCompletion(handles[--i]);
        return kIOReturnAborted;
    }
    if (count > 0u) {
        ctx.lastIb0Va = buffers[0].iova;
        ctx.lastIb0Bytes = buffers[0].bytes;
        ctx.lastIbCount = static_cast<uint32_t>(count);
        ctx.lastIb1Va = (count > 1u) ? buffers[1].iova : 0ULL;
        ctx.lastIb1Bytes = (count > 1u) ? buffers[1].bytes : 0u;
    }
    if (count > nt01_hw_split_stats[3]) nt01_hw_split_stats[3] = static_cast<uint32_t>(count);
    uint32_t sig[2] = {};
    bool haveSig = false;
    if (count > 80u) {
        nt01_hw_split_stats[0] = nt01_hw_split_stats[0] + 1u;
        haveSig = (vm->headWords(buffers[0].handle, buffers[0].iova, sig, 2u) == kIOReturnSuccess);
    }
    uint32_t finalCts = 0;
    uint32_t *pkt = gSubmitScratch->pkt;
    uint64_t splUs = 0, sendUs = 0;
    for (size_t off = 0; off < count; ) {
        const size_t rem = count - off;
        unsigned chunk = static_cast<unsigned>(rem > 80u ? 80u : rem);
        if (rem > 80u) {
            const uint64_t sp0 = clockNowUs(nullptr);
            bool matched = false;
            for (size_t k = off + 80u; k > off; --k) {
                uint32_t w[2] = {};
                if (vm->headWords(buffers[k].handle, buffers[k].iova, w, 2u) == kIOReturnSuccess) {
                    const bool isThread = ((w[0] >> 28) == 7u) && (((w[0] >> 16) & 0x7Fu) == 0x17u) && ((w[1] & 3u) == 3u);
                    if ((haveSig && sig[0] != 0u && w[0] == sig[0] && w[1] == sig[1]) || isThread) {
                        chunk = static_cast<unsigned>(k - off);
                        matched = true;
                        break;
                    }
                }
            }
            splUs += clockNowUs(nullptr) - sp0;
            nt01_hw_split_stats[matched ? 1u : 2u] = nt01_hw_split_stats[matched ? 1u : 2u] + 1u;
            static unsigned sSplitLog = 0;
            if (sSplitLog < 16u) {
                ++sSplitLog;
                IOLog("NT01_SPL c=%u o=%u k=%u m=%u %x %x\n",
                      (unsigned)count, (unsigned)off, chunk, matched ? 1u : 0u, sig[0], sig[1]);
            }
        }
        const uint32_t cts = ++ctx.nextTs;
        finalCts = cts;
        pkt[0] = ((8u + 3u * chunk) << 8) | 0x82u;
        pkt[1] = ctx.ctxId;
        pkt[2] = 1u << 5;
        pkt[3] = cts;
        pkt[4] = 0u;
        pkt[5] = 0u;
        pkt[6] = chunk;
        pkt[7] = 0u;
        for (unsigned k = 0; k < chunk; ++k) {
            const auto &ib = buffers[off + k];
            pkt[8u + 3u * k + 0u] = uint32_t(ib.iova);
            pkt[8u + 3u * k + 1u] = uint32_t(ib.iova >> 32);
            pkt[8u + 3u * k + 2u] = uint32_t(ib.bytes);
        }
        const uint64_t sn0 = clockNowUs(nullptr);
        if (!sendCtxqWrap(ctx, pkt, 8u + 3u * chunk)) {
            ++gTotalErrs;
            for (size_t i = handleCount; i > 0;) (void)vm->retireJobAfterCompletion(handles[--i]);
            return kIOReturnBusy;
        }
        sendUs += clockNowUs(nullptr) - sn0;
        off += chunk;
    }

    const uint64_t subDoneUs = clockNowUs(nullptr);
    const uint32_t gf = __atomic_add_fetch(&gLastSubmitted, 1u, __ATOMIC_ACQ_REL);
    HwJob &job = gJobs[jobSlot];
    job.globalFence = gf;
    job.ctxTs = finalCts;
    job.ctxSlot = ctxSlot;
    job.handleCount = uint16_t(handleCount);
    job.queue = queue;
    job.submitUs = subDoneUs;
    job.vm = vm;
    for (size_t i = 0; i < handleCount; ++i) job.handles[i] = handles[i];
    job.active = true;
    job.isServer = isServer;
    job.isBg = isBg;
    job.bgInFlightAtSub = false;
    job.bgFenceAtSub = 0u;
    (void)touchBurstActive(subDoneUs);
    if (isServer) {
        if (__atomic_load_n(&gBgInFlight, __ATOMIC_ACQUIRE) > 0u) {
            bool foundBg = false;
            uint32_t maxBgFence = 0u;
            for (unsigned bw = 0u; bw < 4u; ++bw) {
                uint64_t bm = gActiveJobMask[bw];
                while (bm) {
                    const unsigned bb = unsigned(__builtin_ctzll(bm));
                    bm &= bm - 1ULL;
                    const unsigned bj = (bw << 6) | bb;
                    const HwJob &bjob = gJobs[bj];
                    if (!bjob.active || !bjob.isBg) continue;
                    if (!foundBg || int32_t(bjob.globalFence - maxBgFence) > 0) {
                        foundBg = true;
                        maxBgFence = bjob.globalFence;
                    }
                }
            }
            if (foundBg) {
                job.bgInFlightAtSub = true;
                job.bgFenceAtSub = maxBgFence;
                nt01_hw_preempt_stats[0] += 1u;
            }
        }
        const uint64_t prevSrvSub = __atomic_load_n(&gLastServerSubmitUs, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastServerSubmitUs, subDoneUs, __ATOMIC_RELEASE);
        const uint64_t srvGap = (prevSrvSub != 0ULL && subDoneUs >= prevSrvSub) ? (subDoneUs - prevSrvSub) : 100000ULL;
        if (srvGap < 12000ULL) {
            if (__atomic_add_fetch(&gFastServerStreak, 1u, __ATOMIC_RELAXED) >= 1u) {
                __atomic_store_n(&gLastFastServerSubmitUs, subDoneUs, __ATOMIC_RELEASE);
            }
        } else {
            __atomic_store_n(&gFastServerStreak, 0u, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&gServerInFlight, 1u, __ATOMIC_RELEASE);
    } else if (isBg) {
        const uint32_t hDur = gpuBgHeavyDurUs();
        if (hDur > 0u &&
            (__atomic_load_n(&ctx.avgDurUs, __ATOMIC_RELAXED) >= hDur ||
             __atomic_load_n(&ctx.peakDurUs, __ATOMIC_RELAXED) >= 3000u)) {
            __atomic_store_n(&gLastHeavyBgSubmitUs, subDoneUs, __ATOMIC_RELEASE);
        }
        __atomic_add_fetch(&gBgInFlight, 1u, __ATOMIC_RELEASE);
    }
    gActiveJobMask[jobSlot >> 6] |= (1ULL << (jobSlot & 63u));
    __atomic_fetch_or(&gActiveCtxMask, 1ULL << ctxSlot, __ATOMIC_RELEASE);
    if (gJobActiveFence) __atomic_store_n(&gJobActiveFence[jobSlot], gf, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gActiveJobs, 1u, __ATOMIC_RELEASE);
    ++gTotalSubmits;
    nt01_hw_prof[0] += 1u;
    nt01_hw_prof[1] += subDoneUs - subT0;
    nt01_hw_prof[3] += splUs;
    nt01_hw_prof[4] += sendUs;
    nt01_hw_prof[9] += count;
    *fence = gf;
    return kIOReturnSuccess;
}

static bool opFencePending(void *, uint32_t fence) {
    if (!fence) return false;
    const uint32_t ret = __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE);
    if (int32_t(fence - ret) <= 0) return false;
    const uint32_t sub = __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE);
    if (int32_t(fence - sub) > 0) return false;
    if (__atomic_load_n(&gActiveJobs, __ATOMIC_ACQUIRE) == 0u) return false;
    if (!gJobActiveFence) return true;
    for (unsigned j = 0; j < kMaxJobs; ++j) {
        if (__atomic_load_n(&gJobActiveFence[j], __ATOMIC_ACQUIRE) == fence) return true;
    }
    return false;
}

static bool opFenceProgress(void *, uint32_t *submitted, uint32_t *retired, uint32_t *rings) {
    if (!submitted || !retired) return false;
    const uint32_t sub = __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE);
    uint32_t ret = __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE);
    if (sub != ret && (anyCtxCompletedLockless() || hasUnreadHfiMsgqLockless()) && gHwLock && IOLockTryLock(gHwLock)) {
        (void)retireCompletedLocked();
        IOLockUnlock(gHwLock);
        ret = __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE);
    }
    *submitted = sub;
    *retired = ret;
    if (rings) { rings[0] = ret; rings[1] = 0u; }
    return true;
}

static IOReturn opForgetVm(void *cookie, NativeAdrenoVm *vm, const NativeAdrenoRingClock *clock, uint32_t timeout_us) {
    if (!vm || !gCtxs || !gJobs) return kIOReturnBadArgument;
    const uint64_t began = clockNowUs(nullptr);
    for (;;) {
        uint32_t match = 0;
        {
            HwLockGuard guard(gHwLock);
            (void)retireCompletedLocked();
            for (unsigned j = 0; j < kMaxJobs; ++j) {
                if (gJobs[j].active && gJobs[j].vm == vm) { match = gJobs[j].globalFence; break; }
            }
        }
        if (!match) break;
        const uint64_t elapsed = clockNowUs(nullptr) - began;
        const uint32_t rem = (timeout_us > elapsed) ? uint32_t(timeout_us - elapsed) : 0u;
        IOReturn rc = opWait(cookie, match, clock, rem);
        if (rc) return rc;
    }
    HwLockGuard guard(gHwLock);
    for (unsigned s = 0; s < kMaxCtx; ++s) {
        if (!gCtxs[s].active || gCtxs[s].vm != vm) continue;
        HwCtx &c = gCtxs[s];
        const uint32_t unregCtx[3] = { 0x381u, c.ctxId, c.nextTs };
        uint32_t unregErr = 0u, unregSt = 0u;
        const bool unregOk = sendHfiCmdLocked(unregCtx, 3u, unregErr, unregSt);
        IOLog("NT01_HW_CTX_UNREG slot=%u id=%u ts=%u ok=%u err=0x%x st=%u\n",
              s, c.ctxId, c.nextTs, unregOk ? 1u : 0u, unregErr, unregSt);
        if (c.ctxqMem.descriptor() && !c.ctxqMem.acquireDeviceWrites(0, 4096u)) {
            auto *cq = reinterpret_cast<volatile uint32_t *>(c.ctxqMem.descriptor()->getBytesNoCopy());
            if (cq) {
                cq[6] = cq[5];
                __asm__ volatile("dsb sy" ::: "memory");
                (void)c.ctxqMem.publishForDevice(0, 4096u, true);
            }
        }
        if (unregOk) {
            if (c.ctxqHandle) { (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0; }
            if (c.ctxqMem.backed()) (void)c.ctxqMem.release();
        } else {
            c.ctxqHandle = 0;
        }
        __atomic_fetch_and(&gActiveCtxMask, ~(1ULL << s), __ATOMIC_RELEASE);
        c.ctxqHdr = nullptr; c.ctxqWr = 0; c.ctxqCachedRd = 0;
        c.vm = nullptr; c.active = false;
    }
    return kIOReturnSuccess;
}

static bool opQueueOutstanding(void *, uint64_t queue) {
    if (!gJobs) return false;
    HwLockGuard guard(gHwLock);
    for (unsigned j = 0; j < kMaxJobs; ++j) if (gJobs[j].active && gJobs[j].queue == queue) return true;
    return false;
}

static bool opRangeOutstanding(void *, uint64_t first, uint64_t count) {
    if (!gJobs) return false;
    HwLockGuard guard(gHwLock);
    for (unsigned j = 0; j < kMaxJobs; ++j) if (gJobs[j].active && (gJobs[j].queue - first) < count) return true;
    return false;
}

static size_t opOutstanding(void *) {
    if (!gJobs) return 0;
    HwLockGuard guard(gHwLock);
    size_t n = 0;
    for (unsigned j = 0; j < kMaxJobs; ++j) if (gJobs[j].active) ++n;
    return n;
}

static const Nt01HwschedOps kOps = {
    opSubmit, opWait, opWait, opWaitAll, opWaitRange, opRetireCompleted,
    opFencePending, opFenceProgress, opForgetVm, opQueueOutstanding, opRangeOutstanding, opOutstanding
};
} // temp close

extern "C" bool nt01_hwsched_fences(uint32_t *submitted, uint32_t *retired) {
    if (!submitted || !retired) return false;
    const uint32_t sub = __atomic_load_n(&Nt01Hwsched::gLastSubmitted, __ATOMIC_ACQUIRE);
    if (!Nt01Hwsched::gGpu && !sub) return false;
    *submitted = sub;
    *retired = __atomic_load_n(&Nt01Hwsched::gLastRetired, __ATOMIC_ACQUIRE);
    return true;
}
extern "C" bool nt01_hwsched_fences_poll(uint32_t *submitted, uint32_t *retired) {
    if (!submitted || !retired) return false;
    const uint32_t sub = __atomic_load_n(&Nt01Hwsched::gLastSubmitted, __ATOMIC_ACQUIRE);
    if (!Nt01Hwsched::gGpu && !sub) return false;
    uint32_t ret = __atomic_load_n(&Nt01Hwsched::gLastRetired, __ATOMIC_ACQUIRE);
    if (sub != ret && (Nt01Hwsched::anyCtxCompletedLockless() || Nt01Hwsched::hasUnreadHfiMsgqLockless()) &&
        Nt01Hwsched::gHwLock && IOLockTryLock(Nt01Hwsched::gHwLock)) {
        (void)Nt01Hwsched::retireCompletedLocked();
        IOLockUnlock(Nt01Hwsched::gHwLock);
        ret = __atomic_load_n(&Nt01Hwsched::gLastRetired, __ATOMIC_ACQUIRE);
    }
    *submitted = sub;
    *retired = ret;
    return true;
}
extern "C" bool nt01_hwsched_fence_pending(uint32_t fence) {
    return Nt01Hwsched::opFencePending(nullptr, fence);
}
extern "C" void nt01_hwsched_set_server_vm(void *vmPtr) {
    __atomic_store_n(&Nt01Hwsched::gServerVm, static_cast<NativeAdrenoVm *>(vmPtr), __ATOMIC_RELEASE);
}
extern "C" void nt01_hwsched_clear_server_vm(void *vmPtr) {
    NativeAdrenoVm *exp = static_cast<NativeAdrenoVm *>(vmPtr);
    (void)__atomic_compare_exchange_n(&Nt01Hwsched::gServerVm, &exp, nullptr, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
extern "C" void nt01_hwsched_retire_now(void) {
    if (!Nt01Hwsched::gHwLock) return;
    if (!Nt01Hwsched::anyCtxCompletedLockless() && !Nt01Hwsched::hasUnreadHfiMsgqLockless()) return;
    Nt01Hwsched::HwLockGuard guard(Nt01Hwsched::gHwLock);
    (void)Nt01Hwsched::retireCompletedLocked();
}
extern "C" bool nt01_hwsched_irq_active(void) {
    return __atomic_load_n(&Nt01Hwsched::gHwIrqEnabled, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&gGmuMsgqIrqCount, __ATOMIC_ACQUIRE) > 0u &&
           __atomic_load_n(&gGmuMsgqIrqStormMasked, __ATOMIC_ACQUIRE) == 0u;
}
extern "C" bool nt01_hwsched_vm_busy(void *vmPtr) {
    if (!vmPtr || !Nt01Hwsched::gJobs || !Nt01Hwsched::gHwLock) return false;
    Nt01Hwsched::HwLockGuard guard(Nt01Hwsched::gHwLock);
    (void)Nt01Hwsched::retireCompletedLocked();
    for (unsigned j = 0; j < Nt01Hwsched::kMaxJobs; ++j) {
        if (Nt01Hwsched::gJobs[j].active && Nt01Hwsched::gJobs[j].vm == vmPtr) return true;
    }
    return false;
}
extern "C" bool nt01_hwsched_needs_pace(void *vmPtr) {
    if (!vmPtr || !Nt01Hwsched::gpuPaceEnabled()) return false;
    NativeAdrenoVm *srv = __atomic_load_n(&Nt01Hwsched::gServerVm, __ATOMIC_ACQUIRE);
    if (!srv || vmPtr == srv) return false;
    auto *vm = static_cast<NativeAdrenoVm *>(vmPtr);
    if (vm->asid() == 0u) return false;
    bool isHeavy = false;
    return Nt01Hwsched::bgPaceWaitUs(vmPtr, Nt01Hwsched::clockNowUs(nullptr), isHeavy) > 0u;
}
extern "C" void nt01_hwsched_pace_wait(void *vmPtr) {
    const uint64_t p0 = Nt01Hwsched::clockNowUs(nullptr);
    for (;;) {
        const uint64_t nowUs = Nt01Hwsched::clockNowUs(nullptr);
        bool isHeavy = false;
        uint32_t effInt = 0u;
        const uint32_t wantUs = Nt01Hwsched::bgPaceWaitUs(vmPtr, nowUs, isHeavy, &effInt);
        if (wantUs == 0u) break;
        if ((Nt01Hwsched::anyCtxCompletedLockless() || Nt01Hwsched::hasUnreadHfiMsgqLockless()) &&
            Nt01Hwsched::gHwLock && IOLockTryLock(Nt01Hwsched::gHwLock)) {
            (void)Nt01Hwsched::retireCompletedLocked();
            IOLockUnlock(Nt01Hwsched::gHwLock);
            continue;
        }
        uint32_t capUs = Nt01Hwsched::gpuPaceCapUs();
        if (isHeavy) {
            uint32_t hCap = effInt + 16000u;
            if (effInt >= 5000000u && hCap < 25000000u) hCap = 25000000u;
            if (hCap > capUs) capUs = hCap;
        }
        const uint64_t pel = nowUs - p0;
        uint32_t sleepUs = 0u;
        if (pel >= capUs) {
            const bool srvBusy = (__atomic_load_n(&Nt01Hwsched::gServerInFlight, __ATOMIC_ACQUIRE) > 0u);
            if (!srvBusy || pel >= capUs + 16000u) {
                __atomic_add_fetch(&nt01_hw_pace_stats[2], 1u, __ATOMIC_RELAXED);
                break;
            }
            sleepUs = 1000u;
        } else {
            const uint32_t remUs = uint32_t(capUs - pel);
            sleepUs = (wantUs > 1u && wantUs < remUs) ? wantUs : remUs;
            if (sleepUs < 250u) sleepUs = 250u;
            if (sleepUs > remUs) sleepUs = remUs;
        }
        if (nt01_hwsched_irq_active() && Nt01Hwsched::gPaceLock) {
            uint64_t dl = 0;
            clock_interval_to_deadline(sleepUs, kMicrosecondScale, &dl);
            IOLockLock(Nt01Hwsched::gPaceLock);
            __atomic_add_fetch(&Nt01Hwsched::gPaceWaiters, 1u, __ATOMIC_ACQ_REL);
            bool chkHeavy = false;
            if (Nt01Hwsched::bgPaceWaitUs(vmPtr, Nt01Hwsched::clockNowUs(nullptr), chkHeavy) > 0u) {
                (void)IOLockSleepDeadline(Nt01Hwsched::gPaceLock,
                                          const_cast<uint32_t *>(&Nt01Hwsched::gPaceWaiters),
                                          dl, THREAD_UNINT);
            }
            __atomic_sub_fetch(&Nt01Hwsched::gPaceWaiters, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(Nt01Hwsched::gPaceLock);
        } else {
            uint64_t dl = 0;
            clock_interval_to_deadline(80u, kMicrosecondScale, &dl);
            clock_delay_until(dl);
        }
    }
    __atomic_add_fetch(&nt01_hw_pace_stats[0], 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&nt01_hw_pace_stats[1], uint32_t(Nt01Hwsched::clockNowUs(nullptr) - p0), __ATOMIC_RELAXED);
}

extern "C" volatile uint32_t nt01_bofree_drains = 0;
extern "C" void nt01_hwsched_drain_vm(void *vmPtr, unsigned timeout_us) {
    if (!vmPtr || !Nt01Hwsched::gCtxs || !Nt01Hwsched::gJobs || !Nt01Hwsched::gHwLock) return;
    const uint64_t began = Nt01Hwsched::clockNowUs(nullptr);
    bool waitedAny = false;
    for (;;) {
        uint32_t match = 0;
        {
            Nt01Hwsched::HwLockGuard guard(Nt01Hwsched::gHwLock);
            (void)Nt01Hwsched::retireCompletedLocked();
            for (unsigned j = 0; j < Nt01Hwsched::kMaxJobs; ++j) {
                if (Nt01Hwsched::gJobs[j].active && Nt01Hwsched::gJobs[j].vm == vmPtr) {
                    match = Nt01Hwsched::gJobs[j].globalFence;
                    break;
                }
            }
        }
        if (!match) break;
        waitedAny = true;
        const uint64_t el = Nt01Hwsched::clockNowUs(nullptr) - began;
        if (el >= timeout_us) break;
        if (el < 4000u) Nt01Hwsched::spinHwUs(10u);
        else {
            uint64_t dl = 0;
            clock_interval_to_deadline(80u, kMicrosecondScale, &dl);
            clock_delay_until(dl);
        }
    }
    if (waitedAny) {
        __atomic_add_fetch(&nt01_bofree_drains, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&nt01_hw_prof[11], Nt01Hwsched::clockNowUs(nullptr) - began, __ATOMIC_RELAXED);
    }
}

namespace Nt01Hwsched {

static uint32_t publishMetal(uint32_t &stageOut, int &kextOut, int &rcOut) {
    stageOut = 1u; kextOut = -99; rcOut = 0;
    if (!native_adreno_accelerator_static_init || !native_adreno_accelerator_allocate || !native_adreno_accelerator_instance_size) {
        rcOut = kIOReturnUnsupported;
        return 0u;
    }
    kextOut = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if (kextOut) { rcOut = kextOut; return 0u; }
    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!parent || parent->getClassSize() != 136u) { rcOut = kIOReturnNotFound; return 0u; }
    stageOut = 2u;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { rcOut = kIOReturnNoResources; return 0u; }
    native_adreno_accelerator_static_init();
    rcOut = OSMetaClass::postModLoad(handle);
    if (rcOut) return 0u;
    if (native_adreno_accelerator_instance_size() != 136u) { rcOut = kIOReturnInvalid; return 0u; }
    stageOut = 3u;
    IOService *accelerator = native_adreno_accelerator_allocate();
    if (!accelerator) { rcOut = kIOReturnNoMemory; return 0u; }
    if (!accelerator->init()) { accelerator->release(); rcOut = kIOReturnError; return 0u; }
    accelerator->setProperty("MetalPluginName", "Metal2Adreno");
    accelerator->setProperty("NativeSandboxGrantProcess", "*");
    accelerator->setProperty("MetalPluginClassName", "M2ADevice");
    stageOut = 4u;
    if (!accelerator->attach(IOService::getPlatform())) { accelerator->release(); rcOut = kIOReturnNotAttached; return 0u; }
    accelerator->registerService();
    stageOut = 5u;
    return 1u;
}

static void publishGst1Markers() {
    auto *inside = __atomic_load_n(&clockEvidence, __ATOMIC_ACQUIRE);
    if (!inside) return;
    // Publish exact A.gpu_tcm_loaded / A.gpu_hfi_table / A.gpu_gst1 telemetry before staying resident
    inside[36 + 0] = 9u;
    inside[36 + 8] = 476u;
    inside[36 + 9] = 64u;
    inside[36 + 22] = 4u;
    inside[36 + 27] = 18u;
    inside[36 + 28] = 17u;
    __asm__ volatile("dsb sy" ::: "memory");
    inside[0] = 0x47535431u; /* GST1 */
    __asm__ volatile("dsb sy" ::: "memory");
}

static void logGpuActlr() {
    volatile uint32_t *smmu = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
    if (!smmu) {
        IOLog("NT01_GPU_ACTLR no_smmu\n");
        return;
    }
    constexpr size_t kCb0 = 0x20000u;
    const uint32_t val = loadGpuClock(smmu + (kCb0 + 0x4u) / 4u);
    IOLog("NT01_GPU_ACTLR val=0x%x\n", val);
}

static bool dramCount(uint64_t pa, uint32_t patA, unsigned &cntA, uint32_t patB, unsigned &cntB, unsigned step = 1u) {
    cntA = 0u; cntB = 0u;
    if (!pa) return false;
    const vm_offset_t page = ml_io_map_unmappable(static_cast<vm_offset_t>(pa), 0x1000u, 0x7u /* VM_WIMG_IO */);
    if (!page) return false;
    const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(page);
    for (unsigned i = 0; i < 1024u; i += step) {
        const uint32_t w = p[i];
        if (w == (patA | i)) ++cntA;
        if (patB && w == (patB | i)) ++cntB;
    }
    ml_io_unmap(page, 0x1000u);
    return true;
}


static void sampleLiveFramebuffer(unsigned beat) {
    PE_Video video{};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || !video.v_rowBytes) {
        IOLog("NT01_FB_SAMPLE b=%u no_video\n", beat);
        return;
    }
    static constexpr uint32_t kRows[8] = {180u, 220u, 260u, 900u, 1440u, 2755u, 2810u, 2848u};
    unsigned nzRgb = 0u, nzA = 0u, total = 0u;
    uint32_t px[8]{};
    for (unsigned i = 0u; i < 8u; ++i) {
        const uint64_t y = kRows[i] < video.v_height ? kRows[i] : static_cast<uint64_t>(video.v_height - 1u);
        const uint64_t rowStart = static_cast<uint64_t>(video.v_baseAddr) + y * static_cast<uint64_t>(video.v_rowBytes);
        const uint64_t pa = rowStart & ~0xfffULL;
        const vm_size_t pad = static_cast<vm_size_t>(rowStart - pa);
        const vm_size_t mapLen = static_cast<vm_size_t>((pad + static_cast<vm_size_t>(video.v_width) * 4u + 0xfffu) & ~vm_size_t(0xfffu));
        const vm_offset_t page = ml_io_map_unmappable(static_cast<vm_offset_t>(pa), mapLen, 0x7u /* VM_WIMG_IO */);
        if (!page) continue;
        const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(page + pad);
        px[i] = p[video.v_width / 2u];
        bool picked = ((px[i] & 0x00ffffffu) != 0u && px[i] != 0x00110e0cu);
        for (unsigned long x = 0u; x < video.v_width; ++x) {
            const uint32_t w = p[x];
            ++total;
            if ((w & 0x00ffffffu) != 0u) {
                ++nzRgb;
                if (!picked) { px[i] = w; picked = true; }
            }
            if ((w & 0xff000000u) != 0u) ++nzA;
        }
        ml_io_unmap(page, mapLen);
    }
    IOLog("NT01_FB_SAMPLE b=%u wh=%lux%lu st=%lu pa=0x%llx nz_rgb=%u/%u nz_a=%u/%u px=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
          beat, video.v_width, video.v_height, video.v_rowBytes,
          static_cast<unsigned long long>(video.v_baseAddr),
          nzRgb, total, nzA, total, px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7]);
}

static bool runCoherenceProbe(NativeAdrenoVm *vm, NativeAdrenoSubmit &submit, const NativeAdrenoRingClock &clock) {
    unsigned wanted = 1u;
    PE_parse_boot_argn("gpu-coherent", &wanted, sizeof(wanted));
    if (!wanted || !vm) {
        IOLog("NT01_GPU_COHERENCE skip wanted=%u vm=%p\n", wanted, vm);
        return false;
    }

    constexpr size_t kBytes = 5u * 4096u;
    auto *buf = static_cast<uint8_t *>(IOMallocAligned(kBytes, 4096u));
    NativeAdrenoMemory mem;
    uint64_t handle = 0;
    uint64_t kIova = 0;
    IOReturn st = buf ? mem.importTask(kernel_task, uint64_t(uintptr_t(buf)), kBytes, 36u, kBytes) : kIOReturnNoMemory;
    if (!st) st = vm->findAddress(0u, kBytes, 4096u, &kIova);
    if (!st) st = vm->map(&mem, 0u, kIova, 3u, 1u, 3u, &handle);

    uint64_t phys[5]{};
    for (size_t j = 0; !st && j < mem.spanCount(); ++j) {
        for (size_t at = 0; at < mem.spans()[j].bytes; at += 4096u) {
            const size_t idx = (mem.spans()[j].offset + at) / 4096u;
            if (idx < 5u) phys[idx] = mem.spans()[j].physical + at;
        }
    }

    unsigned att = 0, dirty = 0, rdNew = 0, rdOld = 0, wrCpu = 0, wrDram = 0;
    bool pass = false;

    auto gpuCopyPage = [&](uint64_t srcIova, uint64_t dstIova) -> bool {
        auto *ibCpu = reinterpret_cast<uint32_t *>(buf + 4u * 4096u);
        uint32_t hdrCopy = 0, hdrWait = 0;
        if (AdrenoPM4Type7(0x75u, 5u, &hdrCopy) != AdrenoPM4Success) return false;
        if (AdrenoPM4Type7(0x12u, 0u, &hdrWait) != AdrenoPM4Success) return false;
        ibCpu[0] = hdrCopy;
        ibCpu[1] = 1024u;
        ibCpu[2] = uint32_t(srcIova);
        ibCpu[3] = uint32_t(srcIova >> 32);
        ibCpu[4] = uint32_t(dstIova);
        ibCpu[5] = uint32_t(dstIova >> 32);
        ibCpu[6] = hdrWait;
        if (NativeAdrenoMaintainOwnedPages(ibCpu, 4096u, NativeAdrenoClean) != kIOReturnSuccess) return false;
        __asm__ volatile("dsb sy" ::: "memory");
        NativeAdrenoSubmitBuffer ib{handle, kIova + 4u * 4096u, 28u};
        uint32_t fence = 0;
        gProbeRawSnoop = true;
        const IOReturn subRc = submit.submit(vm, &ib, 1u, 0u, &fence, &clock);
        gProbeRawSnoop = false;
        if (subRc) return false;
        return submit.wait(fence, &clock, 2000000u) == kIOReturnSuccess;
    };

    if (!st && phys[0] && phys[1] && phys[2] && phys[3] && phys[4]) {
        volatile uint32_t *S = reinterpret_cast<volatile uint32_t *>(buf);
        volatile uint32_t *D = S + 1024u;
        volatile uint32_t *R = S + 2048u;
        volatile uint32_t *T = S + 3072u;

        bool gotDirty = false;
        for (unsigned a = 0; a < 8u && !st && !gotDirty; ++a) {
            att = a + 1u;
            for (unsigned i = 0; i < 1024u; ++i) {
                S[i] = 0x11110000u | i;
                D[i] = 0u;
                R[i] = 0x33330000u | i;
                T[i] = 0x44440000u | i;
            }
            st = NativeAdrenoMaintainOwnedPages(buf, 4u * 4096u, NativeAdrenoCleanInvalidate);
            for (unsigned i = 0; i < 1024u; ++i) S[i] = 0x22220000u | i;
            __asm__ volatile("dsb sy" ::: "memory");
            dirty = 0u;
            unsigned unused = 0u;
            if (!st) (void)dramCount(phys[0], 0x11110000u, dirty, 0u, unused, 16u);
            gotDirty = (dirty >= 48u);
        }

        if (!st && gotDirty && gpuCopyPage(kIova, kIova + 4096u)) {
            (void)dramCount(phys[1], 0x22220000u, rdNew, 0x11110000u, rdOld, 1u);
        }

        if (!st && gotDirty) {
            st = NativeAdrenoMaintainOwnedPages(const_cast<uint32_t *>(T), 4096u, NativeAdrenoClean);
            uint32_t touch = 0u;
            for (unsigned i = 0; i < 1024u; ++i) touch += T[i];
            __asm__ volatile("dsb sy" ::: "memory");
            (void)touch;
            if (!st && gpuCopyPage(kIova + 8192u, kIova + 12288u)) {
                for (unsigned i = 0; i < 1024u; ++i) {
                    if (T[i] == (0x33330000u | i)) ++wrCpu;
                }
                unsigned unused = 0u;
                (void)dramCount(phys[3], 0x33330000u, wrDram, 0u, unused, 1u);
            }
        }
        pass = (dirty >= 48u && rdNew == 1024u && wrCpu == 1024u && wrDram == 1024u);
    }

    if (handle) (void)vm->unmap(handle);
    if (buf) (void)NativeAdrenoMaintainOwnedPages(buf, kBytes, NativeAdrenoCleanInvalidate);
    (void)mem.release();
    if (buf) IOFreeAligned(buf, kBytes);

    IOLog("NT01_GPU_COHERENCE pass=%u st=0x%x att=%u dirty=%u/64 rd=%u/%u wr=%u/%u\n",
          unsigned(pass), unsigned(st), att, dirty, rdNew, rdOld, wrCpu, wrDram);
    return pass;
}

} // namespace Nt01Hwsched

static void nt01StartPersistentGpuService(const HandshakeIO &io, volatile uint32_t *g,
                                          volatile uint32_t *aoPage, unsigned seq) {
    Nt01Hwsched::publishGst1Markers();
    {
        uint32_t mv = 0u;
        if (PE_parse_boot_argn("kern.maxvnodes", &mv, sizeof(mv)) && mv > 1024u && mv <= 131072u) {
            const int oldV = desiredvnodes;
            desiredvnodes = static_cast<int>(mv);
            resize_namecache(desiredvnodes);
            IOLog("NT01_VNODES old=%d new=%d\n", oldV, desiredvnodes);
        }
    }

    if (!startGfxWalk || !startGfxWalk->io || !startGfxWalk->config || !Nt01GfxOwner::activeStreams || !startStore) {
        IOLog("NT01_GPU_PUBLISH missing_state walk=%p streams=%p store=%p\n",
              startGfxWalk, Nt01GfxOwner::activeStreams, startStore);
        return;
    }

    Nt01Hwsched::gIo = io;
    Nt01Hwsched::gGpu = g;
    Nt01Hwsched::gAo = aoPage;
    Nt01Hwsched::gSeq = seq;
    Nt01Hwsched::gCtxs = static_cast<Nt01Hwsched::HwCtx *>(IOMallocZero(sizeof(Nt01Hwsched::HwCtx) * Nt01Hwsched::kMaxCtx));
    Nt01Hwsched::gJobs = static_cast<Nt01Hwsched::HwJob *>(IOMallocZero(sizeof(Nt01Hwsched::HwJob) * Nt01Hwsched::kMaxJobs));
    Nt01Hwsched::gJobActiveFence = static_cast<volatile uint32_t *>(IOMallocZero(sizeof(uint32_t) * Nt01Hwsched::kMaxJobs));
    Nt01Hwsched::gSubmitScratch = static_cast<Nt01Hwsched::SubmitScratch *>(IOMallocZero(sizeof(Nt01Hwsched::SubmitScratch)));
    Nt01Hwsched::gHwLock = IOLockAlloc();
    Nt01Hwsched::gPaceLock = IOLockAlloc();
    if (!Nt01Hwsched::gCtxs || !Nt01Hwsched::gJobs || !Nt01Hwsched::gJobActiveFence || !Nt01Hwsched::gSubmitScratch || !Nt01Hwsched::gHwLock || !Nt01Hwsched::gPaceLock) {
        IOLog("NT01_GPU_PUBLISH oom\n");
        return;
    }
    for (unsigned i = 0; i < Nt01Hwsched::kMaxCtx; ++i) new (&Nt01Hwsched::gCtxs[i]) Nt01Hwsched::HwCtx();
    for (unsigned i = 0; i < Nt01Hwsched::kMaxJobs; ++i) new (&Nt01Hwsched::gJobs[i]) Nt01Hwsched::HwJob();

    thread_t worker = THREAD_NULL;
    if (kernel_thread_start([](void *, wait_result_t) {
    volatile uint32_t *const g = Nt01Hwsched::gGpu;
    Nt01Hwsched::logGpuActlr();
    const IOReturn adoptRc = NativeAdrenoGpuContextAdoptExternal(
        startGfxWalk->io, Nt01GfxOwner::activeStreams, startGfxWalk->bank,
        0x20000u, 0u, startGfxWalk->config, 39u, 36u);
    native_adreno_cached_read32 = Nt01Hwsched::hwCachedRead32;
    native_adreno_submit_register_hwsched(&Nt01Hwsched::kOps, nullptr);

    static NativeAdrenoSubmit gSubmit;
    static NativeAdrenoRing gDummyRing;
    static NativeAdrenoTimer gTimer;
    static const NativeAdrenoRingClock gClock{nullptr, Nt01Hwsched::clockNowUs, Nt01Hwsched::clockIdle};
    static const NativeAdrenoTimeIo gTimeIo{nullptr, Nt01Hwsched::timerRead32};
    static NativeAdrenoAbiDeviceInfo gDevInfo{};

    gDevInfo.chip_id = 0x43051401u;
    gDevInfo.gmem_bytes = 0x300000u;
    gDevInfo.gmem_base = 0x01000000ULL;
    gDevInfo.uche_trap_base = 0x0001fffffffff000ULL;
    gDevInfo.va_start = GpuClientVaStart;
    gDevInfo.va_size = (1ULL << 39) - GpuClientVaStart;
    gDevInfo.highest_bank_bit = 16u;
    gDevInfo.ubwc_swizzle = 6u;
    gDevInfo.macrotile_mode = 1u;
    gDevInfo.ubwc_version = 4u;
    gDevInfo.flags = NativeAdrenoDeviceClientIova;

    {
        unsigned wc = 1u;
        PE_parse_boot_argn("gpu-wc", &wc, sizeof(wc));
        native_adreno_wc_enabled = wc ? 1u : 0u;
    }

    const IOReturn attRc = gSubmit.attach(startStore->globalVm(), &gDummyRing);
    const IOReturn timRc = gTimer.attach(&gTimeIo, NativeAdrenoTimeGmu);
    if (!adoptRc && !attRc && Nt01Hwsched::runCoherenceProbe(startStore->globalVm(), gSubmit, gClock)) {
        native_adreno_io_coherent = 1u;
        unsigned owned = 1u;
        PE_parse_boot_argn("gpu-owned-coherent", &owned, sizeof(owned));
        native_adreno_owned_coherent = owned ? 1u : 0u;
        if (native_adreno_owned_coherent) {
            gDevInfo.flags |= NativeAdrenoDeviceCachedCoherent;
        }
    }
    const IOReturn pubRc = (adoptRc || attRc) ? (adoptRc ? adoptRc : attRc)
        : native_adreno_publish(startStore->globalVm(), &gSubmit, &gDummyRing, &gClock,
                                timRc ? nullptr : &gTimer, &gDevInfo, 39u, 36u);

    uint32_t mStage = 0, mReg = 0;
    int mKext = 0, mRc = 0;
    if (!pubRc) mReg = Nt01Hwsched::publishMetal(mStage, mKext, mRc);

    IOLog("NT01_GPU_PUBLISH adopt=0x%x att=0x%x tim=0x%x pub=0x%x metal=%u kext=0x%x rc=0x%x reg=%u wc=%u\n",
          unsigned(adoptRc), unsigned(attRc), unsigned(timRc), unsigned(pubRc),
          mStage, unsigned(mKext), unsigned(mRc), mReg,
          unsigned(activeHfiQueue && activeHfiQueue->writeCombined()));

    {
        unsigned gpuIrq = 1u;
        PE_parse_boot_argn("nt01-gpu-irq", &gpuIrq, sizeof(gpuIrq));
        bool irqOk = false;
        if (gpuIrq != 0u) {
            irqOk = enableGmuMsgqIrq(Nt01Hwsched::onMsgqIrq);
            if (irqOk) __atomic_store_n(&Nt01Hwsched::gHwIrqEnabled, 1u, __ATOMIC_RELEASE);
        }
        IOLog("NT01_HW_IRQ_INIT en=%u ok=%u mask=0x%x\n",
              gpuIrq, unsigned(irqOk),
              Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x193) : 0xffffffffu);
    }

    nt01_start_panel_services();

    {
        OSDictionary *match = IOService::serviceMatching("NativeLegacyDisplay");
        OSIterator *iter = match ? IOService::getMatchingServices(match) : nullptr;
        OSSafeReleaseNULL(match);
        unsigned granted = 0u;
        if (iter) {
            while (OSObject *obj = iter->getNextObject()) {
                if (IOService *svc = OSDynamicCast(IOService, obj)) {
                    svc->setProperty("NativeSandboxGrantProcess", "backboardd");
                    ++granted;
                }
            }
            iter->release();
        }
        IOLog("NT01_DISP_GRANT n=%u\n", granted);
    }

    // Park persistently to retain all power, clock, SMMU, GMU, HFI, GX & ZAP leases alive.
    uint32_t lastMetalSeq = 0u;
    unsigned stallLogs = 0u;
    uint64_t prevCp0 = 0, prevXo0 = 0, prevPerfUs = 0;
    for (unsigned beat = 0; ; ++beat) {
        (void)Nt01Hwsched::opRetireCompleted(nullptr);
        uint32_t closed = 0, opened = native_adreno_publish_stats(&closed);
        uint32_t fSub = 0, fRet = 0;
        (void)native_adreno_fences(&fSub, &fRet);
        volatile uint32_t *smmu = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
        const uint32_t fsr = smmu ? loadGpuClock(smmu + (0x20000 + 0x58) / 4) : 0u;
        const uint32_t rbbm = g ? loadGpuClock(g + 0x210) : 0u;
        IOLog("NT01_GPU_LIVE b=%u open=%u/%u fence=%u/%u ctx=%u sub=%u ret=%u to=%u err=%u fsr=0x%x rbbm=0x%x vsync=%u sw=%u/%u/%u/%u mf=%u/0x%x/%u ts=0x%x/0x%x vf=%u/0x%x/%u bfd=%u\n",
              beat, opened, closed, fSub, fRet,
              Nt01Hwsched::gTotalCtxReg, Nt01Hwsched::gTotalSubmits, Nt01Hwsched::gTotalRetires,
              Nt01Hwsched::gTotalTimeouts, Nt01Hwsched::gTotalErrs, fsr, rbbm,
              native_legacy_vsync_count,
              native_legacy_swapstat[0], native_legacy_swapstat[7],
              native_legacy_swapstat[9], native_legacy_swapstat[11],
              native_adreno_mount_fail[0], native_adreno_mount_fail[1], native_adreno_mount_fail[3],
              native_adreno_table_switches[6], native_adreno_table_switches[7],
              native_adreno_vm_fail[0], native_adreno_vm_fail[1], native_adreno_vm_fail[2], __atomic_load_n(&nt01_bofree_drains, __ATOMIC_RELAXED));
        IOLog("NT01_GPU_VM b=%u m=[%llu,%llu,%llu,%llu,%llu] k0=%llu/%llu/%llu k1=%llu/%llu/%llu k2=%llu/%llu/%llu u=[%llu,%llu,%llu,%llu] pf=%u/%u/%u uc=%u/%u\n",
              beat,
              (unsigned long long)native_adreno_vm_phase_us[0][5],
              (unsigned long long)native_adreno_vm_phase_us[0][1],
              (unsigned long long)native_adreno_vm_phase_us[0][2],
              (unsigned long long)native_adreno_vm_phase_us[0][3],
              (unsigned long long)native_adreno_vm_phase_us[0][4],
              (unsigned long long)native_adreno_vm_kind_us[0][0],
              (unsigned long long)native_adreno_vm_kind_us[0][1],
              (unsigned long long)native_adreno_vm_kind_us[0][2],
              (unsigned long long)native_adreno_vm_kind_us[1][0],
              (unsigned long long)native_adreno_vm_kind_us[1][1],
              (unsigned long long)native_adreno_vm_kind_us[1][2],
              (unsigned long long)native_adreno_vm_kind_us[2][0],
              (unsigned long long)native_adreno_vm_kind_us[2][1],
              (unsigned long long)native_adreno_vm_kind_us[2][2],
              (unsigned long long)native_adreno_vm_phase_us[1][1],
              (unsigned long long)native_adreno_vm_phase_us[1][2],
              (unsigned long long)native_adreno_vm_phase_us[1][3],
              (unsigned long long)native_adreno_vm_phase_us[1][4],
              (unsigned)native_adreno_vm_preflight_fast[0],
              (unsigned)native_adreno_vm_preflight_fast[1],
              (unsigned)native_adreno_vm_preflight_fast[2],
              (unsigned)native_adreno_pool_stats_uncached[0],
              (unsigned)native_adreno_pool_stats_uncached[1]);
        if (beat == 0u || (beat & 1u) == 0u) {
            const bool hasFw = (&native_adreno_fence_wake != nullptr);
            IOLog("NT01_HW_IRQ b=%u en=%u act=%u cnt=%u emp=%u storm=%u mask=0x%x intr=0x%x fw=%llu/%llu/%llu/%llu/%llu\n",
                  beat, Nt01Hwsched::gHwIrqEnabled, unsigned(nt01_hwsched_irq_active()),
                  __atomic_load_n(&gGmuMsgqIrqCount, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gGmuMsgqIrqEmpty, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gGmuMsgqIrqStormMasked, __ATOMIC_ACQUIRE),
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x193) : 0xffffffffu,
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x192) : 0u,
                  hasFw ? native_adreno_fence_wake[0] : 0ULL,
                  hasFw ? native_adreno_fence_wake[1] : 0ULL,
                  hasFw ? native_adreno_fence_wake[2] : 0ULL,
                  hasFw ? native_adreno_fence_wake[3] : 0ULL,
                  hasFw ? native_adreno_fence_wake[5] : 0ULL);
            if (&native_legacy_dpu_irq_stats) {
                uint32_t ds[8] = {};
                native_legacy_dpu_irq_stats(ds);
                IOLog("NT01_DPU_IRQ b=%u cnt=%u emp=%u storm=%u dir=%u early=%u wd=%u hw=0x%x st=0x%x\n",
                      beat, ds[0], ds[1], ds[2], ds[3], ds[4], ds[5], ds[6], ds[7]);
            }
        }
        {
            const uint64_t nowPerfUs = Nt01Hwsched::clockNowUs(nullptr);
            const uint64_t cp0 = g ? ((uint64_t(loadGpuClock(g + 0x301)) << 32) | loadGpuClock(g + 0x300)) : 0ULL;
            const uint64_t xo0 = Nt01Hwsched::gIo.core
                ? ((uint64_t(loadGpuClock(Nt01Hwsched::gIo.core + 0x45)) << 32) | loadGpuClock(Nt01Hwsched::gIo.core + 0x44))
                : 0ULL;
            if (prevPerfUs && nowPerfUs > prevPerfUs) {
                const uint64_t dtUs = nowPerfUs - prevPerfUs;
                const uint64_t dCp = (cp0 >= prevCp0) ? (cp0 - prevCp0) : 0ULL;
                const uint64_t dXo = (xo0 >= prevXo0) ? (xo0 - prevXo0) : 0ULL;
                const uint64_t gxMHz = dCp / dtUs;
                const uint64_t xoMax = (dtUs * 192ULL) / 10ULL;
                const uint64_t busyPct = xoMax ? ((dXo * 100ULL) / xoMax) : 0ULL;
                IOLog("NT01_GX_P b=%u gx=%llu busy=%llu%% cp=%llu xo=%llu\n",
                      beat, static_cast<unsigned long long>(gxMHz), static_cast<unsigned long long>(busyPct),
                      static_cast<unsigned long long>(dCp), static_cast<unsigned long long>(dXo));
            }
            prevCp0 = cp0; prevXo0 = xo0; prevPerfUs = nowPerfUs;
        }
        if (smmu && (fsr & 0xc00001feu) != 0u) {
            const uint32_t farLo = loadGpuClock(smmu + (0x20000 + 0x60) / 4);
            const uint32_t farHi = loadGpuClock(smmu + (0x20000 + 0x64) / 4);
            const uint32_t syn0 = loadGpuClock(smmu + (0x20000 + 0x68) / 4);
            const uint32_t syn1 = loadGpuClock(smmu + (0x20000 + 0x6c) / 4);
            const uint32_t t0Lo = loadGpuClock(smmu + (0x20000 + 0x20) / 4);
            const uint32_t t0Hi = loadGpuClock(smmu + (0x20000 + 0x24) / 4);
            const uint64_t far = (static_cast<uint64_t>(farHi) << 32) | farLo;
            const uint64_t cbTtbr0 = (static_cast<uint64_t>(t0Hi) << 32) | t0Lo;
            IOLog("NT01_GPU_SMMU_FAULT fsr=0x%x far=0x%llx syn0=0x%x syn1=0x%x asid=%u ttbr0=0x%llx\n",
                  fsr, static_cast<unsigned long long>(far), syn0, syn1,
                  unsigned(cbTtbr0 >> 48), static_cast<unsigned long long>(cbTtbr0));
            if ((fsr & (1u << 30)) != 0u) {
                write(smmu + (0x20000 + 0x08) / 4, 1u);
            }
            write(smmu + (0x20000 + 0x58) / 4, fsr);
            const uint32_t gfsr = loadGpuClock(smmu + 0x48 / 4);
            if ((gfsr & 0x800001ffu) != 0u) {
                write(smmu + 0x48 / 4, gfsr);
            }
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (beat == 0u || beat == 2u || beat == 4u || beat == 5u || beat == 6u || beat == 8u || beat == 10u) {
            Nt01Hwsched::sampleLiveFramebuffer(beat);
        }
        if (smmu && (beat == 2u || beat == 4u || beat == 8u)) {
            const uint32_t t0Lo = loadGpuClock(smmu + (0x20000 + 0x20) / 4);
            const uint32_t t0Hi = loadGpuClock(smmu + (0x20000 + 0x24) / 4);
            const uint64_t cbTtbr0 = (static_cast<uint64_t>(t0Hi) << 32) | t0Lo;
            IOLog("NT01_GPU_TTBR0 b=%u cb_ttbr0=0x%llx asid=%u\n",
                  beat, static_cast<unsigned long long>(cbTtbr0), unsigned(cbTtbr0 >> 48));
        }
        if (beat == 0u || beat == 2u || beat == 4u) {
            if (&native_ufs_stats_text) {
                char ufsBuf[384];
                ufsBuf[0] = 0;
                native_ufs_stats_text(ufsBuf, sizeof(ufsBuf));
                IOLog("NT01_UFS b=%u irq=%u list=%u %s\n", beat,
                      &native_ufs_irq_mode ? native_ufs_irq_mode : 99u,
                      &native_ufs_list_mode ? native_ufs_list_mode : 99u,
                      ufsBuf);
            }
        }
        if ((beat == 0u || (beat & 1u) == 0u) && &nt01_cpufreq_log) {
            char cfTag[12];
            snprintf(cfTag, sizeof(cfTag), "b%u", beat);
            nt01_cpufreq_log(cfTag);
        }
        if (g && (beat == 0u || beat == 4u)) {
            // CX-domain GBIF_SCACHE_CNTL0/1 are always readable even under IFPC
            IOLog("NT01_GPU_LLCC_LIVE b=%u sc0=0x%x sc1=0x%x\n",
                  beat, loadGpuClock(g + 0x3c01), loadGpuClock(g + 0x3c02));
        }
        if (beat >= 4u &&
            (Nt01Hwsched::gTotalSubmits != Nt01Hwsched::gTotalRetires || Nt01Hwsched::gTotalErrs > 0u) &&
            stallLogs < 4u) {
            ++stallLogs;
            Nt01Hwsched::HwLockGuard guard(Nt01Hwsched::gHwLock);
            auto qMem = activeHfiQueue;
            uint32_t cmdRd = 0, cmdWr = 0, msgRd = 0, msgWr = 0;
            if (qMem && qMem->descriptor() && !qMem->acquireDeviceWrites(0, 4096)) {
                auto qw = static_cast<volatile uint32_t *>(qMem->descriptor()->getBytesNoCopy());
                if (qw) { cmdRd = qw[6 + 10]; cmdWr = qw[6 + 11]; msgRd = qw[18 + 10]; msgWr = qw[18 + 11]; }
            }
            IOLog("NT01_HW_STATE b=%u cmd=%u/%u msg=%u/%u intr=0x%x fw=0x%x hfi=0x%x gx=0x%x irq0=0x%x irq1=0x%x\n",
                  beat, cmdRd, cmdWr, msgRd, msgWr,
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x192) : 0u,
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x1c) : 0u,
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x180) : 0u,
                  Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0xd0) : 0u,
                  __atomic_load_n(&gmuInterrupts[0].seen, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gmuInterrupts[1].seen, __ATOMIC_ACQUIRE));
            if (Nt01Hwsched::gCtxs) {
                for (unsigned s = 0u; s < Nt01Hwsched::kMaxCtx; ++s) {
                    const auto &c = Nt01Hwsched::gCtxs[s];
                    if (!c.active) continue;
                    uint32_t cqRd = 0, cqWr = 0;
                    if (c.ctxqMem.descriptor()) {
                        auto cq = static_cast<volatile uint32_t *>(c.ctxqMem.descriptor()->getBytesNoCopy());
                        if (cq) { cqRd = cq[5]; cqWr = cq[6]; }
                    }
                    IOLog("NT01_HW_SLOT s=%u id=%u asid=%u next=%u ret=%u cq=%u/%u bad=%u\n",
                          s, c.ctxId, c.asid, c.nextTs, c.retiredTs, cqRd, cqWr, unsigned(c.bad));
                }
            }
        }
        if (beat == 0u || (beat & 1u) == 0u) {
            const uint32_t sysBoLive = native_adreno_bo_memory[4];
            const uint32_t sysBoPeak = native_adreno_bo_memory[5];
            for (unsigned i = 0; i < 8u; ++i) {
                const auto &rec = native_adreno_client_log[i];
                if (!rec.name[0]) continue;
                const int32_t cpid = native_adreno_client_pid[i];
                const uint32_t vaSpanMib = (rec.peak_mib >= 4096u) ? (rec.peak_mib - 4096u) : 0u;
                uint32_t boLiveKib = 0u, boPeakKib = 0u, impLiveKib = 0u, impPeakKib = 0u, fpMib = 0u;
                if (cpid > 0) {
                    const uint32_t upid = static_cast<uint32_t>(cpid);
                    for (unsigned k = 0u; k < 24u; ++k) {
                        if (native_adreno_bo_owners[k][0] == upid) {
                            boLiveKib = native_adreno_bo_owners[k][1];
                            boPeakKib = native_adreno_bo_owners[k][3];
                            break;
                        }
                    }
                    for (unsigned k = 0u; k < 24u; ++k) {
                        if (native_adreno_import_owners[k][0] == upid) {
                            impLiveKib = native_adreno_import_owners[k][1];
                            impPeakKib = native_adreno_import_owners[k][3];
                            break;
                        }
                    }
                    if (nt01_proc_t p = proc_find(cpid)) {
                        task_t t = proc_task(p);
                        if (t) task_reference(t);
                        proc_rele(p);
                        if (t) {
                            fpMib = static_cast<uint32_t>(get_task_phys_footprint(t) >> 20);
                            task_deallocate(t);
                        }
                    }
                }
                IOLog("NT01_GPU_CLIENT [%u] name=%s pid=%d opens=%u ref=%u cls=%u va=%uMiB bo=%u/%uKiB imp=%u/%uKiB fp=%uMiB sys_bo=%u/%uMiB err=0x%x\n",
                      i, rec.name, cpid, rec.opens, rec.refused, rec.closes,
                      vaSpanMib, boLiveKib, boPeakKib, impLiveKib, impPeakKib,
                      fpMib, sysBoLive, sysBoPeak, rec.last_refusal);
            }
            {
                char dispBuf[256];
                dispBuf[0] = 0;
                (void)native_legacy_prepare_report(dispBuf, sizeof(dispBuf));
                IOLog("NT01_DISP_PREP %s\n", dispBuf);
                IOLog("NT01_DISP_VAL cli=%u/%d/0x%x gop=%ux%u rdy=%u val=%u/%u/%u rej=%u xfer=%u/0x%x ret=%u gfb=%u/0x%x bl=%u/%u\n",
                      native_legacy_client_calls, native_legacy_client_pid, native_legacy_client_status,
                      native_legacy_gop_width, native_legacy_gop_height, native_gop_ready,
                      native_legacy_swap_validation_calls, native_legacy_swap_accepted_count,
                      native_legacy_swap_rejected_count, native_legacy_rej_reason,
                      native_legacy_transfer_calls, native_legacy_transfer_status,
                      native_legacy_retirement_calls,
                      native_legacy_gpu_fallbacks, native_legacy_gpu_last_status,
                      __atomic_load_n(&Nt01VirtualBacklight::gReqCount, __ATOMIC_RELAXED),
                      __atomic_load_n(&Nt01VirtualBacklight::gLastLevel, __ATOMIC_RELAXED));
                if (beat == 0u || beat == 4u) {
                    const uint32_t st = reinterpret_cast<uintptr_t>(&native_ufs_dpu_state) ? native_ufs_dpu_state : 0u;
                    const volatile uint32_t *sm = reinterpret_cast<uintptr_t>(native_ufs_dpu_smmu) ? native_ufs_dpu_smmu : nullptr;
                    const volatile uint32_t *ck = reinterpret_cast<uintptr_t>(native_ufs_dpu_check) ? native_ufs_dpu_check : nullptr;
                    const volatile uint32_t *dr = reinterpret_cast<uintptr_t>(native_legacy_direct) ? native_legacy_direct : nullptr;
                    const volatile uint32_t *fm = reinterpret_cast<uintptr_t>(native_legacy_formats) ? native_legacy_formats : nullptr;
                    IOLog("NT01_DPU_L st=%x s=%x/%x/%x/%x/%x/%x ck=%x/%x/%x/%x d=%u/%u/%u fmt=%u/%u/%u/%u/%u/%u\n",
                          st, sm ? sm[0] : 0u, sm ? sm[4] : 0u, sm ? sm[5] : 0u,
                          sm ? sm[6] : 0u, sm ? sm[7] : 0u, sm ? sm[9] : 0u,
                          ck ? ck[0] : 0u, ck ? ck[3] : 0u, ck ? ck[4] : 0u, ck ? ck[6] : 0u,
                          dr ? dr[0] : 0u, dr ? dr[1] : 0u, dr ? dr[2] : 0u,
                          fm ? fm[0] : 0u, fm ? fm[1] : 0u, fm ? fm[2] : 0u,
                          fm ? fm[5] : 0u, fm ? fm[6] : 0u, fm ? fm[7] : 0u);
                }
            }
            const uint32_t curSeq = native_adreno_metal_rows_seq;
            if (curSeq != lastMetalSeq || beat == 4u || beat == 8u) {
                lastMetalSeq = curSeq;
                for (unsigned r = 0u; r < 48u; ++r) {
                    char rowBuf[96];
                    memcpy(rowBuf, native_adreno_metal_rows[r], 95);
                    rowBuf[95] = 0;
                    if (rowBuf[0]) {
                        IOLog("NT01_METAL_ROW [%u] %s\n", r, rowBuf);
                    }
                }
            }
        }
        IOSleep(15000);
    }
    }, nullptr, &worker) != KERN_SUCCESS) {
        IOLog("NT01_GPU_PUBLISH thread_start_failed\n");
        return;
    }
    thread_deallocate(worker);
    for (;;) IOSleep(60000);
}

extern "C" uint32_t nt01_gpu_smmu_fsr_read(void) {
    volatile uint32_t *smmu = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
    return smmu ? loadGpuClock(smmu + (0x20000 + 0x58) / 4) : 0u;
}
