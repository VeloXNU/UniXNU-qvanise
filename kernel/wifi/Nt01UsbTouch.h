#pragma once

#include <stddef.h>
#include <stdint.h>

struct Nt01UsbTouch {
    uint16_t x0, y0, x1, y1, frames;
};

struct Nt01UsbWifiJoin {
    uint8_t ssidBytes, keyBytes;
    uint8_t bytes[38];
};

static inline void nt01_usb_join_clear(void *buffer, size_t count)
{
    volatile uint8_t *bytes = (volatile uint8_t *)buffer;
    while (count--)
        *bytes++ = 0;
}

static inline int nt01_usb_touch_valid(const struct Nt01UsbTouch *event)
{
    return event && event->x0 < 30480 && event->x1 < 30480 &&
        event->y0 < 20320 && event->y1 < 20320 &&
        event->frames > 0 && event->frames <= 120;
}
