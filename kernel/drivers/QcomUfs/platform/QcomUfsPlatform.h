// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm SM8550 & NT01 platform bindings for QcomUfs.
// Decoupled from QcomAppsSmmu via QcomAppsSmmu.h; zero Display or Wi-Fi logic lives here.
#pragma once

#include <stdint.h>
#include "GccUfs.h"
#include "QcomAppsSmmu.h"

constexpr uint16_t kQcomUfsStreamId = 0x0060;
constexpr uint32_t kQcomUfsIrq = 265 + 32;  // GIC SPI 265
