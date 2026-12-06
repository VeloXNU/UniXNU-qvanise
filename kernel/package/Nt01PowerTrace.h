// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Last samples in the existing run-tagged RAMCON family trace, including boots without USB logs.
enum { Nt01AdspProgress = 13, Nt01BatterySample, Nt01ChargerSample, Nt01PowerTraceEnd };
extern "C" void nt01_family_event(unsigned, unsigned, unsigned, unsigned, unsigned) __attribute__((weak_import));
