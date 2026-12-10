#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Nt01IspState {
    float rGain;
    float gGain;
    float bGain;
    uint32_t avgY;       // 0..255 sRGB luma
    uint32_t avgGreen10; // 0..1023 black-subtracted green
    uint32_t aeFrames;
    bool initialized;
} Nt01IspState;

void nt01_isp_init(Nt01IspState *st);

void nt01_isp_process_nv12(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *yPlane, uint32_t yStride,
    uint8_t *uvPlane, uint32_t uvStride,
    uint32_t dstW, uint32_t dstH,
    Nt01IspState *st, bool highQuality);

void nt01_isp_process_bgra(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *bgra, uint32_t bgraStride,
    uint32_t dstW, uint32_t dstH,
    Nt01IspState *st);

bool nt01_isp_ae_update(
    const Nt01IspState *st,
    uint32_t curExp, uint32_t curGain, uint32_t minVts,
    uint32_t gainUnity, uint32_t gainMax,
    uint32_t *outExp, uint32_t *outGain, uint32_t *outVts);

#ifdef __cplusplus
}
#endif
