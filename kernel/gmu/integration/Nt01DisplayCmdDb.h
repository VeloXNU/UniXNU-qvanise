#pragma once
#include <IOKit/IOService.h>
#include "DisplayCmdDb.h"

class Nt01DisplayCmdDb : public IOService {
    OSDeclareDefaultStructors(Nt01DisplayCmdDb)
    DisplayCmdDb::Table snapshot{};
    DisplayCmdDb::Table gpu{};
    bool gpuValid=false;
    uint32_t phyRow[4]{};
public:
    IOService *probe(IOService *nub,SInt32 *score) override;
    bool start(IOService *nub) override;
    bool lookupGpu(unsigned index,DisplayCmdDb::Resource &row) const;
    void copyDsiVrm(uint32_t *out) const;
    bool lookup(DisplayCmdDb::Rail rail, DisplayCmdDb::Resource &result) const;
};
