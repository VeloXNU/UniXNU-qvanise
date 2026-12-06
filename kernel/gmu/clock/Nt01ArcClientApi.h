#pragma once
#include "Nt01ArcClients.h"
// Kernel-only IOService::callPlatformFunction, directly on the unique
// Nt01ArcClientOwner child of the device's Nt01RpmhController. Param1 is the
// true requesting IOService, param2 is this structure. No user client exists.
struct Nt01ArcClientRequest {
    uint32_t abi=1,tag=0,handoffStatus=0,ready=0,result=0;
    Nt01Arc::Supply supply=Nt01Arc::Supply::MmcxBoth;
    uint8_t selector=0;
    uint32_t transportCalls=0,confirmedChanges=0;
    Nt01Arc::Lease lease{};
};
