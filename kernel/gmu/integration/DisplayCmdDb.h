// Read-only Command DB decoding for the NT01's four display resources.
#pragma once
#include "QcomRpmh.h"

namespace DisplayCmdDb {
enum class Rail : unsigned { Mmcx, Mx, Cx, Xo, Count };
constexpr size_t count = static_cast<size_t>(Rail::Count);
constexpr size_t aperture = 0x20000;
constexpr uint64_t physicalBase = 0x81c60000;
constexpr size_t maxLevels = 32; // Linux rpmhpd.c RPMH_ARC_MAX_LEVELS
constexpr char gmuNames[2][9]={"mxc.lvl","gfx.lvl"};
constexpr char names[count][9] = {"mmcx.lvl", "mx.lvl", "cx.lvl", "xo.lvl"};
enum class Status { Ok, Malformed, NotFound };
enum class Failure : uint8_t { None, InputSize, HeaderMagic, GroupTableBounds, AuxBase,
    DuplicateSlave, GroupTableOverlap, NonArcGroup, NonArcAddress, DuplicateName, OddAux,
    AuxTooLarge, AuxBounds, AuxCrossesDirectory, AuxCrossesGroup, AuxCrossesNextTable,
    DuplicateAddress, PartialAuxOverlap };
struct Resource {
    uint32_t address;
    uint16_t words[maxLevels];
    uint8_t wordCount;
    uint8_t byteCount;
};
struct Table { Resource rows[count]; };
struct Span { size_t begin, end; };

inline bool fits(size_t start, size_t length, size_t limit) {
    return start <= limit && length <= limit - start;
}
inline bool overlaps(Span x, Span y) {
    return x.begin < x.end && y.begin < y.end && x.begin < y.end && y.begin < x.end;
}
inline bool disjointFromManaged(uint64_t base, uint64_t size) {
    if (!size || base > UINT64_MAX - size) return false;
    return base + size <= physicalBase || physicalBase + aperture <= base;
}
// The adapter must present only the verified DT resource. Access is through
// indexed table fields; no signature searches and no whole-aperture copies.
template <class Bytes>
Status read(const Bytes &db, size_t limit, Table &output, bool requireComplete=true, Failure *reason=nullptr, bool phyVrm=false, bool gpu=false, bool bcm=false, bool cnoc=false) {
    if (reason) *reason=Failure::None;
    auto fail=[&](Failure why) {
        if (reason) *reason=why;
        return Status::Malformed;
    };
    constexpr size_t headerSize = 144, groupSize = 16, entrySize = 24, maxGroups = 8;
    const uint16_t accelerator = bcm ? 5 : (phyVrm ? 4 : 3);
    const size_t expectedCount=(phyVrm || cnoc) ? 1 : (gpu ? 2 : count);
    constexpr char bcmNames[4][9]={"SH1","SH0","ACV","MC0"};
    constexpr char cnocId[9]="CN0";
    constexpr char phyId[9]="ldoi1";
    if (limit < headerSize || limit > aperture) return fail(Failure::InputSize);
    auto u16 = [&](size_t at) -> uint16_t {
        return static_cast<uint16_t>(db[at]) | (static_cast<uint16_t>(db[at+1]) << 8);
    };
    auto u32 = [&](size_t at) -> uint32_t {
        return static_cast<uint32_t>(u16(at)) | (static_cast<uint32_t>(u16(at+2)) << 16);
    };
    if (u32(4) != QCOM_CMD_DB_MAGIC) return fail(Failure::HeaderMagic);
    struct Group { uint16_t slave; Span entries; size_t aux; };
    Group groups[maxGroups] = {};
    unsigned nGroups = 0;
    for (size_t s=0; s<maxGroups; ++s) {
        const size_t h=8+s*groupSize;
        const uint16_t slave=u16(h);
        if (!slave) break;
        const uint16_t entriesInGroup=u16(h+6);
        if (!entriesInGroup) continue; // Stock driver skips the group before fetching its offsets.
        const size_t first=headerSize+u16(h+2), aux=headerSize+u16(h+4);
        const size_t bytes=static_cast<size_t>(entriesInGroup)*entrySize;
        if (!fits(first,bytes,limit)) return fail(Failure::GroupTableBounds);
        if (aux>limit) return fail(Failure::AuxBase);
        Span entries{first,first+bytes};
        for (unsigned j=0;j<nGroups;++j) {
            // Multiple directories may describe the same slave type. They must remain non-overlapping.
            if (overlaps(groups[j].entries,entries)) return fail(Failure::GroupTableOverlap);
        }
        groups[nGroups++]={slave,entries,aux};
    }
    Table candidate={};
    bool found[count]={};
    Span used[count]={};
    unsigned matched=0;
    for (unsigned s=0;s<nGroups;++s) {
        const auto &g=groups[s];
        for (size_t at=g.entries.begin;at<g.entries.end;at+=entrySize) {
            uint8_t key[8];
            for (size_t j=0;j<8;++j) key[j]=db[at+j];
            for (size_t r=0;r<expectedCount;++r) {
                const char *wanted=cnoc ? cnocId : bcm ? bcmNames[r] : (phyVrm ? phyId : (gpu ? gmuNames[r] : names[r]));
                bool equals=true;
                for (size_t j=0;j<8;++j) if (key[j]!=static_cast<uint8_t>(wanted[j])) equals=false;
                if (!equals) continue;
                const uint32_t address=u32(at+16);
                const size_t len=u16(at+20), aux=g.aux+u16(at+22);
                if (g.slave!=accelerator) return fail(Failure::NonArcGroup);
                if (((address>>16)&7)!=accelerator) return fail(Failure::NonArcAddress);
                if (found[r]) return fail(Failure::DuplicateName);
                if (!phyVrm && len%2) return fail(Failure::OddAux);
                if (len>2*maxLevels) return fail(Failure::AuxTooLarge);
                if (!fits(aux,len,limit)) return fail(Failure::AuxBounds);
                Span data{aux,aux+len};
                for (unsigned j=0;j<nGroups;++j) {
                    if (overlaps(groups[j].entries,data)) return fail(Failure::AuxCrossesDirectory);
                    // An auxiliary offset must stay in its own group's data region.
                    // Empty auxiliaries read no bytes and may use the shared zero offset.
                    if (len && j!=s && groups[j].aux>g.aux && data.end>groups[j].aux)
                        return fail(Failure::AuxCrossesGroup);
                    if (len && groups[j].entries.begin>g.aux && data.end>groups[j].entries.begin)
                        return fail(Failure::AuxCrossesNextTable);
                }
                for (size_t j=0;j<count;++j) {
                    if (found[j] && candidate.rows[j].address==address) return fail(Failure::DuplicateAddress);
                    // Distinct resources may legitimately reference a shared AUX table.
                    if (found[j] && overlaps(used[j],data) &&
                        (used[j].begin!=data.begin || used[j].end!=data.end)) return fail(Failure::PartialAuxOverlap);
                }
                Resource &row=candidate.rows[r];
                row.address=address;
                row.byteCount=static_cast<uint8_t>(len);
                row.wordCount=static_cast<uint8_t>((len+1)/2);
                for (unsigned j=0;j<len;++j)
                    row.words[j/2]|=static_cast<uint16_t>(db[aux+j])<<((j%2)*8);
                found[r]=true;
                used[r]=data;
                ++matched;
            }
        }
    }
    if (requireComplete && matched!=expectedCount) return Status::NotFound;
    output=candidate;
    return Status::Ok;
}
}
