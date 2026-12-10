#import <AVFoundation/AVFoundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <Foundation/Foundation.h>
#include <ImageIO/ImageIO.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <mach-o/dyld.h>
#include <ptrauth.h>
#include <Block.h>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>

#include "Nt01CameraAbi.h"
#include "nt01_cam_profile.h"
#include "nt01_soft_isp.h"

namespace {

static os_log_t g_os_log = nullptr;
static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t g_conn = MACH_PORT_NULL;
static uint8_t *g_ring_ptrs[kNt01CamRingSlots] = {nullptr, nullptr, nullptr};
static mach_vm_size_t g_ring_sizes[kNt01CamRingSlots] = {0, 0, 0};

static void nt01_cam_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void nt01_cam_log_locked(const char *msg) {
    if (g_os_log) {
        os_log(g_os_log, "%{public}s", msg);
    }
    if (g_conn != MACH_PORT_NULL) {
        char buf[240];
        size_t n = strnlen(msg, sizeof(buf) - 1);
        memcpy(buf, msg, n);
        buf[n] = '\0';
        IOConnectCallStructMethod(g_conn, kNt01CamSelLog, buf, n + 1, nullptr, nullptr);
    }
}

static void nt01_cam_log(const char *fmt, ...) {
    char msg[236];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_io_lock);
    nt01_cam_log_locked(msg);
    pthread_mutex_unlock(&g_io_lock);
}

static bool ensure_iokit_open_locked(int max_wait_ms) {
    if (g_conn != MACH_PORT_NULL) {
        return true;
    }
    const int step_ms = 200;
    int waited = 0;
    while (waited <= max_wait_ms) {
        CFMutableDictionaryRef match = IOServiceMatching(kNt01CamServiceName);
        if (match) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
            if (svc != IO_OBJECT_NULL) {
                io_connect_t c = MACH_PORT_NULL;
                kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
                IOObjectRelease(svc);
                if (kr == KERN_SUCCESS && c != MACH_PORT_NULL) {
                    bool mapped_ok = true;
                    for (uint32_t i = 0; i < kNt01CamRingSlots; i++) {
                        mach_vm_address_t addr = 0;
                        mach_vm_size_t sz = 0;
                        kr = IOConnectMapMemory(c, i, mach_task_self(), &addr, &sz, kIOMapAnywhere);
                        if (kr != KERN_SUCCESS || addr == 0 || sz < kNt01CamSlotBytes) {
                            mapped_ok = false;
                            break;
                        }
                        g_ring_ptrs[i] = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(addr));
                        g_ring_sizes[i] = sz;
                    }
                    if (mapped_ok) {
                        g_conn = c;
                        nt01_cam_log_locked("IOKIT_OPEN ok");
                        return true;
                    }
                    IOServiceClose(c);
                } else {
                    if (g_os_log) {
                        os_log_error(g_os_log, "IOServiceOpen failed kr=0x%x", kr);
                    }
                }
            }
        }
        if (waited >= max_wait_ms) {
            break;
        }
        usleep(step_ms * 1000);
        waited += step_ms;
    }
    if (g_os_log) {
        os_log_error(g_os_log, "Nt01Camera service not available");
    }
    return false;
}

static kern_return_t call_cam_scalar(uint32_t sel, const uint64_t *in, uint32_t inCnt,
                                     uint64_t *out, uint32_t *outCnt) {
    pthread_mutex_lock(&g_io_lock);
    if (!ensure_iokit_open_locked(500)) {
        pthread_mutex_unlock(&g_io_lock);
        return kIOReturnNotReady;
    }
    kern_return_t kr = IOConnectCallScalarMethod(g_conn, sel, in, inCnt, out, outCnt);
    pthread_mutex_unlock(&g_io_lock);
    return kr;
}

// Dynamic CoreMedia / CMCapture bindings with exact iPadOS 27 (24A446) arm64e ptrauth discriminators
typedef const void *Nt01CMClassID;
typedef struct {
    size_t version;
    size_t derivedStorageSize;
    OSStatus (*init)(void *obj);
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x3af8) invalidate)(void *obj);
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x5680) finalize)(void *obj);
    CFStringRef (* __ptrauth(ptrauth_key_function_pointer, 1, 0xf18e) copyDebugDescription)(void *obj);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x9725) copyProperty)(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x2724) setProperty)(void *obj, CFStringRef key, CFTypeRef val);
    CFStringRef (* __ptrauth(ptrauth_key_function_pointer, 1, 0xd563) copyFormattingDescription)(void *obj, CFDictionaryRef formatOptions);
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0x06e4) protocols;
} Nt01CMBaseVTable;

typedef struct {
    size_t reserved;
    const Nt01CMBaseVTable * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0xe0cc) derived;
} Nt01DeviceObjectVTable;

typedef struct {
    size_t reserved;
    const Nt01CMBaseVTable * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0x49c6) derived;
} Nt01StreamObjectVTable;

typedef struct {
    size_t version; // 3
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x14b9) reserved)(void);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x0d64) requestStreams)(void *dev, CFArrayRef streams, CFDictionaryRef options);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x8abf) relinquishStreams)(void *dev, CFArrayRef streams);
} Nt01DeviceDerivedVTable;

typedef struct {
    size_t version; // 2
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x0d9f) start)(void *stream);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x82f5) stop)(void *stream);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0xd980) addAttachmentsToSampleBuffer)(void *stream, CMSampleBufferRef sbuf, CFDictionaryRef options);
} Nt01StreamDerivedVTable;

static OSStatus (*fn_CMDerivedObjectCreate)(CFAllocatorRef, const void *, Nt01CMClassID, void **) = nullptr;
static void *(*fn_CMBaseObjectGetDerivedStorage)(void *) = nullptr;
static Nt01CMClassID (*fn_FigCaptureDeviceGetClassID)(void) = nullptr;
static Nt01CMClassID (*fn_FigCaptureStreamGetClassID)(void) = nullptr;

static CFStringRef g_port_back = nullptr;
static CFStringRef g_port_front = nullptr;
static CFStringRef g_att_metadata_dict = nullptr;
static CFStringRef g_att_orig_pts = nullptr;

static CFStringRef g_meta_port_type = nullptr;
static CFStringRef g_meta_exp_time = nullptr;
static CFStringRef g_meta_agc = nullptr;
static CFStringRef g_meta_isp_dgain = nullptr;
static CFStringRef g_meta_sensor_dgain = nullptr;
static CFStringRef g_meta_iso_base = nullptr;
static CFStringRef g_meta_cur_fps = nullptr;
static CFStringRef g_meta_lux = nullptr;
static CFStringRef g_meta_snr = nullptr;
static CFStringRef g_meta_af_status = nullptr;
static CFStringRef g_meta_focus_method = nullptr;
static CFStringRef g_meta_ae_stable = nullptr;
static CFStringRef g_meta_ae_locked = nullptr;
static CFStringRef g_meta_awb_stable = nullptr;
static CFStringRef g_meta_awb_locked = nullptr;
static CFStringRef g_meta_af_locked = nullptr;
static CFStringRef g_meta_zoom_factor = nullptr;
static CFStringRef g_meta_raw_w = nullptr;
static CFStringRef g_meta_raw_h = nullptr;

static bool load_cmcapture_symbols(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static bool ok = false;
    pthread_once(&once, []() {
        auto load_cfstr = [](const char *name) -> CFStringRef {
            void *sym = dlsym(RTLD_DEFAULT, name);
            if (!sym) return nullptr;
            return *reinterpret_cast<CFStringRef *>(sym);
        };
        fn_CMDerivedObjectCreate = reinterpret_cast<decltype(fn_CMDerivedObjectCreate)>(
            dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate"));
        fn_CMBaseObjectGetDerivedStorage = reinterpret_cast<decltype(fn_CMBaseObjectGetDerivedStorage)>(
            dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage"));
        fn_FigCaptureDeviceGetClassID = reinterpret_cast<decltype(fn_FigCaptureDeviceGetClassID)>(
            dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID"));
        fn_FigCaptureStreamGetClassID = reinterpret_cast<decltype(fn_FigCaptureStreamGetClassID)>(
            dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID"));

        g_port_back = load_cfstr("kFigCapturePortType_BackFacingCamera");
        g_port_front = load_cfstr("kFigCapturePortType_FrontFacingSuperWideCamera");
        if (!g_port_front) {
            g_port_front = load_cfstr("kFigCapturePortType_FrontFacingCamera");
        }
        g_att_metadata_dict = load_cfstr("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
        g_att_orig_pts = load_cfstr("kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp");

        g_meta_port_type = load_cfstr("kFigCaptureStreamMetadata_PortType");
        g_meta_exp_time = load_cfstr("kFigCaptureStreamMetadata_ExposureTime");
        g_meta_agc = load_cfstr("kFigCaptureStreamMetadata_AGC");
        g_meta_isp_dgain = load_cfstr("kFigCaptureStreamMetadata_ispDGain");
        g_meta_sensor_dgain = load_cfstr("kFigCaptureStreamMetadata_sensorDGain");
        g_meta_iso_base = load_cfstr("kFigCaptureStreamMetadata_ISOBase");
        g_meta_cur_fps = load_cfstr("kFigCaptureStreamMetadata_CurrentFrameRate");
        g_meta_lux = load_cfstr("kFigCaptureStreamMetadata_LuxLevel");
        g_meta_snr = load_cfstr("kFigCaptureStreamMetadata_NormalizedSNR");
        g_meta_af_status = load_cfstr("kFigCaptureStreamMetadata_AFStatus");
        g_meta_focus_method = load_cfstr("kFigCaptureStreamMetadata_FocusingMethod");
        g_meta_ae_stable = load_cfstr("kFigCaptureStreamMetadata_AEStable");
        g_meta_ae_locked = load_cfstr("kFigCaptureStreamMetadata_AELocked");
        g_meta_awb_stable = load_cfstr("kFigCaptureStreamMetadata_AWBStable");
        g_meta_awb_locked = load_cfstr("kFigCaptureStreamMetadata_AWBLocked");
        g_meta_af_locked = load_cfstr("kFigCaptureStreamMetadata_AFLocked");
        g_meta_zoom_factor = load_cfstr("kFigCaptureStreamMetadata_ZoomFactor");
        g_meta_raw_w = load_cfstr("kFigCaptureStreamMetadata_RawSensorWidth");
        g_meta_raw_h = load_cfstr("kFigCaptureStreamMetadata_RawSensorHeight");

        ok = fn_CMDerivedObjectCreate && fn_CMBaseObjectGetDerivedStorage &&
             fn_FigCaptureDeviceGetClassID && fn_FigCaptureStreamGetClassID &&
             g_port_back && g_port_front;
    });
    return ok;
}

typedef struct {
    const char *name;
    const char *type;
    const char *rw;
} PropSpec;

static CFDictionaryRef build_supported_props_dict(const PropSpec *specs, size_t count) {
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef kPropType = CFSTR("PropertyType");
    CFStringRef kRW = CFSTR("ReadWriteStatus");
    for (size_t i = 0; i < count; i++) {
        CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].name, kCFStringEncodingUTF8);
        CFStringRef ptype = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].type, kCFStringEncodingUTF8);
        CFStringRef prw = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].rw, kCFStringEncodingUTF8);
        CFMutableDictionaryRef entry = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(entry, kPropType, ptype);
        CFDictionarySetValue(entry, kRW, prw);
        CFDictionarySetValue(dict, key, entry);
        CFRelease(entry);
        CFRelease(prw);
        CFRelease(ptype);
        CFRelease(key);
    }
    return dict;
}

struct SensorProfile {
    uint32_t sensorIdx;
    const char *uniqueId;
    const char *modelId;
    const char *nonLocalizedName;
    const char *localizedName;
    uint32_t nativeW;
    uint32_t nativeH;
    float focalLength;
    float fNumber;
    float pixelSizeUm;
    float fovDeg;
    float maxFps;
    uint32_t blackLevel;
};

static const SensorProfile kSensors[2] = {
    {
        0,
        "com.apple.avfoundation.avcapturedevice.built-in_video:0",
        "NT01-OV13B10",
        "Back Camera",
        "Back Camera",
        2104,
        1560,
        3.5f,
        2.0f,
        1.12f,
        76.0f,
        30.0f,
        64,
    },
    {
        1,
        "com.apple.avfoundation.avcapturedevice.built-in_video:1",
        "NT01-OV20B40",
        "Front Ultra Wide Camera",
        "Front Ultra Wide Camera",
        2592,
        1944,
        2.2f,
        2.2f,
        1.12f,
        102.0f,
        30.0f,
        64,
    },
};

struct OutputSlot {
    const char *name;
    CFDictionaryRef config;
    bool enabled;
    void *handlerBlock; // void (^)(CVPixelBufferRef, CMTime)
    CVPixelBufferRef held[3];
    uint32_t heldPos;
};

static void release_output_held_locked(OutputSlot *slot) {
    for (int i = 0; i < 3; i++) {
        if (slot->held[i]) {
            CVPixelBufferRelease(slot->held[i]);
            slot->held[i] = nullptr;
        }
    }
    slot->heldPos = 0;
}

struct StreamStorage {
    uint32_t sensorIdx;
    const SensorProfile *profile;
    CFArrayRef supportedFormats;
    CFDictionaryRef supportedProps;
    pthread_mutex_t lock;
    bool active;
    bool threadRunning;
    bool stopRequested;
    pthread_t thread;

    int32_t formatIndex;
    double minFps;
    double maxFps;
    double maxAllowedFps;
    double zoomFactor;
    double exposureBias;
    int32_t colorSpace;
    int32_t orientation;
    int32_t flashMode;
    float torchLevel;
    bool highCurrentTorch;
    bool deferAttachments;
    int32_t memoryPoolId;
    uint32_t stillPending;
    uint64_t framesGiven;
    uint64_t photosGiven;
    uint32_t lastYAvg;
    CFDictionaryRef outputsColorInfo;

    OutputSlot outputs[4]; // 0=PrimaryScaler, 1=SecondaryScaler, 2=StillImage, 3=StillImageRaw
};

struct DeviceStorage {
    CFArrayRef streams; // 2 StreamStorage* CF objects
    CFDictionaryRef supportedProps;
    void *streamObjs[2];
    int32_t memoryPoolId;
    bool clientActive;
};

static pthread_mutex_t g_active_lock = PTHREAD_MUTEX_INITIALIZER;
static StreamStorage *g_active_stream = nullptr;
static void *g_active_stream_obj = nullptr;

static OSStatus stop_stream_internal(void *streamObj);

static void dict_set_int(CFMutableDictionaryRef d, CFStringRef k, int32_t v) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    CFDictionarySetValue(d, k, n);
    CFRelease(n);
}

static void dict_set_double(CFMutableDictionaryRef d, CFStringRef k, double v) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
    CFDictionarySetValue(d, k, n);
    CFRelease(n);
}

static void dict_set_bool(CFMutableDictionaryRef d, CFStringRef k, bool v) {
    CFDictionarySetValue(d, k, v ? kCFBooleanTrue : kCFBooleanFalse);
}

static CFDictionaryRef build_output_info_dict(uint32_t w, uint32_t h) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t fmts[7] = {'420f', '420v', 'BGRA', 'bxc8', 'bvc8', 'rgg4', 'bgg4'};
    CFTypeRef arrVals[7];
    for (int i = 0; i < 7; i++) {
        arrVals[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmts[i]);
    }
    CFArrayRef pfArr = CFArrayCreate(kCFAllocatorDefault, arrVals, 7, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 7; i++) CFRelease(arrVals[i]);
    CFDictionarySetValue(d, CFSTR("SupportedPixelFormats"), pfArr);
    CFRelease(pfArr);

    dict_set_int(d, CFSTR("NativeWidth"), (int32_t)w);
    dict_set_int(d, CFSTR("NativeHeight"), (int32_t)h);
    dict_set_double(d, CFSTR("MaxDownscaleFactor"), 16.0);
    dict_set_double(d, CFSTR("MaxScaleFactor"), 1.0);
    dict_set_double(d, CFSTR("MinScaleFactor"), 0.0625);
    dict_set_int(d, CFSTR("OutputWidthAlignmentRequirement"), 16);
    return d;
}

struct FormatSpec {
    uint32_t sensorW;
    uint32_t sensorH;
    uint32_t cropW;
    uint32_t cropH;
    uint32_t preGdcW;
    uint32_t preGdcH;
    uint32_t postGdcW;
    uint32_t postGdcH;
    uint32_t hqW;
    uint32_t hqH;
    uint32_t outW;
    uint32_t outH;
    double maxFps;
    bool binned;
    bool sifr;
    int32_t afSystem;
    int32_t centerOffsetY;
};

static const FormatSpec kRearFormats[] = {
    {4224, 3168, 4032, 3024, 4032, 3024, 4032, 3024, 4032, 3024, 4032, 3024, 30.0, false, true, 2, 0},
    {4224, 3176, 4032, 3024, 4032, 3024, 4032, 3024, 0, 0, 4032, 3024, 60.0, false, false, 2, 0},
    {4224, 3168, 4032, 3024, 4032, 3024, 4032, 3024, 0, 0, 4032, 3024, 30.0, false, true, 2, 0},
    {4224, 2376, 4224, 2376, 4224, 2376, 4224, 2376, 0, 0, 4224, 2376, 60.0, false, false, 2, 0},
    {4224, 3168, 4224, 2376, 4224, 2376, 4224, 2376, 0, 0, 4224, 2376, 30.0, false, true, 2, 0},
    {2112, 1588, 2016, 1512, 2016, 1512, 2016, 1512, 0, 0, 2016, 1512, 120.0, true, false, 0, 0},
};

static const FormatSpec kFrontFormats[] = {
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 2936, 2202, 3744, 3024, 30.0, false, true, 0, -156},
    {3744, 3024, 3744, 3024, 3096, 2590, 4008, 3006, 0, 0, 4008, 3006, 30.0, false, true, 0, -156},
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 2936, 2202, 2936, 2202, 60.0, false, false, 0, -156},
    {3744, 3024, 3744, 3024, 3096, 2592, 4008, 3006, 0, 0, 4008, 3006, 60.0, false, false, 0, -156},
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 3200, 1800, 3200, 1800, 30.0, false, true, 0, -156},
    {3744, 3024, 3744, 3024, 3096, 1742, 4448, 2502, 0, 0, 4448, 2502, 30.0, false, true, 0, -156},
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 3200, 1800, 3200, 1800, 60.0, false, false, 0, -156},
    {3744, 3024, 3744, 3024, 3096, 1742, 4448, 2502, 0, 0, 4448, 2502, 60.0, false, false, 0, -156},
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 0, 0, 3744, 3024, 30.0, false, true, 0, 0},
    {3744, 3024, 3744, 3024, 3744, 3024, 3744, 3024, 0, 0, 3744, 3024, 60.0, false, false, 0, 0},
    {1856, 1512, 1856, 1512, 1856, 1512, 1856, 1512, 1464, 1098, 1464, 1098, 60.0, true, false, 0, -78},
    {1856, 1512, 1856, 1512, 1548, 1296, 1984, 1488, 0, 0, 1984, 1488, 60.0, true, false, 0, -78},
    {1856, 1512, 1856, 1512, 1856, 1512, 1856, 1512, 1600, 900, 1600, 900, 60.0, true, false, 0, -78},
    {1856, 1512, 1856, 1512, 1548, 1296, 1984, 1116, 0, 0, 1984, 1116, 60.0, true, false, 0, -78},
};

static CFDictionaryRef build_format_dict_from_spec(const SensorProfile *p, const FormatSpec *fs) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CMVideoFormatDescriptionRef fmtDesc = nullptr;
    CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, '420f', static_cast<int32_t>(fs->outW), static_cast<int32_t>(fs->outH),
        nullptr, &fmtDesc);
    if (fmtDesc) {
        CFDictionarySetValue(d, CFSTR("FormatDescription"), fmtDesc);
        CFRelease(fmtDesc);
    }
    dict_set_double(d, CFSTR("VideoMinFrameRate"), 2.0);
    dict_set_double(d, CFSTR("VideoMaxFrameRate"), fs->maxFps);
    dict_set_bool(d, CFSTR("VideoIsBinned"), fs->binned);
    dict_set_int(d, CFSTR("VideoBinningFactorHorizontal"), fs->binned ? 2 : 1);
    dict_set_int(d, CFSTR("VideoBinningFactorVertical"), fs->binned ? 2 : 1);
    dict_set_double(d, CFSTR("VideoFieldOfView"), static_cast<double>(p->fovDeg));
    dict_set_int(d, CFSTR("VideoMinIntegrationTime"), 100);
    dict_set_int(d, CFSTR("VideoMaxIntegrationTime"), 66666);
    dict_set_int(d, CFSTR("VideoRawBitDepth"), 10);
    dict_set_int(d, CFSTR("VideoMaxWidth"), static_cast<int32_t>(fs->outW));
    dict_set_int(d, CFSTR("VideoMaxHeight"), static_cast<int32_t>(fs->outH));
    dict_set_bool(d, CFSTR("Experimental"), false);
    dict_set_int(d, CFSTR("SensorWidth"), static_cast<int32_t>(fs->sensorW));
    dict_set_int(d, CFSTR("SensorHeight"), static_cast<int32_t>(fs->sensorH));
    dict_set_double(d, CFSTR("ISOBase"), 50.0);
    dict_set_double(d, CFSTR("DefaultAEMaxGain"), 16.0);
    dict_set_int(d, CFSTR("SensorCropWidth"), static_cast<int32_t>(fs->cropW));
    dict_set_int(d, CFSTR("SensorCropHeight"), static_cast<int32_t>(fs->cropH));
    dict_set_int(d, CFSTR("PreGDCSensorCropWidth"), static_cast<int32_t>(fs->preGdcW));
    dict_set_int(d, CFSTR("PreGDCSensorCropHeight"), static_cast<int32_t>(fs->preGdcH));
    dict_set_int(d, CFSTR("PostGDCCropWidth"), static_cast<int32_t>(fs->postGdcW));
    dict_set_int(d, CFSTR("PostGDCCropHeight"), static_cast<int32_t>(fs->postGdcH));
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeWidth"), static_cast<int32_t>(fs->postGdcW));
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeHeight"), static_cast<int32_t>(fs->postGdcH));
    if (fs->sifr) {
        dict_set_bool(d, CFSTR("SIFREnabled"), true);
    }
    if (fs->hqW > 0 && fs->hqH > 0) {
        dict_set_int(d, CFSTR("HighQualitySensorWidth"), static_cast<int32_t>(fs->hqW));
        dict_set_int(d, CFSTR("HighQualitySensorHeight"), static_cast<int32_t>(fs->hqH));
    }
    if (fs->afSystem > 0) {
        dict_set_int(d, CFSTR("AutoFocusSystem"), fs->afSystem);
    }
    if (fs->centerOffsetY != 0) {
        dict_set_int(d, CFSTR("SensorCenterOffsetY"), fs->centerOffsetY);
        dict_set_bool(d, CFSTR("SensorCenterOffsetSupported"), true);
    }

    CFMutableDictionaryRef outs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef oi = build_output_info_dict(fs->outW, fs->outH);
    CFDictionarySetValue(outs, CFSTR("PrimaryScaler"), oi);
    CFDictionarySetValue(outs, CFSTR("SecondaryScaler"), oi);
    CFDictionarySetValue(outs, CFSTR("StillImage"), oi);
    CFDictionarySetValue(outs, CFSTR("StillImageRaw"), oi);
    CFRelease(oi);
    CFDictionarySetValue(d, CFSTR("SupportedOutputs"), outs);
    CFRelease(outs);
    return d;
}

static const PropSpec kStreamPropSpecs[] = {
    {"PortType", "String", "ReadOnly"},
    {"UniqueID", "String", "ReadOnly"},
    {"ModelID", "String", "ReadOnly"},
    {"NonLocalizedName", "String", "ReadOnly"},
    {"LocalizedName", "String", "ReadOnly"},
    {"Manufacturer", "String", "ReadOnly"},
    {"SupportedFormatsArray", "Collection", "ReadOnly"},
    {"FocalLength", "Number", "ReadOnly"},
    {"LensFNumber", "Number", "ReadOnly"},
    {"PixelSize", "Number", "ReadOnly"},
    {"MaxZoomFactor", "Number", "ReadOnly"},
    {"SupportedColorSpaces", "Collection", "ReadOnly"},
    {"HasAutoFocusPositionSensor", "Boolean", "ReadOnly"},
    {"Clock", "Clock", "ReadOnly"},
    {"FormatIndex", "Number", "ReadWrite"},
    {"MinimumFrameRate", "Number", "ReadWrite"},
    {"MaximumFrameRate", "Number", "ReadWrite"},
    {"MaximumAllowedFrameRate", "Number", "ReadWrite"},
    {"VideoOutputConfigurations", "Collection", "ReadWrite"},
    {"VideoOutputsEnabled", "Collection", "ReadWrite"},
    {"VideoOutputHandlers", "Collection", "WriteOnly"},
    {"DeferAdditionOfAttachments", "Boolean", "ReadWrite"},
    {"TorchLevel", "Number", "ReadWrite"},
    {"HighCurrentTorchEnabled", "Boolean", "ReadWrite"},
    {"ColorSpace", "Number", "ReadWrite"},
    {"ZoomFactor", "Number", "ReadWrite"},
    {"ExposureBias", "Number", "ReadWrite"},
    {"DeviceOrientation", "Number", "ReadWrite"},
    {"FlashMode", "Number", "ReadWrite"},
    {"StillImageCaptureNow", "Collection", "WriteOnly"},
    {"LockAENow", "Boolean", "WriteOnly"},
    {"UnlockAENow", "Boolean", "WriteOnly"},
    {"LockAWBNow", "Boolean", "WriteOnly"},
    {"UnlockAWBNow", "Boolean", "WriteOnly"},
    {"MaxIntegrationTime", "Number", "ReadWrite"},
    {"AEMaxGain", "Number", "ReadWrite"},
    {"AEMinGain", "Number", "ReadWrite"},
    {"FaceDetectionEnabled", "Boolean", "ReadWrite"},
    {"VideoRecordingInProgress", "Boolean", "ReadWrite"},
    {"MemoryPoolID", "Number", "ReadWrite"},
    {"ChromaNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {"TemporalNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {"MultipleOutputSupportEnabled", "Boolean", "ReadWrite"},
    {"VideoOutputsColorInfo", "Collection", "ReadWrite"},
    {"RegionOfInterestForCameraControls", "Collection", "ReadWrite"},
    {"AEMeteringMode", "Number", "ReadWrite"},
    {"MaxFrameCoalescingDuration", "Number", "ReadWrite"},
    {"LimitAERange", "Boolean", "ReadWrite"},
    {"TimeMachineSuspendNow", "Boolean", "WriteOnly"},
    {"TimeMachineResumeNow", "Boolean", "WriteOnly"},
    {"AutoFocusNow", "Collection", "WriteOnly"},
    {"ContinuousAutoFocusNow", "Collection", "WriteOnly"},
    {"FocusNow", "Collection", "WriteOnly"},
    {"PeakTrackingFocusNow", "Collection", "WriteOnly"},
    {"LockAFNow", "Boolean", "WriteOnly"},
    {"ManualFocusNow", "Collection", "WriteOnly"},
    {"AFWindowParams", "Collection", "ReadWrite"},
    {"AutoFocusMode", "Number", "ReadWrite"},
};

static const PropSpec kDevicePropSpecs[] = {
    {"StreamArray", "Collection", "ReadOnly"},
    {"Clock", "Clock", "ReadOnly"},
    {"ClientIsActive", "Boolean", "ReadWrite"},
    {"SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly"},
    {"MemoryPoolID", "Number", "ReadWrite"},
    {"kFigCaptureStreamMetadata_PortType", "Collection", "ReadOnly"},
    {"kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_ExposureTime", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AGC", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_ispDGain", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_sensorDGain", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_ISOBase", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_CurrentFrameRate", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_LuxLevel", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_NormalizedSNR", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AFStatus", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_FocusingMethod", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AEStable", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AELocked", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AWBStable", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AWBLocked", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_AFLocked", "Collection", "ReadOnly"},
    {"kFigCaptureStreamMetadata_ZoomFactor", "Collection", "ReadOnly"},
};

static pthread_mutex_t g_prop_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_prop_seen[64][96];
static size_t g_prop_seen_cnt = 0;

static void reset_prop_log(void) {
    pthread_mutex_lock(&g_prop_log_mu);
    g_prop_seen_cnt = 0;
    pthread_mutex_unlock(&g_prop_log_mu);
}

static void log_prop_once(const char *kind, uint32_t idx, const char *key, int rc) {
    char entry[96];
    snprintf(entry, sizeof(entry), "%s:%u:%s", kind, idx, key ? key : "?");
    pthread_mutex_lock(&g_prop_log_mu);
    bool found = false;
    for (size_t i = 0; i < g_prop_seen_cnt; i++) {
        if (strcmp(g_prop_seen[i], entry) == 0) {
            found = true;
            break;
        }
    }
    if (!found && g_prop_seen_cnt < 64) {
        snprintf(g_prop_seen[g_prop_seen_cnt], sizeof(g_prop_seen[0]), "%s", entry);
        g_prop_seen_cnt++;
    }
    pthread_mutex_unlock(&g_prop_log_mu);
    if (!found) {
        nt01_cam_log("%s s=%u key=%s rc=%d", kind, idx, key ? key : "?", rc);
    }
}

static void set_attachment_if_key(CVPixelBufferRef pb, CFStringRef key, CFTypeRef val) {
    if (key && val) {
        CVBufferSetAttachment(pb, key, val, kCVAttachmentMode_ShouldPropagate);
    }
}

static void dict_set_cfnum_d(CFMutableDictionaryRef d, CFStringRef key, double val) {
    if (!key) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &val);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

static void dict_set_cfnum_i(CFMutableDictionaryRef d, CFStringRef key, int32_t val) {
    if (!key) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &val);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

static void dict_set_cfbool(CFMutableDictionaryRef d, CFStringRef key, bool val) {
    if (!key) return;
    CFDictionarySetValue(d, key, val ? kCFBooleanTrue : kCFBooleanFalse);
}

static std::atomic<int> g_still_trace_budget{0};
static std::atomic<bool> g_still_emitted{false};
static std::atomic<void *> g_mscsn_node{nullptr};

static void deliver_to_output(StreamStorage *st, int slotIdx, const uint8_t *raw10,
                              uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint8_t bayer,
                              uint64_t tsMach, uint32_t expLines, uint32_t gain,
                              uint64_t lineNs, uint32_t gainUnity, Nt01IspState *isp,
                              bool isStill) {
    pthread_mutex_lock(&st->lock);
    OutputSlot *slot = &st->outputs[slotIdx];
    bool enabled = slot->enabled;
    CFDictionaryRef cfg = slot->config ? (CFDictionaryRef)CFRetain(slot->config) : nullptr;
    void *handler = slot->handlerBlock ? Block_copy(slot->handlerBlock) : nullptr;
    double zoom = st->zoomFactor;
    pthread_mutex_unlock(&st->lock);

    if (!enabled || !cfg || !handler) {
        if (isStill) {
            nt01_cam_log("STILL_SKIP sensor=%u slot=%d en=%d cfg=%d h=%d",
                         st->sensorIdx, slotIdx, enabled ? 1 : 0, cfg ? 1 : 0, handler ? 1 : 0);
        }
        if (cfg) CFRelease(cfg);
        if (handler) Block_release(handler);
        return;
    }

    CFTypeRef poolObj = CFDictionaryGetValue(cfg, CFSTR("BufferPool"));
    CVPixelBufferRef pb = nullptr;
    if (poolObj && CFGetTypeID(poolObj) == CVPixelBufferPoolGetTypeID()) {
        CVPixelBufferPoolRef pool = reinterpret_cast<CVPixelBufferPoolRef>(const_cast<void *>(poolObj));
        CVReturn cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
        if (cvr != kCVReturnSuccess || !pb) {
            if (isStill) {
                nt01_cam_log("STILL_SKIP sensor=%u slot=%d cvr=%d", st->sensorIdx, slotIdx, (int)cvr);
            }
            CFRelease(cfg);
            Block_release(handler);
            return;
        }
    } else if (isStill) {
        int32_t w = (int32_t)srcW, h = (int32_t)srcH, pf = '420f';
        CFTypeRef v;
        if ((v = CFDictionaryGetValue(cfg, CFSTR("Width"))) && CFGetTypeID(v) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &w);
        if ((v = CFDictionaryGetValue(cfg, CFSTR("Height"))) && CFGetTypeID(v) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &h);
        if ((v = CFDictionaryGetValue(cfg, CFSTR("PixelFormat"))) && CFGetTypeID(v) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &pf);
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionaryRef emptyIo = CFDictionaryCreate(
            kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, emptyIo);
        CVReturn cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)w, (size_t)h, (OSType)pf, attrs, &pb);
        CFRelease(emptyIo);
        CFRelease(attrs);
        nt01_cam_log("STILL_ALLOC sensor=%u slot=%d %dx%d pf=0x%08x cvr=%d",
                     st->sensorIdx, slotIdx, w, h, (unsigned)pf, (int)cvr);
        if (cvr != kCVReturnSuccess || !pb) {
            CFRelease(cfg);
            Block_release(handler);
            return;
        }
    } else {
        CFRelease(cfg);
        Block_release(handler);
        return;
    }

    OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    uint32_t dstW = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t dstH = (uint32_t)CVPixelBufferGetHeight(pb);
    uint32_t yAvg = 0;

    if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
        if (fmt == '420f' || fmt == '420v' || fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            uint8_t *yPtr = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            uint32_t yStride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            uint8_t *uvPtr = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            uint32_t uvStride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            nt01_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                  yPtr, yStride, uvPtr, uvStride, dstW, dstH, isp, isStill);
            if (yPtr && dstW > 0 && dstH > 0) {
                const uint8_t *row = yPtr + (dstH / 2) * yStride;
                uint64_t sum = 0;
                for (uint32_t x = 0; x < dstW; x += 4) sum += row[x];
                yAvg = (uint32_t)(sum / ((dstW + 3) / 4));
            }
        } else if (fmt == 'xf20' || fmt == 'x420' ||
                   fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                   fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
            uint8_t *yTmp = static_cast<uint8_t *>(malloc((size_t)dstW * dstH));
            uint8_t *uvTmp = static_cast<uint8_t *>(malloc((size_t)dstW * ((dstH + 1) / 2)));
            if (yTmp && uvTmp) {
                nt01_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                      yTmp, dstW, uvTmp, dstW, dstW, dstH, isp, isStill);
                uint8_t *yDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                size_t yDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                uint8_t *uvDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                size_t uvDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (yDst && uvDst) {
                    for (uint32_t y = 0; y < dstH; y++) {
                        const uint8_t *sr = yTmp + (size_t)y * dstW;
                        uint16_t *dr = reinterpret_cast<uint16_t *>(yDst + (size_t)y * yDstStride);
                        for (uint32_t x = 0; x < dstW; x++) {
                            dr[x] = (uint16_t)sr[x] << 8;
                        }
                    }
                    uint32_t uvH = dstH / 2;
                    for (uint32_t y = 0; y < uvH; y++) {
                        const uint8_t *sr = uvTmp + (size_t)y * dstW;
                        uint16_t *dr = reinterpret_cast<uint16_t *>(uvDst + (size_t)y * uvDstStride);
                        for (uint32_t x = 0; x < dstW; x++) {
                            dr[x] = (uint16_t)sr[x] << 8;
                        }
                    }
                    const uint8_t *row = yTmp + (size_t)(dstH / 2) * dstW;
                    uint64_t sum = 0;
                    for (uint32_t x = 0; x < dstW; x += 4) sum += row[x];
                    yAvg = (uint32_t)(sum / ((dstW + 3) / 4));
                }
            }
            free(uvTmp);
            free(yTmp);
        } else if (fmt == 'BGRA' || fmt == kCVPixelFormatType_32BGRA) {
            uint8_t *bgraPtr = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pb));
            uint32_t bgraStride = (uint32_t)CVPixelBufferGetBytesPerRow(pb);
            nt01_isp_process_bgra(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                  bgraPtr, bgraStride, dstW, dstH, isp);
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
    }
    {
        static std::atomic<uint32_t> loggedMask{0};
        uint32_t bit = 1u << ((st->sensorIdx & 1u) * 4u + (slotIdx & 3u));
        if ((loggedMask.fetch_or(bit) & bit) == 0) {
            nt01_cam_log("OUT_DELIVER sensor=%u slot=%d %ux%u fmt=0x%08x yAvg=%u",
                         st->sensorIdx, slotIdx, dstW, dstH, (unsigned)fmt, yAvg);
        }
    }

    set_attachment_if_key(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2);
    set_attachment_if_key(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2);
    set_attachment_if_key(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4);

    CMTime hostNow = CMClockGetTime(CMClockGetHostTimeClock());
    CMTime pts = tsMach ? CMClockMakeHostTimeFromSystemUnits(tsMach) : hostNow;
    double dt = CMTimeGetSeconds(pts) - CMTimeGetSeconds(hostNow);
    if (dt < -2.0 || dt > 2.0) {
        pts = hostNow;
    }

    CFMutableDictionaryRef meta = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef port = (st->sensorIdx == 0) ? g_port_back : g_port_front;
    if (g_meta_port_type && port) CFDictionarySetValue(meta, g_meta_port_type, port);
    double expSec = ((double)expLines * (double)(lineNs ? lineNs : 10000ULL)) / 1e9;
    double agc = (gainUnity > 0) ? ((double)gain / (double)gainUnity) : 1.0;
    dict_set_cfnum_d(meta, g_meta_exp_time, expSec);
    dict_set_cfnum_d(meta, g_meta_agc, agc);
    dict_set_cfnum_d(meta, g_meta_isp_dgain, 1.0);
    dict_set_cfnum_d(meta, g_meta_sensor_dgain, 1.0);
    dict_set_cfnum_i(meta, g_meta_iso_base, (int32_t)(50.0 * agc));
    dict_set_cfnum_d(meta, g_meta_cur_fps, st->profile->maxFps);
    dict_set_cfnum_i(meta, g_meta_lux, 200);
    dict_set_cfnum_i(meta, g_meta_snr, 20);
    dict_set_cfnum_i(meta, g_meta_af_status, 4); // focused
    dict_set_cfnum_i(meta, g_meta_focus_method, 0);
    dict_set_cfbool(meta, g_meta_ae_stable, true);
    dict_set_cfbool(meta, g_meta_ae_locked, false);
    dict_set_cfbool(meta, g_meta_awb_stable, true);
    dict_set_cfbool(meta, g_meta_awb_locked, false);
    dict_set_cfbool(meta, g_meta_af_locked, false);
    dict_set_cfnum_d(meta, g_meta_zoom_factor, zoom > 0.0 ? zoom : 1.0);
    dict_set_cfnum_i(meta, g_meta_raw_w, static_cast<int32_t>(srcW));
    dict_set_cfnum_i(meta, g_meta_raw_h, static_cast<int32_t>(srcH));
    if (g_att_orig_pts) {
        CFDictionaryRef ptsDict = CMTimeCopyAsDictionary(pts, kCFAllocatorDefault);
        if (ptsDict) {
            CVBufferSetAttachment(pb, g_att_orig_pts, ptsDict, kCVAttachmentMode_ShouldPropagate);
            CFDictionarySetValue(meta, g_att_orig_pts, ptsDict);
            CFRelease(ptsDict);
        }
    }
    if (g_att_metadata_dict) {
        CVBufferSetAttachment(pb, g_att_metadata_dict, meta, kCVAttachmentMode_ShouldPropagate);
    }
    CFRelease(meta);

    {
        static std::atomic<bool> dumpedPbh{false};
        if (!dumpedPbh.exchange(true)) {
            struct BlkLit { void *isa; int flags; int res; void *invoke; void *desc; };
            void *inv = reinterpret_cast<BlkLit *>(handler)->invoke;
#if __has_feature(ptrauth_calls)
            inv = ptrauth_strip(inv, ptrauth_key_function_pointer);
#endif
            Dl_info dli = {};
            if (dladdr(inv, &dli) && dli.dli_fbase) {
                const char *bn = dli.dli_fname ? strrchr(dli.dli_fname, '/') : nullptr;
                nt01_cam_log("PBH_INV %s+0x%lx", bn ? bn + 1 : "?",
                             (unsigned long)((uintptr_t)inv - (uintptr_t)dli.dli_fbase));
                const uint32_t *ins = reinterpret_cast<const uint32_t *>(inv);
                for (int i = 0; i < 32; i += 8) {
                    nt01_cam_log("PBH_CODE[%02x] %08x %08x %08x %08x %08x %08x %08x %08x",
                                 i * 4, ins[i], ins[i+1], ins[i+2], ins[i+3],
                                 ins[i+4], ins[i+5], ins[i+6], ins[i+7]);
                }
            }
        }
    }
    if (isStill) {
        static std::atomic<bool> dumpedStillPbh{false};
        if (!dumpedStillPbh.exchange(true)) {
            struct BlkLit { void *isa; int flags; int res; void *invoke; void *desc; };
            void *inv = reinterpret_cast<BlkLit *>(handler)->invoke;
#if __has_feature(ptrauth_calls)
            inv = ptrauth_strip(inv, ptrauth_key_function_pointer);
#endif
            int32_t outIdx = *reinterpret_cast<const int32_t *>(reinterpret_cast<const uint8_t *>(handler) + 0x28);
            Dl_info dli = {};
            if (dladdr(inv, &dli) && dli.dli_fbase) {
                const uint32_t *ins = reinterpret_cast<const uint32_t *>(inv);
                uint32_t blInsn = ins[16];
                int32_t imm26 = (int32_t)(blInsn & 0x03ffffffu);
                if (imm26 & 0x02000000) imm26 |= (int32_t)0xfc000000u;
                const uint32_t *target = ins + 16 + imm26;
                nt01_cam_log("PBH_STILL_META slot=%d outIdx=%d target=+0x%lx",
                             slotIdx, outIdx,
                             (unsigned long)((uintptr_t)target - (uintptr_t)dli.dli_fbase));
                for (int i = 0; i < 48; i += 8) {
                    nt01_cam_log("PBH_TGT[%02x] %08x %08x %08x %08x %08x %08x %08x %08x",
                                 i * 4, target[i], target[i+1], target[i+2], target[i+3],
                                 target[i+4], target[i+5], target[i+6], target[i+7]);
                }
            }
        }
        g_still_emitted.store(false);
        g_still_trace_budget.store(24);
    }
    typedef void (^PBHandler)(CVPixelBufferRef, CMTime, OSStatus);
    PBHandler blk = reinterpret_cast<PBHandler>(handler);
    blk(pb, pts, 0);

    if (isStill && !g_still_emitted.load()) {
        id mscsn = (__bridge id)g_mscsn_node.load();
        id stillOut = (mscsn && [mscsn respondsToSelector:sel_registerName("stillImageOutput")])
                          ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(mscsn, sel_registerName("stillImageOutput"))
                          : nil;
        nt01_cam_log("STILL_DIRECT_EMIT mscsn=%d stillOut=%d %ux%u fmt=0x%08x",
                     mscsn ? 1 : 0, stillOut ? 1 : 0, dstW, dstH, (unsigned)fmt);
        if (stillOut) {
            CMVideoFormatDescriptionRef fdesc = nullptr;
            CMSampleBufferRef sbuf = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fdesc) == 0 && fdesc) {
                CMSampleTimingInfo ti = {kCMTimeInvalid, pts, kCMTimeInvalid};
                OSStatus sbrc = CMSampleBufferCreateForImageBuffer(
                    kCFAllocatorDefault, pb, true, nullptr, nullptr, fdesc, &ti, &sbuf);
                CFRelease(fdesc);
                if (sbrc == 0 && sbuf) {
                    if (g_att_metadata_dict) {
                        CFTypeRef mv = CVBufferCopyAttachment(pb, g_att_metadata_dict, nullptr);
                        if (mv) {
                            CFMutableDictionaryRef mc = (CFGetTypeID(mv) == CFDictionaryGetTypeID())
                                ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)mv)
                                : nullptr;
                            CMSetAttachment(sbuf, g_att_metadata_dict, mc ? (CFTypeRef)mc : mv,
                                            kCMAttachmentMode_ShouldPropagate);
                            if (mc) CFRelease(mc);
                            CFRelease(mv);
                        }
                    }
                    if (g_att_orig_pts) {
                        CFTypeRef pv = CVBufferCopyAttachment(pb, g_att_orig_pts, nullptr);
                        if (pv) {
                            CMSetAttachment(sbuf, g_att_orig_pts, pv, kCMAttachmentMode_ShouldPropagate);
                            CFRelease(pv);
                        }
                    }
                    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                        stillOut, sel_registerName("emitSampleBuffer:"), (__bridge id)sbuf);
                    CFRelease(sbuf);
                }
            }
        }
    }

    pthread_mutex_lock(&st->lock);
    st->framesGiven++;
    st->lastYAvg = yAvg;
    if (isStill) {
        st->photosGiven++;
    } else {
        uint32_t hpos = st->outputs[slotIdx].heldPos % 3;
        if (st->outputs[slotIdx].held[hpos]) {
            CVPixelBufferRelease(st->outputs[slotIdx].held[hpos]);
        }
        st->outputs[slotIdx].held[hpos] = CVPixelBufferRetain(pb);
        st->outputs[slotIdx].heldPos = (hpos + 1) % 3;
    }
    uint64_t pCnt = st->photosGiven;
    pthread_mutex_unlock(&st->lock);

    if (isStill) {
        nt01_cam_log("PHOTO_DELIVERED sensor=%u count=%llu %ux%u fmt=0x%08x",
                     st->sensorIdx, (unsigned long long)pCnt, dstW, dstH, (unsigned)fmt);
    }

    CVPixelBufferRelease(pb);
    Block_release(handler);
    CFRelease(cfg);
}

static void *stream_worker(void *arg) {
    StreamStorage *st = static_cast<StreamStorage *>(arg);
    uint64_t startIn[2] = {st->sensorIdx, 1}; // mode 1: rear 2104x1560 (60fps), front 2592x1944 (30fps)
    uint64_t startOut[8] = {};
    uint32_t startOutCnt = 8;
    kern_return_t kr = call_cam_scalar(kNt01CamSelStart, startIn, 2, startOut, &startOutCnt);
    if (kr != KERN_SUCCESS || startOutCnt < 8) {
        nt01_cam_log("STREAM_START_FAIL sensor=%u kr=0x%x cnt=%u", st->sensorIdx, kr, startOutCnt);
        pthread_mutex_lock(&st->lock);
        st->active = false;
        st->threadRunning = false;
        pthread_mutex_unlock(&st->lock);
        return nullptr;
    }

    uint32_t srcW = (uint32_t)startOut[0];
    uint32_t srcH = (uint32_t)startOut[1];
    uint32_t srcStride = (uint32_t)startOut[2];
    uint8_t bayer = (uint8_t)startOut[3];
    uint32_t minVts = (uint32_t)startOut[4];
    uint64_t lineNs = startOut[5];
    uint32_t gainUnity = (uint32_t)startOut[6];
    uint32_t gainMax = (uint32_t)startOut[7];

    Nt01IspState isp;
    nt01_isp_init(&isp);
    nt01_cam_log("STREAM_START sensor=%u %ux%u stride=%u minVts=%u",
                 st->sensorIdx, srcW, srcH, srcStride, minVts);

    uint64_t loopFrames = 0;
    while (true) {
        pthread_mutex_lock(&st->lock);
        bool stopping = st->stopRequested;
        pthread_mutex_unlock(&st->lock);
        if (stopping) break;

        uint64_t acqIn[1] = {250};
        uint64_t acqOut[8] = {};
        uint32_t acqOutCnt = 8;
        kr = call_cam_scalar(kNt01CamSelAcquireFrame, acqIn, 1, acqOut, &acqOutCnt);
        if (kr != KERN_SUCCESS || acqOutCnt < 8) {
            usleep(10000);
            continue;
        }
        uint32_t ringSlot = (uint32_t)acqOut[0];
        uint64_t tsMach = acqOut[2];
        uint32_t expLines = (uint32_t)acqOut[3];
        uint32_t gain = (uint32_t)acqOut[4];
        uint32_t frameBytes = (uint32_t)acqOut[7];

        if (ringSlot < kNt01CamRingSlots && g_ring_ptrs[ringSlot] &&
            frameBytes <= g_ring_sizes[ringSlot]) {
            const uint8_t *raw10 = g_ring_ptrs[ringSlot];
            deliver_to_output(st, 0, raw10, srcW, srcH, srcStride, bayer,
                              tsMach, expLines, gain, lineNs, gainUnity, &isp, false);
            deliver_to_output(st, 1, raw10, srcW, srcH, srcStride, bayer,
                              tsMach, expLines, gain, lineNs, gainUnity, &isp, false);

            bool wantStill = false;
            pthread_mutex_lock(&st->lock);
            if (st->stillPending > 0) {
                st->stillPending--;
                wantStill = true;
            }
            pthread_mutex_unlock(&st->lock);
            if (wantStill) {
                deliver_to_output(st, 2, raw10, srcW, srcH, srcStride, bayer,
                                  tsMach, expLines, gain, lineNs, gainUnity, &isp, true);
            }

            loopFrames++;
            if ((loopFrames % 60) == 0) {
                uint32_t rawMid = 0, rawMin = 255, rawMax = 0;
                if (srcH > 2 && srcStride > 16) {
                    const uint8_t *r = raw10 + (srcH / 2) * srcStride;
                    uint64_t s = 0;
                    for (uint32_t x = 0; x < srcStride; x += 5) {
                        uint8_t v = r[x];
                        s += v;
                        if (v < rawMin) rawMin = v;
                        if (v > rawMax) rawMax = v;
                    }
                    rawMid = (uint32_t)(s / ((srcStride + 4) / 5));
                }
                nt01_cam_log("PREVIEW_HB sensor=%u slot=%u frames=%llu photos=%llu yAvg=%u raw=%u/%u/%u exp=%u gain=%u",
                             st->sensorIdx, ringSlot, (unsigned long long)loopFrames,
                             (unsigned long long)st->photosGiven, st->lastYAvg,
                             rawMin, rawMid, rawMax, expLines, gain);
            }
            if ((loopFrames % 4) == 0) {
                uint32_t newExp = expLines, newGain = gain, newVts = minVts;
                if (nt01_isp_ae_update(&isp, expLines, gain, minVts, gainUnity, gainMax,
                                       &newExp, &newGain, &newVts)) {
                    uint64_t expIn[3] = {newExp, newGain, newVts};
                    uint32_t zero = 0;
                    call_cam_scalar(kNt01CamSelSetExposure, expIn, 3, nullptr, &zero);
                }
            }
        }

        uint64_t relIn[1] = {ringSlot};
        uint32_t zero = 0;
        call_cam_scalar(kNt01CamSelReleaseFrame, relIn, 1, nullptr, &zero);
    }

    uint32_t zero = 0;
    call_cam_scalar(kNt01CamSelStop, nullptr, 0, nullptr, &zero);
    nt01_cam_log("STREAM_STOP sensor=%u frames=%llu photos=%llu",
                 st->sensorIdx, (unsigned long long)loopFrames, (unsigned long long)st->photosGiven);
    return nullptr;
}

static OSStatus start_stream_internal(void *streamObj) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(streamObj));
    if (!st) return kIOReturnBadArgument;

    pthread_mutex_lock(&g_active_lock);
    if (g_active_stream_obj && g_active_stream_obj != streamObj) {
        void *prev = g_active_stream_obj;
        nt01_cam_log("SWITCH_SENSOR from=%u to=%u", g_active_stream->sensorIdx, st->sensorIdx);
        stop_stream_internal(prev);
    }

    pthread_mutex_lock(&st->lock);
    if (st->threadRunning) {
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_unlock(&g_active_lock);
        return 0;
    }
    st->active = true;
    st->stopRequested = false;
    int rc = pthread_create(&st->thread, nullptr, stream_worker, st);
    if (rc == 0) {
        st->threadRunning = true;
        g_active_stream = st;
        g_active_stream_obj = streamObj;
    } else {
        st->active = false;
    }
    pthread_mutex_unlock(&st->lock);
    pthread_mutex_unlock(&g_active_lock);
    return rc == 0 ? 0 : -12780;
}

static OSStatus stop_stream_internal(void *streamObj) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(streamObj));
    if (!st) return 0;

    pthread_t th = nullptr;
    bool join = false;
    pthread_mutex_lock(&st->lock);
    if (st->threadRunning) {
        st->stopRequested = true;
        th = st->thread;
        st->threadRunning = false;
        st->active = false;
        join = true;
    }
    pthread_mutex_unlock(&st->lock);

    if (join) {
        pthread_join(th, nullptr);
    }

    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; i++) {
        release_output_held_locked(&st->outputs[i]);
    }
    pthread_mutex_unlock(&st->lock);

    if (g_active_stream_obj == streamObj) {
        g_active_stream = nullptr;
        g_active_stream_obj = nullptr;
    }
    return 0;
}

// Stream VTable methods
static void stream_invalidate(void *obj) {
    stop_stream_internal(obj);
}

static void stream_finalize(void *obj) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!st) return;
    stop_stream_internal(obj);
    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; i++) {
        release_output_held_locked(&st->outputs[i]);
        if (st->outputs[i].config) {
            CFRelease(st->outputs[i].config);
            st->outputs[i].config = nullptr;
        }
        if (st->outputs[i].handlerBlock) {
            Block_release(st->outputs[i].handlerBlock);
            st->outputs[i].handlerBlock = nullptr;
        }
    }
    pthread_mutex_unlock(&st->lock);
    if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
    if (st->supportedFormats) CFRelease(st->supportedFormats);
    if (st->supportedProps) CFRelease(st->supportedProps);
    pthread_mutex_destroy(&st->lock);
}

static CFStringRef stream_description(void *obj) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    return CFStringCreateWithFormat(kCFAllocatorDefault, nullptr,
                                    CFSTR("<Nt01CaptureStream: %s>"),
                                    st && st->profile ? st->profile->nonLocalizedName : "unknown");
}

static std::atomic<bool> g_trace_pe{false};
static const char *decode_objc_stub_sel(uintptr_t tgt);

static OSStatus stream_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!st || !key || !valOut) return -12780;
    void **out = static_cast<void **>(valOut);
    *out = nullptr;

    char kbuf[128] = {};
    CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
    log_prop_once("STR_PROP", st->sensorIdx, kbuf, 0);
    if (g_trace_pe.load()) {
        nt01_cam_log("PE_STR_PROP s=%u key=%s", st->sensorIdx, kbuf);
    }

    if (strcmp(kbuf, "PortType") == 0) {
        CFStringRef pt = (st->sensorIdx == 0) ? g_port_back : g_port_front;
        *out = const_cast<void *>(CFRetain(pt));
        return 0;
    }
    if (strcmp(kbuf, "UniqueID") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFStringCreateWithCString(alloc, st->profile->uniqueId, kCFStringEncodingUTF8)));
        return 0;
    }
    if (strcmp(kbuf, "ModelID") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFStringCreateWithCString(alloc, st->profile->modelId, kCFStringEncodingUTF8)));
        return 0;
    }
    if (strcmp(kbuf, "NonLocalizedName") == 0 || strcmp(kbuf, "LocalizedName") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFStringCreateWithCString(alloc, st->profile->nonLocalizedName, kCFStringEncodingUTF8)));
        return 0;
    }
    if (strcmp(kbuf, "Manufacturer") == 0) {
        *out = const_cast<void *>(CFRetain(CFSTR("Apple Inc.")));
        return 0;
    }
    if (strcmp(kbuf, "SupportedFormatsArray") == 0) {
        *out = const_cast<void *>(CFRetain(st->supportedFormats));
        return 0;
    }
    if (strcmp(kbuf, "SupportedPropertiesDictionary") == 0) {
        *out = const_cast<void *>(CFRetain(st->supportedProps));
        return 0;
    }
    if (strcmp(kbuf, "FormatIndex") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &st->formatIndex)));
        return 0;
    }
    if (strcmp(kbuf, "MinimumFrameRate") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &st->minFps)));
        return 0;
    }
    if (strcmp(kbuf, "MaximumFrameRate") == 0 || strcmp(kbuf, "MaximumAllowedFrameRate") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &st->maxFps)));
        return 0;
    }
    if (strcmp(kbuf, "Clock") == 0) {
        *out = const_cast<void *>(CFRetain(CMClockGetHostTimeClock()));
        return 0;
    }
    if (strcmp(kbuf, "FocalLength") == 0) {
        double v = st->profile->focalLength;
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &v)));
        return 0;
    }
    if (strcmp(kbuf, "LensFNumber") == 0) {
        double v = st->profile->fNumber;
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &v)));
        return 0;
    }
    if (strcmp(kbuf, "PixelSize") == 0) {
        double v = st->profile->pixelSizeUm;
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &v)));
        return 0;
    }
    if (strcmp(kbuf, "MaxZoomFactor") == 0) {
        double v = 8.0;
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &v)));
        return 0;
    }
    if (strcmp(kbuf, "ZoomFactor") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &st->zoomFactor)));
        return 0;
    }
    if (strcmp(kbuf, "ExposureBias") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat64Type, &st->exposureBias)));
        return 0;
    }
    if (strcmp(kbuf, "SupportedColorSpaces") == 0) {
        int32_t cs = 0;
        CFTypeRef v = CFNumberCreate(alloc, kCFNumberSInt32Type, &cs);
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFArrayCreate(alloc, &v, 1, &kCFTypeArrayCallBacks)));
        CFRelease(v);
        return 0;
    }
    if (strcmp(kbuf, "ColorSpace") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &st->colorSpace)));
        return 0;
    }
    if (strcmp(kbuf, "DeviceOrientation") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &st->orientation)));
        return 0;
    }
    if (strcmp(kbuf, "FlashMode") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &st->flashMode)));
        return 0;
    }
    if (strcmp(kbuf, "HasAutoFocusPositionSensor") == 0 ||
        strcmp(kbuf, "HighCurrentTorchEnabled") == 0 ||
        strcmp(kbuf, "DeferAdditionOfAttachments") == 0 ||
        strcmp(kbuf, "FaceDetectionEnabled") == 0 ||
        strcmp(kbuf, "VideoRecordingInProgress") == 0 ||
        strcmp(kbuf, "ChromaNoiseReductionEnabled") == 0 ||
        strcmp(kbuf, "TemporalNoiseReductionEnabled") == 0 ||
        strcmp(kbuf, "MultipleOutputSupportEnabled") == 0 ||
        strcmp(kbuf, "LimitAERange") == 0) {
        bool b = false;
        if (strcmp(kbuf, "DeferAdditionOfAttachments") == 0) b = st->deferAttachments;
        *out = const_cast<void *>(CFRetain(b ? kCFBooleanTrue : kCFBooleanFalse));
        return 0;
    }
    if (strcmp(kbuf, "TorchLevel") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberFloat32Type, &st->torchLevel)));
        return 0;
    }
    if (strcmp(kbuf, "MemoryPoolID") == 0) {
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &st->memoryPoolId)));
        return 0;
    }
    if (strcmp(kbuf, "VideoOutputConfigurations") == 0) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            alloc, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        pthread_mutex_lock(&st->lock);
        for (int i = 0; i < 4; i++) {
            if (st->outputs[i].config) {
                CFStringRef ok = CFStringCreateWithCString(alloc, st->outputs[i].name, kCFStringEncodingUTF8);
                CFDictionarySetValue(d, ok, st->outputs[i].config);
                CFRelease(ok);
            }
        }
        pthread_mutex_unlock(&st->lock);
        *out = d;
        return 0;
    }
    if (strcmp(kbuf, "VideoOutputsEnabled") == 0) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            alloc, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        pthread_mutex_lock(&st->lock);
        for (int i = 0; i < 4; i++) {
            CFStringRef ok = CFStringCreateWithCString(alloc, st->outputs[i].name, kCFStringEncodingUTF8);
            CFDictionarySetValue(d, ok, st->outputs[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
            CFRelease(ok);
        }
        pthread_mutex_unlock(&st->lock);
        *out = d;
        return 0;
    }
    if (strcmp(kbuf, "VideoOutputsColorInfo") == 0) {
        if (st->outputsColorInfo) {
            *out = const_cast<void *>(CFRetain(st->outputsColorInfo));
        } else {
            CFDictionaryRef ci = nullptr;
            Class vfCls = objc_getClass("BWVideoFormat");
            SEL pbaSel = sel_registerName("pixelBufferAttachmentsForColorSpaceProperties:");
            if (vfCls && class_getClassMethod(vfCls, pbaSel)) {
                id d1 = reinterpret_cast<id (*)(id, SEL, int)>(objc_msgSend)(vfCls, pbaSel, 1);
                if (d1) ci = reinterpret_cast<CFDictionaryRef>(CFRetain((__bridge CFTypeRef)d1));
            }
            if (!ci) {
                CFMutableDictionaryRef mci = CFDictionaryCreateMutable(
                    alloc, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(mci, CFSTR("CVImageBufferColorPrimaries"), CFSTR("ITU_R_709_2"));
                CFDictionarySetValue(mci, CFSTR("CVImageBufferTransferFunction"), CFSTR("ITU_R_709_2"));
                CFDictionarySetValue(mci, CFSTR("CVImageBufferYCbCrMatrix"), CFSTR("ITU_R_601_4"));
                ci = mci;
            }
            CFMutableDictionaryRef d = CFDictionaryCreateMutable(
                alloc, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(d, CFSTR("PrimaryScaler"), ci);
            CFDictionarySetValue(d, CFSTR("SecondaryScaler"), ci);
            CFDictionarySetValue(d, CFSTR("StillImage"), ci);
            CFDictionarySetValue(d, CFSTR("StillImageRaw"), ci);
            CFRelease(ci);
            *out = d;
        }
        return 0;
    }

    nt01_cam_log("STR_UNHANDLED_PROP sensor=%u key=%s", st->sensorIdx, kbuf);
    return -12783;
}

static int find_output_slot(const char *name) {
    if (strcmp(name, "PrimaryScaler") == 0) return 0;
    if (strcmp(name, "SecondaryScaler") == 0) return 1;
    if (strcmp(name, "StillImage") == 0) return 2;
    if (strcmp(name, "StillImageRaw") == 0) return 3;
    return -1;
}

static std::atomic<bool> g_video_rec_active{false};
static void nt01_schedule_video_finish_check(void);

static OSStatus stream_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!st || !key) return -12780;

    char kbuf[128] = {};
    CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
    log_prop_once("STR_SET", st->sensorIdx, kbuf, 0);

    if (strcmp(kbuf, "FormatIndex") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        int32_t idx = 0;
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &idx);
        CFIndex cnt = CFArrayGetCount(st->supportedFormats);
        if (idx < 0 || idx >= cnt) idx = 0;
        st->formatIndex = idx;
        return 0;
    }
    if (strcmp(kbuf, "MinimumFrameRate") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->minFps);
        return 0;
    }
    if (strcmp(kbuf, "MaximumFrameRate") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->maxFps);
        return 0;
    }
    if (strcmp(kbuf, "MaximumAllowedFrameRate") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->maxAllowedFps);
        return 0;
    }
    if (strcmp(kbuf, "ZoomFactor") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->zoomFactor);
        return 0;
    }
    if (strcmp(kbuf, "ExposureBias") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->exposureBias);
        return 0;
    }
    if (strcmp(kbuf, "ColorSpace") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->colorSpace);
        return 0;
    }
    if (strcmp(kbuf, "DeviceOrientation") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->orientation);
        return 0;
    }
    if (strcmp(kbuf, "FlashMode") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->flashMode);
        return 0;
    }
    if (strcmp(kbuf, "MemoryPoolID") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->memoryPoolId);
        return 0;
    }
    if (strcmp(kbuf, "TorchLevel") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &st->torchLevel);
        return 0;
    }
    if (strcmp(kbuf, "DeferAdditionOfAttachments") == 0 && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        st->deferAttachments = CFBooleanGetValue((CFBooleanRef)val);
        return 0;
    }
    if (strcmp(kbuf, "VideoOutputsColorInfo") == 0 && val && CFGetTypeID(val) == CFDictionaryGetTypeID()) {
        if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
        st->outputsColorInfo = (CFDictionaryRef)CFRetain(val);
        return 0;
    }
    if ((strcmp(kbuf, "VideoOutputConfigurations") == 0 ||
         strcmp(kbuf, "VideoOutputsEnabled") == 0 ||
         strcmp(kbuf, "VideoOutputHandlers") == 0) &&
        val && CFGetTypeID(val) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)val;
        CFIndex cnt = CFDictionaryGetCount(d);
        if (cnt <= 0) return 0;
        const void **keys = static_cast<const void **>(calloc((size_t)cnt, sizeof(void *)));
        const void **vals = static_cast<const void **>(calloc((size_t)cnt, sizeof(void *)));
        CFDictionaryGetKeysAndValues(d, keys, vals);
        pthread_mutex_lock(&st->lock);
        for (CFIndex i = 0; i < cnt; i++) {
            char obuf[64] = {};
            if (!keys[i] || CFGetTypeID(keys[i]) != CFStringGetTypeID() ||
                !CFStringGetCString((CFStringRef)keys[i], obuf, sizeof(obuf), kCFStringEncodingUTF8)) {
                continue;
            }
            int sidx = find_output_slot(obuf);
            if (sidx < 0) continue;
            if (strcmp(kbuf, "VideoOutputConfigurations") == 0 && vals[i] &&
                CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
                CFDictionaryRef incoming = (CFDictionaryRef)vals[i];
                CFMutableDictionaryRef merged = st->outputs[sidx].config
                    ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, st->outputs[sidx].config)
                    : CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
                if (merged) {
                    CFIndex icnt = CFDictionaryGetCount(incoming);
                    if (icnt > 0) {
                        const void **ik = static_cast<const void **>(calloc((size_t)icnt, sizeof(void *)));
                        const void **iv = static_cast<const void **>(calloc((size_t)icnt, sizeof(void *)));
                        if (ik && iv) {
                            CFDictionaryGetKeysAndValues(incoming, ik, iv);
                            for (CFIndex j = 0; j < icnt; j++) {
                                if (ik[j] && iv[j]) {
                                    CFDictionarySetValue(merged, ik[j], iv[j]);
                                }
                            }
                        }
                        free(ik);
                        free(iv);
                    }
                    if (st->outputs[sidx].config) CFRelease(st->outputs[sidx].config);
                    st->outputs[sidx].config = merged;
                }
            } else if (strcmp(kbuf, "VideoOutputsEnabled") == 0 && vals[i] &&
                       CFGetTypeID(vals[i]) == CFBooleanGetTypeID()) {
                st->outputs[sidx].enabled = CFBooleanGetValue((CFBooleanRef)vals[i]);
                nt01_cam_log("OUT_CFG sensor=%u slot=%d en=%d handler=%d",
                             st->sensorIdx, sidx,
                             st->outputs[sidx].enabled ? 1 : 0,
                             st->outputs[sidx].handlerBlock ? 1 : 0);
            } else if (strcmp(kbuf, "VideoOutputHandlers") == 0 && vals[i] &&
                       CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
                CFTypeRef blk = CFDictionaryGetValue((CFDictionaryRef)vals[i], CFSTR("PixelBufferHandler"));
                if (st->outputs[sidx].handlerBlock) {
                    Block_release(st->outputs[sidx].handlerBlock);
                    st->outputs[sidx].handlerBlock = nullptr;
                }
                if (blk) {
                    st->outputs[sidx].handlerBlock = Block_copy(const_cast<void *>(blk));
                }
                nt01_cam_log("OUT_CFG sensor=%u slot=%d en=%d handler=%d",
                             st->sensorIdx, sidx,
                             st->outputs[sidx].enabled ? 1 : 0,
                             st->outputs[sidx].handlerBlock ? 1 : 0);
            }
        }
        pthread_mutex_unlock(&st->lock);
        free(keys);
        free(vals);
        return 0;
    }
    if (strcmp(kbuf, "VideoRecordingInProgress") == 0 && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        bool rec = CFBooleanGetValue((CFBooleanRef)val);
        g_video_rec_active.store(rec);
        nt01_cam_log("VIDEO_REC_STATE sensor=%u rec=%d", st->sensorIdx, rec ? 1 : 0);
        if (!rec) {
            nt01_schedule_video_finish_check();
        }
        return 0;
    }
    if (strcmp(kbuf, "StillImageCaptureNow") == 0) {
        pthread_mutex_lock(&st->lock);
        st->stillPending++;
        uint32_t pend = st->stillPending;
        pthread_mutex_unlock(&st->lock);
        nt01_cam_log("STILL_REQUESTED sensor=%u pending=%u val=%s",
                     st->sensorIdx, pend,
                     val ? [[(__bridge id)val description] UTF8String] : "nil");
        return 0;
    }
    // Accept standard camera control properties cleanly
    return 0;
}

static void copy_dict_attachment_to_sbuf(CVImageBufferRef pb, CMSampleBufferRef sbuf, CFStringRef key) {
    if (!key) return;
    CFTypeRef val = CVBufferCopyAttachment(pb, key, nullptr);
    if (!val) return;
    if (CFGetTypeID(val) == CFDictionaryGetTypeID()) {
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(
            kCFAllocatorDefault, 0, static_cast<CFDictionaryRef>(val));
        if (copy) {
            CMSetAttachment(sbuf, key, copy, kCMAttachmentMode_ShouldPropagate);
            CFRelease(copy);
        }
    } else {
        CMSetAttachment(sbuf, key, val, kCMAttachmentMode_ShouldPropagate);
    }
    CFRelease(val);
}

static OSStatus stream_add_attachments(void *obj, CMSampleBufferRef sbuf, CFDictionaryRef options) {
    (void)obj;
    (void)options;
    if (!sbuf) return 0;
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sbuf);
    if (!pb) return 0;
    copy_dict_attachment_to_sbuf(pb, sbuf, g_att_metadata_dict);
    copy_dict_attachment_to_sbuf(pb, sbuf, g_att_orig_pts);
    return 0;
}

static const Nt01CMBaseVTable kStreamBaseVTable = {
    1,
    sizeof(StreamStorage),
    nullptr,
    stream_invalidate,
    stream_finalize,
    stream_description,
    stream_copy_property,
    stream_set_property,
    nullptr,
    nullptr,
};

static const Nt01StreamDerivedVTable kStreamDerivedVTable = {
    2,
    start_stream_internal,
    stop_stream_internal,
    stream_add_attachments,
};

static const Nt01StreamObjectVTable kStreamVTable = {
    0,
    &kStreamBaseVTable,
    &kStreamDerivedVTable,
};

static void *create_stream(CFAllocatorRef alloc, uint32_t sensorIdx) {
    void *obj = nullptr;
    OSStatus stCode = fn_CMDerivedObjectCreate(alloc, &kStreamVTable, fn_FigCaptureStreamGetClassID(), &obj);
    if (stCode != 0 || !obj) {
        nt01_cam_log("STREAM_CREATE_FAIL sensor=%u st=%d", sensorIdx, (int)stCode);
        return nullptr;
    }
    StreamStorage *st = static_cast<StreamStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->lock, nullptr);
    st->sensorIdx = sensorIdx;
    st->profile = &kSensors[sensorIdx];
    st->minFps = 15.0;
    st->maxFps = kSensors[sensorIdx].maxFps;
    st->maxAllowedFps = kSensors[sensorIdx].maxFps;
    st->zoomFactor = 1.0;
    st->outputs[0].name = "PrimaryScaler";
    st->outputs[1].name = "SecondaryScaler";
    st->outputs[2].name = "StillImage";
    st->outputs[3].name = "StillImageRaw";

    const FormatSpec *specs = (sensorIdx == 0) ? kRearFormats : kFrontFormats;
    size_t nSpecs = (sensorIdx == 0)
                        ? (sizeof(kRearFormats) / sizeof(kRearFormats[0]))
                        : (sizeof(kFrontFormats) / sizeof(kFrontFormats[0]));
    CFMutableArrayRef fmts = CFArrayCreateMutable(
        kCFAllocatorDefault, static_cast<CFIndex>(nSpecs), &kCFTypeArrayCallBacks);
    for (size_t i = 0; i < nSpecs; i++) {
        CFDictionaryRef fd = build_format_dict_from_spec(st->profile, &specs[i]);
        if (fd) {
            CFArrayAppendValue(fmts, fd);
            CFRelease(fd);
        }
    }
    st->supportedFormats = fmts;

    st->supportedProps = build_supported_props_dict(
        kStreamPropSpecs, sizeof(kStreamPropSpecs) / sizeof(kStreamPropSpecs[0]));
    return obj;
}

// Device VTable methods
static void device_invalidate(void *obj) {
    nt01_cam_log("DEV_INV");
    DeviceStorage *d = static_cast<DeviceStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!d) return;
    for (int i = 0; i < 2; i++) {
        if (d->streamObjs[i]) stop_stream_internal(d->streamObjs[i]);
    }
}

static void device_finalize(void *obj) {
    nt01_cam_log("DEV_FIN");
    DeviceStorage *d = static_cast<DeviceStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!d) return;
    device_invalidate(obj);
    if (d->streams) CFRelease(d->streams);
    if (d->supportedProps) CFRelease(d->supportedProps);
}

static CFStringRef device_description(void *obj) {
    (void)obj;
    return static_cast<CFStringRef>(CFRetain(CFSTR("<Nt01CaptureDevice: SM8650 Dual Camera>")));
}

static OSStatus device_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    DeviceStorage *d = static_cast<DeviceStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!d || !key || !valOut) return -12780;
    void **out = static_cast<void **>(valOut);
    *out = nullptr;

    char kbuf[128] = {};
    CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);

    if (strcmp(kbuf, "StreamArray") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(CFRetain(d->streams));
        return 0;
    }
    if (strcmp(kbuf, "Clock") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(CFRetain(CMClockGetHostTimeClock()));
        return 0;
    }
    if (strcmp(kbuf, "SupportedPropertiesDictionary") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(CFRetain(d->supportedProps));
        return 0;
    }
    if (strcmp(kbuf, "SupportedSynchronizedStreamsGroups") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFArrayCreate(alloc, nullptr, 0, &kCFTypeArrayCallBacks)));
        return 0;
    }
    if (strcmp(kbuf, "ClientIsActive") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(CFRetain(d->clientActive ? kCFBooleanTrue : kCFBooleanFalse));
        return 0;
    }
    if (strcmp(kbuf, "MemoryPoolID") == 0) {
        log_prop_once("DEV_PROP", 0, kbuf, 0);
        *out = const_cast<void *>(reinterpret_cast<const void *>(
            CFNumberCreate(alloc, kCFNumberSInt32Type, &d->memoryPoolId)));
        return 0;
    }
    log_prop_once("DEV_PROP", 0, kbuf, -12783);
    nt01_cam_log("DEV_UNHANDLED_PROP key=%s", kbuf);
    return -12783;
}

static OSStatus device_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    DeviceStorage *d = static_cast<DeviceStorage *>(fn_CMBaseObjectGetDerivedStorage(obj));
    if (!d || !key) return -12780;
    char kbuf[128] = {};
    CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
    log_prop_once("DEV_SET", 0, kbuf, 0);
    if (strcmp(kbuf, "ClientIsActive") == 0 && val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
        d->clientActive = CFBooleanGetValue((CFBooleanRef)val);
    } else if (strcmp(kbuf, "MemoryPoolID") == 0 && val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &d->memoryPoolId);
    }
    return 0;
}

static OSStatus device_request_streams(void *dev, CFArrayRef streams, CFDictionaryRef options) {
    (void)dev;
    (void)options;
    CFIndex cnt = streams ? CFArrayGetCount(streams) : 0;
    nt01_cam_log("DEV_REQUEST_STREAMS count=%ld", (long)cnt);
    return 0;
}

static std::atomic<bool> g_mscsn_cfg_ok{false};
static std::atomic<bool> g_bwgraph_commit_ok{false};
static std::atomic<bool> g_logged_relinquish_bt{false};
static void log_backtrace_crash(const char *tag);

static OSStatus device_relinquish_streams(void *dev, CFArrayRef streams) {
    (void)dev;
    CFIndex cnt = streams ? CFArrayGetCount(streams) : 0;
    nt01_cam_log("DEV_RELINQUISH_STREAMS count=%ld", (long)cnt);
    if (g_bwgraph_commit_ok.load() && !g_logged_relinquish_bt.exchange(true)) {
        log_backtrace_crash("RELINQ_BT");
        void *bt[16] = {};
        int n = backtrace(bt, 16);
        if (n > 11 && bt[11]) {
            void *p11 = bt[11];
#if __has_feature(ptrauth_calls)
            p11 = ptrauth_strip(p11, ptrauth_key_return_address);
#endif
            Dl_info dli = {};
            if (dladdr(p11, &dli) && dli.dli_fbase) {
                // Dump selectors of CMCapture+0x1ae4f0 + 0x680..0x1200 and CMCapture+0x1af20c..+0x400
                const uint32_t *ins1 = reinterpret_cast<const uint32_t *>((uint8_t *)dli.dli_fbase + 0x1ae4f0 + 0x680);
                for (int i = 0, p = 0; i < 768 && p < 50; i++) {
                    uint32_t w = ins1[i];
                    if ((w & 0xfc000000u) == 0x94000000u) {
                        int32_t imm = (int32_t)(w << 6) >> 6;
                        uintptr_t tgt = (uintptr_t)&ins1[i] + ((int64_t)imm << 2);
                        const char *sel = decode_objc_stub_sel(tgt);
                        if (sel && sel[0] >= 0x20 && sel[0] < 0x7f) {
                            nt01_cam_log("START2_SEL[+%03x] %s", 0x680 + i * 4, sel);
                            p++;
                        }
                    } else if (w == 0xd65f03c0u || w == 0xd65f0fffu) {
                        nt01_cam_log("START2_END[+%03x]", 0x680 + i * 4);
                        break;
                    }
                }
                const uint32_t *ins2 = reinterpret_cast<const uint32_t *>((uint8_t *)dli.dli_fbase + 0x1af20c);
                for (int i = 0, p = 0; i < 384 && p < 40; i++) {
                    uint32_t w = ins2[i];
                    if ((w & 0xfc000000u) == 0x94000000u) {
                        int32_t imm = (int32_t)(w << 6) >> 6;
                        uintptr_t tgt = (uintptr_t)&ins2[i] + ((int64_t)imm << 2);
                        const char *sel = decode_objc_stub_sel(tgt);
                        if (sel && sel[0] >= 0x20 && sel[0] < 0x7f) {
                            nt01_cam_log("AF20C_SEL[+%03x] %s", i * 4, sel);
                            p++;
                        }
                    } else if (w == 0xd65f03c0u || w == 0xd65f0fffu) {
                        nt01_cam_log("AF20C_END[+%03x]", i * 4);
                        break;
                    }
                }
            }
        }
    }
    for (CFIndex i = 0; i < cnt; i++) {
        void *s = const_cast<void *>(CFArrayGetValueAtIndex(streams, i));
        stop_stream_internal(s);
    }
    return 0;
}

static const Nt01CMBaseVTable kDeviceBaseVTable = {
    1,
    sizeof(DeviceStorage),
    nullptr,
    device_invalidate,
    device_finalize,
    device_description,
    device_copy_property,
    device_set_property,
    nullptr,
    nullptr,
};

static const Nt01DeviceDerivedVTable kDeviceDerivedVTable = {
    3,
    nullptr,
    device_request_streams,
    device_relinquish_streams,
};

static const Nt01DeviceObjectVTable kDeviceVTable = {
    0,
    &kDeviceBaseVTable,
    &kDeviceDerivedVTable,
};

static OSStatus nt01_device_create(CFAllocatorRef alloc, CFDictionaryRef options, void **deviceOut) {
    (void)options;
    reset_prop_log();
    nt01_cam_log("DEV_CREATE_ENTER");
    if (!deviceOut) return -12780;
    *deviceOut = nullptr;

    pthread_mutex_lock(&g_io_lock);
    bool iok = ensure_iokit_open_locked(10000);
    pthread_mutex_unlock(&g_io_lock);
    if (!iok || !load_cmcapture_symbols()) {
        nt01_cam_log("DEV_CREATE_FAIL iok=%d", iok ? 1 : 0);
        return -12782;
    }

    void *dev = nullptr;
    OSStatus st = fn_CMDerivedObjectCreate(alloc, &kDeviceVTable, fn_FigCaptureDeviceGetClassID(), &dev);
    if (st != 0 || !dev) {
        nt01_cam_log("DEV_OBJ_FAIL st=%d", (int)st);
        return st ? st : -12780;
    }
    DeviceStorage *d = static_cast<DeviceStorage *>(fn_CMBaseObjectGetDerivedStorage(dev));
    memset(d, 0, sizeof(*d));
    d->streamObjs[0] = create_stream(alloc, 0);
    d->streamObjs[1] = create_stream(alloc, 1);
    if (!d->streamObjs[0] || !d->streamObjs[1]) {
        if (d->streamObjs[0]) CFRelease(d->streamObjs[0]);
        if (d->streamObjs[1]) CFRelease(d->streamObjs[1]);
        CFRelease(dev);
        return -12780;
    }
    CFTypeRef arr[2] = {d->streamObjs[0], d->streamObjs[1]};
    d->streams = CFArrayCreate(alloc, arr, 2, &kCFTypeArrayCallBacks);
    CFRelease(d->streamObjs[0]);
    CFRelease(d->streamObjs[1]);
    d->supportedProps = build_supported_props_dict(
        kDevicePropSpecs, sizeof(kDevicePropSpecs) / sizeof(kDevicePropSpecs[0]));
    *deviceOut = dev;
    nt01_cam_log("DEV_CREATE_OK rear=2104x1560 front=2592x1944");
    return 0;
}

// Swizzling BWFigCaptureDeviceVendor
static pthread_mutex_t g_vendor_lock = PTHREAD_MUTEX_INITIALIZER;
static id g_vendor_instance = nil;

static id create_vendor_instance(Class cls) {
    pthread_mutex_lock(&g_vendor_lock);
    if (!g_vendor_instance) {
        id inst = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
        SEL s3 = sel_registerName("initWithDefaultDeviceCreateFunction:cmioExtensionDeviceCreateFunction:cmioDiscoverySession:");
        SEL s2 = sel_registerName("initWithDefaultDeviceCreateFunction:");
        SEL s1 = sel_registerName("initWithDeviceCreateFunction:");
        const char *chosen = "none";
        if ([inst respondsToSelector:s3]) {
            g_vendor_instance = ((id (*)(id, SEL, void *, void *, id))objc_msgSend)(
                inst, s3, reinterpret_cast<void *>(&nt01_device_create), nullptr, nil);
            chosen = "initWithDefaultDeviceCreateFunction:cmioExtension...:cmioDiscoverySession:";
        } else if ([inst respondsToSelector:s2]) {
            g_vendor_instance = ((id (*)(id, SEL, void *))objc_msgSend)(
                inst, s2, reinterpret_cast<void *>(&nt01_device_create));
            chosen = "initWithDefaultDeviceCreateFunction:";
        } else if ([inst respondsToSelector:s1]) {
            g_vendor_instance = ((id (*)(id, SEL, void *))objc_msgSend)(
                inst, s1, reinterpret_cast<void *>(&nt01_device_create));
            chosen = "initWithDeviceCreateFunction:";
        }
        pthread_mutex_lock(&g_io_lock);
        ensure_iokit_open_locked(5000);
        pthread_mutex_unlock(&g_io_lock);
        nt01_cam_log("VENDOR_READY ok=%d sel=%s", g_vendor_instance ? 1 : 0, chosen);
    }
    id out = g_vendor_instance;
    pthread_mutex_unlock(&g_vendor_lock);
    return out;
}

static id hooked_shared_vendor(id self, SEL _cmd) {
    (void)_cmd;
    return create_vendor_instance((Class)self);
}

static id hooked_shared_vendor_with_fn(id self, SEL _cmd, void *fn) {
    (void)_cmd;
    (void)fn;
    return create_vendor_instance((Class)self);
}

static pthread_mutex_t g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_hooked = false;

static void register_hevc_encoder(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, []() {
        void *vcp = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_LAZY | RTLD_LOCAL);
        void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_GLOBAL);
        void *createFn = vcp ? dlsym(vcp, "HEVCVideoEncoder_CreateInstance") : nullptr;
        typedef OSStatus (*VTRegFn)(uint32_t codecType, CFDictionaryRef info, void *factoryFn);
        VTRegFn regFn = vt ? reinterpret_cast<VTRegFn>(dlsym(vt, "VTRegisterVideoEncoderWithInfo")) : nullptr;
        CFStringRef *kId = vt ? reinterpret_cast<CFStringRef *>(dlsym(vt, "kVTVideoEncoderList_EncoderID")) : nullptr;
        CFStringRef *kName = vt ? reinterpret_cast<CFStringRef *>(dlsym(vt, "kVTVideoEncoderList_EncoderName")) : nullptr;
        CFStringRef *kHw = vt ? reinterpret_cast<CFStringRef *>(dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated")) : nullptr;
        if (!createFn || !regFn || !kId || !kName || !kHw || !*kId || !*kName || !*kHw) {
            nt01_cam_log("HEVC_REG ok=0 vcp=%d vt=%d fn=%d reg=%d",
                         vcp ? 1 : 0, vt ? 1 : 0, createFn ? 1 : 0, regFn ? 1 : 0);
            return;
        }
        const void *keys[3] = {*kId, *kName, *kHw};
        const void *vals[3] = {
            CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"),
            CFSTR("HEVC (VCPHEVC, software)"),
            kCFBooleanFalse,
        };
        CFDictionaryRef info = CFDictionaryCreate(
            kCFAllocatorDefault, keys, vals, 3,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        OSStatus rc = info ? regFn('hvc1', info, createFn) : -1;
        if (info) CFRelease(info);
        nt01_cam_log("HEVC_REG ok=%d rc=%d", (rc == 0) ? 1 : 0, (int)rc);
    });
}

// CMCapture runtime hooks for Camera.app live preview & still photo capture + diagnostics
static IMP g_orig_still_qp = nullptr;
static IMP g_orig_audio_start = nullptr;
static IMP g_orig_node_emit = nullptr;
static IMP g_orig_backings_init = nullptr;
static IMP g_orig_copy_sources = nullptr;
static IMP g_orig_prewarm = nullptr;
static IMP g_orig_copy_dev = nullptr;
static IMP g_orig_copy_str = nullptr;
static IMP g_orig_dev_copy_str = nullptr;
static IMP g_orig_mscsn_cfg = nullptr;
static IMP g_orig_mscsn_req = nullptr;
static IMP g_orig_mscsn_gdc = nullptr;
static IMP g_orig_mscsn_prepare = nullptr;
static IMP g_orig_mscsn_start = nullptr;
static IMP g_orig_bwgraph_commit = nullptr;
static IMP g_orig_bwgraph_start = nullptr;
static IMP g_orig_bwgraph_add_node = nullptr;
static IMP g_orig_bwgraph_connect = nullptr;
static IMP g_orig_pipe_init = nullptr;
static IMP g_orig_sink_pipe_init = nullptr;
static IMP g_orig_prev_dealloc = nullptr;
static IMP g_orig_nserr_init = nullptr;
static IMP g_orig_nsobject_alloc = nullptr;
static IMP g_orig_sess_sinks = nullptr;
static std::atomic<bool> g_logged_sess_sinks{false};
static std::atomic<int> g_add_node_log_cnt{0};
static std::atomic<int> g_connect_fail_log_cnt{0};
static std::atomic<int> g_pipe_init_log_cnt{0};
static std::atomic<int> g_pipe_alloc_log_cnt{0};
static std::atomic<int> g_nserr_log_cnt{0};
static IMP g_orig_build_mscsn = nullptr;
static bool g_nb_fc_patched = false;
static bool g_logged_qp_clamp = false;
static bool g_logged_gnr_bypass = false;
static bool g_logged_null_sbuf = false;

static id hooked_backings_init(id self, SEL _cmd, id dicts, id commonSettings) {
    unsigned long n = ([dicts isKindOfClass:[NSArray class]]) ? (unsigned long)[(NSArray *)dicts count] : 0;
    nt01_cam_log("BACKINGS_INIT dicts=%lu common=%d", n, commonSettings ? 1 : 0);
    if ([dicts isKindOfClass:[NSArray class]]) {
        unsigned long idx = 0;
        for (id item in (NSArray *)dicts) {
            if (idx >= 8) break;
            if ([item isKindOfClass:[NSDictionary class]]) {
                NSDictionary *d = (NSDictionary *)item;
                id pos = [d objectForKey:@"Position"];
                id devID = [d objectForKey:@"CaptureDeviceID"];
                id st = [d objectForKey:@"SourceType"];
                id fmts = [d objectForKey:@"Formats"];
                unsigned long nfmts = [fmts isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)fmts count] : 0;
                const char *devS = [devID isKindOfClass:[NSString class]] ? [(NSString *)devID UTF8String] : "-";
                nt01_cam_log("BACKING[%lu] type=%d pos=%d dev=%s fmts=%lu",
                             idx,
                             [st isKindOfClass:[NSNumber class]] ? [st intValue] : -1,
                             [pos isKindOfClass:[NSNumber class]] ? [pos intValue] : -1,
                             devS ? devS : "-", nfmts);
            }
            idx++;
        }
    }
    NSMutableDictionary *cs = nil;
    id useCommon = commonSettings;
    if ([commonSettings isKindOfClass:[NSDictionary class]]) {
        cs = [(NSDictionary *)commonSettings mutableCopy];
        [cs setObject:@NO forKey:@"softISPSupported"];
        for (id k in [(NSDictionary *)commonSettings allKeys]) {
            if (![k isKindOfClass:[NSString class]]) continue;
            const char *ks = [(NSString *)k UTF8String];
            if (!ks) continue;
            if (strstr(ks, "Style") || strstr(ks, "style") || strstr(ks, "SDOF") ||
                strstr(ks, "Depth") || strstr(ks, "Portrait") || strstr(ks, "Fusion") ||
                strstr(ks, "Raw") || strstr(ks, "RAW") || strstr(ks, "SoftISP")) {
                nt01_cam_log("COMMON_KEY %s", ks);
                id val = [(NSDictionary *)commonSettings objectForKey:k];
                if ([val isKindOfClass:[NSNumber class]]) {
                    [cs setObject:@NO forKey:k];
                }
            }
        }
        useCommon = cs;
    }
    id ret = reinterpret_cast<id (*)(id, SEL, id, id)>(g_orig_backings_init)(self, _cmd, dicts, useCommon);
    if (cs) [cs release];
    return ret;
}

static id hooked_copy_sources(id self, SEL _cmd, int type, const audit_token_t *token, BOOL isBincompat) {
    id ret = reinterpret_cast<id (*)(id, SEL, int, const audit_token_t *, BOOL)>(g_orig_copy_sources)(
        self, _cmd, type, token, isBincompat);
    int pid = token ? static_cast<int>(token->val[5]) : -1;
    unsigned long cnt = ([ret isKindOfClass:[NSArray class]]) ? (unsigned long)[(NSArray *)ret count] : 0;
    nt01_cam_log("COPY_SOURCES type=%d pid=%d ret=%lu nil=%d", type, pid, cnt, ret ? 0 : 1);
    return ret;
}

static void hooked_prewarm(id self, SEL _cmd, int pid, id handler) {
    nt01_cam_log("VENDOR_PREWARM pid=%d", pid);
    reinterpret_cast<void (*)(id, SEL, int, id)>(g_orig_prewarm)(self, _cmd, pid, handler);
}

static id hooked_copy_dev(id self, SEL _cmd, id devID, int clientID, BOOL inform, int *errOut) {
    int err = 0;
    int *ep = errOut ? errOut : &err;
    id ret = reinterpret_cast<id (*)(id, SEL, id, int, BOOL, int *)>(g_orig_copy_dev)(
        self, _cmd, devID, clientID, inform, ep);
    const char *idS = [devID isKindOfClass:[NSString class]] ? [(NSString *)devID UTF8String] : "-";
    nt01_cam_log("VENDOR_COPY_DEV id=%s client=%d ok=%d err=%d", idS ? idS : "-", clientID, ret ? 1 : 0, *ep);
    return ret;
}

static id hooked_copy_streams(id self, SEL _cmd, id dev, id positions, id deviceTypes, int priority, BOOL allowsLoss, int *errOut) {
    int err = 0;
    int *ep = errOut ? errOut : &err;
    id ret = reinterpret_cast<id (*)(id, SEL, id, id, id, int, BOOL, int *)>(g_orig_copy_str)(
        self, _cmd, dev, positions, deviceTypes, priority, allowsLoss, ep);
    unsigned long nPos = [positions isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)positions count] : 0;
    unsigned long nTypes = [deviceTypes isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)deviceTypes count] : 0;
    unsigned long nRet = [ret isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)ret count] : 0;
    int p0 = (nPos > 0 && [[positions objectAtIndex:0] respondsToSelector:@selector(intValue)]) ? [[positions objectAtIndex:0] intValue] : -1;
    int t0 = (nTypes > 0 && [[deviceTypes objectAtIndex:0] respondsToSelector:@selector(intValue)]) ? [[deviceTypes objectAtIndex:0] intValue] : -1;
    nt01_cam_log("VENDOR_COPY_STR dev=%d pos=%lu(%d) types=%lu(%d) pri=%d ret=%lu err=%d",
                 dev ? 1 : 0, nPos, p0, nTypes, t0, priority, nRet, *ep);
    return ret;
}

static id hooked_dev_copy_streams(id self, SEL _cmd, id portTypes, int *errOut) {
    int err = 0;
    int *ep = errOut ? errOut : &err;
    id ret = reinterpret_cast<id (*)(id, SEL, id, int *)>(g_orig_dev_copy_str)(self, _cmd, portTypes, ep);
    unsigned long nReq = [portTypes isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)portTypes count] : 0;
    unsigned long nRet = [ret isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)ret count] : 0;
    const char *pt0 = (nReq > 0 && [[portTypes objectAtIndex:0] isKindOfClass:[NSString class]])
                          ? [(NSString *)[portTypes objectAtIndex:0] UTF8String]
                          : "-";
    nt01_cam_log("DEV_COPY_STR req=%lu(%s) ret=%lu err=%d", nReq, pt0 ? pt0 : "-", nRet, *ep);
    return ret;
}

static int hooked_mscsn_req(id self, SEL _cmd) {
    int rc = reinterpret_cast<int (*)(id, SEL)>(g_orig_mscsn_req)(self, _cmd);
    nt01_cam_log("MSCSN_REQ rc=%d", rc);
    return rc;
}

static int hooked_mscsn_gdc(id self, SEL _cmd) {
    int rc = reinterpret_cast<int (*)(id, SEL)>(g_orig_mscsn_gdc)(self, _cmd);
    nt01_cam_log("MSCSN_GDC rc=%d", rc);
    return rc;
}

static int get_cfg_bool(id obj, const char *selName) {
    if (!obj) return -1;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return -1;
    return reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(obj, s) ? 1 : 0;
}

static unsigned int get_cfg_u32(id obj, const char *selName) {
    if (!obj) return 0;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return 0;
    return reinterpret_cast<unsigned int (*)(id, SEL)>(objc_msgSend)(obj, s);
}

static const char *get_ivar_cstr(id obj, const char *name) {
    if (!obj) return "-";
    Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
    if (!iv) return "?";
    id v = object_getIvar(obj, iv);
    if ([v isKindOfClass:[NSString class]]) {
        const char *s = [(NSString *)v UTF8String];
        return s ? s : "-";
    }
    return v ? "obj" : "nil";
}

static BOOL hooked_return_no(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return NO;
}

static int hooked_mscsn_cfg(id self, SEL _cmd, id cfg) {
    int origSraw = get_cfg_bool(cfg, "sensorRawStillImageOutputEnabled");
    nt01_cam_log("MSCSN_CFG_IN fmt=%u prev=%d vid=%d fwStill=%d raw=%d sraw=%d(orig=%d) soft=%d lsm=%d kpt=%d sem=%d gdc=%d/%d/%d",
                 get_cfg_u32(cfg, "formatIndex"),
                 get_cfg_bool(cfg, "previewOutputEnabled"),
                 get_cfg_bool(cfg, "videoCaptureOutputEnabled"),
                 get_cfg_bool(cfg, "usesFirmwareStillImageOutput"),
                 get_cfg_bool(cfg, "sensorRawOutputEnabled"),
                 get_cfg_bool(cfg, "sensorRawStillImageOutputEnabled"),
                 origSraw,
                 get_cfg_bool(cfg, "configureForSoftISPSupport"),
                 get_cfg_bool(cfg, "lightSourceMaskOutputEnabled"),
                 get_cfg_bool(cfg, "keypointDescriptorDataOutputEnabled"),
                 get_cfg_bool(cfg, "semanticMasksOutputEnabled"),
                 get_cfg_bool(cfg, "geometricDistortionCorrectionOnPreviewOutputEnabled"),
                 get_cfg_bool(cfg, "geometricDistortionCorrectionOnVideoCaptureOutputEnabled"),
                 get_cfg_bool(cfg, "geometricDistortionCorrectionOnStillImageOutputEnabled"));
    int rc = reinterpret_cast<int (*)(id, SEL, id)>(g_orig_mscsn_cfg)(self, _cmd, cfg);
    nt01_cam_log("MSCSN_CFG rc=%d", rc);
    if (rc == 0) {
        g_mscsn_cfg_ok.store(true);
        g_mscsn_node.store((__bridge void *)self);
        static std::atomic<bool> loggedOuts{false};
        if (!loggedOuts.exchange(true)) {
            auto hasOut = [&](const char *sel) -> int {
                SEL s = sel_registerName(sel);
                if (![self respondsToSelector:s]) return -1;
                return reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, s) ? 1 : 0;
            };
            nt01_cam_log("MSCSN_OUTS prev=%d vid=%d still=%d sraw=%d det=%d",
                         hasOut("previewOutput"), hasOut("videoCaptureOutput"),
                         hasOut("stillImageOutput"), hasOut("stillImageSensorRawOutput"),
                         hasOut("detectedObjectsOutput"));
        }
    } else {
        nt01_cam_log("MSCSN_CFG_IDS prev=%s vid=%s still=%s sraw=%s raw=%s",
                     get_ivar_cstr(self, "_previewStreamOutputID"),
                     get_ivar_cstr(self, "_videoCaptureStreamOutputID"),
                     get_ivar_cstr(self, "_stillImageStreamOutputID"),
                     get_ivar_cstr(self, "_stillImageSensorRawStreamOutputID"),
                     get_ivar_cstr(self, "_sensorRawStreamOutputID"));
    }
    return rc;
}

static int hooked_skip_prewarm_sdof(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    nt01_cam_log("SKIP_PREWARM sdof");
    return 0;
}

static int hooked_skip_prewarm_v1(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    nt01_cam_log("SKIP_PREWARM v1");
    return 0;
}

static int hooked_skip_prewarm_portrait(id self, SEL _cmd, unsigned int ver, id semanticFilters) {
    (void)self;
    (void)_cmd;
    (void)semanticFilters;
    nt01_cam_log("SKIP_PREWARM portrait ver=%u", ver);
    return 0;
}

static void hooked_mscsn_prepare(id self, SEL _cmd) {
    nt01_cam_log("MSCSN_PREPARE enter");
    reinterpret_cast<void (*)(id, SEL)>(g_orig_mscsn_prepare)(self, _cmd);
    nt01_cam_log("MSCSN_PREPARE done");
}

static BOOL hooked_mscsn_start(id self, SEL _cmd, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(g_orig_mscsn_start)(self, _cmd, ep);
    nt01_cam_log("MSCSN_START ok=%d err=%ld", ok ? 1 : 0, *ep ? (long)[*ep code] : 0L);
    return ok;
}

static IMP g_orig_conn_resolve = nullptr;
static IMP g_orig_fmt_resolve = nullptr;
static IMP g_orig_fmt_resolve2 = nullptr;

static void strip_lossy_formats_in_reqs(id reqs) {
    if (![reqs isKindOfClass:[NSArray class]]) return;
    SEL getSel = sel_registerName("supportedPixelFormats");
    SEL setSel = sel_registerName("setSupportedPixelFormats:");
    for (id r in (NSArray *)reqs) {
        if (![r respondsToSelector:getSel] || ![r respondsToSelector:setSel]) continue;
        id fmts = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(r, getSel);
        if (![fmts isKindOfClass:[NSArray class]] || [(NSArray *)fmts count] <= 1) continue;
        NSMutableArray *clean = [NSMutableArray array];
        bool stripped = false;
        for (id f in (NSArray *)fmts) {
            if ([f isKindOfClass:[NSNumber class]]) {
                uint32_t v = [(NSNumber *)f unsignedIntValue];
                uint8_t b0 = (uint8_t)(v >> 24);
                if (b0 == '-' || b0 == '&') {
                    stripped = true;
                    continue;
                }
            }
            [clean addObject:f];
        }
        if (stripped && [clean count] > 0) {
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(r, setSel, clean);
            static std::atomic<int> scnt{0};
            if (scnt.fetch_add(1) < 5) {
                nt01_cam_log("FMT_STRIP_LOSSY kept=%lu", (unsigned long)[clean count]);
            }
        }
    }
}

static id hooked_fmt_resolve(id self, SEL _cmd, id reqs) {
    strip_lossy_formats_in_reqs(reqs);
    id ret = reinterpret_cast<id (*)(id, SEL, id)>(g_orig_fmt_resolve)(self, _cmd, reqs);
    if (!ret && [reqs isKindOfClass:[NSArray class]]) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 3) {
            NSArray *arr = (NSArray *)reqs;
            nt01_cam_log("FMT_RESOLVE_NIL count=%lu", (unsigned long)[arr count]);
            unsigned long i = 0;
            for (id r in arr) {
                nt01_cam_log("FMT_REQ[%lu] %s", i++, r ? [[r description] UTF8String] : "nil");
            }
        }
    }
    return ret;
}

static id hooked_fmt_resolve2(id self, SEL _cmd, id reqs, BOOL printErr) {
    strip_lossy_formats_in_reqs(reqs);
    id ret = reinterpret_cast<id (*)(id, SEL, id, BOOL)>(g_orig_fmt_resolve2)(self, _cmd, reqs, printErr);
    if (!ret && [reqs isKindOfClass:[NSArray class]]) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 3) {
            NSArray *arr = (NSArray *)reqs;
            nt01_cam_log("FMT_RESOLVE2_NIL count=%lu", (unsigned long)[arr count]);
            unsigned long i = 0;
            for (id r in arr) {
                nt01_cam_log("FMT_REQ2[%lu] %s", i++, r ? [[r description] UTF8String] : "nil");
            }
        }
    }
    return ret;
}

static BOOL hooked_conn_resolve(id self, SEL _cmd) {
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL)>(g_orig_conn_resolve)(self, _cmd);
    if (!ok) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 3) {
            id out = [self respondsToSelector:@selector(output)] ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(output)) : nil;
            id in = [self respondsToSelector:@selector(input)] ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(input)) : nil;
            id on = (out && [out respondsToSelector:@selector(node)]) ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, @selector(node)) : nil;
            id inn = (in && [in respondsToSelector:@selector(node)]) ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(in, @selector(node)) : nil;
            nt01_cam_log("CONN_FMT_FAIL %s -> %s",
                         on ? class_getName(object_getClass(on)) : "nil",
                         inn ? class_getName(object_getClass(inn)) : "nil");
        }
    }
    return ok;
}

static id hooked_nserr_init(id self, SEL _cmd, id domain, long code, id userInfo) {
    id ret = reinterpret_cast<id (*)(id, SEL, id, long, id)>(g_orig_nserr_init)(self, _cmd, domain, code, userInfo);
    if (g_mscsn_cfg_ok.load()) {
        const char *ds = [domain isKindOfClass:[NSString class]] ? [(NSString *)domain UTF8String] : "-";
        if (ds && strncmp(ds, "com.metal2adreno", 16) != 0) {
            int n = g_nserr_log_cnt.fetch_add(1);
            if (n < 15) {
                nt01_cam_log("NSERR[%d] dom=%s code=%ld info=%s", n, ds, code,
                             userInfo ? [[userInfo description] UTF8String] : "nil");
            }
            if (code == 561145203L) {
                static std::atomic<bool> loggedRes{false};
                if (!loggedRes.exchange(true)) {
                    log_backtrace_crash("RES_ERR_BT");
                }
            }
        }
    }
    return ret;
}

static void hooked_prev_dealloc(id self, SEL _cmd) {
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load()) {
        int n = g_pipe_alloc_log_cnt.fetch_add(1);
        if (n < 20) {
            nt01_cam_log("PREV_DEALLOC[%d]", n);
        }
    }
    if (g_orig_prev_dealloc) {
        reinterpret_cast<void (*)(id, SEL)>(g_orig_prev_dealloc)(self, _cmd);
    }
}

static IMP g_orig_sess_srcs = nullptr;
static id hooked_sess_srcs(id self, SEL _cmd) {
    id ret = reinterpret_cast<id (*)(id, SEL)>(g_orig_sess_srcs)(self, _cmd);
    if (g_bwgraph_commit_ok.load()) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 3) {
            nt01_cam_log("POST_COMMIT_SRCS count=%lu",
                         [ret respondsToSelector:@selector(count)] ? (unsigned long)[ret count] : 0UL);
        }
    }
    return ret;
}

static id hooked_sess_sinks(id self, SEL _cmd) {
    id ret = reinterpret_cast<id (*)(id, SEL)>(g_orig_sess_sinks)(self, _cmd);
    if (g_mscsn_cfg_ok.load() && !g_logged_sess_sinks.exchange(true) && [ret isKindOfClass:[NSArray class]]) {
        NSArray *arr = (NSArray *)ret;
        nt01_cam_log("SESS_SINKS count=%lu", (unsigned long)[arr count]);
        unsigned long i = 0;
        for (id item in arr) {
            if (i >= 10) break;
            const char *cls = item ? class_getName(object_getClass(item)) : "nil";
            id sidObj = [item respondsToSelector:@selector(sinkID)]
                            ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(item, @selector(sinkID))
                            : nil;
            const char *sid = [sidObj isKindOfClass:[NSString class]] ? [(NSString *)sidObj UTF8String] : "-";
            nt01_cam_log("SESS_SINK[%lu] cls=%s sid=%s", i, cls ? cls : "?", sid ? sid : "-");
            i++;
        }
    }
    return ret;
}

static std::atomic<bool> g_dumped_pe_code{false};
static IMP g_orig_pe_cfg_dealloc = nullptr;
static IMP g_orig_pe_set_sfhr = nullptr;

static const char *decode_objc_stub_sel(uintptr_t tgt) {
    const uint32_t *st = reinterpret_cast<const uint32_t *>(tgt);
    uint32_t w0 = st[0], w1 = st[1];
    if ((w0 & 0x9f00001fu) == 0x90000001u) {
        int64_t immlo = (w0 >> 29) & 3;
        int64_t immhi = (int32_t)(w0 << 8) >> 13;
        int64_t imm = (immhi << 2) | immlo;
        uintptr_t page = (tgt & ~0xfffULL) + (uintptr_t)(imm << 12);
        if ((w1 & 0xffc003ffu) == 0x91000021u) {
            uint32_t imm12 = (w1 >> 10) & 0xfffu;
            return reinterpret_cast<const char *>(page + imm12);
        }
        if ((w1 & 0xffc003ffu) == 0xf9400021u) {
            uint32_t imm12 = (w1 >> 10) & 0xfffu;
            return *reinterpret_cast<const char *const *>(page + imm12 * 8);
        }
    }
    return nullptr;
}

static IMP g_orig_dev_raw_fmt = nullptr;

static uint32_t hooked_dev_raw_fmt(id self, SEL _cmd) {
    uint32_t fmt = 0;
    if (g_orig_dev_raw_fmt) {
        fmt = reinterpret_cast<uint32_t (*)(id, SEL)>(g_orig_dev_raw_fmt)(self, _cmd);
    }
    if (fmt == 0) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 3) {
            nt01_cam_log("DEV_RAW_FMT orig=0 -> 0x62786338 ('bxc8')");
        }
        return 0x62786338u; // 'bxc8'
    }
    return fmt;
}

static void hooked_pe_set_sfhr(id self, SEL _cmd, uint32_t mode) {
    if (g_orig_pe_set_sfhr) {
        reinterpret_cast<void (*)(id, SEL, uint32_t)>(g_orig_pe_set_sfhr)(self, _cmd, mode);
    }
}

static IMP g_orig_pe_set_caminfo = nullptr;
static IMP g_orig_pe_set_secsign = nullptr;
static IMP g_orig_pe_set_optuhr = nullptr;
static IMP g_orig_pe_set_softisp = nullptr;
static IMP g_orig_caminfo_lsc = nullptr;

static void hooked_pe_set_softisp(id self, SEL _cmd, BOOL val) {
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 3) {
        nt01_cam_log("PE_SET_SOFTISP orig=%d -> 0", val ? 1 : 0);
    }
    if (g_orig_pe_set_softisp) {
        reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_pe_set_softisp)(self, _cmd, NO);
    }
}

static id hooked_caminfo_lsc(id self, SEL _cmd, BOOL lsc, BOOL raw) {
    id ret = reinterpret_cast<id (*)(id, SEL, BOOL, BOOL)>(g_orig_caminfo_lsc)(self, _cmd, lsc, raw);
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 5) {
        nt01_cam_log("PE_CAMINFO_LSC cls=%s lsc=%d raw=%d ret=%p cnt=%lu",
                     class_getName(object_getClass(self)), lsc ? 1 : 0, raw ? 1 : 0,
                     (__bridge void *)ret,
                     [ret respondsToSelector:@selector(count)] ? (unsigned long)[ret count] : 0UL);
    }
    return ret;
}

static void hooked_pe_set_caminfo(id self, SEL _cmd, id val) {
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 3) {
        nt01_cam_log("PE_SET_CAMINFO val=%p count=%lu", (__bridge void *)val,
                     [val respondsToSelector:@selector(count)] ? (unsigned long)[val count] : 0UL);
    }
    if (g_orig_pe_set_caminfo) {
        reinterpret_cast<void (*)(id, SEL, id)>(g_orig_pe_set_caminfo)(self, _cmd, val);
    }
}

static void hooked_pe_set_optuhr(id self, SEL _cmd, BOOL val) {
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 3) {
        nt01_cam_log("PE_SET_OPTUHR val=%d", val ? 1 : 0);
    }
    if (g_orig_pe_set_optuhr) {
        reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_pe_set_optuhr)(self, _cmd, val);
    }
}

static void hooked_pe_set_secsign(id self, SEL _cmd, BOOL val) {
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 3) {
        nt01_cam_log("PE_SET_SECSIGN val=%d", val ? 1 : 0);
    }
    if (g_orig_pe_set_secsign) {
        reinterpret_cast<void (*)(id, SEL, BOOL)>(g_orig_pe_set_secsign)(self, _cmd, val);
    }
}

static void hooked_pe_cfg_dealloc(id self, SEL _cmd) {
    static std::atomic<bool> logged{false};
    if (g_trace_pe.load() && !logged.exchange(true)) {
        g_trace_pe.store(false);
        Class cls = object_getClass(self);
        unsigned int n = 0;
        Ivar *ivars = class_copyIvarList(cls, &n);
        nt01_cam_log("PE_CFG_DEALLOC ivars=%u", n);
        bool afterSfhr = false;
        for (unsigned int i = 0; i < n && ivars; i++) {
            const char *name = ivar_getName(ivars[i]);
            if (name && strcmp(name, "_sfhrMode") == 0) {
                afterSfhr = true;
                continue;
            }
            if (afterSfhr) {
                nt01_cam_log("PE_NEXT_IVAR[%u] %s", i, name ? name : "?");
            }
        }
        if (ivars) free(ivars);
    }
    if (g_orig_pe_cfg_dealloc) {
        reinterpret_cast<void (*)(id, SEL)>(g_orig_pe_cfg_dealloc)(self, _cmd);
    }
}

static id hooked_sink_alloc(id self, SEL _cmd, struct _NSZone *zone) {
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load() && !g_logged_relinquish_bt.load()) {
        int n = g_pipe_alloc_log_cnt.fetch_add(1);
        const char *cls = class_getName((Class)self);
        if (n < 30) {
            nt01_cam_log("PIPE_ALLOC[%d] cls=%s", n, cls ? cls : "?");
        }
        if (cls && strcmp(cls, "FigCapturePhotonicEngineSinkPipelineConfiguration") == 0) {
            g_trace_pe.store(true);
        }
    }
    return reinterpret_cast<id (*)(id, SEL, struct _NSZone *)>(g_orig_nsobject_alloc)(self, _cmd, zone);
}

static id hooked_pipe_init(id self, SEL _cmd, id graph, id name) {
    id ret = reinterpret_cast<id (*)(id, SEL, id, id)>(g_orig_pipe_init)(self, _cmd, graph, name);
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load()) {
        int n = g_pipe_init_log_cnt.fetch_add(1);
        if (n < 25) {
            const char *cls = self ? class_getName(object_getClass(self)) : "nil";
            const char *ns = [name isKindOfClass:[NSString class]] ? [(NSString *)name UTF8String] : "-";
            nt01_cam_log("PIPE_INIT[%d] cls=%s name=%s ok=%d", n, cls ? cls : "?", ns ? ns : "-", ret ? 1 : 0);
        }
    }
    return ret;
}

static id hooked_sink_pipe_init(id self, SEL _cmd, id graph, id name, id sinkID) {
    id ret = reinterpret_cast<id (*)(id, SEL, id, id, id)>(g_orig_sink_pipe_init)(self, _cmd, graph, name, sinkID);
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load()) {
        int n = g_pipe_init_log_cnt.fetch_add(1);
        if (n < 25) {
            const char *cls = self ? class_getName(object_getClass(self)) : "nil";
            const char *ns = [name isKindOfClass:[NSString class]] ? [(NSString *)name UTF8String] : "-";
            const char *sid = [sinkID isKindOfClass:[NSString class]] ? [(NSString *)sinkID UTF8String] : "-";
            nt01_cam_log("SINK_PIPE[%d] cls=%s name=%s sid=%s ok=%d", n, cls ? cls : "?", ns ? ns : "-", sid ? sid : "-", ret ? 1 : 0);
        }
    }
    return ret;
}

static BOOL hooked_bwgraph_add_node(id self, SEL _cmd, id node, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL, id, NSError **)>(g_orig_bwgraph_add_node)(
        self, _cmd, node, ep);
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load()) {
        int n = g_add_node_log_cnt.fetch_add(1);
        if (n < 30 || !ok) {
            const char *cls = node ? class_getName(object_getClass(node)) : "nil";
            nt01_cam_log("BWGRAPH_ADD[%d] cls=%s ok=%d err=%ld",
                         n, cls ? cls : "?", ok ? 1 : 0, *ep ? (long)[*ep code] : 0L);
        }
    }
    return ok;
}

static BOOL hooked_bwgraph_connect(id self, SEL _cmd, id out, id in, id stage) {
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL, id, id, id)>(g_orig_bwgraph_connect)(
        self, _cmd, out, in, stage);
    if (g_mscsn_cfg_ok.load() && !g_bwgraph_commit_ok.load() && !g_logged_relinquish_bt.load()) {
        int n = g_connect_fail_log_cnt.fetch_add(1);
        if (n < 25 || !ok) {
            id on = [out respondsToSelector:@selector(node)] ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, @selector(node)) : nil;
            id inn = [in respondsToSelector:@selector(node)] ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(in, @selector(node)) : nil;
            const char *oc = on ? class_getName(object_getClass(on)) : "nil";
            const char *ic = inn ? class_getName(object_getClass(inn)) : "nil";
            nt01_cam_log("BWGRAPH_CONN[%d] %s -> %s ok=%d", n, oc ? oc : "?", ic ? ic : "?", ok ? 1 : 0);
        }
    }
    return ok;
}

static BOOL hooked_bwgraph_commit(id self, SEL _cmd, int64_t cfgId, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL, int64_t, NSError **)>(g_orig_bwgraph_commit)(
        self, _cmd, cfgId, ep);
    if (ok) {
        g_bwgraph_commit_ok.store(true);
        if (!g_dumped_pe_code.exchange(true)) {
            void *ra = __builtin_return_address(0);
#if __has_feature(ptrauth_calls)
            ra = ptrauth_strip(ra, ptrauth_key_return_address);
#endif
            const uint32_t *ins = reinterpret_cast<const uint32_t *>(ra);
            for (int i = 0; i < 64; i += 8) {
                nt01_cam_log("COMMIT_CODE[%03x] %08x %08x %08x %08x %08x %08x %08x %08x",
                             i * 4, ins[i], ins[i+1], ins[i+2], ins[i+3],
                             ins[i+4], ins[i+5], ins[i+6], ins[i+7]);
            }
        }
    }
    nt01_cam_log("BWGRAPH_COMMIT id=%lld ok=%d err=%ld", (long long)cfgId, ok ? 1 : 0,
                 *ep ? (long)[*ep code] : 0L);
    return ok;
}

static BOOL hooked_bwgraph_start(id self, SEL _cmd, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(g_orig_bwgraph_start)(self, _cmd, ep);
    nt01_cam_log("BWGRAPH_START ok=%d err=%ld", ok ? 1 : 0, *ep ? (long)[*ep code] : 0L);
    return ok;
}

static int hooked_build_mscsn(id self, SEL _cmd, id cfg, id graph, id delegate, BOOL fastSwitch, id rtsc, id sched) {
    int rc = reinterpret_cast<int (*)(id, SEL, id, id, id, BOOL, id, id)>(g_orig_build_mscsn)(
        self, _cmd, cfg, graph, delegate, fastSwitch, rtsc, sched);
    nt01_cam_log("BUILD_MSCSN rc=%d", rc);
    return rc;
}

static BOOL hooked_nb_fc_required(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return NO;
}

static void hook_method_checked(Class c, const char *selName, IMP hook, IMP *origOut) {
    if (!c) return;
    Method m = class_getInstanceMethod(c, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, hook);
}

static void hook_class_method_checked(Class c, const char *selName, IMP hook, IMP *origOut) {
    if (!c) return;
    Method m = class_getClassMethod(c, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, hook);
}

static int hooked_vis_zero(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 0;
}

static int hooked_still_qp(id self, SEL _cmd) {
    int qp = 1;
    if (g_orig_still_qp) {
        qp = reinterpret_cast<int (*)(id, SEL)>(g_orig_still_qp)(self, _cmd);
    }
    if (qp >= 2) {
        if (!g_logged_qp_clamp) {
            g_logged_qp_clamp = true;
            nt01_cam_log("STILL_QP_CLAMP orig=%d -> 1", qp);
        }
        return 1;
    }
    return qp;
}

static void hooked_gnr_render(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    if (!g_logged_gnr_bypass) {
        g_logged_gnr_bypass = true;
        nt01_cam_log("GNR_BYPASS");
    }
    id out = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"));
    if (out) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}

static IMP g_orig_audio_stop = nullptr;
static std::atomic<uint32_t> g_audio_sil_gen{0};

struct AudioSilCtx {
    void *outputObj; // CFRetained BWNodeOutput
    AudioStreamBasicDescription asbd;
    uint32_t gen;
};

static void *audio_silence_thread(void *arg) {
    AudioSilCtx *ctx = static_cast<AudioSilCtx *>(arg);
    id out = (__bridge id)ctx->outputObj;
    uint32_t myGen = ctx->gen;
    AudioStreamBasicDescription asbd = ctx->asbd;
    if (asbd.mSampleRate <= 0.0) {
        asbd.mSampleRate = 48000.0;
        asbd.mFormatID = kAudioFormatLinearPCM;
        asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        asbd.mChannelsPerFrame = 1;
        asbd.mBitsPerChannel = 16;
        asbd.mBytesPerFrame = 2;
        asbd.mFramesPerPacket = 1;
        asbd.mBytesPerPacket = 2;
    }
    CMAudioFormatDescriptionRef afd = nullptr;
    OSStatus fdrc = CMAudioFormatDescriptionCreate(
        kCFAllocatorDefault, &asbd, 0, nullptr, 0, nullptr, nullptr, &afd);
    uint32_t framesPerBuf = 1024;
    size_t byteLen = (size_t)framesPerBuf * (asbd.mBytesPerFrame ? asbd.mBytesPerFrame : 2);
    uint64_t emitted = 0;
    nt01_cam_log("AUDIO_SIL_START gen=%u sr=%.0f ch=%u bpf=%u fdrc=%d",
                 myGen, asbd.mSampleRate, (unsigned)asbd.mChannelsPerFrame, (unsigned)asbd.mBytesPerFrame, (int)fdrc);
    if (fdrc == 0 && afd && out) {
        while (g_audio_sil_gen.load() == myGen) {
            void *pcm = calloc(1, byteLen);
            if (!pcm) break;
            CMBlockBufferRef bb = nullptr;
            if (CMBlockBufferCreateWithMemoryBlock(
                    kCFAllocatorDefault, pcm, byteLen, kCFAllocatorMalloc,
                    nullptr, 0, byteLen, 0, &bb) == 0 && bb) {
                CMTime hostPts = CMClockGetTime(CMClockGetHostTimeClock());
                CMSampleBufferRef sb = nullptr;
                OSStatus sbrc = CMAudioSampleBufferCreateReadyWithPacketDescriptions(
                    kCFAllocatorDefault, bb, afd, (CMItemCount)framesPerBuf, hostPts, nullptr, &sb);
                CFRelease(bb);
                if (sbrc == 0 && sb) {
                    @autoreleasepool {
                        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                            out, sel_registerName("emitSampleBuffer:"), (__bridge id)sb);
                    }
                    CFRelease(sb);
                    emitted++;
                    if (emitted == 1 || (emitted % 250) == 0) {
                        nt01_cam_log("AUDIO_SIL_EMIT gen=%u cnt=%llu", myGen, (unsigned long long)emitted);
                    }
                }
            } else {
                free(pcm);
            }
            usleep(20000);
        }
    }
    if (afd) CFRelease(afd);
    if (ctx->outputObj) CFRelease(ctx->outputObj);
    free(ctx);
    nt01_cam_log("AUDIO_SIL_STOP gen=%u emitted=%llu", myGen, (unsigned long long)emitted);
    return nullptr;
}

static BOOL hooked_audio_start(id self, SEL _cmd, NSError **errPtr) {
    BOOL ok = YES;
    if (g_orig_audio_start) {
        ok = reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(g_orig_audio_start)(self, _cmd, errPtr);
    }
    if (!ok) {
        long code = (errPtr && *errPtr) ? (long)[*errPtr code] : 0L;
        if (errPtr) *errPtr = nil;
        nt01_cam_log("AUDIO_SRC_BYPASS code=%ld", code);
        id out = [self respondsToSelector:sel_registerName("output")]
                     ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
                     : nil;
        if (out) {
            uint32_t gen = g_audio_sil_gen.fetch_add(1) + 1;
            AudioSilCtx *ctx = static_cast<AudioSilCtx *>(calloc(1, sizeof(AudioSilCtx)));
            ctx->outputObj = const_cast<void *>(CFRetain((__bridge CFTypeRef)out));
            ctx->gen = gen;
            id fmt = [out respondsToSelector:sel_registerName("format")]
                         ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("format"))
                         : nil;
            if (fmt && [fmt respondsToSelector:sel_registerName("audioStreamBasicDescription")]) {
                const AudioStreamBasicDescription *p =
                    reinterpret_cast<const AudioStreamBasicDescription *(*)(id, SEL)>(objc_msgSend)(
                        fmt, sel_registerName("audioStreamBasicDescription"));
                if (p) ctx->asbd = *p;
            }
            pthread_t thr;
            if (pthread_create(&thr, nullptr, audio_silence_thread, ctx) == 0) {
                pthread_detach(thr);
            } else {
                CFRelease(ctx->outputObj);
                free(ctx);
            }
        }
        return YES;
    }
    return ok;
}

static BOOL hooked_audio_stop(id self, SEL _cmd, NSError **errPtr) {
    g_audio_sil_gen.fetch_add(1);
    if (g_orig_audio_stop) {
        return reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(g_orig_audio_stop)(self, _cmd, errPtr);
    }
    return YES;
}

static void scale_or_rotate_nv12(CVPixelBufferRef srcPb, CVPixelBufferRef dstPb) {
    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
    if (CVPixelBufferLockBaseAddress(dstPb, 0) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
        return;
    }
    uint32_t sw = (uint32_t)CVPixelBufferGetWidth(srcPb);
    uint32_t sh = (uint32_t)CVPixelBufferGetHeight(srcPb);
    uint32_t dw = (uint32_t)CVPixelBufferGetWidth(dstPb);
    uint32_t dh = (uint32_t)CVPixelBufferGetHeight(dstPb);
    const uint8_t *sy = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
    const uint8_t *suv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
    uint32_t syS = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
    uint32_t suvS = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
    uint8_t *dy = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
    uint8_t *duv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
    uint32_t dyS = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
    uint32_t duvS = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
    if (sy && suv && dy && duv && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
        bool rot90 = (sw > sh && dh > dw);
        if (rot90) {
            uint32_t xStep = (sh << 16) / dw;
            uint32_t yStep = (sw << 16) / dh;
            for (uint32_t y = 0; y < dh; y++) {
                uint32_t sx = (y * yStep) >> 16;
                uint8_t *drow = dy + y * dyS;
                uint32_t acc = 0;
                for (uint32_t x = 0; x < dw; x++, acc += xStep) {
                    uint32_t syIdx = (sh - 1u) - (acc >> 16);
                    drow[x] = sy[syIdx * syS + sx];
                }
            }
            uint32_t cw = dw >> 1, ch = dh >> 1;
            uint32_t scw = sw >> 1, sch = sh >> 1;
            uint32_t cxStep = (sch << 16) / (cw ? cw : 1);
            uint32_t cyStep = (scw << 16) / (ch ? ch : 1);
            for (uint32_t y = 0; y < ch; y++) {
                uint32_t sx = (y * cyStep) >> 16;
                uint16_t *drow = (uint16_t *)(duv + y * duvS);
                uint32_t acc = 0;
                for (uint32_t x = 0; x < cw; x++, acc += cxStep) {
                    uint32_t syIdx = (sch - 1u) - (acc >> 16);
                    drow[x] = ((const uint16_t *)(suv + syIdx * suvS))[sx];
                }
            }
        } else {
            uint32_t xStep = (sw << 16) / dw;
            uint32_t yStep = (sh << 16) / dh;
            for (uint32_t y = 0; y < dh; y++) {
                const uint8_t *srow = sy + ((y * yStep) >> 16) * syS;
                uint8_t *drow = dy + y * dyS;
                uint32_t sx = 0;
                for (uint32_t x = 0; x < dw; x++, sx += xStep) {
                    drow[x] = srow[sx >> 16];
                }
            }
            uint32_t cw = dw >> 1, ch = dh >> 1;
            uint32_t scw = sw >> 1, sch = sh >> 1;
            uint32_t cxStep = (scw << 16) / (cw ? cw : 1);
            uint32_t cyStep = (sch << 16) / (ch ? ch : 1);
            for (uint32_t y = 0; y < ch; y++) {
                const uint16_t *srow = (const uint16_t *)(suv + ((y * cyStep) >> 16) * suvS);
                uint16_t *drow = (uint16_t *)(duv + y * duvS);
                uint32_t sx = 0;
                for (uint32_t x = 0; x < cw; x++, sx += cxStep) {
                    drow[x] = srow[sx >> 16];
                }
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(dstPb, 0);
    CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
}

static thread_local bool g_ptn_emitted = false;
static IMP g_orig_ptn_render = nullptr;

static IMP g_orig_ptn_set_fmt = nullptr;
static void hooked_ptn_set_fmt(id self, SEL _cmd, uint32_t fmt) {
    if (fmt != '420f' && fmt != '420v' && fmt != 'BGRA' && fmt != 0) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 5) {
            nt01_cam_log("PTN_FMT_CLAMP 0x%08x -> 0x34323066 ('420f')", (unsigned)fmt);
        }
        fmt = '420f';
    }
    if (g_orig_ptn_set_fmt) {
        reinterpret_cast<void (*)(id, SEL, uint32_t)>(g_orig_ptn_set_fmt)(self, _cmd, fmt);
    }
}

static void hooked_ptn_render(id self, SEL _cmd, id sbuf, id input) {
    if (!sbuf) {
        if (g_orig_ptn_render) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_ptn_render)(self, _cmd, sbuf, input);
        }
        return;
    }
    id out = [self respondsToSelector:@selector(output)]
                 ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(output))
                 : nil;
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef inPb = CMSampleBufferGetImageBuffer(inSb);
    OSType inFmt = inPb ? CVPixelBufferGetPixelFormatType(inPb) : 0;
    id vf = (out && [out respondsToSelector:sel_registerName("videoFormat")])
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("videoFormat"))
                : nil;
    uint32_t outW = vf && [vf respondsToSelector:sel_registerName("width")]
                        ? (uint32_t)reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(vf, sel_registerName("width"))
                        : 0;
    uint32_t outH = vf && [vf respondsToSelector:sel_registerName("height")]
                        ? (uint32_t)reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(vf, sel_registerName("height"))
                        : 0;
    uint32_t outFmt = vf && [vf respondsToSelector:sel_registerName("pixelFormat")]
                          ? reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(vf, sel_registerName("pixelFormat"))
                          : 0;

    if (out && inPb && outW > 0 && outH > 0 &&
        (inFmt == '420f' || inFmt == '420v') &&
        (outFmt == '420f' || outFmt == '420v' || outFmt == 0)) {
        id pool = [out respondsToSelector:sel_registerName("livePixelBufferPool")]
                      ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("livePixelBufferPool"))
                      : nil;
        static std::atomic<int> bpCnt{0};
        int n = bpCnt.fetch_add(1);
        if (n < 5) {
            nt01_cam_log("PTN_SW[%d] in=%ux%u(0x%08x) out=%ux%u(0x%08x) pool=%d", n,
                         (unsigned)CVPixelBufferGetWidth(inPb),
                         (unsigned)CVPixelBufferGetHeight(inPb),
                         (unsigned)inFmt, outW, outH, (unsigned)outFmt, pool ? 1 : 0);
        }
        CVPixelBufferRef outPb = nullptr;
        if (pool && [pool respondsToSelector:sel_registerName("newPixelBuffer")]) {
            outPb = reinterpret_cast<CVPixelBufferRef (*)(id, SEL)>(objc_msgSend)(
                pool, sel_registerName("newPixelBuffer"));
            if (outPb) {
                OSType pf = CVPixelBufferGetPixelFormatType(outPb);
                if (pf != '420f' && pf != '420v') {
                    CVPixelBufferRelease(outPb);
                    outPb = nullptr;
                }
            }
        }
        if (!outPb) {
            CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionaryRef emptyIo = CFDictionaryCreate(
                kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, emptyIo);
            CVPixelBufferCreate(kCFAllocatorDefault, outW, outH, outFmt ? outFmt : '420f', attrs, &outPb);
            CFRelease(emptyIo);
            CFRelease(attrs);
        }
        if (outPb) {
            scale_or_rotate_nv12(inPb, outPb);
            CVBufferPropagateAttachments(inPb, outPb);
            CMVideoFormatDescriptionRef fdesc = nullptr;
            CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, outPb, &fdesc);
            CMSampleTimingInfo timing = kCMTimingInfoInvalid;
            CMSampleBufferGetSampleTimingInfo(inSb, 0, &timing);
            timing.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
            CMSampleBufferRef emitSb = nullptr;
            if (fdesc) {
                CMSampleBufferCreateReadyWithImageBuffer(
                    kCFAllocatorDefault, outPb, fdesc, &timing, &emitSb);
                CFRelease(fdesc);
            }
            CVPixelBufferRelease(outPb);
            if (emitSb) {
                CMPropagateAttachments(inSb, emitSb);
                reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                    out, sel_registerName("emitSampleBuffer:"), (__bridge id)emitSb);
                CFRelease(emitSb);
                return;
            }
        }
    }
    if (g_orig_ptn_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_ptn_render)(self, _cmd, sbuf, input);
    }
}

static thread_local bool g_fcoord_emitted_video = false;

static void hooked_node_emit(id self, SEL _cmd, id sbuf) {
    if (!sbuf) {
        if (!g_logged_null_sbuf) {
            g_logged_null_sbuf = true;
            nt01_cam_log("AUDIO_NULL_SBUF_DROP");
        }
        return;
    }
    id node = [self respondsToSelector:@selector(node)]
                  ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(node))
                  : nil;
    const char *cn = node ? class_getName(object_getClass(node)) : "nil";
    if (cn && strcmp(cn, "BWPixelTransferNode") == 0) {
        g_ptn_emitted = true;
    }
    if (cn && strcmp(cn, "BWFileCoordinatorNode") == 0) {
        g_fcoord_emitted_video = true;
    }
    static pthread_mutex_t emitLogLock = PTHREAD_MUTEX_INITIALIZER;
    static char seenNodes[32][64];
    static int seenNodeCount = 0;
    if (cn && seenNodeCount < 32) {
        pthread_mutex_lock(&emitLogLock);
        bool found = false;
        for (int i = 0; i < seenNodeCount; i++) {
            if (strcmp(seenNodes[i], cn) == 0) { found = true; break; }
        }
        if (!found && seenNodeCount < 32) {
            strlcpy(seenNodes[seenNodeCount], cn, 64);
            int idx = seenNodeCount++;
            pthread_mutex_unlock(&emitLogLock);
            nt01_cam_log("NODE_EMIT[%d] node=%s", idx, cn);
        } else {
            pthread_mutex_unlock(&emitLogLock);
        }
    }
    if (g_still_trace_budget.load() > 0 && cn &&
        strcmp(cn, "BWSynchronizerNode") != 0 &&
        strcmp(cn, "BWFanOutNode") != 0 &&
        strcmp(cn, "BWFrameRateGovernorNode") != 0 &&
        strcmp(cn, "BWPixelTransferNode") != 0 &&
        strcmp(cn, "BWAssistiveOverlayNode") != 0 &&
        strcmp(cn, "BWInferenceNode") != 0 &&
        strcmp(cn, "BWMetadataDetectorGatingNode") != 0) {
        id nmObj = [self respondsToSelector:@selector(name)]
                       ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(name))
                       : nil;
        const char *onm = [nmObj isKindOfClass:[NSString class]] ? [(NSString *)nmObj UTF8String] : "-";
        if (!onm || strstr(onm, "VideoCapture") == nullptr) {
            if (strcmp(cn, "BWMultiStreamCameraSourceNode") == 0) {
                g_still_emitted.store(true);
            }
            if (g_still_trace_budget.fetch_sub(1) > 0) {
                CVImageBufferRef pb = CMSampleBufferGetImageBuffer(reinterpret_cast<CMSampleBufferRef>(sbuf));
                nt01_cam_log("STILL_EMIT node=%s out=%s %ux%u fmt=0x%08x",
                             cn, onm ? onm : "-",
                             pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                             pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u,
                             pb ? (unsigned)CVPixelBufferGetPixelFormatType(pb) : 0u);
            }
        }
    }
    if (g_orig_node_emit) {
        reinterpret_cast<void (*)(id, SEL, id)>(g_orig_node_emit)(self, _cmd, sbuf);
    }
}

static IMP g_orig_node_err = nullptr;
static void hooked_node_err(id self, SEL _cmd, id err) {
    id node = [self respondsToSelector:@selector(node)]
                  ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(node))
                  : nil;
    const char *cn = node ? class_getName(object_getClass(node)) : "nil";
    int code = [err respondsToSelector:sel_registerName("errorCode")]
                   ? reinterpret_cast<int (*)(id, SEL)>(objc_msgSend)(err, sel_registerName("errorCode"))
                   : 0;
    nt01_cam_log("NODE_ERR node=%s code=%d err=%s", cn ? cn : "?", code,
                 err ? [[err description] UTF8String] : "nil");
    if (cn && strcmp(cn, "BWPhotoEncoderNode") == 0) {
        void *bt[6] = {};
        int n = backtrace(bt, 6);
        if (n >= 3 && bt[2]) {
            void *ra = bt[2];
#if __has_feature(ptrauth_calls)
            ra = ptrauth_strip(ra, ptrauth_key_return_address);
#endif
            const uint32_t *ins = reinterpret_cast<const uint32_t *>(ra) - 40;
            for (int i = 0; i < 40; i += 8) {
                nt01_cam_log("PENC_CODE[-%02x] %08x %08x %08x %08x %08x %08x %08x %08x",
                             (40 - i) * 4, ins[i], ins[i+1], ins[i+2], ins[i+3],
                             ins[i+4], ins[i+5], ins[i+6], ins[i+7]);
            }
        }
    }
    if (g_orig_node_err) {
        reinterpret_cast<void (*)(id, SEL, id)>(g_orig_node_err)(self, _cmd, err);
    }
}

static IMP g_orig_alloc_pools = nullptr;
static int hooked_alloc_pools(id self, SEL _cmd, id srcNode) {
    int rc = reinterpret_cast<int (*)(id, SEL, id)>(g_orig_alloc_pools)(self, _cmd, srcNode);
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 10 || rc != 0) {
        nt01_cam_log("ALLOC_POOLS rc=%d", rc);
    }
    return rc;
}

static IMP g_orig_pba_for_cs = nullptr;
static id hooked_pba_for_cs(id self, SEL _cmd, int props) {
    id ret = reinterpret_cast<id (*)(id, SEL, int)>(g_orig_pba_for_cs)(self, _cmd, props);
    static std::atomic<int> cnt{0};
    if (g_bwgraph_commit_ok.load() && cnt.fetch_add(1) < 8) {
        nt01_cam_log("COLOR_PROPS props=%d dict=%s", props, ret ? [[ret description] UTF8String] : "nil");
    }
    return ret;
}

static std::atomic<void *> g_sic_node{nullptr};
static IMP g_orig_sic_cap = nullptr;
static int hooked_sic_cap(id self, SEL _cmd, id settings) {
    g_sic_node.store((__bridge void *)self);
    int rc = g_orig_sic_cap ? reinterpret_cast<int (*)(id, SEL, id)>(g_orig_sic_cap)(self, _cmd, settings) : 0;
    nt01_cam_log("SIC_CAP_NOW rc=%d sel=%s", rc, sel_getName(_cmd));
    return rc;
}

static IMP g_orig_sic_render = nullptr;
static void hooked_sic_render(id self, SEL _cmd, id sbuf, id input) {
    CVImageBufferRef pb = sbuf ? CMSampleBufferGetImageBuffer(reinterpret_cast<CMSampleBufferRef>(sbuf)) : nullptr;
    nt01_cam_log("SIC_IN %ux%u fmt=0x%08x",
                 pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                 pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u,
                 pb ? (unsigned)CVPixelBufferGetPixelFormatType(pb) : 0u);
    if (g_orig_sic_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_sic_render)(self, _cmd, sbuf, input);
    }
}

static IMP g_orig_pe_render = nullptr;
static void hooked_pe_render(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = inSb ? CMSampleBufferGetImageBuffer(inSb) : nullptr;
    id out = [self respondsToSelector:sel_registerName("output")]
                 ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
                 : nil;
    if (!out && [self respondsToSelector:sel_registerName("outputs")]) {
        id outs = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputs"));
        if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 0) {
            out = [(NSArray *)outs objectAtIndex:0];
        }
    }
    id outFmtObj = (out && [out respondsToSelector:sel_registerName("format")])
                       ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("format"))
                       : nil;
    uint32_t outPf = (outFmtObj && [outFmtObj respondsToSelector:sel_registerName("pixelFormat")])
                         ? reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(outFmtObj, sel_registerName("pixelFormat"))
                         : 0u;
    uint32_t inW = pb ? (uint32_t)CVPixelBufferGetWidth(pb) : 0u;
    uint32_t inH = pb ? (uint32_t)CVPixelBufferGetHeight(pb) : 0u;
    uint32_t inPf = pb ? (uint32_t)CVPixelBufferGetPixelFormatType(pb) : 0u;
    nt01_cam_log("PE_BYPASS out=%d %ux%u fmt=0x%08x outFmt=0x%08x",
                 out ? 1 : 0, inW, inH, inPf, outPf);
    if (inSb) {
        CFDictionaryRef atts = CMCopyDictionaryOfAttachments(kCFAllocatorDefault, inSb, kCMAttachmentMode_ShouldPropagate);
        if (atts) {
            NSArray *keys = [(__bridge NSDictionary *)atts allKeys];
            id manifest = [(__bridge NSDictionary *)atts objectForKey:@"PhotoManifest"];
            nt01_cam_log("PE_ATT_KEYS cnt=%lu %s", (unsigned long)[keys count],
                         [[keys componentsJoinedByString:@","] UTF8String]);
            if (manifest) {
                nt01_cam_log("PE_MANIFEST %s", [[manifest description] UTF8String]);
            }
            CFRelease(atts);
        }
    }
    auto ensure_still_atts = [](CMSampleBufferRef sb) {
        static CFStringRef kFrameType = nullptr;
        static CFStringRef kProcFlags = nullptr;
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, []() {
            auto load_k = [](const char *sym, CFStringRef fallback) -> CFStringRef {
                void *p = dlsym(RTLD_DEFAULT, sym);
                return (p && *reinterpret_cast<CFStringRef *>(p)) ? *reinterpret_cast<CFStringRef *>(p) : fallback;
            };
            kFrameType = load_k("kFigCaptureSampleBufferAttachmentKey_StillImageBufferFrameType",
                                CFSTR("StillImageBufferFrameType"));
            kProcFlags = load_k("kFigCaptureSampleBufferAttachmentKey_StillImageProcessingFlags",
                                CFSTR("StillImageProcessingFlags"));
        });
        int32_t one = 1;
        int32_t zero = 0;
        CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &one);
        CFNumberRef nZero = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero);
        if (nOne && kFrameType && !CMGetAttachment(sb, kFrameType, nullptr)) {
            CMSetAttachment(sb, kFrameType, nOne, kCMAttachmentMode_ShouldPropagate);
        }
        if (nZero && kProcFlags && !CMGetAttachment(sb, kProcFlags, nullptr)) {
            CMSetAttachment(sb, kProcFlags, nZero, kCMAttachmentMode_ShouldPropagate);
        }
        if (nOne) CFRelease(nOne);
        if (nZero) CFRelease(nZero);
    };
    if (out && inSb) {
        uint32_t targetPf = (outPf == '420f' || outPf == '420v') ? outPf : '420f';
        if (pb && (inPf == 'xf20' || inPf == 'x420') && inPf != targetPf) {
            CVPixelBufferRef outPb = nullptr;
            id bwPool = [out respondsToSelector:sel_registerName("livePixelBufferPool")]
                            ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("livePixelBufferPool"))
                            : nil;
            if (bwPool && [bwPool respondsToSelector:sel_registerName("newPixelBuffer")]) {
                outPb = reinterpret_cast<CVPixelBufferRef (*)(id, SEL)>(objc_msgSend)(
                    bwPool, sel_registerName("newPixelBuffer"));
            }
            if (!outPb) {
                CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
                    kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionaryRef emptyIo = CFDictionaryCreate(
                    kCFAllocatorDefault, nullptr, nullptr, 0,
                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, emptyIo);
                CVPixelBufferCreate(kCFAllocatorDefault, inW, inH, targetPf, attrs, &outPb);
                CFRelease(emptyIo);
                CFRelease(attrs);
            }
            if (outPb) {
                if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
                    if (CVPixelBufferLockBaseAddress(outPb, 0) == kCVReturnSuccess) {
                        uint32_t dstW = (uint32_t)CVPixelBufferGetWidth(outPb);
                        uint32_t dstH = (uint32_t)CVPixelBufferGetHeight(outPb);
                        uint32_t cw = (inW < dstW) ? inW : dstW;
                        uint32_t ch = (inH < dstH) ? inH : dstH;
                        const uint8_t *sy = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                        size_t sys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                        uint8_t *dy = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(outPb, 0));
                        size_t dys = CVPixelBufferGetBytesPerRowOfPlane(outPb, 0);
                        if (sy && dy) {
                            for (uint32_t y = 0; y < ch; y++) {
                                const uint16_t *sr = reinterpret_cast<const uint16_t *>(sy + (size_t)y * sys);
                                uint8_t *dr = dy + (size_t)y * dys;
                                for (uint32_t x = 0; x < cw; x++) dr[x] = (uint8_t)(sr[x] >> 8);
                            }
                        }
                        const uint8_t *suv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                        size_t suvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                        uint8_t *duv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(outPb, 1));
                        size_t duvs = CVPixelBufferGetBytesPerRowOfPlane(outPb, 1);
                        if (suv && duv) {
                            uint32_t uvh = ch / 2;
                            for (uint32_t y = 0; y < uvh; y++) {
                                const uint16_t *sr = reinterpret_cast<const uint16_t *>(suv + (size_t)y * suvs);
                                uint8_t *dr = duv + (size_t)y * duvs;
                                for (uint32_t x = 0; x < cw; x++) dr[x] = (uint8_t)(sr[x] >> 8);
                            }
                        }
                        CVPixelBufferUnlockBaseAddress(outPb, 0);
                    }
                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                }
                set_attachment_if_key(outPb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2);
                set_attachment_if_key(outPb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2);
                set_attachment_if_key(outPb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4);

                CMVideoFormatDescriptionRef fdesc = nullptr;
                CMSampleBufferRef outSb = nullptr;
                if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, outPb, &fdesc) == 0 && fdesc) {
                    CMSampleTimingInfo ti = {kCMTimeInvalid, CMSampleBufferGetPresentationTimeStamp(inSb), kCMTimeInvalid};
                    CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, outPb, true, nullptr, nullptr, fdesc, &ti, &outSb);
                    CFRelease(fdesc);
                }
                CVPixelBufferRelease(outPb);
                if (outSb) {
                    CMPropagateAttachments(inSb, outSb);
                    ensure_still_atts(outSb);
                    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                        out, sel_registerName("emitSampleBuffer:"), (__bridge id)outSb);
                    CFRelease(outSb);
                    return;
                }
            }
        }
        ensure_still_atts(inSb);
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
            out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (g_orig_pe_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_pe_render)(self, _cmd, sbuf, input);
    }
}

static IMP g_orig_penc_render = nullptr;
static void hooked_penc_render(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = inSb ? CMSampleBufferGetImageBuffer(inSb) : nullptr;
    id out = [self respondsToSelector:sel_registerName("output")]
                 ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
                 : nil;
    if (!out && [self respondsToSelector:sel_registerName("outputs")]) {
        id outs = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputs"));
        if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 0) {
            out = [(NSArray *)outs objectAtIndex:0];
        }
    }
    if (!pb || !out) {
        if (g_orig_penc_render) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_penc_render)(self, _cmd, sbuf, input);
        }
        return;
    }

    uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    uint32_t pf = (uint32_t)CVPixelBufferGetPixelFormatType(pb);

    // Inspect requested output format from StillSettings / StillImageSettings
    uint32_t reqFmt = kCMVideoCodecType_JPEG;
    id reqSettings = nil;
    CFTypeRef ssAtt = CMGetAttachment(inSb, CFSTR("StillSettings"), nullptr);
    if (ssAtt) {
        id ss = (__bridge id)ssAtt;
        if ([ss respondsToSelector:sel_registerName("requestedSettings")]) {
            reqSettings = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(ss, sel_registerName("requestedSettings"));
        }
    }
    if (!reqSettings) {
        CFTypeRef sisAtt = CMGetAttachment(inSb, CFSTR("StillImageSettings"), nullptr);
        if (sisAtt) reqSettings = (__bridge id)sisAtt;
    }
    if (reqSettings && [reqSettings respondsToSelector:sel_registerName("outputFormat")]) {
        reqFmt = reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(reqSettings, sel_registerName("outputFormat"));
    }

    uint8_t *rgba = static_cast<uint8_t *>(malloc((size_t)w * h * 4));
    if (!rgba) {
        if (g_orig_penc_render) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_penc_render)(self, _cmd, sbuf, input);
        }
        return;
    }

    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        if (pf == '420f' || pf == '420v' ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            const uint8_t *yBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            const uint8_t *uvBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            if (yBase && uvBase && w <= 8192) {
                uint8_t *yBuf0 = static_cast<uint8_t *>(malloc(w));
                uint8_t *yBuf1 = static_cast<uint8_t *>(malloc(w));
                uint8_t *uvBuf = static_cast<uint8_t *>(malloc(w));
                if (yBuf0 && yBuf1 && uvBuf) {
                    for (uint32_t y = 0; y + 1 < h; y += 2) {
                        memcpy(yBuf0, yBase + (size_t)y * yStride, w);
                        memcpy(yBuf1, yBase + (size_t)(y + 1) * yStride, w);
                        memcpy(uvBuf, uvBase + (size_t)(y >> 1) * uvStride, w);
                        uint8_t *dr0 = rgba + (size_t)y * w * 4;
                        uint8_t *dr1 = dr0 + (size_t)w * 4;
                        for (uint32_t x = 0; x + 1 < w; x += 2) {
                            int U = (int)uvBuf[x] - 128;
                            int V = (int)uvBuf[x + 1] - 128;
                            int rv = (359 * V) >> 8;
                            int guv = (88 * U + 183 * V) >> 8;
                            int bu = (454 * U) >> 8;
                            auto write_px = [&](uint8_t *dst, int Y) {
                                int R = Y + rv;
                                int G = Y - guv;
                                int B = Y + bu;
                                dst[0] = (uint8_t)(R < 0 ? 0 : (R > 255 ? 255 : R));
                                dst[1] = (uint8_t)(G < 0 ? 0 : (G > 255 ? 255 : G));
                                dst[2] = (uint8_t)(B < 0 ? 0 : (B > 255 ? 255 : B));
                                dst[3] = 255;
                            };
                            write_px(dr0 + x * 4, (int)yBuf0[x]);
                            write_px(dr0 + (x + 1) * 4, (int)yBuf0[x + 1]);
                            write_px(dr1 + x * 4, (int)yBuf1[x]);
                            write_px(dr1 + (x + 1) * 4, (int)yBuf1[x + 1]);
                        }
                    }
                }
                free(uvBuf);
                free(yBuf1);
                free(yBuf0);
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, rgba, (size_t)w * h * 4, nullptr);
    CGImageRef cgImg = (cs && prov)
                           ? CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs,
                                           kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big,
                                           prov, nullptr, false, kCGRenderingIntentDefault)
                           : nullptr;
    if (prov) CGDataProviderRelease(prov);
    if (cs) CGColorSpaceRelease(cs);

    CFMutableDataRef encData = nullptr;
    uint32_t outCodec = kCMVideoCodecType_JPEG;
    auto encode_with_uti = [&](CFStringRef uti) -> CFMutableDataRef {
        CFMutableDataRef d = CFDataCreateMutable(kCFAllocatorDefault, 0);
        if (!d) return nullptr;
        CGImageDestinationRef dest = CGImageDestinationCreateWithData(d, uti, 1, nullptr);
        if (!dest) {
            CFRelease(d);
            return nullptr;
        }
        float q = 0.90f;
        CFNumberRef qNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &q);
        const void *pKeys[1] = {kCGImageDestinationLossyCompressionQuality};
        const void *pVals[1] = {qNum};
        CFDictionaryRef opts = qNum ? CFDictionaryCreate(
                                          kCFAllocatorDefault, pKeys, pVals, 1,
                                          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)
                                    : nullptr;
        CGImageDestinationAddImage(dest, cgImg, opts);
        bool ok = CGImageDestinationFinalize(dest);
        if (opts) CFRelease(opts);
        if (qNum) CFRelease(qNum);
        CFRelease(dest);
        if (!ok || CFDataGetLength(d) < 128) {
            CFRelease(d);
            return nullptr;
        }
        return d;
    };

    double encT0 = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
    if (cgImg) {
        // Encode real HEIC when requested (1.4s for 7MP, ~2.5s for 12MP), else fast SIMD JPEG.
        if (reqFmt == kCMVideoCodecType_HEVC) {
            encData = encode_with_uti(CFSTR("public.heic"));
            outCodec = kCMVideoCodecType_HEVC;
        }
        if (!encData) {
            encData = encode_with_uti(CFSTR("public.jpeg"));
            outCodec = kCMVideoCodecType_JPEG;
            if (encData && reqFmt != kCMVideoCodecType_JPEG && reqSettings) {
                if ([reqSettings respondsToSelector:sel_registerName("setOutputFormat:")]) {
                    reinterpret_cast<void (*)(id, SEL, uint32_t)>(objc_msgSend)(
                        reqSettings, sel_registerName("setOutputFormat:"), kCMVideoCodecType_JPEG);
                }
                if ([reqSettings respondsToSelector:sel_registerName("setOutputFileType:")]) {
                    reinterpret_cast<void (*)(id, SEL, int)>(objc_msgSend)(
                        reqSettings, sel_registerName("setOutputFileType:"), 1);
                }
            }
        }
        CGImageRelease(cgImg);
    }
    int encMs = (int)((CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())) - encT0) * 1000.0);
    free(rgba);

    if (encData) {
        size_t dataLen = (size_t)CFDataGetLength(encData);
        const uint8_t *bytes = CFDataGetBytePtr(encData);
        // Allocate an IOSurface-backed buffer as well so XPC consumers expecting
        // kFigCaptureSampleBufferAttachmentKey_Surface can transfer zero-copy.
        IOSurfaceRef jpgSurf = nullptr;
        {
            int32_t iLen = (int32_t)dataLen, iOne = 1;
            CFNumberRef nLen = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iLen);
            CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iOne);
            const void *sKeys[5] = {
                kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                kIOSurfaceBytesPerRow, kIOSurfaceAllocSize
            };
            const void *sVals[5] = { nLen, nOne, nOne, nLen, nLen };
            CFDictionaryRef sProps = CFDictionaryCreate(
                kCFAllocatorDefault, sKeys, sVals, 5,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (sProps) {
                jpgSurf = IOSurfaceCreate(sProps);
                CFRelease(sProps);
            }
            if (nLen) CFRelease(nLen);
            if (nOne) CFRelease(nOne);
            if (jpgSurf) {
                IOSurfaceLock(jpgSurf, 0, nullptr);
                void *base = IOSurfaceGetBaseAddress(jpgSurf);
                if (base) memcpy(base, bytes, dataLen);
                IOSurfaceUnlock(jpgSurf, 0, nullptr);
            }
        }
        void *bufCopy = malloc(dataLen);
        if (bufCopy) {
            memcpy(bufCopy, bytes, dataLen);
            CMBlockBufferRef bb = nullptr;
            OSStatus bbrc = CMBlockBufferCreateWithMemoryBlock(
                kCFAllocatorDefault, bufCopy, dataLen, kCFAllocatorMalloc,
                nullptr, 0, dataLen, 0, &bb);
            if (bbrc == 0 && bb) {
                CMVideoFormatDescriptionRef fdesc = nullptr;
                OSStatus fdrc = CMVideoFormatDescriptionCreate(
                    kCFAllocatorDefault, outCodec, (int32_t)w, (int32_t)h, nullptr, &fdesc);
                CMSampleBufferRef outSb = nullptr;
                if (fdrc == 0 && fdesc) {
                    CMSampleTimingInfo ti = {
                        kCMTimeInvalid,
                        CMSampleBufferGetPresentationTimeStamp(inSb),
                        kCMTimeInvalid
                    };
                    size_t sampleSize = dataLen;
                    CMSampleBufferCreateReady(
                        kCFAllocatorDefault, bb, fdesc, 1, 1, &ti, 1, &sampleSize, &outSb);
                    CFRelease(fdesc);
                }
                CFRelease(bb);
                if (outSb) {
                    CMPropagateAttachments(inSb, outSb);
                    if (jpgSurf) {
                        static CFStringRef kSurfKey = nullptr;
                        static CFStringRef kSurfSizeKey = nullptr;
                        static pthread_once_t sOnce = PTHREAD_ONCE_INIT;
                        pthread_once(&sOnce, []() {
                            void *p1 = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_Surface");
                            kSurfKey = (p1 && *reinterpret_cast<CFStringRef *>(p1))
                                           ? *reinterpret_cast<CFStringRef *>(p1) : CFSTR("Surface");
                            void *p2 = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_SurfaceSize");
                            kSurfSizeKey = (p2 && *reinterpret_cast<CFStringRef *>(p2))
                                               ? *reinterpret_cast<CFStringRef *>(p2) : CFSTR("SurfaceSize");
                        });
                        CMSetAttachment(outSb, kSurfKey, jpgSurf, kCMAttachmentMode_ShouldPropagate);
                        int64_t sz64 = (int64_t)dataLen;
                        CFNumberRef nSz = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &sz64);
                        if (nSz) {
                            CMSetAttachment(outSb, kSurfSizeKey, nSz, kCMAttachmentMode_ShouldPropagate);
                            CFRelease(nSz);
                        }
                        CFRelease(jpgSurf);
                        jpgSurf = nullptr;
                    }
                    nt01_cam_log("PENC_SW_OK req=0x%08x codec=0x%08x %ux%u bytes=%zu ms=%d hdr=%02x%02x%02x%02x%02x%02x%02x%02x",
                                 reqFmt, outCodec, w, h, dataLen, encMs,
                                 bytes[0], bytes[1], bytes[2], bytes[3],
                                 bytes[4], bytes[5], bytes[6], bytes[7]);
                    // Persist verified photo to DCIM storage and validate written file size/dimensions/magic.
                    {
                        static std::atomic<uint32_t> photoSeq{1};
                        uint32_t seq = photoSeq.fetch_add(1);
                        const char *ext = (outCodec == kCMVideoCodecType_HEVC) ? "HEIC" : "JPG";
                        const char *dir = "/var/mobile/Media/DCIM/100APPLE";
                        (void)mkdir("/var/mobile/Media/DCIM", 0755);
                        if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
                            dir = "/var/mobile/Media/DCIM/.MISC/Incoming";
                            (void)mkdir("/var/mobile/Media/DCIM/.MISC", 0755);
                            (void)mkdir(dir, 0755);
                        }
                        char outPath[256];
                        snprintf(outPath, sizeof(outPath), "%s/IMG_%04u.%s", dir, seq, ext);
                        FILE *fp = fopen(outPath, "wb");
                        if (!fp) {
                            dir = "/var/mobile/Media/DCIM/.MISC/Incoming";
                            snprintf(outPath, sizeof(outPath), "%s/IMG_%04u.%s", dir, seq, ext);
                            fp = fopen(outPath, "wb");
                        }
                        if (fp) {
                            size_t wr = fwrite(bytes, 1, dataLen, fp);
                            fflush(fp);
                            fclose(fp);
                            struct stat pst = {};
                            int stRc = stat(outPath, &pst);
                            uint8_t phdr[12] = {};
                            FILE *rfp = fopen(outPath, "rb");
                            if (rfp) { (void)fread(phdr, 1, 12, rfp); fclose(rfp); }
                            int vw = 0, vh = 0;
                            NSURL *furl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:outPath]];
                            CGImageSourceRef isrc = furl ? CGImageSourceCreateWithURL((__bridge CFURLRef)furl, nullptr) : nullptr;
                            if (isrc) {
                                CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(isrc, 0, nullptr);
                                if (props) {
                                    CFNumberRef nw = (CFNumberRef)CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
                                    CFNumberRef nh = (CFNumberRef)CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
                                    if (nw) CFNumberGetValue(nw, kCFNumberIntType, &vw);
                                    if (nh) CFNumberGetValue(nh, kCFNumberIntType, &vh);
                                    CFRelease(props);
                                }
                                CFRelease(isrc);
                            }
                            nt01_cam_log("PHOTO_SAVED_OK path=%s wr=%zu stat=%d diskSize=%lld dims=%dx%d hdr=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                                         outPath, wr, stRc, (long long)pst.st_size, vw, vh,
                                         phdr[0], phdr[1], phdr[2], phdr[3], phdr[4], phdr[5],
                                         phdr[6], phdr[7], phdr[8], phdr[9], phdr[10], phdr[11]);
                        } else {
                            nt01_cam_log("PHOTO_SAVE_ERR path=%s errno=%d", outPath, errno);
                        }
                    }
                    CFRelease(encData);
                    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                        out, sel_registerName("emitSampleBuffer:"), (__bridge id)outSb);
                    CFRelease(outSb);
                    return;
                }
            } else {
                free(bufCopy);
            }
        }
        if (jpgSurf) CFRelease(jpgSurf);
        CFRelease(encData);
    }

    nt01_cam_log("PENC_SW_FAIL req=0x%08x %ux%u", reqFmt, w, h);
    if (g_orig_penc_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_penc_render)(self, _cmd, sbuf, input);
    }
}

static void *dcim_scan_thread(void *arg) {
    (void)arg;
    usleep(2500000);
    const char *dirs[4] = {
        "/var/mobile/Media/DCIM/100APPLE",
        "/var/mobile/Media/DCIM/.MISC/Incoming",
        "/var/mobile/Media/DCIM",
        "/var/mobile/Media/PhotoData/OutgoingTemp"
    };
    for (int di = 0; di < 4; di++) {
        DIR *dp = opendir(dirs[di]);
        if (!dp) {
            nt01_cam_log("DCIM_SCAN dir=%s err=%d", dirs[di], errno);
            continue;
        }
        int cnt = 0;
        char lastName[64] = "-";
        long long lastSize = 0;
        uint8_t hdr[12] = {};
        struct dirent *de = nullptr;
        while ((de = readdir(dp)) != nullptr) {
            if (de->d_name[0] == '.') continue;
            cnt++;
            char full[256];
            snprintf(full, sizeof(full), "%s/%s", dirs[di], de->d_name);
            struct stat st = {};
            if (stat(full, &st) == 0) {
                strlcpy(lastName, de->d_name, sizeof(lastName));
                lastSize = (long long)st.st_size;
                memset(hdr, 0, sizeof(hdr));
                FILE *fp = fopen(full, "rb");
                if (fp) { (void)fread(hdr, 1, 12, fp); fclose(fp); }
            }
        }
        closedir(dp);
        nt01_cam_log("DCIM_SCAN dir=%s count=%d last=%s size=%lld hdr=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                     dirs[di], cnt, lastName, lastSize,
                     hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5],
                     hdr[6], hdr[7], hdr[8], hdr[9], hdr[10], hdr[11]);
    }
    return nullptr;
}

static IMP g_orig_turnstile_render = nullptr;
static void hooked_turnstile_render(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    id out = [self respondsToSelector:sel_registerName("output")]
                 ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
                 : nil;
    if (out && sbuf) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (g_orig_turnstile_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_turnstile_render)(self, _cmd, sbuf, input);
    }
}

static IMP g_orig_sis_render = nullptr;
static void hooked_sis_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : nullptr;
    CMBlockBufferRef bb = sb ? CMSampleBufferGetDataBuffer(sb) : nullptr;
    CMFormatDescriptionRef fd = sb ? CMSampleBufferGetFormatDescription(sb) : nullptr;
    uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
    size_t bbLen = bb ? CMBlockBufferGetDataLength(bb) : 0;
    uint8_t hdr[12] = {};
    if (bb && bbLen >= 12) {
        CMBlockBufferCopyDataBytes(bb, 0, 12, hdr);
    }
    CMVideoDimensions dims = fd ? CMVideoFormatDescriptionGetDimensions(fd) : (CMVideoDimensions){0, 0};
    nt01_cam_log("STILL_SINK_IN sub=0x%08x %dx%d pb=%ux%u bytes=%zu hdr=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                 sub, (int)dims.width, (int)dims.height,
                 pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                 pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u,
                 bbLen,
                 hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5],
                 hdr[6], hdr[7], hdr[8], hdr[9], hdr[10], hdr[11]);
    if (g_orig_sis_render) {
        static std::atomic<bool> dumpedSis{false};
        if (!dumpedSis.exchange(true)) {
            void *fn = reinterpret_cast<void *>(g_orig_sis_render);
#if __has_feature(ptrauth_calls)
            fn = ptrauth_strip(fn, ptrauth_key_function_pointer);
#endif
            Dl_info dli = {};
            if (dladdr(fn, &dli) && dli.dli_fbase) {
                nt01_cam_log("SIS_FN +0x%lx", (unsigned long)((uintptr_t)fn - (uintptr_t)dli.dli_fbase));
                const uint32_t *ins = reinterpret_cast<const uint32_t *>(fn);
                for (int i = 0; i < 48; i += 8) {
                    nt01_cam_log("SIS_CODE[%02x] %08x %08x %08x %08x %08x %08x %08x %08x",
                                 i * 4, ins[i], ins[i+1], ins[i+2], ins[i+3],
                                 ins[i+4], ins[i+5], ins[i+6], ins[i+7]);
                }
            }
            id h = [self respondsToSelector:sel_registerName("sampleBufferAvailableHandler")]
                       ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("sampleBufferAvailableHandler"))
                       : nil;
            nt01_cam_log("SIS_HANDLER has=%d", h ? 1 : 0);
        }
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_sis_render)(self, _cmd, sbuf, input);
        nt01_cam_log("STILL_SINK_DONE bytes=%zu", bbLen);
        id sic = (__bridge id)g_sic_node.load();
        if (sic) {
            id figSettings = sb ? (__bridge id)CMGetAttachment(sb, CFSTR("StillImageSettings"), nullptr) : nil;
            if (!figSettings && sb) {
                id bwSettings = (__bridge id)CMGetAttachment(sb, CFSTR("StillSettings"), nullptr);
                if (bwSettings && [bwSettings respondsToSelector:sel_registerName("requestedSettings")]) {
                    figSettings = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
                        bwSettings, sel_registerName("requestedSettings"));
                }
            }
            if (figSettings &&
                [sic respondsToSelector:sel_registerName("clientReceivedPayloadForSettings:status:clientIsMidStillImageGraph:")]) {
                int mm = [figSettings respondsToSelector:sel_registerName("movieMode")]
                             ? reinterpret_cast<int (*)(id, SEL)>(objc_msgSend)(figSettings, sel_registerName("movieMode"))
                             : -1;
                @try {
                    reinterpret_cast<void (*)(id, SEL, id, int, BOOL)>(objc_msgSend)(
                        sic, sel_registerName("clientReceivedPayloadForSettings:status:clientIsMidStillImageGraph:"),
                        figSettings, 0, NO);
                    nt01_cam_log("SIC_PAYLOAD_ACK ok=1 cls=%s movieMode=%d",
                                 class_getName(object_getClass(figSettings)), mm);
                } @catch (NSException *ex) {
                    nt01_cam_log("SIC_PAYLOAD_ACK_EXC %s", [[ex reason] UTF8String]);
                }
            }
            if ([sic respondsToSelector:sel_registerName("captureStreamDidCompleteStillImageCapture:")]) {
                id mscsn = (__bridge id)g_mscsn_node.load();
                id capStr = (mscsn && [mscsn respondsToSelector:sel_registerName("captureStream")])
                                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(mscsn, sel_registerName("captureStream"))
                                : nil;
                @try {
                    if (capStr && [sic respondsToSelector:sel_registerName("captureStream:didCaptureReferenceFrameWithPTS:referenceFrameBracketedCaptureSequenceNumber:")]) {
                        CMTime pts = sb ? CMSampleBufferGetPresentationTimeStamp(sb) : CMClockGetTime(CMClockGetHostTimeClock());
                        reinterpret_cast<void (*)(id, SEL, id, CMTime, id)>(objc_msgSend)(
                            sic, sel_registerName("captureStream:didCaptureReferenceFrameWithPTS:referenceFrameBracketedCaptureSequenceNumber:"),
                            capStr, pts, @(1));
                    }
                    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                        sic, sel_registerName("captureStreamDidCompleteStillImageCapture:"), capStr);
                    nt01_cam_log("SIC_COMPLETE_SENT stream=%d", capStr ? 1 : 0);
                } @catch (NSException *ex) {
                    nt01_cam_log("SIC_COMPLETE_EXC %s", [[ex reason] UTF8String]);
                }
            }
            if (Ivar curIvar = class_getInstanceVariable(object_getClass(sic), "_currentCaptureRequest")) {
                id curReq = object_getIvar(sic, curIvar);
                if (curReq) {
                    object_setIvar(sic, curIvar, nil);
                    [curReq release];
                    nt01_cam_log("SIC_CLEAR_CUR ok=1");
                }
            }
            if ([sic respondsToSelector:sel_registerName("_unpackNextRequest")]) {
                @try {
                    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(sic, sel_registerName("_unpackNextRequest"));
                    nt01_cam_log("SIC_UNPACK_NEXT ok=1");
                } @catch (NSException *ex) {
                    nt01_cam_log("SIC_UNPACK_EXC %s", [[ex reason] UTF8String]);
                }
            }
        }
        pthread_t dt;
        if (pthread_create(&dt, nullptr, dcim_scan_thread, nullptr) == 0) {
            pthread_detach(dt);
        }
    }
}

static int hooked_iris_movie_mode_zero(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 0;
}

static IMP g_orig_iris_set_mm = nullptr;
static void hooked_iris_set_movie_mode(id self, SEL _cmd, int mode) {
    (void)mode;
    if (g_orig_iris_set_mm) {
        reinterpret_cast<void (*)(id, SEL, int)>(g_orig_iris_set_mm)(self, _cmd, 0);
    }
}

static IMP g_orig_fcoord_render = nullptr;
static std::atomic<uint64_t> g_fcoord_in_cnt{0};
static void hooked_fcoord_render(id self, SEL _cmd, id sbuf, id input) {
    uint64_t n = g_fcoord_in_cnt.fetch_add(1) + 1;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CMSampleBufferRef restamped = nullptr;
    bool isVideoFrame = false;
    bool isAudioFrame = false;
    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        uint32_t mt = fd ? (uint32_t)CMFormatDescriptionGetMediaType(fd) : 0u;
        uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
        CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        CMTime hostNow = CMClockGetTime(CMClockGetHostTimeClock());
        double ptsS = CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0;
        double hostS = CMTimeGetSeconds(hostNow);
        if (mt == kCMMediaType_Audio) {
            isAudioFrame = true;
        }
        if (mt == kCMMediaType_Video && pb) {
            isVideoFrame = true;
            if (ptsS < 0.0 || fabs(ptsS - hostS) > 0.5) {
                CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                CMSampleBufferGetSampleTimingInfo(sb, 0, &ti);
                ti.presentationTimeStamp = hostNow;
                if (CMTIME_IS_NUMERIC(ti.decodeTimeStamp)) {
                    ti.decodeTimeStamp = hostNow;
                }
                if (CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sb, 1, &ti, &restamped) == 0 && restamped) {
                    if (g_att_orig_pts) {
                        CFDictionaryRef ptsDict = CMTimeCopyAsDictionary(hostNow, kCFAllocatorDefault);
                        if (ptsDict) {
                            CMSetAttachment(restamped, g_att_orig_pts, ptsDict, kCMAttachmentMode_ShouldPropagate);
                            CFRelease(ptsDict);
                        }
                    }
                    ptsS = hostS;
                }
            }
        }
        if (n <= 6 || (n % 120) == 0) {
            unsigned long inIdx = (input && [input respondsToSelector:sel_registerName("index")])
                                      ? reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(input, sel_registerName("index"))
                                      : 99ul;
            nt01_cam_log("FCOORD_IN n=%llu in=%lu mt=0x%08x sub=0x%08x pb=%d pts=%.2f host=%.2f fix=%d rec=%d",
                         (unsigned long long)n, inIdx, mt, sub, pb ? 1 : 0, ptsS, hostS,
                         restamped ? 1 : 0, g_video_rec_active.load() ? 1 : 0);
        }
    }
    g_fcoord_emitted_video = false;
    if (g_orig_fcoord_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_fcoord_render)(
            self, _cmd, restamped ? (__bridge id)restamped : sbuf, input);
    }
    if (isVideoFrame && g_video_rec_active.load() && !g_fcoord_emitted_video) {
        // Pace to ~15fps (65ms) so software H.264 encodes in real time with zero stop backlog.
        static double lastFwdHost = 0.0;
        double nowHost = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
        if (nowHost - lastFwdHost >= 0.065) {
            lastFwdHost = nowHost;
            id outs = [self respondsToSelector:sel_registerName("outputs")]
                          ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputs"))
                          : nil;
            if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 0) {
                id vidOut = [(NSArray *)outs objectAtIndex:0];
                static std::atomic<uint64_t> fwdCnt{0};
                uint64_t fc = fwdCnt.fetch_add(1) + 1;
                if (fc == 1 || (fc % 30) == 0) {
                    nt01_cam_log("FCOORD_FWD_VID cnt=%llu outs=%lu", (unsigned long long)fc, (unsigned long)[(NSArray *)outs count]);
                }
                reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                    vidOut, sel_registerName("emitSampleBuffer:"), restamped ? (__bridge id)restamped : sbuf);
            }
        }
    } else if (isAudioFrame && g_video_rec_active.load() && !g_fcoord_emitted_video) {
        id outs = [self respondsToSelector:sel_registerName("outputs")]
                      ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputs"))
                      : nil;
        if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 1) {
            id audOut = [(NSArray *)outs objectAtIndex:1];
            static std::atomic<uint64_t> fwdAudCnt{0};
            uint64_t ac = fwdAudCnt.fetch_add(1) + 1;
            if (ac == 1 || (ac % 100) == 0) {
                nt01_cam_log("FCOORD_FWD_AUD cnt=%llu", (unsigned long long)ac);
            }
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                audOut, sel_registerName("emitSampleBuffer:"), sbuf);
        }
    }
    if (restamped) CFRelease(restamped);
}

static char g_last_movie_path[256] = {0};
static pthread_mutex_t g_movie_path_lock = PTHREAD_MUTEX_INITIALIZER;

static IMP g_orig_movie_vid_settings = nullptr;
static id hooked_movie_vid_settings(id self, SEL _cmd) {
    if ([self respondsToSelector:sel_registerName("outputURL")]) {
        NSURL *u = reinterpret_cast<NSURL *(*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputURL"));
        if ([u isKindOfClass:[NSURL class]] && [u path]) {
            const char *p = [[u path] UTF8String];
            if (p && p[0]) {
                pthread_mutex_lock(&g_movie_path_lock);
                bool changed = (strcmp(g_last_movie_path, p) != 0);
                strlcpy(g_last_movie_path, p, sizeof(g_last_movie_path));
                pthread_mutex_unlock(&g_movie_path_lock);
                if (changed) {
                    nt01_cam_log("MOVIE_OUT_URL path=%s", p);
                }
            }
        }
    }
    id ret = g_orig_movie_vid_settings
                 ? reinterpret_cast<id (*)(id, SEL)>(g_orig_movie_vid_settings)(self, _cmd)
                 : nil;
    if ([ret isKindOfClass:[NSDictionary class]]) {
        id codec = [(NSDictionary *)ret objectForKey:@"AVVideoCodecKey"];
        if ([codec isKindOfClass:[NSString class]] &&
            ([(NSString *)codec isEqualToString:@"hvc1"] || [(NSString *)codec isEqualToString:@"hevc"])) {
            NSMutableDictionary *m = [(NSDictionary *)ret mutableCopy];
            [m setObject:@"avc1" forKey:@"AVVideoCodecKey"];
            id cp = [m objectForKey:@"AVVideoCompressionPropertiesKey"];
            if ([cp isKindOfClass:[NSDictionary class]]) {
                NSMutableDictionary *mcp = [(NSDictionary *)cp mutableCopy];
                [mcp removeObjectForKey:@"ProfileLevel"];
                [mcp setObject:@(YES) forKey:@"RealTime"];
                [m setObject:mcp forKey:@"AVVideoCompressionPropertiesKey"];
                [mcp release];
            }
            static std::atomic<int> cnt{0};
            if (cnt.fetch_add(1) < 4) {
                nt01_cam_log("MOVIE_CODEC_SW hvc1 -> avc1 (realtime H.264)");
            }
            return [m autorelease];
        }
    }
    return ret;
}

static IMP g_orig_vcomp_set_cfg = nullptr;
static void hooked_vcomp_set_cfg(id self, SEL _cmd, id settings) {
    id useSettings = settings;
    if ([settings isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *m = [settings mutableCopy];
        id curCodec = [m objectForKey:@"AVVideoCodecKey"];
        if (!curCodec) curCodec = [m objectForKey:@"CodecType"];
        // Switch software-only HEVC ('hvc1') to NEON-accelerated H.264 ('avc1') for real-time 30fps recording
        if ([curCodec isKindOfClass:[NSString class]] &&
            ([(NSString *)curCodec isEqualToString:@"hvc1"] || [(NSString *)curCodec isEqualToString:@"hevc"])) {
            [m setObject:@"avc1" forKey:@"AVVideoCodecKey"];
        }
        id codecNum = [m objectForKey:@"CodecType"];
        if ([codecNum isKindOfClass:[NSNumber class]] && [(NSNumber *)codecNum unsignedIntValue] == 'hvc1') {
            [m setObject:@((uint32_t)'avc1') forKey:@"CodecType"];
        }
        id compProps = [m objectForKey:@"AVVideoCompressionPropertiesKey"];
        if ([compProps isKindOfClass:[NSDictionary class]]) {
            NSMutableDictionary *cp = [compProps mutableCopy];
            [cp removeObjectForKey:@"ProfileLevel"];
            [cp setObject:@(YES) forKey:@"RealTime"];
            [m setObject:cp forKey:@"AVVideoCompressionPropertiesKey"];
            [cp release];
        }
        nt01_cam_log("VCOMP_CFG keys=%s", [[[m allKeys] componentsJoinedByString:@","] UTF8String]);
        useSettings = [m autorelease];
    }
    if (g_orig_vcomp_set_cfg) {
        reinterpret_cast<void (*)(id, SEL, id)>(g_orig_vcomp_set_cfg)(self, _cmd, useSettings);
    }
}

static IMP g_orig_vcomp_render = nullptr;
static std::atomic<uint64_t> g_vcomp_in_cnt{0};
static void hooked_vcomp_render(id self, SEL _cmd, id sbuf, id input) {
    uint64_t n = g_vcomp_in_cnt.fetch_add(1) + 1;
    if (n <= 5 || (n % 30) == 0) {
        CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
        CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : nullptr;
        CMFormatDescriptionRef fd = sb ? CMSampleBufferGetFormatDescription(sb) : nullptr;
        uint32_t mt = fd ? (uint32_t)CMFormatDescriptionGetMediaType(fd) : 0u;
        uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
        nt01_cam_log("VCOMP_IN n=%llu mt=0x%08x sub=0x%08x pb=%ux%u",
                     (unsigned long long)n, mt, sub,
                     pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                     pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u);
    }
    if (g_orig_vcomp_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_vcomp_render)(self, _cmd, sbuf, input);
    }
}

static IMP g_orig_qt_render = nullptr;
static std::atomic<void *> g_qt_node{nullptr};
static std::atomic<uint64_t> g_qt_all_cnt{0};
static std::atomic<uint64_t> g_qt_vid_frames{0};
static std::atomic<uint64_t> g_qt_vid_bytes{0};
static double g_qt_first_host = 0.0;
static double g_qt_last_host = 0.0;

static pthread_mutex_t g_avw_lock = PTHREAD_MUTEX_INITIALIZER;
static AVAssetWriter *g_avw_writer = nil;
static AVAssetWriterInput *g_avw_vinput = nil;
static bool g_avw_started = false;
static char g_avw_path[256] = {0};
static uint64_t g_avw_appended = 0;

static void avw_append_video_sample(CMSampleBufferRef sb, CMFormatDescriptionRef fd) {
    pthread_mutex_lock(&g_avw_lock);
    if (!g_avw_writer) {
        static std::atomic<uint32_t> movSeq{1};
        char path[256] = {0};
        pthread_mutex_lock(&g_movie_path_lock);
        strlcpy(path, g_last_movie_path, sizeof(path));
        pthread_mutex_unlock(&g_movie_path_lock);
        if (!path[0]) {
            (void)mkdir("/var/mobile/Media/DCIM", 0755);
            (void)mkdir("/var/mobile/Media/DCIM/100APPLE", 0755);
            snprintf(path, sizeof(path), "/var/mobile/Media/DCIM/100APPLE/IMG_%04u.MOV",
                     movSeq.fetch_add(1));
        }
        unlink(path);
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
        NSError *err = nil;
        AVAssetWriter *w = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeQuickTimeMovie error:&err];
        if (!w || err) {
            nt01_cam_log("AVW_INIT_ERR path=%s err=%ld", path, err ? (long)[err code] : -1L);
            if (w) [w release];
            pthread_mutex_unlock(&g_avw_lock);
            return;
        }
        AVAssetWriterInput *vi = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo
                                                                outputSettings:nil
                                                              sourceFormatHint:fd];
        vi.expectsMediaDataInRealTime = YES;
        if ([w canAddInput:vi]) {
            [w addInput:vi];
            if ([w startWriting]) {
                CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
                if (!CMTIME_IS_NUMERIC(pts)) pts = CMClockGetTime(CMClockGetHostTimeClock());
                [w startSessionAtSourceTime:pts];
                g_avw_writer = w;
                g_avw_vinput = vi;
                g_avw_started = true;
                g_avw_appended = 0;
                strlcpy(g_avw_path, path, sizeof(g_avw_path));
                nt01_cam_log("AVW_START ok=1 path=%s", path);
            } else {
                nt01_cam_log("AVW_START_FAIL err=%ld", w.error ? (long)[w.error code] : -1L);
                [vi release];
                [w release];
            }
        } else {
            nt01_cam_log("AVW_ADD_FAIL");
            [vi release];
            [w release];
        }
    }
    if (g_avw_writer && g_avw_vinput && g_avw_started) {
        if ([g_avw_vinput isReadyForMoreMediaData]) {
            if ([g_avw_vinput appendSampleBuffer:sb]) {
                g_avw_appended++;
            }
        }
    }
    pthread_mutex_unlock(&g_avw_lock);
}

static void hooked_qt_render(id self, SEL _cmd, id sbuf, id input) {
    g_qt_node.store((__bridge void *)self);
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    uint64_t allN = g_qt_all_cnt.fetch_add(1) + 1;
    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        FourCharCode mt = fd ? CMFormatDescriptionGetMediaType(fd) : 0;
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
        size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
        if (allN <= 6) {
            uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
            CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
            nt01_cam_log("QT_IN n=%llu mt=0x%08x sub=0x%08x bb=%zu pb=%d",
                         (unsigned long long)allN, (uint32_t)mt, sub, len, pb ? 1 : 0);
        }
        if (mt == kCMMediaType_Video && len > 0 && g_video_rec_active.load()) {
            avw_append_video_sample(sb, fd);
            uint64_t n = g_qt_vid_frames.fetch_add(1) + 1;
            uint64_t tot = g_qt_vid_bytes.fetch_add(len) + len;
            double now = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
            if (n == 1) g_qt_first_host = now;
            g_qt_last_host = now;
            if (n == 1 || (n % 30) == 0) {
                double dt = now - g_qt_first_host;
                double fps = (dt > 0.05 && n > 1) ? ((double)(n - 1) / dt) : 0.0;
                uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
                CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
                nt01_cam_log("MOVIE_REC frames=%llu codec=0x%08x %dx%d frameBytes=%zu totBytes=%llu fps=%.1f",
                             (unsigned long long)n, sub, (int)d.width, (int)d.height,
                             len, (unsigned long long)tot, fps);
            }
        }
    }
    if (g_orig_qt_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_qt_render)(self, _cmd, sbuf, input);
    }
}

static void *video_finish_check_thread(void *arg) {
    (void)arg;
    // Allow trailing H.264 frames to flush from BWVideoCompressorNode (~1.2s)
    usleep(1500000);
    AVAssetWriter *w = nil;
    AVAssetWriterInput *vi = nil;
    char wpath[256] = {0};
    uint64_t appended = 0;
    pthread_mutex_lock(&g_avw_lock);
    w = g_avw_writer;
    vi = g_avw_vinput;
    g_avw_writer = nil;
    g_avw_vinput = nil;
    g_avw_started = false;
    appended = g_avw_appended;
    strlcpy(wpath, g_avw_path, sizeof(wpath));
    g_avw_path[0] = '\0';
    pthread_mutex_unlock(&g_avw_lock);

    if (w && vi) {
        [vi markAsFinished];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [w finishWritingWithCompletionHandler:^{
            dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
        long st = (long)w.status;
        long errCode = w.error ? (long)[w.error code] : 0L;
        [vi release];
        [w release];
        struct stat mst = {};
        int mstat = (wpath[0] ? stat(wpath, &mst) : -1);
        uint8_t mhdr[12] = {};
        if (mstat == 0) {
            FILE *fp = fopen(wpath, "rb");
            if (fp) { (void)fread(mhdr, 1, 12, fp); fclose(fp); }
            // Also persist a copy in /var/mobile/Media/DCIM/100APPLE/ so photos & videos share DCIM/100APPLE.
            static std::atomic<uint32_t> dcimMovSeq{1};
            (void)mkdir("/var/mobile/Media/DCIM", 0755);
            if (mkdir("/var/mobile/Media/DCIM/100APPLE", 0755) == 0 || errno == EEXIST) {
                char dstPath[256];
                snprintf(dstPath, sizeof(dstPath), "/var/mobile/Media/DCIM/100APPLE/VID_%04u.MOV",
                         dcimMovSeq.fetch_add(1));
                if (link(wpath, dstPath) != 0) {
                    FILE *sf = fopen(wpath, "rb");
                    FILE *df = sf ? fopen(dstPath, "wb") : nullptr;
                    if (sf && df) {
                        uint8_t buf[65536];
                        size_t nr;
                        while ((nr = fread(buf, 1, sizeof(buf), sf)) > 0) {
                            (void)fwrite(buf, 1, nr, df);
                        }
                    }
                    if (df) fclose(df);
                    if (sf) fclose(sf);
                }
            }
        }
        pthread_mutex_lock(&g_movie_path_lock);
        g_last_movie_path[0] = '\0';
        pthread_mutex_unlock(&g_movie_path_lock);
        uint64_t frames = g_qt_vid_frames.load();
        uint64_t totBytes = g_qt_vid_bytes.load();
        double dt = g_qt_last_host - g_qt_first_host;
        double fps = (dt > 0.05 && frames > 1) ? ((double)(frames - 1) / dt) : 0.0;
        nt01_cam_log("MOVIE_SAVED_OK status=%ld err=%ld appended=%llu frames=%llu totBytes=%llu dur=%.2f fps=%.1f stat=%d diskSize=%lld hdr=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x path=%s",
                     st, errCode, (unsigned long long)appended, (unsigned long long)frames,
                     (unsigned long long)totBytes, dt, fps, mstat, (long long)mst.st_size,
                     mhdr[0], mhdr[1], mhdr[2], mhdr[3], mhdr[4], mhdr[5],
                     mhdr[6], mhdr[7], mhdr[8], mhdr[9], mhdr[10], mhdr[11],
                     wpath[0] ? wpath : "-");
    } else {
        nt01_cam_log("MOVIE_SAVED_NONE frames=%llu", (unsigned long long)g_qt_vid_frames.load());
    }
    g_qt_vid_frames.store(0);
    g_qt_vid_bytes.store(0);
    dcim_scan_thread(nullptr);
    return nullptr;
}

static void nt01_schedule_video_finish_check(void) {
    pthread_t vt;
    if (pthread_create(&vt, nullptr, video_finish_check_thread, nullptr) == 0) {
        pthread_detach(vt);
    }
}

static IMP g_orig_qt_finish = nullptr;
static void hooked_qt_finish(id self, SEL _cmd, id settings, int err) {
    const char *path = "-";
    struct stat st = {};
    int statRc = -1;
    uint8_t hdr[12] = {};
    if (settings && [settings respondsToSelector:sel_registerName("outputURL")]) {
        NSURL *u = reinterpret_cast<NSURL *(*)(id, SEL)>(objc_msgSend)(settings, sel_registerName("outputURL"));
        if ([u isKindOfClass:[NSURL class]] && [u path]) {
            path = [[u path] UTF8String];
            statRc = stat(path, &st);
            if (statRc == 0) {
                FILE *fp = fopen(path, "rb");
                if (fp) {
                    (void)fread(hdr, 1, 12, fp);
                    fclose(fp);
                }
            }
        }
    }
    nt01_cam_log("MOVIE_SAVED err=%d stat=%d size=%lld frames=%llu totBytes=%llu hdr=%02x%02x%02x%02x%02x%02x%02x%02x path=%s",
                 err, statRc, (long long)st.st_size,
                 (unsigned long long)g_qt_vid_frames.load(),
                 (unsigned long long)g_qt_vid_bytes.load(),
                 hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7],
                 path ? path : "-");
    g_qt_vid_frames.store(0);
    g_qt_vid_bytes.store(0);
    if (g_orig_qt_finish) {
        reinterpret_cast<void (*)(id, SEL, id, int)>(g_orig_qt_finish)(self, _cmd, settings, err);
    }
}

static CVPixelBufferPoolRef g_iq_bgra_pool = nullptr;
static uint32_t g_iq_bgra_w = 0;
static uint32_t g_iq_bgra_h = 0;
static pthread_mutex_t g_iq_bgra_lock = PTHREAD_MUTEX_INITIALIZER;

static CVPixelBufferRef nv12_to_bgra_surface(CVImageBufferRef srcPb) {
    if (!srcPb) return nullptr;
    OSType pf = CVPixelBufferGetPixelFormatType(srcPb);
    if (pf != '420f' && pf != '420v') return nullptr;
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(srcPb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(srcPb);
    if (w == 0 || h == 0 || w > 4096) return nullptr;

    pthread_mutex_lock(&g_iq_bgra_lock);
    if (!g_iq_bgra_pool || g_iq_bgra_w != w || g_iq_bgra_h != h) {
        if (g_iq_bgra_pool) {
            CVPixelBufferPoolRelease(g_iq_bgra_pool);
            g_iq_bgra_pool = nullptr;
        }
        CFMutableDictionaryRef pbAttrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionaryRef emptyIo = CFDictionaryCreate(
            kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t iw = (int32_t)w, ih = (int32_t)h, ipf = kCVPixelFormatType_32BGRA;
        CFNumberRef nw = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iw);
        CFNumberRef nh = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ih);
        CFNumberRef npf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ipf);
        CFDictionarySetValue(pbAttrs, kCVPixelBufferWidthKey, nw);
        CFDictionarySetValue(pbAttrs, kCVPixelBufferHeightKey, nh);
        CFDictionarySetValue(pbAttrs, kCVPixelBufferPixelFormatTypeKey, npf);
        CFDictionarySetValue(pbAttrs, kCVPixelBufferIOSurfacePropertiesKey, emptyIo);
        CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, pbAttrs, &g_iq_bgra_pool);
        g_iq_bgra_w = w;
        g_iq_bgra_h = h;
        CFRelease(nw);
        CFRelease(nh);
        CFRelease(npf);
        CFRelease(emptyIo);
        CFRelease(pbAttrs);
    }
    CVPixelBufferRef dstPb = nullptr;
    if (g_iq_bgra_pool) {
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, g_iq_bgra_pool, &dstPb);
    }
    pthread_mutex_unlock(&g_iq_bgra_lock);
    if (!dstPb) return nullptr;

    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        if (CVPixelBufferLockBaseAddress(dstPb, 0) == kCVReturnSuccess) {
            const uint8_t *yBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 0));
            size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
            const uint8_t *uvBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 1));
            size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
            uint8_t *bgraBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(dstPb));
            size_t bgraStride = CVPixelBufferGetBytesPerRow(dstPb);
            if (yBase && uvBase && bgraBase) {
                uint8_t yRow0[4096], yRow1[4096], uvRow[4096];
                for (uint32_t y = 0; y + 1 < h; y += 2) {
                    memcpy(yRow0, yBase + (size_t)y * yStride, w);
                    memcpy(yRow1, yBase + (size_t)(y + 1) * yStride, w);
                    memcpy(uvRow, uvBase + (size_t)(y >> 1) * uvStride, w);
                    uint8_t *d0 = bgraBase + (size_t)y * bgraStride;
                    uint8_t *d1 = bgraBase + (size_t)(y + 1) * bgraStride;
                    for (uint32_t x = 0; x + 1 < w; x += 2) {
                        int U = (int)uvRow[x] - 128;
                        int V = (int)uvRow[x + 1] - 128;
                        int rv = (359 * V) >> 8;
                        int guv = (88 * U + 183 * V) >> 8;
                        int bu = (454 * U) >> 8;
                        auto wr = [&](uint8_t *p, int Y) {
                            int B = Y + bu;
                            int G = Y - guv;
                            int R = Y + rv;
                            p[0] = (uint8_t)(B < 0 ? 0 : (B > 255 ? 255 : B));
                            p[1] = (uint8_t)(G < 0 ? 0 : (G > 255 ? 255 : G));
                            p[2] = (uint8_t)(R < 0 ? 0 : (R > 255 ? 255 : R));
                            p[3] = 255;
                        };
                        wr(d0 + x * 4, (int)yRow0[x]);
                        wr(d0 + (x + 1) * 4, (int)yRow0[x + 1]);
                        wr(d1 + x * 4, (int)yRow1[x]);
                        wr(d1 + (x + 1) * 4, (int)yRow1[x + 1]);
                    }
                }
            }
            CVPixelBufferUnlockBaseAddress(dstPb, 0);
        }
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
    }
    set_attachment_if_key(dstPb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2);
    set_attachment_if_key(dstPb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2);
    return dstPb;
}

static IMP g_orig_iq_render = nullptr;
static void hooked_iq_render(id self, SEL _cmd, id sbuf, id input) {
    static std::atomic<uint64_t> cnt{0};
    uint64_t n = cnt.fetch_add(1) + 1;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : nullptr;
    CMSampleBufferRef bgraSb = nullptr;
    if (pb) {
        CVPixelBufferRef bgraPb = nv12_to_bgra_surface(pb);
        if (bgraPb) {
            CMVideoFormatDescriptionRef fdesc = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, bgraPb, &fdesc) == 0 && fdesc) {
                CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                CMSampleBufferGetSampleTimingInfo(sb, 0, &ti);
                ti.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
                CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, bgraPb, true, nullptr, nullptr, fdesc, &ti, &bgraSb);
                CFRelease(fdesc);
            }
            CVPixelBufferRelease(bgraPb);
            if (bgraSb) {
                CMPropagateAttachments(sb, bgraSb);
                sb = bgraSb;
                pb = CMSampleBufferGetImageBuffer(sb);
            }
        }
    }
    if (n == 1 || (n % 60) == 0) {
        IOSurfaceRef surf = pb ? CVPixelBufferGetIOSurface(pb) : nullptr;
        uint32_t slot = [self respondsToSelector:sel_registerName("imageQueueSlot")]
                            ? reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("imageQueueSlot"))
                            : 0;
        double ptsS = sb ? CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb)) : -1.0;
        double hostS = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
        uint32_t pbY = 0;
        if (pb && CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
            uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
            const uint8_t *yp = (const uint8_t *)(CVPixelBufferIsPlanar(pb)
                                                      ? CVPixelBufferGetBaseAddressOfPlane(pb, 0)
                                                      : CVPixelBufferGetBaseAddress(pb));
            size_t ys = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
                                                  : CVPixelBufferGetBytesPerRow(pb);
            if (yp && w > 0 && h > 0) {
                const uint8_t *row = yp + (h / 2) * ys;
                uint64_t sum = 0;
                uint32_t step = CVPixelBufferIsPlanar(pb) ? 4 : 16;
                uint32_t bpp = CVPixelBufferIsPlanar(pb) ? 1 : 4;
                uint32_t samples = 0;
                for (uint32_t x = 0; x < w * bpp; x += step) { sum += row[x]; samples++; }
                pbY = samples ? (uint32_t)(sum / samples) : 0;
            }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        nt01_cam_log("IQ_RENDER count=%llu %ux%u fmt=0x%08x ios=%d slot=%u pts=%.2f host=%.2f pbY=%u",
                     (unsigned long long)n,
                     pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                     pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u,
                     pb ? (unsigned)CVPixelBufferGetPixelFormatType(pb) : 0u,
                     surf ? 1 : 0, slot, ptsS, hostS, pbY);
    }
    if (g_orig_iq_render) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(g_orig_iq_render)(
            self, _cmd, bgraSb ? (__bridge id)bgraSb : sbuf, input);
    }
    if (bgraSb) CFRelease(bgraSb);
}

static void hooked_mps_encode_noop(id self, SEL _cmd, ...) {
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 10) {
        nt01_cam_log("MPS_BYPASS cls=%s sel=%s",
                     self ? class_getName(object_getClass(self)) : "nil",
                     _cmd ? sel_getName(_cmd) : "?");
    }
}

static bool g_mps_img_patched = false;
static void try_patch_mps_image(void) {
    if (g_mps_img_patched) return;
    Class mpsKernel = objc_getClass("MPSKernel");
    if (!mpsKernel) return;
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    int hooked = 0;
    for (unsigned int ci = 0; ci < ncls; ci++) {
        Class cls = clsList[ci];
        const char *img = class_getImageName(cls);
        if (!img || !strstr(img, "MPSImage")) continue;
        unsigned int mcnt = 0;
        if (Method *ms = class_copyMethodList(cls, &mcnt)) {
            for (unsigned int i = 0; i < mcnt; i++) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (nm && strncmp(nm, "encodeToCommandBuffer:", 22) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_mps_encode_noop));
                    hooked++;
                }
            }
            free(ms);
        }
    }
    free(clsList);
    if (hooked > 0) {
        g_mps_img_patched = true;
        nt01_cam_log("PATCHED_MPS_IMAGE methods=%d", hooked);
    }
}

static void hook_cmcapture_classes(void) {
    int visM = 0, visT = 0, qp = 0, gnr = 0, aud = 0, emit = 0;

    if (Class c = objc_getClass("FigVideoCaptureConnectionConfiguration")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("videoStabilizationMethod"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_vis_zero));
            visM = 1;
        }
        if (Method m = class_getInstanceMethod(c, sel_registerName("videoStabilizationType"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_vis_zero));
            visT = 1;
        }
    }
    if (Class c = objc_getClass("FigCaptureStillImageSettings")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("qualityPrioritization"))) {
            g_orig_still_qp = method_getImplementation(m);
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_still_qp));
            qp = 1;
        }
    }
    if (Class c = objc_getClass("BWGNRNode")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("renderSampleBuffer:forInput:"))) {
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_gnr_render));
            gnr = 1;
        }
    }
    if (Class c = objc_getClass("BWAudioSourceNode")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("start:"))) {
            g_orig_audio_start = method_getImplementation(m);
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_audio_start));
            aud = 1;
        }
        hook_method_checked(c, "stop:", reinterpret_cast<IMP>(&hooked_audio_stop), &g_orig_audio_stop);
    }
    if (Class c = objc_getClass("BWNodeOutput")) {
        if (Method m = class_getInstanceMethod(c, sel_registerName("emitSampleBuffer:"))) {
            g_orig_node_emit = method_getImplementation(m);
            method_setImplementation(m, reinterpret_cast<IMP>(&hooked_node_emit));
            emit = 1;
        }
        hook_method_checked(c, "emitNodeError:",
                            reinterpret_cast<IMP>(&hooked_node_err), &g_orig_node_err);
    }
    if (Class c = objc_getClass("FigCaptureSourceBackingsProvider")) {
        hook_method_checked(c, "initWithSourceInfoDictionaries:commonSettings:",
                            reinterpret_cast<IMP>(&hooked_backings_init), &g_orig_backings_init);
    }
    if (Class c = objc_getClass("FigCaptureSourceManager")) {
        hook_method_checked(c, "copySourcesWithType:clientAuditToken:clientIsBincompat:",
                            reinterpret_cast<IMP>(&hooked_copy_sources), &g_orig_copy_sources);
    }
    if (Class c = objc_getClass("BWFigCaptureDeviceVendor")) {
        hook_method_checked(c, "prewarmDefaultVideoDeviceForPID:completionHandler:",
                            reinterpret_cast<IMP>(&hooked_prewarm), &g_orig_prewarm);
        hook_method_checked(c, "copyDeviceWithID:forClient:informClientWhenDeviceAvailableAgain:error:",
                            reinterpret_cast<IMP>(&hooked_copy_dev), &g_orig_copy_dev);
        hook_method_checked(c, "copyStreamsFromDevice:positions:deviceTypes:deviceClientPriority:allowsStreamControlLoss:error:",
                            reinterpret_cast<IMP>(&hooked_copy_streams), &g_orig_copy_str);
    }
    if (Class c = objc_getClass("BWFigCaptureDevice")) {
        hook_method_checked(c, "copyStreamsWithPortTypes:error:",
                            reinterpret_cast<IMP>(&hooked_dev_copy_streams), &g_orig_dev_copy_str);
    }
    if (Class c = objc_getClass("BWMultiStreamCameraSourceNode")) {
        hook_method_checked(c, "configure:",
                            reinterpret_cast<IMP>(&hooked_mscsn_cfg), &g_orig_mscsn_cfg);
        hook_method_checked(c, "_updateOutputRequirements",
                            reinterpret_cast<IMP>(&hooked_mscsn_req), &g_orig_mscsn_req);
        hook_method_checked(c, "_updateGDCStrengthAndBaseZoomFactorAfterGDC",
                            reinterpret_cast<IMP>(&hooked_mscsn_gdc), &g_orig_mscsn_gdc);
        hook_method_checked(c, "prepareForCurrentConfigurationToBecomeLive",
                            reinterpret_cast<IMP>(&hooked_mscsn_prepare), &g_orig_mscsn_prepare);
        hook_method_checked(c, "allocateOrReuseBufferPoolsFromSourceNode:",
                            reinterpret_cast<IMP>(&hooked_alloc_pools), &g_orig_alloc_pools);
        hook_method_checked(c, "start:",
                            reinterpret_cast<IMP>(&hooked_mscsn_start), &g_orig_mscsn_start);
    }
    if (Class c = objc_getClass("BWCoreImageFilterRenderer")) {
        hook_class_method_checked(c, "prewarmCoreImageSDOFRenderingFilter",
                                  reinterpret_cast<IMP>(&hooked_skip_prewarm_sdof), nullptr);
        hook_class_method_checked(c, "_prewarmCoreImagePortraitFilterV1",
                                  reinterpret_cast<IMP>(&hooked_skip_prewarm_v1), nullptr);
        hook_class_method_checked(c, "prewarmPortraitFilterVersion:semanticStyleFilters:",
                                  reinterpret_cast<IMP>(&hooked_skip_prewarm_portrait), nullptr);
    }
    if (Class c = objc_getClass("FigCapturePipeline")) {
        hook_method_checked(c, "initWithGraph:name:",
                            reinterpret_cast<IMP>(&hooked_pipe_init), &g_orig_pipe_init);
    }
    if (Class c = objc_getClass("FigCaptureSinkPipeline")) {
        hook_method_checked(c, "initWithGraph:name:sinkID:",
                            reinterpret_cast<IMP>(&hooked_sink_pipe_init), &g_orig_sink_pipe_init);
    }
    if (Class c = objc_getClass("FigCaptureSessionPreviewSinkPipeline")) {
        hook_method_checked(c, "dealloc",
                            reinterpret_cast<IMP>(&hooked_prev_dealloc), &g_orig_prev_dealloc);
    }
    if (Class c = objc_getClass("FigCapturePhotonicEngineSinkPipeline")) {
        unsigned int nm = 0;
        if (Method *ms = class_copyMethodList(c, &nm)) {
            for (unsigned int i = 0; i < nm; i++) {
                const char *sn = sel_getName(method_getName(ms[i]));
                if (sn && (strncmp(sn, "init", 4) == 0 || strstr(sn, "build") || strstr(sn, "Build"))) {
                    nt01_cam_log("PE_PIPE_METH %s", sn);
                }
            }
            free(ms);
        }
    }
    if (Class c = objc_getClass("FigCapturePhotonicEngineSinkPipelineConfiguration")) {
        hook_method_checked(c, "setSfhrMode:",
                            reinterpret_cast<IMP>(&hooked_pe_set_sfhr), &g_orig_pe_set_sfhr);
        hook_method_checked(c, "setSoftISPSupported:",
                            reinterpret_cast<IMP>(&hooked_pe_set_softisp), &g_orig_pe_set_softisp);
        hook_method_checked(c, "setCameraInfoByPortType:",
                            reinterpret_cast<IMP>(&hooked_pe_set_caminfo), &g_orig_pe_set_caminfo);
        hook_method_checked(c, "setOptimizedUltraHighResolutionProcessingWithAspectRatioCropSupported:",
                            reinterpret_cast<IMP>(&hooked_pe_set_optuhr), &g_orig_pe_set_optuhr);
        hook_method_checked(c, "setSecureSigningPhotoCaptureSupportEnabled:",
                            reinterpret_cast<IMP>(&hooked_pe_set_secsign), &g_orig_pe_set_secsign);
        if (Method m = class_getInstanceMethod(c, sel_registerName("dealloc"))) {
            g_orig_pe_cfg_dealloc = method_getImplementation(m);
            if (!class_addMethod(c, sel_registerName("dealloc"),
                                 reinterpret_cast<IMP>(&hooked_pe_cfg_dealloc), "v@:")) {
                method_setImplementation(m, reinterpret_cast<IMP>(&hooked_pe_cfg_dealloc));
            }
        }
    }
    if (Class c = objc_getClass("BWFigVideoCaptureDevice")) {
        hook_method_checked(c, "cameraInfoByPortTypeIncludingLSCGains:includeCameraInfoForSensorRawProcessing:",
                            reinterpret_cast<IMP>(&hooked_caminfo_lsc), &g_orig_caminfo_lsc);
        hook_method_checked(c, "sensorRawPixelFormat",
                            reinterpret_cast<IMP>(&hooked_dev_raw_fmt), &g_orig_dev_raw_fmt);
    }
    if (Class c = objc_getClass("NSError")) {
        hook_method_checked(c, "initWithDomain:code:userInfo:",
                            reinterpret_cast<IMP>(&hooked_nserr_init), &g_orig_nserr_init);
    }
    if (Class nsObj = objc_getClass("NSObject")) {
        if (Method m = class_getClassMethod(nsObj, sel_registerName("allocWithZone:"))) {
            g_orig_nsobject_alloc = method_getImplementation(m);
        }
    }
    if (Class c = objc_getClass("FigCaptureSessionConfiguration")) {
        hook_method_checked(c, "sinkConfigurations",
                            reinterpret_cast<IMP>(&hooked_sess_sinks), &g_orig_sess_sinks);
        hook_method_checked(c, "sourceConfigurations",
                            reinterpret_cast<IMP>(&hooked_sess_srcs), &g_orig_sess_srcs);
    }
    if (g_orig_nsobject_alloc) {
        unsigned int ncls = 0;
        if (Class *clsList = objc_copyClassList(&ncls)) {
            int hookedSink = 0;
            for (unsigned int i = 0; i < ncls; i++) {
                const char *cn = class_getName(clsList[i]);
                if (!cn) continue;
                size_t len = strlen(cn);
                bool isPipe = (strncmp(cn, "FigCapture", 10) == 0 && len > 8 &&
                               strcmp(cn + len - 8, "Pipeline") == 0 &&
                               strcmp(cn, "FigCapturePipeline") != 0 &&
                               strcmp(cn, "FigCaptureSinkPipeline") != 0 &&
                               strcmp(cn, "FigCaptureSourcePipeline") != 0);
                bool isPipeCfg = (strncmp(cn, "FigCapture", 10) == 0 && len > 21 &&
                                  strcmp(cn + len - 21, "PipelineConfiguration") == 0);
                if (isPipe || isPipeCfg) {
                    Class meta = object_getClass(clsList[i]);
                    if (meta) {
                        class_addMethod(meta, sel_registerName("allocWithZone:"),
                                        reinterpret_cast<IMP>(&hooked_sink_alloc), "@@:^{_NSZone=}");
                        hookedSink++;
                    }
                }
            }
            free(clsList);
            nt01_cam_log("HOOKED_SINK_ALLOC count=%d", hookedSink);
        }
    }
    if (Class c = objc_getClass("BWNodeConnection")) {
        hook_method_checked(c, "resolveCommonBufferFormat",
                            reinterpret_cast<IMP>(&hooked_conn_resolve), &g_orig_conn_resolve);
    }
    if (Class c = objc_getClass("BWVideoFormat")) {
        hook_class_method_checked(c, "formatByResolvingRequirements:",
                                  reinterpret_cast<IMP>(&hooked_fmt_resolve), &g_orig_fmt_resolve);
        hook_class_method_checked(c, "formatByResolvingRequirements:printErrors:",
                                  reinterpret_cast<IMP>(&hooked_fmt_resolve2), &g_orig_fmt_resolve2);
        hook_class_method_checked(c, "pixelBufferAttachmentsForColorSpaceProperties:",
                                  reinterpret_cast<IMP>(&hooked_pba_for_cs), &g_orig_pba_for_cs);
    }
    if (Class c = objc_getClass("BWPixelTransferNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_ptn_render), &g_orig_ptn_render);
        hook_method_checked(c, "setOutputPixelFormat:",
                            reinterpret_cast<IMP>(&hooked_ptn_set_fmt), &g_orig_ptn_set_fmt);
    }
    if (Class c = objc_getClass("BWStillImageCoordinatorNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_sic_render), &g_orig_sic_render);
        hook_method_checked(c, "captureStillImageNowWithSettings:",
                            reinterpret_cast<IMP>(&hooked_sic_cap), &g_orig_sic_cap);
        if (!g_orig_sic_cap) {
            hook_method_checked(c, "initiateCaptureNowWithSettings:",
                                reinterpret_cast<IMP>(&hooked_sic_cap), &g_orig_sic_cap);
        }
    }
    if (Class c = objc_getClass("BWPhotonicEngineNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_pe_render), &g_orig_pe_render);
    }
    if (Class c = objc_getClass("BWStillImageTurnstileNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_turnstile_render), &g_orig_turnstile_render);
    }
    if (Class c = objc_getClass("BWPhotoEncoderNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_penc_render), &g_orig_penc_render);
    }
    if (Class c = objc_getClass("BWStillImageSampleBufferSinkNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_sis_render), &g_orig_sis_render);
    }
    if (Class c = objc_getClass("FigCaptureIrisStillImageSettings")) {
        hook_method_checked(c, "movieMode",
                            reinterpret_cast<IMP>(&hooked_iris_movie_mode_zero), nullptr);
        hook_method_checked(c, "setMovieMode:",
                            reinterpret_cast<IMP>(&hooked_iris_set_movie_mode), &g_orig_iris_set_mm);
    }
    if (Class c = objc_getClass("BWFileCoordinatorNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_fcoord_render), &g_orig_fcoord_render);
    }
    if (Class c = objc_getClass("FigCaptureMovieFileRecordingSettings")) {
        hook_method_checked(c, "videoSettings",
                            reinterpret_cast<IMP>(&hooked_movie_vid_settings), &g_orig_movie_vid_settings);
    }
    if (Class c = objc_getClass("BWVideoCompressorNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_vcomp_render), &g_orig_vcomp_render);
        hook_method_checked(c, "setCompressionSettings:",
                            reinterpret_cast<IMP>(&hooked_vcomp_set_cfg), &g_orig_vcomp_set_cfg);
    }
    if (Class c = objc_getClass("BWQuickTimeMovieFileSinkNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_qt_render), &g_orig_qt_render);
        hook_method_checked(c, "_preprocessingForEndingRecordingWithSettings:error:",
                            reinterpret_cast<IMP>(&hooked_qt_finish), &g_orig_qt_finish);
    }
    const Nt01DeviceCameraProfile *prof = nt01_active_camera_profile();
    nt01_cam_log("CAM_PROFILE dev=%s model=%s sensors=%u bgra=%d swPhoto=%d h264Rec=%d",
                 prof->deviceName, prof->appleModelId, prof->sensorCount,
                 prof->bgraPreviewRequired ? 1 : 0,
                 prof->swPhotoEncoderEnabled ? 1 : 0,
                 prof->realtimeH264MovieRec ? 1 : 0);
    if (Class c = objc_getClass("BWImageQueueSinkNode")) {
        hook_method_checked(c, "renderSampleBuffer:forInput:",
                            reinterpret_cast<IMP>(&hooked_iq_render), &g_orig_iq_render);
    }
    if (Class c = objc_getClass("BWGraph")) {
        hook_method_checked(c, "addNode:error:",
                            reinterpret_cast<IMP>(&hooked_bwgraph_add_node), &g_orig_bwgraph_add_node);
        hook_method_checked(c, "connectOutput:toInput:pipelineStage:",
                            reinterpret_cast<IMP>(&hooked_bwgraph_connect), &g_orig_bwgraph_connect);
        hook_method_checked(c, "commitConfigurationWithID:error:",
                            reinterpret_cast<IMP>(&hooked_bwgraph_commit), &g_orig_bwgraph_commit);
        hook_method_checked(c, "start:",
                            reinterpret_cast<IMP>(&hooked_bwgraph_start), &g_orig_bwgraph_start);
    }
    if (Class c = objc_getClass("FigCaptureCameraSourcePipeline")) {
        hook_method_checked(
            c,
            "_buildMultiStreamCameraSourcePipeline:graph:renderDelegate:fastModeSwitch:rtscProcessorsBySourceDeviceType:inferenceScheduler:",
            reinterpret_cast<IMP>(&hooked_build_mscsn), &g_orig_build_mscsn);
    }
    if (Class c = objc_getClass("FigCaptureSourceVideoFormat")) {
        hook_method_checked(c, "configureForSoftISPSupport",
                            reinterpret_cast<IMP>(&hooked_return_no), nullptr);
    }
    if (Class c = objc_getClass("FigCaptureCameraSourcePipelineConfiguration")) {
        hook_method_checked(c, "softISPEnabled",
                            reinterpret_cast<IMP>(&hooked_return_no), nullptr);
    }
    typedef CFStringRef (*ModelFn)(void);
    if (ModelFn mfn = reinterpret_cast<ModelFn>(dlsym(RTLD_DEFAULT, "FigCaptureGetModelSpecificName"))) {
        CFStringRef m = mfn();
        char mbuf[64] = {};
        if (m) CFStringGetCString(m, mbuf, sizeof(mbuf), kCFStringEncodingUTF8);
        nt01_cam_log("MODEL_NAME=%s", mbuf[0] ? mbuf : "(null)");
    }
    nt01_cam_log("HOOKED_CMCAPTURE vis=%d/%d qp=%d gnr=%d aud=%d emit=%d dbg=%d%d%d%d%d%d",
                 visM, visT, qp, gnr, aud, emit,
                 g_orig_backings_init ? 1 : 0, g_orig_copy_sources ? 1 : 0,
                 g_orig_prewarm ? 1 : 0, g_orig_copy_dev ? 1 : 0,
                 g_orig_copy_str ? 1 : 0, g_orig_dev_copy_str ? 1 : 0);
}

static void try_hook_vendor_class(void) {
    pthread_mutex_lock(&g_hook_lock);
    if (g_hooked) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    Class cls = objc_getClass("BWFigCaptureDeviceVendor");
    if (!cls) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    Method m0 = class_getClassMethod(cls, sel_registerName("sharedCaptureDeviceVendor"));
    if (m0) method_setImplementation(m0, reinterpret_cast<IMP>(&hooked_shared_vendor));

    Method m1 = class_getClassMethod(cls, sel_registerName("sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:"));
    if (m1) method_setImplementation(m1, reinterpret_cast<IMP>(&hooked_shared_vendor_with_fn));

    Method m2 = class_getClassMethod(cls, sel_registerName("sharedCaptureDeviceVendorWithDeviceCreateFunction:"));
    if (m2) method_setImplementation(m2, reinterpret_cast<IMP>(&hooked_shared_vendor_with_fn));

    hook_cmcapture_classes();
    register_hevc_encoder();
    try_patch_mps_image();

    g_hooked = true;
    pthread_mutex_unlock(&g_hook_lock);
    nt01_cam_log("HOOKED_VENDOR m0=%d m1=%d m2=%d", m0 ? 1 : 0, m1 ? 1 : 0, m2 ? 1 : 0);
}

static void try_patch_nb_metal_compat(void) {
    pthread_mutex_lock(&g_hook_lock);
    if (g_nb_fc_patched) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    Class fc = objc_getClass("NBFunctionConstant");
    if (!fc) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    int added = 0;
    SEL reqSel = sel_registerName("required");
    if (!class_getInstanceMethod(fc, reqSel)) {
        added = class_addMethod(fc, reqSel, reinterpret_cast<IMP>(&hooked_nb_fc_required), "B@:") ? 1 : 0;
    }
    g_nb_fc_patched = true;
    pthread_mutex_unlock(&g_hook_lock);
    nt01_cam_log("PATCHED_NB_FC required=%d", added);
}

static id hooked_return_nil(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
    return nil;
}

static int hooked_return_zero_int(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
    return 0;
}

static void patch_image_classes_no_init(const char *substr, const char *tag) {
    if (!substr) return;
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    int matched = 0, hookedInst = 0, hookedCls = 0;
    for (unsigned int ci = 0; ci < ncls; ci++) {
        Class cls = clsList[ci];
        const char *img = class_getImageName(cls);
        if (!img || !strstr(img, substr)) continue;
        matched++;
        unsigned int mcnt = 0;
        if (Method *ms = class_copyMethodList(cls, &mcnt)) {
            for (unsigned int i = 0; i < mcnt; i++) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (!nm) continue;
                if (strncmp(nm, "init", 4) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_return_nil));
                    hookedInst++;
                } else if (strncmp(nm, "prewarm", 7) == 0 ||
                           strncmp(nm, "allocate", 8) == 0 ||
                           strncmp(nm, "prepare", 7) == 0 ||
                           strncmp(nm, "setup", 5) == 0 ||
                           strncmp(nm, "enableFGBlur", 12) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_return_zero_int));
                    hookedInst++;
                }
            }
            free(ms);
        }
        if (Class meta = object_getClass(cls)) {
            unsigned int ccnt = 0;
            if (Method *cms = class_copyMethodList(meta, &ccnt)) {
                for (unsigned int i = 0; i < ccnt; i++) {
                    const char *nm = sel_getName(method_getName(cms[i]));
                    if (!nm) continue;
                    if (strncmp(nm, "prewarm", 7) == 0) {
                        method_setImplementation(cms[i], reinterpret_cast<IMP>(&hooked_return_zero_int));
                        hookedCls++;
                    }
                }
                free(cms);
            }
        }
    }
    free(clsList);
    nt01_cam_log("PATCHED_IMG %s classes=%d inst=%d cls=%d", tag, matched, hookedInst, hookedCls);
}

static bool g_m2a_lib_patched = false;
static bool g_sdof_img_patched = false;
static bool g_ccportrait_img_patched = false;

static id hooked_m2a_new_fn_pl(id self, SEL _cmd, id name, id constants, id pipelineLib, NSError **errOut) {
    (void)_cmd;
    (void)pipelineLib;
    SEL s = sel_registerName("newFunctionWithName:constantValues:error:");
    return reinterpret_cast<id (*)(id, SEL, id, id, NSError **)>(objc_msgSend)(self, s, name, constants, errOut);
}

static void try_patch_m2a_library(void) {
    pthread_mutex_lock(&g_hook_lock);
    if (g_m2a_lib_patched) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    Class libCls = objc_getClass("M2ALibrary");
    if (!libCls) {
        pthread_mutex_unlock(&g_hook_lock);
        return;
    }
    SEL s = sel_registerName("newFunctionWithName:constantValues:pipelineLibrary:error:");
    int added = 0;
    if (!class_getInstanceMethod(libCls, s)) {
        added = class_addMethod(libCls, s, reinterpret_cast<IMP>(&hooked_m2a_new_fn_pl), "@@:@@@^^@") ? 1 : 0;
    }
    g_m2a_lib_patched = true;
    pthread_mutex_unlock(&g_hook_lock);
    nt01_cam_log("PATCHED_M2A_LIB added=%d", added);
}

static void scan_dyld_images_for_sdof(void) {
    if (g_sdof_img_patched && g_ccportrait_img_patched) return;
    uint32_t cnt = _dyld_image_count();
    for (uint32_t i = 0; i < cnt; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (!g_sdof_img_patched && strstr(name, "SDOFRendering")) {
            g_sdof_img_patched = true;
            patch_image_classes_no_init("SDOFRendering", "SDOF");
        } else if (!g_ccportrait_img_patched && strstr(name, "CCPortrait")) {
            g_ccportrait_img_patched = true;
            patch_image_classes_no_init("CCPortrait", "CCPortrait");
        }
    }
}

static void on_dyld_image_added(const struct mach_header *mh, intptr_t slide) {
    (void)mh;
    (void)slide;
    if (!g_hooked) try_hook_vendor_class();
    if (!g_nb_fc_patched) try_patch_nb_metal_compat();
    if (!g_m2a_lib_patched) try_patch_m2a_library();
    if (!g_mps_img_patched) try_patch_mps_image();
    if (!g_sdof_img_patched || !g_ccportrait_img_patched) scan_dyld_images_for_sdof();
}

static int clear_pref_domain(CFStringRef appID, CFStringRef user, CFStringRef host) {
    CFArrayRef keys = CFPreferencesCopyKeyList(appID, user, host);
    int n = keys ? static_cast<int>(CFArrayGetCount(keys)) : 0;
    if (keys && n > 0) {
        CFPreferencesSetMultiple(nullptr, keys, appID, user, host);
    }
    if (keys) CFRelease(keys);
    CFPreferencesSynchronize(appID, user, host);
    return n;
}

static void wipe_volatile_camera_cache(void) {
    CFStringRef domain = CFSTR("com.apple.cameracapture.volatile");
    int k0 = clear_pref_domain(domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int k1 = clear_pref_domain(domain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    int k2 = clear_pref_domain(domain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    int u0 = unlink("/private/var/mobile/Library/Preferences/com.apple.cameracapture.volatile.plist");
    int u1 = unlink("/private/var/root/Library/Preferences/com.apple.cameracapture.volatile.plist");
    nt01_cam_log("VOLATILE_WIPE keys=%d/%d/%d unlink=%d/%d", k0, k1, k2, u0, u1);
}

static void nt01_cam_log_crash(const char *msg) {
    if (g_conn == MACH_PORT_NULL) return;
    char buf[240];
    size_t n = strnlen(msg, sizeof(buf) - 1);
    memcpy(buf, msg, n);
    buf[n] = '\0';
    IOConnectCallStructMethod(g_conn, kNt01CamSelLog, buf, n + 1, nullptr, nullptr);
}

static void log_backtrace_crash(const char *tag) {
    void *frames[16];
    int cnt = backtrace(frames, 16);
    char line[236];
    snprintf(line, sizeof(line), "%s frames=%d", tag, cnt);
    nt01_cam_log_crash(line);
    for (int i = 0; i < cnt; i++) {
        Dl_info info = {};
        if (dladdr(frames[i], &info)) {
            const char *fn = info.dli_fname ? strrchr(info.dli_fname, '/') : nullptr;
            const char *img = fn ? (fn + 1) : (info.dli_fname ? info.dli_fname : "?");
            const char *sym = info.dli_sname ? info.dli_sname : "?";
            long off = static_cast<const char *>(frames[i]) - static_cast<const char *>(info.dli_fbase);
            long soff = info.dli_saddr
                            ? (static_cast<const char *>(frames[i]) - static_cast<const char *>(info.dli_saddr))
                            : 0;
            snprintf(line, sizeof(line), "ABRT_BT[%d] %s+0x%lx %s+0x%lx", i, img, off, sym, soff);
        } else {
            snprintf(line, sizeof(line), "ABRT_BT[%d] %p", i, frames[i]);
        }
        nt01_cam_log_crash(line);
    }
}

static void on_uncaught_exception(NSException *exc) {
    const char *nm = [[exc name] UTF8String];
    const char *rs = [[exc reason] UTF8String];
    char line[236];
    snprintf(line, sizeof(line), "ABRT_EXC name=%s reason=%s", nm ? nm : "?", rs ? rs : "?");
    nt01_cam_log_crash(line);
    log_backtrace_crash("ABRT_EXC_BT");
}

static std::atomic<int> g_crash_entered{0};

static void on_crash_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    if (g_crash_entered.exchange(1) != 0) {
        _exit(128 + sig);
    }
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "CRASH_SIG sig=%d code=%d addr=%p",
             sig, si ? si->si_code : 0, si ? si->si_addr : nullptr);
    nt01_cam_log_crash(hdr);
    log_backtrace_crash("SIG_CAUGHT");
    signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(sig);
    _exit(128 + sig);
}

static void install_crash_diagnostics(void) {
    NSSetUncaughtExceptionHandler(&on_uncaught_exception);
    struct sigaction sa = {};
    sa.sa_sigaction = on_crash_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGTRAP, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}

static IMP g_orig_bundle_load = nullptr;
static IMP g_orig_bundle_load_err = nullptr;

static bool is_blocked_bundle(id self) {
    if (!self) return false;
    NSString *path = [(NSBundle *)self bundlePath];
    if (!path) return false;
    const char *p = [path UTF8String];
    if (!p) return false;
    return (strstr(p, "SDOFRendering") != nullptr || strstr(p, "CCPortrait") != nullptr);
}

static BOOL hooked_bundle_load(id self, SEL _cmd) {
    if (is_blocked_bundle(self)) {
        nt01_cam_log("BLOCKED_BUNDLE load=%s", [[(NSBundle *)self bundlePath] UTF8String]);
        return NO;
    }
    return reinterpret_cast<BOOL (*)(id, SEL)>(g_orig_bundle_load)(self, _cmd);
}

static BOOL hooked_bundle_load_err(id self, SEL _cmd, NSError **errOut) {
    if (is_blocked_bundle(self)) {
        nt01_cam_log("BLOCKED_BUNDLE loadErr=%s", [[(NSBundle *)self bundlePath] UTF8String]);
        if (errOut) {
            *errOut = [NSError errorWithDomain:@"com.nt01.camera" code:-1 userInfo:nil];
        }
        return NO;
    }
    return reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(g_orig_bundle_load_err)(self, _cmd, errOut);
}

static void hook_nsbundle_block_sdof(void) {
    if (Class c = objc_getClass("NSBundle")) {
        hook_method_checked(c, "load", reinterpret_cast<IMP>(&hooked_bundle_load), &g_orig_bundle_load);
        hook_method_checked(c, "loadAndReturnError:",
                            reinterpret_cast<IMP>(&hooked_bundle_load_err), &g_orig_bundle_load_err);
    }
}

__attribute__((constructor))
static void nt01_cam_bridge_init(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "cameracaptured") != 0) {
        return;
    }
    g_os_log = os_log_create("com.nt01.camera", "bridge");
    pthread_mutex_lock(&g_io_lock);
    ensure_iokit_open_locked(2000);
    pthread_mutex_unlock(&g_io_lock);
    install_crash_diagnostics();
    hook_nsbundle_block_sdof();
    wipe_volatile_camera_cache();
    {
        int32_t zeroVal = 0;
        CFNumberRef zeroNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zeroVal);
        if (zeroNum) {
            CFPreferencesSetValue(CFSTR("preload_shaders_mask"), zeroNum, CFSTR("com.apple.coremedia"),
                                  kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFPreferencesSynchronize(CFSTR("com.apple.coremedia"),
                                     kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            CFRelease(zeroNum);
        }
    }
    try_hook_vendor_class();
    try_patch_nb_metal_compat();
    _dyld_register_func_for_add_image(on_dyld_image_added);
}

} // namespace
