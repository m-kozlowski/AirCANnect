#pragma once

#include <stdint.h>

namespace aircannect {

// Combine two typed inputs to a listing witness. Callers accumulate a
// token per directory member so FAT enumeration order is not an input.
inline uint64_t report_input_mix(uint64_t a, uint64_t b) {
    b ^= a * UINT64_C(0x9e3779b97f4a7c15) + UINT64_C(0xd1b54a32d192ed03);
    b ^= b >> 30;
    b *= UINT64_C(0xbf58476d1ce4e5b9);
    b ^= b >> 27;
    b *= UINT64_C(0x94d049bb133111eb);
    return b ^ (b >> 31);
}

}  // namespace aircannect
