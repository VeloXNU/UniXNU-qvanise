#pragma once

#include <stddef.h>
#include <stdint.h>

#define NT01_USB_PHASE_MAX 24u

struct Nt01UsbTouch {
    uint16_t x0, y0, x1, y1, frames;
};

static inline int nt01_usb_touch_valid(const struct Nt01UsbTouch *event)
{
    return event && event->x0 < 30480 && event->x1 < 30480 &&
        event->y0 < 20320 && event->y1 < 20320 &&
        event->frames > 0 && event->frames <= 120;
}

static inline int nt01_usb_phase_char_valid(uint8_t ch)
{
    return (ch >= (uint8_t)'A' && ch <= (uint8_t)'Z') ||
        (ch >= (uint8_t)'a' && ch <= (uint8_t)'z') ||
        (ch >= (uint8_t)'0' && ch <= (uint8_t)'9') ||
        ch == (uint8_t)'_' || ch == (uint8_t)'-';
}
