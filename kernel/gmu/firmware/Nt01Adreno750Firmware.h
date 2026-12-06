/* Routines to inspect PQ83P02-UN release files supplied by the caller. */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum Nt01FirmwareKind { Nt01Gmu, Nt01Sqe, Nt01Aqe };
enum Nt01FirmwareStatus { Nt01Valid, Nt01InvalidArgument, Nt01OtherChip,
                          Nt01SizeMismatch, Nt01DigestMismatch, Nt01InvalidLayout };
struct Nt01FirmwareInfo {
    uint32_t bytes;
    uint32_t metadata_blocks;
    uint32_t payload_blocks;
    uint32_t itcm_bytes;
    uint32_t icache_bytes;
    uint32_t dtcm_bytes;
};
extern "C" Nt01FirmwareStatus nt01_inspect_adreno750_firmware(
    uint32_t chip, Nt01FirmwareKind kind, const uint8_t *data, size_t size,
    Nt01FirmwareInfo *info);
