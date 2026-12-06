#include "Nt01UsbTouch.h"

namespace {
enum LiveTouchState : unsigned { TouchIdle, TouchReserved, TouchQueued };
unsigned liveTouchState, liveTouchInit;
bool liveTouchStarted;
bool autoSwipeFinished;
Nt01UsbTouch liveTouchEvent;

void liveTouchThread(void *waitForAutoSwipe, wait_result_t)
{
    thread_set_thread_name(current_thread(), "nt01-usb-touch");
    while (!__atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) ||
           (waitForAutoSwipe && !__atomic_load_n(&autoSwipeFinished, __ATOMIC_ACQUIRE)))
        IOSleep(25);
    __atomic_store_n(&liveTouchStarted, true, __ATOMIC_RELEASE);
    IOLog("NT01_USB_TOUCH: ready\n");
    unsigned contact = 1;
    for (;;) {
        if (__atomic_load_n(&liveTouchState, __ATOMIC_ACQUIRE) == TouchQueued) {
            const auto event = liveTouchEvent;
            const auto before = native_touch_hid_reports;
            strokeFast(contact, event.x0, event.y0, event.x1, event.y1, event.frames, 8000);
            contact = contact % 8 + 1;
            IOLog("NT01_USB_TOUCH: done frames=%u reports=%u edges=%u hid=0x%x\n",
                  event.frames,
                  native_touch_hid_reports - before, native_touch_edge_stats[2],
                  &native_hid_input_results ? native_hid_input_results[6] : -1);
            __atomic_store_n(&liveTouchState, TouchIdle, __ATOMIC_RELEASE);
        }
        IOSleep(10);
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
                            autoSwipe ? &autoSwipeFinished : nullptr, &worker) != KERN_SUCCESS) {
        __atomic_store_n(&liveTouchInit, 0u, __ATOMIC_RELEASE);
        return;
    }
    thread_deallocate(worker);
}

void nt01LiveTouchAutoSwipeFinished()
{
    __atomic_store_n(&autoSwipeFinished, true, __ATOMIC_RELEASE);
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
