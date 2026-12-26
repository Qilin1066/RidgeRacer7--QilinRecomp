// The C library's functions that the lifter recognises in a program (recomp/src/main.cpp's cmd_lift, by a hash of
// their instructions) and lifts as calls of the host's own: each returns false where the host's can't give the guest's
// result, and the lifted body runs instead.
#pragma once

#include <cstdint>
#include <cstring>

#include "qilin/rt/cpu.hpp"

namespace qilin::rt {

// memcpy(r3 to, r4 from, r5 bytes), returning `to` in r3 (both addresses 32-bit, as the guest's code masks them). Not
// for ranges that overlap (the guest's copies forwards or backwards by the two addresses' places in their pages, and
// what an overlapping call leaves follows that order) or that run past the guest's 4 GiB: false, for the lifted body.
inline bool native_copy(Cpu& c) {
    const uint64_t to = static_cast<uint32_t>(c.r[3]), from = static_cast<uint32_t>(c.r[4]), n = c.r[5];
    constexpr uint64_t kSpace = uint64_t{1} << 32;
    if (n > kSpace - to || n > kSpace - from) return false;
    if (n && to < from + n && from < to + n) return false;
    if (n) std::memcpy(c.mem + to, c.mem + from, static_cast<size_t>(n));
    c.r[3] = to;
    return true;
}

// memmove(r3 to, r4 from, r5 bytes), returning r3 as it was; the ranges may overlap. Not for ranges that run up to or past
// the guest's 4 GiB (the guest compares and counts down from their ends' low words), nor a count past 32 bits.
inline bool native_move(Cpu& c) {
    const uint64_t to = static_cast<uint32_t>(c.r[3]), from = static_cast<uint32_t>(c.r[4]), n = c.r[5];
    constexpr uint64_t kSpace = uint64_t{1} << 32;
    if (n >= kSpace - to || n >= kSpace - from) return false;
    if (n) std::memmove(c.mem + to, c.mem + from, static_cast<size_t>(n));
    return true;
}

// memset(r3 to, r4 the byte in its low 8 bits, r5 bytes), returning r3 as it was. Not for a range that ends at or past the
// guest's 4 GiB (the guest compares its end's low word), nor one starting in the first 64 bytes, where the guest's
// 64-byte rounds count wrongly: false, for the lifted body.
inline bool native_set(Cpu& c) {
    const uint64_t to = static_cast<uint32_t>(c.r[3]), n = static_cast<uint32_t>(c.r[5]);
    if (to < 64 || to + n >= uint64_t{1} << 32) return false;
    if (n) std::memset(c.mem + to, static_cast<int>(c.r[4] & 0xFF), static_cast<size_t>(n));
    return true;
}

}  // namespace qilin::rt
