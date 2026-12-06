// SPDX-License-Identifier: BSD-2-Clause-Patent
// Arm IHI 0062: CBAR.S1_MEMATTR[15:12] are memory attributes.
// Both NT01 samples use the same stage format and address routing. Accept only
// the two observed attribute encodings. Never program the firmware context.
#pragma once

#include <stdint.h>

static constexpr bool qcomSmmuFirmwareAttributesOk(uint32_t sctlr, uint32_t cbar, uint32_t cba2r)
{
  return (sctlr & 1U) == 0 && cba2r == 1U &&
         (cbar == 0x00010000U || cbar == 0x0001f000U);
}

static_assert(qcomSmmuFirmwareAttributesOk(0x0a9f00e0, 0x10000, 1), "B after configuration");
static_assert(qcomSmmuFirmwareAttributesOk(0x0a9f00e0, 0x1f000, 1), "A before writes");
static_assert(!qcomSmmuFirmwareAttributesOk(0x0a9f00e1, 0x1f000, 1), "translation active");
static_assert(!qcomSmmuFirmwareAttributesOk(0x0a9f00e0, 0x2f000, 1), "different stage format");
static_assert(!qcomSmmuFirmwareAttributesOk(0x0a9f00e0, 0x1f000, 0), "32-bit context");
static_assert(!qcomSmmuFirmwareAttributesOk(0x0a9f00e0, 0x1a000, 1), "untested attributes");
