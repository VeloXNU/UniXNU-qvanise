#include "Nt01Adreno750Firmware.h"
#include "NativeAdrenoFirmware.h"
#include "AdrenoFirmware.h"

static const NativeAdrenoFirmwareRules pins[] = {
#include "Nt01FirmwarePins.inc"
};

// Linux a6xx_gmu.c names these A7xx GMU-local address ranges. This table
// classifies existing records; it is not a physical address or DMA mapping.
static const AdrenoFirmwareRegion regions[] = {
    {0, 0x4000, 0}, {0x4000, 0x1000000 - 0x4000, 1}, {0x10004000, 0x4000, 2}
};

extern "C" Nt01FirmwareStatus nt01_inspect_adreno750_firmware(
    uint32_t chip, Nt01FirmwareKind kind, const uint8_t *data, size_t size,
    Nt01FirmwareInfo *info)
{
    if (!info) return Nt01InvalidArgument;
    *info = {};
    if (!data || static_cast<unsigned>(kind) >= sizeof(pins)/sizeof(pins[0]))
        return Nt01InvalidArgument;
    if (chip != 0x43051401) return Nt01OtherChip;
    const NativeAdrenoFirmwareRules &rule = pins[kind];
    if (size != rule.bytes) return Nt01SizeMismatch;
    NativeAdrenoFirmwareView view{};
    if (NativeAdrenoFirmware::validate(data, size, &rule, &view) != kIOReturnSuccess)
        return Nt01DigestMismatch;
    Nt01FirmwareInfo result{};
    result.bytes = static_cast<uint32_t>(view.length);
    if (kind == Nt01Gmu) {
        AdrenoFirmwareBlock blocks[16];
        size_t count = 0;
        if (AdrenoFirmwarePlanGmu(view.bytes, view.length, regions, 3,
                                  blocks, 16, &count) != AdrenoFirmwareSuccess)
            return Nt01InvalidLayout;
        for (size_t i = 0; i < count; ++i) {
            const AdrenoFirmwareBlock &block = blocks[i];
            if (block.bytes == 0) {
                ++result.metadata_blocks;
                continue;
            }
            ++result.payload_blocks;
            switch (block.region_identifier) {
            case 0: result.itcm_bytes += block.bytes; break;
            case 1: result.icache_bytes += block.bytes; break;
            case 2: result.dtcm_bytes += block.bytes; break;
            default: return Nt01InvalidLayout;
            }
        }
    }
    *info = result;
    return Nt01Valid;
}
