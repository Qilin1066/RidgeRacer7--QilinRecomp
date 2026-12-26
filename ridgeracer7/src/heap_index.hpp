// An index of the game's heap's used lists, so its allocation and its free find a block's place in the list without
// walking it from the start (recomp/src/main.cpp's cmd_lift puts the calls in the three lifted functions).
//
// The heap, as the game keeps it in guest memory (every word big-endian): a node is {next, previous, size, address},
// 16 bytes from the C library's malloc; a heap has its free list's sentinel at +0 and its used list's at +16 (each a
// circular list through the sentinel's own next and previous). The used list is in address order: the allocation
// inserts a node before the first one whose address is greater (an unsigned compare), and the free takes out the first
// one whose address is equal.
//
// The index is a map from address to node per heap, kept as the lifted code changes the list (heap_used_insert, _remove,
// _lost, heap_reset). Its answer is checked against the list each time: its ends against the sentinel's links and the
// node it gives (and the one after) against their own links and addresses. Anything that disagrees, or a list not in
// strictly rising order, drops the index and it is built again from the list at the next use; a list that won't build
// is walked as before. The lifted code is given the node just before the place and does the walk's last step itself, so
// its registers and every write are as the walk from the start leaves them.
//
// RR7_HEAP_INDEX=0 leaves every walk as it was. RR7_HEAP_CHECK=1 also walks each list from its start and compares.
//
// The free list is not indexed: the allocation walks it to the first block large enough, and the free to the block's
// place by address. RR7_HEAP_WALKS=1 (a development aid) goes through it as each of them does, and logs every 8,192
// how many blocks that was and how long it took. An allocation that finds no block is not counted.
#pragma once

#include <cstdint>

namespace rr7 {

// (The calls the lifted code makes: m the guest's memory, the others its registers, of which the low 32 bits are the
// guest's addresses.)
void heap_reset(uint8_t* m, uint64_t heap);
uint64_t heap_used_from(uint8_t* m, uint64_t heap, uint64_t node, uint64_t first);
void heap_used_insert(uint8_t* m, uint64_t heap, uint64_t node, uint64_t before);
uint64_t heap_used_find(uint8_t* m, uint64_t heap, uint64_t address, uint64_t first);
void heap_used_remove(uint8_t* m, uint64_t heap, uint64_t node);
void heap_used_lost(uint8_t* m, uint64_t heap);

struct HeapIndexStats {
    uint64_t started = 0;   // walks started from the index (allocations and frees)
    uint64_t walked = 0;    // walks left to start at the list's start
    uint64_t built = 0;     // indexes built from a list
    uint64_t dropped = 0;   // indexes dropped (a disagreement, a lost free, a reset)
    uint64_t refused = 0;   // lists that wouldn't build (not in strictly rising order, or not linked both ways)
    uint64_t checked = 0;   // RR7_HEAP_CHECK: answers compared with the full walk
    uint64_t differed = 0;  // and those that weren't the same (the full walk's answer was given)
};
HeapIndexStats heap_index_stats();

// RR7_HEAP_WALKS's counts since the last line logged: [0] the frees', [1] the allocations'.
struct HeapWalks {
    uint64_t calls = 0, blocks = 0, longest = 0, ns = 0;
};
HeapWalks heap_walks(bool allocations);
// (For the tests: as RR7_HEAP_INDEX, RR7_HEAP_CHECK and RR7_HEAP_WALKS, and every heap's index dropped.)
void heap_index_configure(bool enabled, bool check, bool walks = false);

}  // namespace rr7
