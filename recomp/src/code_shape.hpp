// A function's shape: a hash of its instructions without what the linker wrote into them, so the same source compiled into
// another region's program has the same one wherever it and what it uses lie.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace qilin {

// 64-bit FNV-1a over the function's code (big-endian words), with these left out: how far a
// call or branch out of the function goes, and which entry of the table of contents (r2) an instruction names. Branches
// inside the function, registers, sizes and every other constant count.
inline uint64_t code_shape(std::span<const uint8_t> code) {
    uint64_t hash = 0xCBF29CE484222325ull;
    const auto outside = [&](size_t at, uint32_t displacement, uint32_t sign) {
        const int64_t to = static_cast<int64_t>(at) + static_cast<int64_t>(displacement) - (displacement & sign ? int64_t{sign} * 2 : 0);
        return to < 0 || to >= static_cast<int64_t>(code.size());
    };
    for (size_t at = 0; at + 4 <= code.size(); at += 4) {
        uint32_t word = uint32_t{code[at]} << 24 | uint32_t{code[at + 1]} << 16 | uint32_t{code[at + 2]} << 8 | code[at + 3];
        const uint32_t op = word >> 26, base = (word >> 16) & 31;
        const bool absolute = (word & 2) != 0;  // (the branches')
        if (op == 18 && !absolute) {
            if (outside(at, word & 0x03FFFFFCu, 0x02000000u)) word &= ~0x03FFFFFCu;
        } else if (op == 16 && !absolute) {
            if (outside(at, word & 0xFFFCu, 0x8000u)) word &= ~0xFFFCu;
        } else if (base == 2 && (op == 14 || op == 15 || (op >= 32 && op <= 55))) {  // addi, addis, the loads and stores
            word &= ~0xFFFFu;
        } else if (base == 2 && (op == 58 || op == 62)) {  // ld, std and theirs: the last two bits say which
            word &= ~0xFFFCu;
        }
        for (int shift = 24; shift >= 0; shift -= 8) hash = (hash ^ ((word >> shift) & 0xFF)) * 0x100000001B3ull;
    }
    return hash;
}

// How often each of a set of functions was found, for a mend that needs them all: whether each was, exactly once. (One found
// twice is another function that looks the same, or a second copy: which of them the game means isn't known.)
inline bool each_found_once(std::span<const size_t> found) {
    for (const size_t n : found)
        if (n != 1) return false;
    return !found.empty();
}

}  // namespace qilin
