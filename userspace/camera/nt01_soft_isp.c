#include "nt01_soft_isp.h"

#include <dispatch/dispatch.h>
#include <math.h>
#include <string.h>

static uint8_t gGammaLut[1024];
static uint8_t gGammaInit = 0;

static void ensure_gamma_lut(void) {
    if (__atomic_load_n(&gGammaInit, __ATOMIC_ACQUIRE)) return;
    for (uint32_t i = 0; i < 1024; ++i) {
        float x = (float)i / 1023.0f;
        float s = (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
        int v = (int)(s * 255.0f + 0.5f);
        gGammaLut[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    __atomic_store_n(&gGammaInit, 1, __ATOMIC_RELEASE);
}

void nt01_isp_init(Nt01IspState *st) {
    ensure_gamma_lut();
    st->rGain = 1.45f;
    st->gGain = 1.00f;
    st->bGain = 1.55f;
    st->avgY = 110;
    st->avgGreen10 = 180;
    st->aeFrames = 0;
    st->initialized = true;
}

static inline uint32_t unpack_raw10(const uint8_t *row, uint32_t x) {
    const uint8_t *g = row + (x >> 2) * 5u;
    const uint32_t r = x & 3u;
    return ((uint32_t)g[r] << 2) | (((uint32_t)g[4] >> (r * 2u)) & 3u);
}

static inline void sample_bayer2x2(
    const uint8_t *r0, const uint8_t *r1, uint32_t sx0, uint8_t bayer,
    uint32_t bl, uint32_t rGainQ8, uint32_t gGainQ8, uint32_t bGainQ8,
    uint8_t *outR, uint8_t *outG, uint8_t *outB)
{
    uint32_t p00 = unpack_raw10(r0, sx0);
    uint32_t p01 = unpack_raw10(r0, sx0 + 1u);
    uint32_t p10 = unpack_raw10(r1, sx0);
    uint32_t p11 = unpack_raw10(r1, sx0 + 1u);
    p00 = p00 > bl ? p00 - bl : 0;
    p01 = p01 > bl ? p01 - bl : 0;
    p10 = p10 > bl ? p10 - bl : 0;
    p11 = p11 > bl ? p11 - bl : 0;

    uint32_t rr, gg, bb;
    switch (bayer & 3u) {
    case 0: // BGGR: B G / G R
        bb = p00; gg = (p01 + p10) >> 1; rr = p11; break;
    case 1: // GBRG: G B / R G
        gg = (p00 + p11) >> 1; bb = p01; rr = p10; break;
    case 2: // GRBG: G R / B G
        gg = (p00 + p11) >> 1; rr = p01; bb = p10; break;
    default: // RGGB: R G / G B
        rr = p00; gg = (p01 + p10) >> 1; bb = p11; break;
    }
    const uint32_t scaleBl = (1023u * 1024u) / (bl < 900u ? (1023u - bl) : 123u);
    rr = (rr * rGainQ8 * scaleBl) >> 18;
    gg = (gg * gGainQ8 * scaleBl) >> 18;
    bb = (bb * bGainQ8 * scaleBl) >> 18;
    if (rr > 1023u) rr = 1023u;
    if (gg > 1023u) gg = 1023u;
    if (bb > 1023u) bb = 1023u;
    *outR = gGammaLut[rr];
    *outG = gGammaLut[gg];
    *outB = gGammaLut[bb];
}

typedef struct {
    const uint8_t *raw10;
    uint32_t srcW, srcH, srcStride;
    uint8_t bayer;
    uint32_t bl;
    uint8_t *yPlane, *uvPlane;
    uint32_t yStride, uvStride;
    uint32_t dstW, dstH;
    uint32_t cropX0, cropY0, cropW, cropH;
    uint32_t rGainQ8, gGainQ8, bGainQ8;
    uint32_t slices;
} Nv12JobCtx;

static void nv12_slice_fn(void *ctxVoid, size_t sliceIdx) {
    const Nv12JobCtx *c = (const Nv12JobCtx *)ctxVoid;
    const uint32_t pairRows = c->dstH >> 1;
    const uint32_t yPairStart = (uint32_t)((pairRows * (uint32_t)sliceIdx) / c->slices);
    const uint32_t yPairEnd = (uint32_t)((pairRows * ((uint32_t)sliceIdx + 1u)) / c->slices);

    for (uint32_t py = yPairStart; py < yPairEnd; ++py) {
        const uint32_t dy0 = py * 2u;
        const uint32_t dy1 = dy0 + 1u;
        const uint32_t sy0 = (c->cropY0 + (dy0 * c->cropH) / c->dstH) & ~1u;
        const uint32_t sy1 = (c->cropY0 + (dy1 * c->cropH) / c->dstH) & ~1u;
        const uint8_t *row0a = c->raw10 + (size_t)sy0 * c->srcStride;
        const uint8_t *row0b = row0a + c->srcStride;
        const uint8_t *row1a = c->raw10 + (size_t)sy1 * c->srcStride;
        const uint8_t *row1b = row1a + c->srcStride;
        uint8_t *yOut0 = c->yPlane + (size_t)dy0 * c->yStride;
        uint8_t *yOut1 = c->yPlane + (size_t)dy1 * c->yStride;
        uint8_t *uvOut = c->uvPlane + (size_t)py * c->uvStride;

        for (uint32_t dx = 0; dx + 1u < c->dstW; dx += 2u) {
            const uint32_t sx0 = (c->cropX0 + (dx * c->cropW) / c->dstW) & ~1u;
            const uint32_t sx1 = (c->cropX0 + ((dx + 1u) * c->cropW) / c->dstW) & ~1u;
            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            sample_bayer2x2(row0a, row0b, sx0, c->bayer, c->bl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r00, &g00, &b00);
            if (sx1 == sx0) {
                r01 = r00; g01 = g00; b01 = b00;
            } else {
                sample_bayer2x2(row0a, row0b, sx1, c->bayer, c->bl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r01, &g01, &b01);
            }
            if (sy1 == sy0) {
                r10 = r00; g10 = g00; b10 = b00;
                r11 = r01; g11 = g01; b11 = b01;
            } else {
                sample_bayer2x2(row1a, row1b, sx0, c->bayer, c->bl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r10, &g10, &b10);
                if (sx1 == sx0) {
                    r11 = r10; g11 = g10; b11 = b10;
                } else {
                    sample_bayer2x2(row1a, row1b, sx1, c->bayer, c->bl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r11, &g11, &b11);
                }
            }
            yOut0[dx]      = (uint8_t)((77u * r00 + 150u * g00 + 29u * b00) >> 8);
            yOut0[dx + 1u] = (uint8_t)((77u * r01 + 150u * g01 + 29u * b01) >> 8);
            yOut1[dx]      = (uint8_t)((77u * r10 + 150u * g10 + 29u * b10) >> 8);
            yOut1[dx + 1u] = (uint8_t)((77u * r11 + 150u * g11 + 29u * b11) >> 8);

            const uint32_t ar = (r00 + r01 + r10 + r11) >> 2;
            const uint32_t ag = (g00 + g01 + g10 + g11) >> 2;
            const uint32_t ab = (b00 + b01 + b10 + b11) >> 2;
            int u = 128 + (((-43 * (int)ar - 85 * (int)ag + 128 * (int)ab)) >> 8);
            int v = 128 + (((128 * (int)ar - 107 * (int)ag - 21 * (int)ab)) >> 8);
            uvOut[dx]      = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
            uvOut[dx + 1u] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

static void update_stats(const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                         uint8_t bayer, uint32_t bl, Nt01IspState *st) {
    uint64_t sumR = 0, sumG = 0, sumB = 0, cnt = 0;
    const uint32_t yStart = srcH / 8u, yEnd = (srcH * 7u) / 8u;
    const uint32_t xStart = srcW / 8u, xEnd = (srcW * 7u) / 8u;
    for (uint32_t y = yStart & ~1u; y + 1u < yEnd; y += 32u) {
        const uint8_t *r0 = raw10 + (size_t)y * srcStride;
        const uint8_t *r1 = r0 + srcStride;
        for (uint32_t x = xStart & ~1u; x + 1u < xEnd; x += 32u) {
            uint32_t p00 = unpack_raw10(r0, x);
            uint32_t p01 = unpack_raw10(r0, x + 1u);
            uint32_t p10 = unpack_raw10(r1, x);
            uint32_t p11 = unpack_raw10(r1, x + 1u);
            p00 = p00 > bl ? p00 - bl : 0;
            p01 = p01 > bl ? p01 - bl : 0;
            p10 = p10 > bl ? p10 - bl : 0;
            p11 = p11 > bl ? p11 - bl : 0;
            uint32_t rr, gg, bb;
            switch (bayer & 3u) {
            case 0: bb = p00; gg = (p01 + p10) >> 1; rr = p11; break;
            case 1: gg = (p00 + p11) >> 1; bb = p01; rr = p10; break;
            case 2: gg = (p00 + p11) >> 1; rr = p01; bb = p10; break;
            default: rr = p00; gg = (p01 + p10) >> 1; bb = p11; break;
            }
            sumR += rr;
            sumG += gg;
            sumB += bb;
            ++cnt;
        }
    }
    if (!cnt) return;
    float mr = (float)sumR / (float)cnt;
    float mg = (float)sumG / (float)cnt;
    float mb = (float)sumB / (float)cnt;
    st->avgGreen10 = (uint32_t)(mg + 0.5f);
    if (mr > 8.0f && mg > 8.0f && mb > 8.0f) {
        float targetR = mg / mr;
        float targetB = mg / mb;
        if (targetR < 0.80f) targetR = 0.80f;
        if (targetR > 2.80f) targetR = 2.80f;
        if (targetB < 0.80f) targetB = 0.80f;
        if (targetB > 2.80f) targetB = 2.80f;
        st->rGain = st->rGain * 0.80f + targetR * 0.20f;
        st->bGain = st->bGain * 0.80f + targetB * 0.20f;
        st->gGain = 1.0f;
    }
    uint32_t gi = st->avgGreen10;
    if (gi > 1023u) gi = 1023u;
    st->avgY = gGammaLut[gi];
    ++st->aeFrames;
}

static void compute_aspect_crop(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
                                uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch) {
    uint64_t lhs = (uint64_t)srcW * dstH;
    uint64_t rhs = (uint64_t)dstW * srcH;
    if (lhs > rhs) {
        uint32_t w = (uint32_t)((rhs / dstH) & ~1ULL);
        *cw = w ? w : srcW;
        *ch = srcH;
        *cx = ((srcW - *cw) / 2u) & ~1u;
        *cy = 0;
    } else if (rhs > lhs) {
        uint32_t h = (uint32_t)((lhs / dstW) & ~1ULL);
        *cw = srcW;
        *ch = h ? h : srcH;
        *cx = 0;
        *cy = ((srcH - *ch) / 2u) & ~1u;
    } else {
        *cx = 0; *cy = 0; *cw = srcW; *ch = srcH;
    }
}

void nt01_isp_process_nv12(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *yPlane, uint32_t yStride,
    uint8_t *uvPlane, uint32_t uvStride,
    uint32_t dstW, uint32_t dstH,
    Nt01IspState *st, bool highQuality)
{
    (void)highQuality;
    ensure_gamma_lut();
    if (!st->initialized) nt01_isp_init(st);
    update_stats(raw10, srcW, srcH, srcStride, bayer, blackLevel, st);

    uint32_t cx, cy, cw, ch;
    compute_aspect_crop(srcW, srcH, dstW, dstH, &cx, &cy, &cw, &ch);
    Nv12JobCtx ctx = {
        .raw10 = raw10, .srcW = srcW, .srcH = srcH, .srcStride = srcStride,
        .bayer = bayer, .bl = blackLevel,
        .yPlane = yPlane, .uvPlane = uvPlane, .yStride = yStride, .uvStride = uvStride,
        .dstW = dstW, .dstH = dstH,
        .cropX0 = cx, .cropY0 = cy, .cropW = cw, .cropH = ch,
        .rGainQ8 = (uint32_t)(st->rGain * 256.0f),
        .gGainQ8 = (uint32_t)(st->gGain * 256.0f),
        .bGainQ8 = (uint32_t)(st->bGain * 256.0f),
        .slices = 4u,
    };
    dispatch_apply_f(ctx.slices, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &ctx, nv12_slice_fn);
}

void nt01_isp_process_bgra(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *bgra, uint32_t bgraStride,
    uint32_t dstW, uint32_t dstH,
    Nt01IspState *st)
{
    ensure_gamma_lut();
    if (!st->initialized) nt01_isp_init(st);
    update_stats(raw10, srcW, srcH, srcStride, bayer, blackLevel, st);

    uint32_t cx, cy, cw, ch;
    compute_aspect_crop(srcW, srcH, dstW, dstH, &cx, &cy, &cw, &ch);
    const uint32_t rQ8 = (uint32_t)(st->rGain * 256.0f);
    const uint32_t gQ8 = (uint32_t)(st->gGain * 256.0f);
    const uint32_t bQ8 = (uint32_t)(st->bGain * 256.0f);
    for (uint32_t dy = 0; dy < dstH; ++dy) {
        const uint32_t sy = (cy + (dy * ch) / dstH) & ~1u;
        const uint8_t *r0 = raw10 + (size_t)sy * srcStride;
        const uint8_t *r1 = r0 + srcStride;
        uint8_t *out = bgra + (size_t)dy * bgraStride;
        for (uint32_t dx = 0; dx < dstW; ++dx) {
            const uint32_t sx = (cx + (dx * cw) / dstW) & ~1u;
            uint8_t rr, gg, bb;
            sample_bayer2x2(r0, r1, sx, bayer, blackLevel, rQ8, gQ8, bQ8, &rr, &gg, &bb);
            out[dx * 4u + 0u] = bb;
            out[dx * 4u + 1u] = gg;
            out[dx * 4u + 2u] = rr;
            out[dx * 4u + 3u] = 255u;
        }
    }
}

bool nt01_isp_ae_update(
    const Nt01IspState *st,
    uint32_t curExp, uint32_t curGain, uint32_t minVts,
    uint32_t gainUnity, uint32_t gainMax,
    uint32_t *outExp, uint32_t *outGain, uint32_t *outVts)
{
    if (!st || (st->aeFrames % 3u) != 0u) return false;
    const uint32_t target = 160u; // ~16% linear 10-bit green after black subtraction
    uint32_t curG = st->avgGreen10;
    if (curG < 8u) curG = 8u;
    if (curG >= 120u && curG <= 215u) return false; // deadband

    float ratio = (float)target / (float)curG;
    if (ratio > 1.5f) ratio = 1.5f;
    if (ratio < 0.65f) ratio = 0.65f;
    // Damped proportional step
    ratio = 1.0f + (ratio - 1.0f) * 0.5f;

    uint64_t product = (uint64_t)((double)curExp * (double)curGain * (double)ratio);
    const uint32_t maxExp = minVts > 40u ? (minVts - 40u) : 1000u;
    uint32_t newExp = curExp;
    uint32_t newGain = curGain;

    if (product <= (uint64_t)maxExp * gainUnity) {
        newGain = gainUnity;
        newExp = (uint32_t)(product / gainUnity);
        if (newExp < 16u) newExp = 16u;
    } else {
        newExp = maxExp;
        newGain = (uint32_t)(product / maxExp);
        if (newGain < gainUnity) newGain = gainUnity;
        if (newGain > gainMax) newGain = gainMax;
    }
    if (newExp == curExp && newGain == curGain) return false;
    *outExp = newExp;
    *outGain = newGain;
    *outVts = minVts;
    return true;
}
