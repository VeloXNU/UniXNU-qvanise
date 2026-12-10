#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define kNt01CamServiceName "Nt01Camera"
#define kNt01CamRingSlots 3u
#define kNt01CamSlotBytes (6656u * 1024u)

enum Nt01CamSelector {
    kNt01CamSelStart = 0,        // in: [sensorIdx, modeIdx] -> out: [width, height, stride, bayer, frameLengthMin, lineNs, gainUnity, gainMax]
    kNt01CamSelStop = 1,         // in: [] -> out: []
    kNt01CamSelAcquireFrame = 2, // in: [timeoutMs] -> out: [slotIdx, sequence, timestampMach, expLines, gain, frameLines, sensorIdx, frameBytes]
    kNt01CamSelReleaseFrame = 3, // in: [slotIdx] -> out: []
    kNt01CamSelSetExposure = 4,  // in: [expLines, gain, frameLines] -> out: []
    kNt01CamSelGetStatus = 5,    // in: [] -> out: [sensorCount, activeSensor, streaming, framesDone, framesGiven, errors]
    kNt01CamSelLog = 6,          // structIn: null-terminated ASCII string <= 240 bytes
};

#ifdef KERNEL
class IOBufferMemoryDescriptor;
void nt01_cam_uc_open(void);
void nt01_cam_uc_close(void);
IOBufferMemoryDescriptor *nt01_cam_uc_memory(uint32_t type);
int nt01_cam_uc_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[8]);
int nt01_cam_uc_stop(void);
int nt01_cam_uc_acquire(uint32_t timeoutMs, uint64_t out[8]);
int nt01_cam_uc_release(uint32_t slotIdx);
int nt01_cam_uc_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines);
void nt01_cam_uc_get_status(uint64_t out[6]);
void nt01_cam_uc_log(const char *msg);
#endif

#ifdef __cplusplus
}
#endif
