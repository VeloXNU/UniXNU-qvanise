#ifndef NT01_CAM_PROFILE_H
#define NT01_CAM_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Generic iOS 27 / iPadOS 27 camera hardware abstraction profile.
// Platform/SoC backends (e.g. Qualcomm CAMSS on qvanise, future iPhone/iPad targets)
// supply sensor metadata and frame-source callbacks without modifying the Apple
// CMCapture / FigCapture / BWGraph userspace bridge.

typedef enum Nt01CameraPosition {
    NT01_CAM_POS_BACK = 1,
    NT01_CAM_POS_FRONT = 2,
} Nt01CameraPosition;

typedef struct Nt01CameraSensorProfile {
    uint32_t sensorIdx;
    const char *name;
    const char *portTypeKey; // e.g. "PortTypeBack", "PortTypeFrontSuperWide"
    Nt01CameraPosition position;
    uint32_t activeW;
    uint32_t activeH;
    uint32_t previewW;
    uint32_t previewH;
    uint32_t stillW;
    uint32_t stillH;
    float focalLengthMm;
    float fNumber;
    uint32_t maxFps;
    uint32_t targetVideoRecFps; // CPU H.264 realtime pacing cap (0 = uncapped)
} Nt01CameraSensorProfile;

typedef struct Nt01DeviceCameraProfile {
    const char *deviceName;      // e.g. "qvanise"
    const char *appleModelId;    // e.g. "J820" (iPad) or iPhone model code
    bool bgraPreviewRequired;    // Convert 420f -> 32BGRA for Metal/backboardd compositor
    bool swPhotoEncoderEnabled;  // ImageIO HEIC/JPEG fallback for BWPhotoEncoderNode
    bool realtimeH264MovieRec;   // Switch software hvc1 -> avc1 for realtime .mov recording
    bool silenceAudioFallback;   // Emit 48kHz LPCM silence when mic hardware unavailable
    uint32_t sensorCount;
    const Nt01CameraSensorProfile *sensors;
} Nt01DeviceCameraProfile;

static const Nt01CameraSensorProfile kNt01QvaniseSensors[2] = {
    {
        .sensorIdx = 0,
        .name = "ov13b10",
        .portTypeKey = "PortTypeBack",
        .position = NT01_CAM_POS_BACK,
        .activeW = 4208,
        .activeH = 3120,
        .previewW = 2104,
        .previewH = 1560,
        .stillW = 4032,
        .stillH = 3024,
        .focalLengthMm = 3.55f,
        .fNumber = 2.0f,
        .maxFps = 60,
        .targetVideoRecFps = 15,
    },
    {
        .sensorIdx = 1,
        .name = "ov20b40",
        .portTypeKey = "PortTypeFrontSuperWide",
        .position = NT01_CAM_POS_FRONT,
        .activeW = 5184,
        .activeH = 3888,
        .previewW = 2592,
        .previewH = 1944,
        .stillW = 3088,
        .stillH = 2316,
        .focalLengthMm = 2.22f,
        .fNumber = 2.2f,
        .maxFps = 30,
        .targetVideoRecFps = 15,
    },
};

static inline const Nt01DeviceCameraProfile *nt01_active_camera_profile(void) {
    static const Nt01DeviceCameraProfile kQvaniseProfile = {
        .deviceName = "qvanise",
        .appleModelId = "J820",
        .bgraPreviewRequired = true,
        .swPhotoEncoderEnabled = true,
        .realtimeH264MovieRec = true,
        .silenceAudioFallback = true,
        .sensorCount = 2,
        .sensors = kNt01QvaniseSensors,
    };
    return &kQvaniseProfile;
}

#ifdef __cplusplus
}
#endif

#endif // NT01_CAM_PROFILE_H
