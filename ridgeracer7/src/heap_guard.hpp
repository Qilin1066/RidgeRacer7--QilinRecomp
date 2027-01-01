// The C library's heap, when a mark of it was written over.
//
// The library keeps a word before each block it gives (its size, and whether it and the one before it are in use). Its free
// looks at the block's and at the next one's, and calls abort() where they can't be: the game ends with "abort() is called"
// and exit code 1, however small the harm. The menus' cars did that (car_scene.hpp, issues 49 and 54).
//
// qilin lift puts heap_block_left before that call (recomp/src/main.cpp), which is known by the library's own code and needs
// nothing of the game's: the block is left as it is, never given out again. A block with a spoiled mark is refused in the same
// way when its own turn comes, so nothing is ever made of the wrong size.
#pragma once

#include <algorithm>
#include <cstdint>

namespace rr7 {

// Whether to leave the block and go on (else the library ends the game): `chunk` its place, 8 before what the game was given.
bool heap_block_left(uint64_t chunk);
uint64_t heap_blocks_left();  // how many were
// A development aid: RR7_HEAP_MARKS=<where the program keeps the place of the library's state, hex> follows the marks from the
// first block to the last at each turn of the window's loop, and logs the first that can't be (docs/runtime.md).
void heap_marks_look(uint64_t flip);
// What the log shows around a block's place: up to 32 bytes before it and 64 from it, but not past the 64 KB page it is in. The
// game's memory is given in whole ones of those, and next to the heap's last may be none (a read there would end the game).
struct MarkWords {
    uint32_t from, count;  // of four bytes each
};
constexpr MarkWords words_around(uint32_t at) {
    const uint32_t in_page = at & 0xffffu, before = std::min(in_page, 32u), after = std::min(0x10000u - in_page, 64u);
    return {at - before, (before + after) / 4};
}
// As the program starts: what qilin lift found in it, and whether that is all the menus' cars need.
void lifted_places(bool cars_mended, const char* found);

}  // namespace rr7
