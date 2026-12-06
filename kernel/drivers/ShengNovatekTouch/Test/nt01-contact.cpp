// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host sanitizer test for Nt01NvtContact 109B point decoder, seqlock publisher, and NT01 portrait 1800x2880 calibration.
#include "../Nt01NvtContact.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned sinkCalls = 0;
static void testSink(void *) { ++sinkCalls; }
static bool calibrateNt01(void *, uint16_t rawX, uint16_t rawY, int *x, int *y) {
    if (!x || !y || rawX >= 18000u || rawY >= 28800u) return false;
    *x = (int)((uint32_t)rawX * 30479u / 17999u);
    *y = (int)((uint32_t)rawY * 20319u / 28799u);
    return true;
}
static void sealChecksum(uint8_t *f) {
    unsigned sum = 0;
    for (unsigned i = 1; i <= 64; ++i) sum += f[i];
    f[65] = (uint8_t)((0u - sum) & 0xffu);
}
static void putPoint(uint8_t *f, unsigned slot, unsigned id, unsigned status, uint16_t x, uint16_t y) {
    uint8_t *r = f + 1 + 6 * slot;
    r[0] = (uint8_t)((id << 3) | (status & 7u));
    r[1] = (uint8_t)(x >> 8); r[2] = (uint8_t)(x & 0xff);
    r[3] = (uint8_t)(y >> 8); r[4] = (uint8_t)(y & 0xff);
    r[5] = 20;
}

int main() {
    using namespace nt01touch;
    volatile uint32_t seq = 0, count = 99;
    volatile int ids[12] = {}, xs[12] = {}, ys[12] = {};
    Mailbox box{&seq, &count, ids, xs, ys, 10, testSink, nullptr};
    State st{}; Changes ch{};
    uint8_t f[frameBytes] = {};

    // 1. Special recovery (0xfe) and handshake (0x77) frames
    for (unsigned i = 1; i <= 6; ++i) f[i] = 0xfe;
    assert(decode(f, frameBytes, 10, st, ch) == Status::special);
    for (unsigned i = 1; i <= 6; ++i) f[i] = 0x77;
    assert(decode(f, frameBytes, 10, st, ch) == Status::special);

    // 2. Two-finger touch at corners (0,0) and (17999,28799) -> (0,0) and (30479,20319)
    memset(f, 0, sizeof f);
    putPoint(f, 0, 1, 1, 0, 0);
    putPoint(f, 1, 3, 2, 17999, 28799);
    sealChecksum(f);
    assert(consume(f, frameBytes, 10, st, ch, box, calibrateNt01, nullptr) == Status::ok);
    assert(st.mask == 0x5 && ch.down == 0x5 && ch.move == 0 && ch.up == 0);
    assert(seq == 2 && count == 2 && sinkCalls == 1);
    assert(ids[0] == 1 && xs[0] == 0 && ys[0] == 0);
    assert(ids[1] == 3 && xs[1] == 30479 && ys[1] == 20319);

    // 3. Bad checksum rejected without mutating state
    f[65] ^= 1;
    assert(consume(f, frameBytes, 10, st, ch, box, calibrateNt01, nullptr) == Status::integrity);
    assert(st.mask == 0x5 && seq == 2);

    // 4. Out-of-range coordinate and invalid ID slots are skipped individually while preserving valid fingers
    memset(f, 0, sizeof f);
    putPoint(f, 0, 2, 1, 9000, 14000);
    putPoint(f, 1, 1, 1, 18000, 100);
    putPoint(f, 2, 0, 1, 100, 100);
    putPoint(f, 3, 11, 1, 200, 200);
    sealChecksum(f);
    assert(consume(f, frameBytes, 10, st, ch, box, calibrateNt01, nullptr) == Status::ok);
    assert(st.mask == 0x2 && count == 1 && ids[0] == 2);

    // 4b. Duplicate ID still rejected without mutating state
    memset(f, 0, sizeof f);
    putPoint(f, 0, 2, 1, 100, 200);
    putPoint(f, 1, 2, 2, 300, 400);
    sealChecksum(f);
    assert(decode(f, frameBytes, 10, st, ch) == Status::duplicate);
    assert(st.mask == 0x2);

    // 5. All fingers lifted -> explicit release
    memset(f, 0, sizeof f);
    sealChecksum(f);
    assert(consume(f, frameBytes, 10, st, ch, box, calibrateNt01, nullptr) == Status::ok);
    assert(st.mask == 0 && ch.up == 0x2 && count == 0 && seq == 6 && sinkCalls == 3);

    puts("PASS: Nt01NvtContact 109B point decode, bounds/CRC checks, seqlock publish, and 1800x2880 calibration");
    return 0;
}
