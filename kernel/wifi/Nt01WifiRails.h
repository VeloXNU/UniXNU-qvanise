#pragma once

#include <stdint.h>
#ifdef KERNEL
#include <pexpert/pexpert.h>
#endif

namespace Nt01Wifi {
#ifdef KERNEL
inline bool flagEnabled(const char *specific) {
    unsigned val = 0;
    if (PE_parse_boot_argn("nt01-wifi", &val, sizeof(val)) && val == 1)
        return true;
    val = 0;
    return specific && PE_parse_boot_argn(specific, &val, sizeof(val)) && val == 1;
}
#endif
constexpr int powerRestoreUncertain = 18;
constexpr int powerRuntimeOwned = 22;
struct Rail {
    const char *name;
    uint32_t millivolts;
};

// NT01 1.0.31 active.dtb, /soc/qcom,cnss-kiwi@b0000000.
// Each command address is resolved against this boot's command database.
constexpr Rail rails[] = {
    {"smpi4", 940}, {"ldob15", 1800}, {"smpc2", 976},
    {"smpc3", 916}, {"ldoc3", 1200}, {"smpc1", 1316}, {"smpc6", 1864},
};
constexpr unsigned railCount = sizeof(rails) / sizeof(rails[0]);
constexpr unsigned registerCount = 3;
constexpr unsigned Mode = 2, Enable = 1, Voltage = 0;
constexpr unsigned order[] = {Voltage, Mode, Enable};

// The VRM response carries a flag in bit 31 once this voter has submitted
// the resource. The requested value and the restored zero both set it on
// NT01, so compare and replay the regulator payload only.
constexpr uint32_t votePayload(uint32_t response) {
    return response & ~(1u << 31);
}

struct Vote {
    uint32_t address;
    uint32_t oldValue;
    uint32_t newValue;
};

inline bool validAddresses(const uint32_t *bases) {
    for (unsigned i = 0; i < railCount; ++i) {
        if (bases[i] < 0x40000 || bases[i] > 0x4ff00 || (bases[i] & 0xff))
            return false;
        for (unsigned previous = 0; previous < i; ++previous)
            if (bases[i] == bases[previous])
                return false;
    }
    return true;
}

inline bool makeVotes(const uint32_t *bases,
                      const uint32_t (&snapshot)[railCount][registerCount],
                      Vote *votes, unsigned &count) {
    count = 0;
    if (!validAddresses(bases))
        return false;
    for (unsigned i = 0; i < railCount; ++i) {
        const auto &old = snapshot[i];
        if (old[Enable] > 1 || old[Mode] > 7 || old[Voltage] > rails[i].millivolts)
            return false;
        // An inherited enabled rail belongs to another consumer. It is
        // usable only when its existing voltage satisfies the NT01 table.
        if (old[Enable] && old[Voltage] != rails[i].millivolts)
            return false;
        if (old[Enable])
            continue;
        const uint32_t values[] = {rails[i].millivolts, 1, 7};
        for (const unsigned reg : order)
            if (old[reg] != values[reg])
                votes[count++] = {bases[i] + 4 * reg, old[reg], values[reg]};
    }
    return true;
}
}
