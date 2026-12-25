// The game's own unpacker of its archive's packs, run as host code: the lifter recognises the function by a hash of its
// instructions, as it does the C library's memcpy (native_calls.hpp), and calls this; the lifted body runs whatever this
// leaves undone.
//
// The packed data is a run of 16-bit little-endian tokens. Above 0xFEFF: (token & 0xFF) + 1 bytes follow and are copied
// as they are. Otherwise (token & 31) + 3 bytes are copied, one after another, from (token >> 5) + 1 bytes back in what
// was unpacked. The state is four big-endian words: +0 the packed data's end, +4 where it is read next, +12 where the
// next byte goes. The game reads a pack into the end of the buffer it unpacks to, so the output runs up behind the input.
#pragma once

#include <cstdint>
#include <cstring>

#include "qilin/rt/cpu.hpp"

namespace qilin::rt {

namespace unpack_detail {

inline uint32_t be32(const uint8_t* p) { return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]; }
inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24), p[1] = static_cast<uint8_t>(v >> 16), p[2] = static_cast<uint8_t>(v >> 8), p[3] = static_cast<uint8_t>(v);
}

// A match copied in wide steps: `n` bytes (3 to 34) to `to` from `back` bytes before it, writing up to 48 bytes in all.
inline void copy_match_wide(uint8_t* to, uint32_t back, uint32_t n) {
    const uint8_t* from = to - back;
    if (back >= 16) {
        // (Two steps whatever the length: whether one would do is not a thing the processor can guess.)
        std::memcpy(to, from, 16);
        std::memcpy(to + 16, from + 16, 16);
        if (n > 32) std::memcpy(to + 32, from + 32, 16);
        return;
    }
    // Nearer than a step: the bytes repeat. The first eight are made one by one (or as a whole for the common short
    // periods); from there a source a whole number of periods back is at least eight bytes away.
    static constexpr uint8_t kPeriods[8] = {0, 8, 8, 9, 8, 10, 12, 14};
    uint32_t period = back;
    if (back < 8) {
        if (back == 1) {
            std::memset(to, *from, 8);
        } else if (back == 4) {
            std::memcpy(to, from, 4);
            std::memcpy(to + 4, from, 4);
        } else {
            for (unsigned i = 0; i < 8; ++i) to[i] = from[i];
        }
        period = kPeriods[back];
    } else {
        std::memcpy(to, from, 8);
    }
    for (uint32_t at = 8; at < n; at += 8) std::memcpy(to + at, to + at - period, 8);
}

}  // namespace unpack_detail

// r3 the state, r4 how long it may take in ticks of the time base (0x7FFFFFFF: as long as it needs), looked at every 1000
// tokens as the game does. True: done or out of time, r3 what the game's returns (1 when all of the input is used up).
// False: the state in guest memory is good up to the next token, which needs the lifted body: a literal run whose place
// overlaps its source (the guest's memcpy decides what that leaves), an address that would wrap, or output about to run
// over the state itself.
inline bool native_unpack(Cpu& c) {
    using namespace unpack_detail;
    // What a wide copy may write past its last byte, and how much input must be left for the output still to come to
    // cover that (three bytes of input are at least one of output): so nothing past the output's end is touched.
    constexpr uint64_t kPast = 48, kLeft = 3 * kPast + 2 + 256;
    uint8_t* const m = c.mem;
    const uint64_t state = static_cast<uint32_t>(c.r[3]);
    if (state > 0xFFFFFFF0u) return false;
    const uint32_t budget = static_cast<uint32_t>(c.r[4]);
    const bool timed = budget != 0x7FFFFFFFu;
    const uint32_t began = timed ? static_cast<uint32_t>(c.hooks->time_base(c)) : 0;
    const uint64_t end = be32(m + state);
    uint64_t src = be32(m + state + 4), dst = be32(m + state + 12);
    if (src < end && dst < state + 16 && state < dst) return false;  // (the output starts in the state)
    if (end > state && src < state + 16 && src < end) return false;  // (the input runs through it)
    const uint64_t barrier = state >= dst ? state : uint64_t{1} << 32;  // the output stays below this
    uint32_t used = 0;
    bool finished = true;
    for (;;) {
        if (timed) {
            used = static_cast<uint32_t>(c.hooks->time_base(c)) - began;
            if (used > budget) break;
        }
        unsigned left = 1000;
        for (; src < end && left; --left) {
            if (src > 0xFFFFFE00u) { finished = false; break; }
            const uint32_t token = uint32_t{m[src]} | uint32_t{m[src + 1]} << 8;
            if (token > 0xFEFF) {
                const uint64_t from = src + 2;
                const uint32_t n = (token & 0xFF) + 1;
                if (dst + n > barrier || (dst < from + n && from < dst + n)) { finished = false; break; }
                if (n <= 32 && end - src >= kLeft && dst + kPast <= barrier && (dst + kPast <= from || dst >= end)) {
                    uint8_t run[32];
                    std::memcpy(run, m + from, 32);
                    std::memcpy(m + dst, run, 32);
                } else {
                    std::memcpy(m + dst, m + from, n);
                }
                src = from + n;
                dst += n;
            } else {
                const uint32_t n = (token & 31) + 3, back = (token >> 5) + 1;
                if (dst + n > barrier || back > dst) { finished = false; break; }
                src += 2;
                if (end >= src + kLeft && dst + kPast <= barrier && (dst + kPast <= src || dst >= end)) {
                    copy_match_wide(m + dst, back, n);
                } else {
                    for (uint32_t i = 0; i < n; ++i) m[dst + i] = m[dst + i - back];
                }
                dst += n;
            }
        }
        if (!finished || left) break;
        if (!timed && src >= end) break;
    }
    put_be32(m + state + 4, static_cast<uint32_t>(src));
    put_be32(m + state + 12, static_cast<uint32_t>(dst));
    if (!finished) {
        if (timed) c.r[4] = budget - used;
        return false;
    }
    c.r[3] = src == end;
    return true;
}

}  // namespace qilin::rt
