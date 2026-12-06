#pragma once
#include <pexpert/pexpert.h>

// The baseline enables the whole board sensor path with sensors=1.
// A per-feature option can override it for isolated lane experiments.
static inline unsigned nt01SensorOption(const char *feature)
{
    unsigned value = 0;
    if (!PE_parse_boot_argn(feature, &value, sizeof(value)))
        PE_parse_boot_argn("sensors", &value, sizeof(value));
    return value;
}
