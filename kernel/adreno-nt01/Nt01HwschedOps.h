/* SPDX-License-Identifier: MIT */
#ifndef NT01_HWSCHED_OPS_H
#define NT01_HWSCHED_OPS_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>

class NativeAdrenoVm;
struct NativeAdrenoSubmitBuffer;
struct NativeAdrenoRingClock;

struct Nt01HwschedOps {
    IOReturn (*submit)(void *cookie, NativeAdrenoVm *vm, const NativeAdrenoSubmitBuffer *buffers,
                       size_t count, uint64_t queue, uint32_t *fence, const NativeAdrenoRingClock *clock);
    IOReturn (*wait)(void *cookie, uint32_t fence, const NativeAdrenoRingClock *clock, uint32_t timeout_us);
    IOReturn (*observeFence)(void *cookie, uint32_t fence, const NativeAdrenoRingClock *clock, uint32_t timeout_us);
    IOReturn (*waitAll)(void *cookie, const NativeAdrenoRingClock *clock, uint32_t timeout_us);
    IOReturn (*waitRange)(void *cookie, uint64_t first, uint64_t count, const NativeAdrenoRingClock *clock, uint32_t timeout_us);
    IOReturn (*retireCompleted)(void *cookie);
    bool (*fencePending)(void *cookie, uint32_t fence);
    bool (*fenceProgress)(void *cookie, uint32_t *submitted, uint32_t *retired, uint32_t *rings);
    IOReturn (*forgetVm)(void *cookie, NativeAdrenoVm *vm, const NativeAdrenoRingClock *clock, uint32_t timeout_us);
    bool (*queueOutstanding)(void *cookie, uint64_t queue);
    bool (*rangeOutstanding)(void *cookie, uint64_t first, uint64_t count);
    size_t (*outstanding)(void *cookie);
};

extern "C" void native_adreno_submit_register_hwsched(const Nt01HwschedOps *ops, void *cookie);
#endif
