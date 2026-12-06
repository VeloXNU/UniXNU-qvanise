#include "Nt01WifiRails.h"
#include <assert.h>

int main() {
    using namespace Nt01Wifi;
    static_assert(votePayload(0x800003ac) == 940);
    static_assert(votePayload(0x80000000) == 0);
    static_assert(votePayload(0xc00003ac) != 940);
    uint32_t bases[railCount] = {0x40000, 0x40100, 0x40200, 0x40300, 0x40400, 0x40500, 0x40600};
    uint32_t snapshot[railCount][registerCount]{};
    Vote votes[railCount * registerCount]{};
    unsigned count = 0;
    assert(makeVotes(bases, snapshot, votes, count));
    assert(count == railCount * registerCount);
    for (unsigned i = 0; i < railCount; ++i) {
        const Vote *row = votes + i * registerCount;
        assert(row[0].address == bases[i] && row[0].newValue == rails[i].millivolts);
        assert(row[1].address == bases[i] + 8 && row[1].newValue == 7);
        assert(row[2].address == bases[i] + 4 && row[2].newValue == 1);
    }
    snapshot[0][Enable] = 1;
    assert(!makeVotes(bases, snapshot, votes, count));
    snapshot[0][Voltage] = rails[0].millivolts;
    assert(makeVotes(bases, snapshot, votes, count));
    assert(count == (railCount - 1) * registerCount && votes[0].address == bases[1]);
    bases[1] = bases[0];
    assert(!makeVotes(bases, snapshot, votes, count));
    bases[1] = 0x30000;
    assert(!makeVotes(bases, snapshot, votes, count));
}
