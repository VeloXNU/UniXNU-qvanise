#pragma once
#include <stdint.h>
namespace Nt01Xo {
enum Flag : unsigned {
    Before = 1, Preexisting = 2, SetAttempt = 4, ObservedSet = 8,
    Measured = 16, ReleaseAttempt = 32, Returned = 64
};
// The covered register is the local GCC display XO branch CBCR. The exclusive
// caller owns bit 0 for this boot-time request. Preserve all other RW fields.
template<class Gate, class Measure>
void exercise(Gate &gate, Measure &measure, uint32_t *record) {
    const uint32_t before=gate.read();
    record[36]=before;
    uint32_t flags=Before;
    if(before&1) flags|=Preexisting;
    else {
        flags|=SetAttempt;
        gate.write(before|1U);
    }
    uint32_t active=gate.read();
    record[37]=active;
    if(active&1) {
        flags|=ObservedSet;
        measure();
        flags|=Measured;
    }
    if(!(before&1)) {
        uint32_t current=gate.read();
        if(current&1) {
            flags|=ReleaseAttempt;
            gate.write(current&~1U);
        }
    }
    record[38]=gate.read();
    if(!((record[38]^before)&1)) flags|=Returned;
    record[39]=flags;
}
}
