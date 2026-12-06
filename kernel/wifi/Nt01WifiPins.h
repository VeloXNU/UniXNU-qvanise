#pragma once

#include <stdint.h>

namespace Nt01Wifi {
// NT01 active.dtb: cnss_wlan_en_active and pcie0_perst_default.
constexpr unsigned enablePin = 16, statusPin = 19, resetPin = 94;
constexpr uint32_t gpioFields = 0x3ff, outputEnable = 1u << 9;
constexpr uint32_t muxMask = 0xfu << 2;
constexpr uint32_t input = 1, output = 2;
constexpr uint32_t resetOutput = 1 | outputEnable; // pull-down, 2 mA
constexpr uint32_t enableOutput = 3 | (7u << 6) | outputEnable; // pull-up, 16 mA
constexpr unsigned pcieCollapseOffset = 0x5214c; // /soc/syscon@15214c, from GCC base
constexpr uint32_t pcieCollapseMask = (1u << 0) | (1u << 3);
}
