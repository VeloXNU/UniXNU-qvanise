// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng board entry of the QcomDwc3 driver: the controller's classes register here, after the hardware answered, the way a module
// load would register them (see HidInputProbe.cpp for the same deferred metaclass registration).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/cpu_number.h>
#include <IOKit/IODeviceMemory.h>
#include "AppsSmmuLock.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" bool qcom_dwc3_bring_up(void);
extern "C" void qcom_dwc3_publish(void);
extern "C" void qcom_dwc3_diag(bool);
extern "C" void qcom_dwc3_sample_and_log(unsigned seconds);
extern "C" void qcom_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_QcomDwc3.cpp");
extern "C" volatile uint32_t native_usb_stats[54];
extern "C" void qcom_dwc3_host_load(int);
extern "C" int qcom_usb_debug_stop(void) __attribute__((weak_import));
extern "C" void qcom_usb_debug_get_status(void *status_buf) __attribute__((weak_import));
extern "C" processor_t thread_bind(processor_t);

static volatile int g_usb_ios_started = 0;

static void release_debug_usb_smmu_stream(void) {
    IODeviceMemory *mem = IODeviceMemory::withRange(0x15000000ULL, 0xd0000ULL);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return;
    volatile uint32_t *smmu = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    {
        AppsSmmuLock guard;
        if (guard.ready()) {
            const uint32_t idr0 = smmu[0x20 / 4], idr1 = smmu[0x24 / 4];
            unsigned count = idr0 & 255u;
            if (count > 128u) count = 128u;
            const unsigned banks = idr1 & 255u;
            const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
            for (unsigned i = 0; i < count; ++i) {
                const uint32_t smr = smmu[(0x800 + 4u * i) / 4];
                if (!(smr & 0x80000000u)) continue;
                if (((smr ^ 0x40u) & 0xffffu & ~((smr >> 16) & 0x7fffu)) == 0) {
                    const uint32_t s2cr = smmu[(0xc00 + 4u * i) / 4];
                    /* Unroute SID 0x40 to fault before clearing SMR and bank state. */
                    smmu[(0xc00 + 4u * i) / 4] = (2u << 16);
                    __asm__ volatile("dsb sy" ::: "memory");
                    smmu[(0x800 + 4u * i) / 4] = 0u;
                    __asm__ volatile("dsb sy" ::: "memory");
                    if (((s2cr >> 16) & 3u) == 0u && (s2cr & 255u) + 1u < banks &&
                        (pages + banks) * 4096u <= 0xd0000u) {
                        const unsigned bank = s2cr & 255u;
                        smmu[(pages + bank) * 1024u] = 0u;
                        __asm__ volatile("dsb sy" ::: "memory");
                    }
                    IOLog("[VELO_USB] released debug SMMU stream slot=%u s2cr=0x%x\n", i, s2cr);
                }
            }
        }
    }
    map->release();
}

static bool bring_up_ios_usb_stack(void) {
    if (!qcom_dwc3_bring_up()) return false;
    // AppleUSBXDCI has no personality of its own, so nothing has loaded it: its constructors and metaclasses, and those of
    // IOUSBDeviceFamily below it, run on this load.
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    native_usb_stats[21] = (uint32_t)loaded;
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        native_usb_stats[0] = (uint32_t)-9;
        return false;
    }
    // The same for host mode: Apple's xHCI driver and the USB host family below it.
    qcom_dwc3_host_load((int)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI"));
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_usb_stats[0] = (uint32_t)-10;
        return false;
    }
    qcom_dwc3_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        native_usb_stats[0] = (uint32_t)-11;
        return false;
    }
    qcom_dwc3_publish();
    return true;
}

static void worker(void *, wait_result_t) {
    IOSleep(3000);
    if (bring_up_ios_usb_stack()) {
        unsigned mode = 0;
        PE_parse_boot_argn("usb", &mode, sizeof mode);
        if (mode == 2 || mode == 3) qcom_dwc3_diag(mode == 3);
    }
    thread_terminate(current_thread());
}

static void handoff_worker(void *, wait_result_t) {
    /* qcom_usb_debug_stop / get_status require execution on boot_cpu_id. */
    processor_t boot_proc = cpu_to_processor(boot_cpu_id);
    if (boot_proc != PROCESSOR_NULL) {
        thread_bind(boot_proc);
        thread_block(THREAD_CONTINUE_NULL);
    }
    /* Let QUL TX pump deliver the OK + CH_HANDOFF frame before halting DWC3. */
    IOSleep(150);
    int stop_rc = 1;
    uint32_t st[128] = {};
    if (qcom_usb_debug_stop) {
        for (int attempt = 0; attempt < 50; ++attempt) {
            stop_rc = qcom_usb_debug_stop();
            if (qcom_usb_debug_get_status) qcom_usb_debug_get_status(st);
            if (stop_rc == 1 || st[0] != 3u) break; /* 3 == QCOM_USB_DEBUG_ACTIVE */
            IOSleep(5);
        }
    } else if (qcom_usb_debug_get_status) {
        qcom_usb_debug_get_status(st);
    }
    /* Allow qcom_usb_worker (period_ms=5) to observe STOPPED and exit. */
    IOSleep(50);
    IOLog("[VELO_USB] debug cpu=%d boot=%d stop_rc=%d phase=%u err=%u\n",
          cpu_number(), boot_cpu_id, stop_rc, st[0], st[1]);
    if (boot_proc != PROCESSOR_NULL) {
        thread_bind(PROCESSOR_NULL);
    }
    if (qcom_usb_debug_stop && stop_rc == 0 && st[0] == 3u) {
        IOLog("[VELO_USB] handoff aborted: debug USB did not stop cleanly\n");
        thread_terminate(current_thread());
        return;
    }
    release_debug_usb_smmu_stream();
    bool ok = bring_up_ios_usb_stack();
    IOLog("[VELO_USB] handoff -> iOS mode (05ac:12ab) %s (stage=%d id=0x%x gdsc=0x%x/0x%x smmu=0x%x)\n",
          ok ? "OK" : "FAILED",
          (int)native_usb_stats[0],
          (unsigned)native_usb_stats[1],
          (unsigned)native_usb_stats[5],
          (unsigned)native_usb_stats[6],
          (unsigned)native_usb_stats[7]);
    if (ok) qcom_dwc3_sample_and_log(8);
    thread_terminate(current_thread());
    return;
}

extern "C" void nt01_host_handoff_ios_trigger(void) {
    if (__atomic_exchange_n(&g_usb_ios_started, 1, __ATOMIC_ACQ_REL) != 0) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(handoff_worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

extern "C" void sheng_usb_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usb", &enabled, sizeof enabled) || !enabled) return;
    if (__atomic_exchange_n(&g_usb_ios_started, 1, __ATOMIC_ACQ_REL) != 0) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
