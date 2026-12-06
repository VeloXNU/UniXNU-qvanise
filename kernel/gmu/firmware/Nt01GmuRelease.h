#pragma once
#include <stddef.h>
#include <stdint.h>
namespace Nt01GmuRelease {
struct Blob { const uint8_t *data; size_t size; };
struct Images { Blob gmu, sqe, aqe; };
enum class Region : uint8_t { Itcm, Cache, Dtcm, NoncachedKernel };
struct Load { Region region; uint32_t gmuAddress; Blob payload; };
struct Requirement { Region region; uint32_t gmuAddress, bytes; bool persistent; };
struct Prepared {
    Images images;
    Load loads[16];
    Requirement requirements[16];
    uint8_t loadCount, requirementCount;
};
enum class Status : unsigned { Ok, WrongChip, InvalidInput, InvalidDigest, InvalidLayout };
Status prepare(uint32_t chip,const Images &images,Prepared &out);
unsigned prepareBuiltin(uint32_t chip);
const Prepared *published();
}
