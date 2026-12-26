// The heap index (ridgeracer7/src/heap_index.hpp) against the walk it shortens: the game's heap set-up, allocation and
// free written out here instruction by instruction as their lifted code runs them (000C19C4, 000C1A7C and 000C1C20,
// with the calls qilin lift puts in at the same places), run on one synthetic heap three times over the same random
// sequence: index off (the lifted code as it was), on, and on with RR7_HEAP_CHECK. Every result and every register
// the lifted code leaves, and the guest memory at the end, must be the same in all three, including after blocks of no
// bytes (an address twice in the list) and nodes another writer takes out of the list behind the index's back.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "heap_index.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "heap_index_test: %s\n", message);
    std::exit(1);
}

constexpr uint32_t kHeap = 0x800, kNodes = 0x1000, kMemory = 8u << 20, kBase = 0x10000000u, kSize = 0x08000000u;

struct Guest {
    std::vector<uint8_t> mem = std::vector<uint8_t>(kMemory);
    uint32_t bump = kNodes;
    std::vector<uint32_t> spare;  // freed nodes, given again last first (as a C library's malloc may)

    uint8_t* m() { return mem.data(); }
    uint32_t rd(uint64_t at) const {
        const uint8_t* p = mem.data() + static_cast<uint32_t>(at);
        return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
    }
    void wr(uint64_t at, uint64_t value) {
        uint8_t* p = mem.data() + static_cast<uint32_t>(at);
        const auto v = static_cast<uint32_t>(value);
        p[0] = static_cast<uint8_t>(v >> 24), p[1] = static_cast<uint8_t>(v >> 16), p[2] = static_cast<uint8_t>(v >> 8), p[3] = static_cast<uint8_t>(v);
    }
    uint32_t node_alloc() {
        if (!spare.empty()) {
            const uint32_t n = spare.back();
            spare.pop_back();
            return n;
        }
        check(bump + 16 <= kMemory, "test node space");
        bump += 16;
        return bump - 16;
    }
    void node_free(uint32_t n) { spare.push_back(n); }
};

// What the lifted code leaves in the registers its callers can see.
struct Regs {
    uint64_t r0 = 0, r3 = 0, r7 = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0, k7a = 0, k7b = 0;
    bool operator==(const Regs&) const = default;
};

uint64_t lo(uint64_t v) { return v & 0xFFFFFFFFull; }

// 000C19C4: one free node over the whole space, the used list empty.
void heap_init(Guest& g, uint32_t h, uint32_t base, uint32_t size) {
    rr7::heap_reset(g.m(), h);
    g.wr(h + 32, base);
    g.wr(h + 36, size);
    const uint32_t r3 = g.node_alloc();
    const uint64_t r9 = lo(h + 16ull);
    g.wr(r3 + 4, h);
    g.wr(r3 + 12, g.rd(h + 32));
    g.wr(h + 0, r3);
    g.wr(h + 20, r9);
    g.wr(r3 + 0, h);
    g.wr(h + 4, r3);
    g.wr(h + 16, r9);
    g.wr(r3 + 8, g.rd(h + 36));
}

// 000C1A7C(heap, bytes): the first free block that fits, split or taken whole, its node put in the used list.
Regs heap_alloc(Guest& g, uint32_t h, uint64_t bytes) {
    uint64_t r0 = 0, r3 = h, r4 = bytes, r8 = 0xAAAA, r9 = 0xBBBB, r10 = 0xCCCC, r11 = 0xDDDD, r27 = 0, r28 = 0, r29 = 0, r31 = 0;
    uint64_t k7a = 0, k7b = 0;
    r4 = r4 + 127;
    r31 = g.rd(r3);
    r27 = r3;
    k7a = lo(r31), k7b = lo(r3);
    r28 = lo(r4) & 0xFFFFFF80ull;
    if (k7a == k7b) goto fail;
    r0 = g.rd(r31 + 8);
    k7a = lo(r28), k7b = lo(r0);
    if (k7a > k7b) goto B60;
ABC:
    k7a = lo(r28), k7b = lo(r0);
    if (k7a < k7b) goto B7C;
    r10 = g.rd(r31 + 4);
    r0 = r27 + 16;
    r11 = g.rd(r31);
    r9 = lo(r10);
    r8 = lo(r0);
    g.wr(r9, r11);
    r3 = g.rd(r27 + 16);
    r9 = g.rd(r31);
    k7a = lo(r3), k7b = lo(r8);
    g.wr(r9 + 4, r10);
    if (k7a == k7b) goto BF0;
AF0:
    r3 = rr7::heap_used_from(g.m(), r27, r31, r3);
    r11 = g.rd(r31 + 12);
    r0 = g.rd(r3 + 12);
    r9 = lo(r11);
    k7a = lo(r0), k7b = lo(r9);
    if (!(k7a > k7b)) goto B44;
B04:
    rr7::heap_used_insert(g.m(), r27, r31, r3);
    r0 = g.rd(r3 + 4);
    r11 = lo(r11);
    g.wr(r31, r3);
    g.wr(r31 + 4, r0);
    r9 = g.rd(r3 + 4);
    g.wr(r3 + 4, r31);
    r3 = r11;
    g.wr(r9, r31);
    return {.r0 = r0, .r3 = r3, .r7 = 0, .r8 = r8, .r9 = r9, .r10 = r10, .r11 = r11, .k7a = k7a, .k7b = k7b};
B44:
    r3 = g.rd(r3);
    k7a = lo(r8), k7b = lo(r3);
    if (k7a == k7b) goto B04;
    r0 = g.rd(r3 + 12);
    k7a = lo(r0), k7b = lo(r9);
    if (!(k7a > k7b)) goto B44;
    goto B04;
B60:
    r31 = g.rd(r31);
    k7a = lo(r27), k7b = lo(r31);
    if (k7a == k7b) goto fail;
    r0 = g.rd(r31 + 8);
    k7a = lo(r28), k7b = lo(r0);
    if (k7a > k7b) goto B60;
    goto ABC;
B7C:
    r29 = g.rd(r31 + 12);
    r3 = g.node_alloc();
    r10 = g.rd(r31);
    r0 = g.rd(r31 + 8);
    r29 = r29 + r28;
    g.wr(r3, r10);
    r0 = r0 - r28;
    r29 = lo(r29);
    r9 = g.rd(r10 + 4);
    g.wr(r3 + 8, r0);
    r0 = r27 + 16;
    g.wr(r3 + 4, r9);
    r11 = g.rd(r10 + 4);
    r8 = lo(r0);
    g.wr(r10 + 4, r3);
    r10 = g.rd(r31 + 4);
    g.wr(r11, r3);
    r9 = lo(r10);
    r11 = g.rd(r31);
    g.wr(r3 + 12, r29);
    g.wr(r9, r11);
    r3 = g.rd(r27 + 16);
    r9 = g.rd(r31);
    k7a = lo(r3), k7b = lo(r8);
    g.wr(r31 + 8, r28);
    g.wr(r9 + 4, r10);
    if (!(k7a == k7b)) goto AF0;
BF0:
    r11 = g.rd(r31 + 12);
    goto B04;
fail:
    return {.r0 = r0, .r3 = 0, .r7 = 0, .r8 = r8, .r9 = r9, .r10 = r10, .r11 = 0, .k7a = k7a, .k7b = k7b};
}

// 000C1C20(heap, address): the block's node out of the used list, into the free list in address order, merged with
// the free blocks either side that touch it. (Only for addresses the heap gave: the guest's own "not found" path
// unlinks a node at address 0.)
Regs heap_free(Guest& g, uint32_t h, uint64_t address) {
    uint64_t r0 = 0, r3 = h, r4 = address, r7 = 0, r8 = 0xAAAA, r9 = 0, r10 = 0xCCCC, r11 = 0xDDDD, r31 = 0;
    uint64_t k7a = 0, k7b = 0;
    r7 = r3;
    r0 = r3 + 16;
    r3 = g.rd(r3 + 16);
    r9 = lo(r0);
    r3 = rr7::heap_used_find(g.m(), r7, r4, r3);
    k7a = lo(r3), k7b = lo(r9);
    check(k7a != k7b, "free of a block in an empty list");
    goto C58;
C4C:
    r3 = g.rd(r3);
    k7a = lo(r9), k7b = lo(r3);
    check(k7a != k7b, "free of a block not in the list");
C58:
    r0 = g.rd(r3 + 12);
    k7a = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r0))), k7b = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r4)));
    if (!(k7a == k7b)) goto C4C;
    rr7::heap_used_remove(g.m(), r7, r3);
    r31 = r3;
    r11 = g.rd(r31 + 4);
    r0 = g.rd(r31);
    r9 = lo(r11);
    g.wr(r9, r0);
    r10 = g.rd(r7);
    r9 = g.rd(r31);
    k7a = lo(r10), k7b = lo(r7);
    g.wr(r9 + 4, r11);
    if (k7a == k7b) {
        r8 = g.rd(r31 + 12);
        goto CA0;
    }
    r8 = g.rd(r31 + 12);
    r0 = g.rd(r10 + 12);
    r9 = lo(r8);
    k7a = lo(r0), k7b = lo(r9);
    if (k7a > k7b) goto CA0;
D00:
    r10 = g.rd(r10);
    k7a = lo(r7), k7b = lo(r10);
    if (k7a == k7b) goto CA0;
    r0 = g.rd(r10 + 12);
    k7a = lo(r0), k7b = lo(r9);
    if (!(k7a > k7b)) goto D00;
CA0:
    r0 = g.rd(r10 + 4);
    g.wr(r31, r10);
    g.wr(r31 + 4, r0);
    r9 = g.rd(r10 + 4);
    r7 = g.rd(r31 + 8);
    g.wr(r9, r31);
    r3 = g.rd(r31);
    r9 = r8 + r7;
    g.wr(r10 + 4, r31);
    r0 = g.rd(r3 + 12);
    k7a = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r9))), k7b = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r0)));
    if (k7a == k7b) {
        // D48: the next free block taken into this one.
        r10 = g.rd(r3 + 4);
        r11 = g.rd(r3);
        r9 = lo(r10);
        r0 = g.rd(r3 + 8);
        g.wr(r9, r11);
        r0 = r7 + r0;
        r9 = g.rd(r3);
        g.wr(r31 + 8, r0);
        g.wr(r9 + 4, r10);
        g.node_free(static_cast<uint32_t>(r3));
    }
    r7 = g.rd(r31 + 4);
    r8 = g.rd(r31 + 12);
    r10 = lo(r7);
    r0 = g.rd(r10 + 12);
    r11 = g.rd(r10 + 8);
    r0 = r0 + r11;
    k7a = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r0))), k7b = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(r8)));
    if (k7a == k7b) {
        // D94: this one taken into the free block before it.
        r0 = g.rd(r31);
        r3 = r31;
        r9 = g.rd(r31 + 8);
        g.wr(r10, r0);
        r9 = r11 + r9;
        r11 = g.rd(r31);
        g.wr(r10 + 8, r9);
        g.wr(r11 + 4, r7);
        g.node_free(static_cast<uint32_t>(r3));
    }
    return {.r0 = r0, .r3 = r3, .r7 = r7, .r8 = r8, .r9 = r9, .r10 = r10, .r11 = r11, .k7a = k7a, .k7b = k7b};
}

struct Run {
    std::vector<Regs> results;
    std::vector<uint8_t> memory;
    rr7::HeapIndexStats stats;
};

// One sequence, by its seed: allocations of up to 70,000 bytes (now and then one of none), frees of blocks the heap gave, now and
// then a node taken out of the used list by "another writer" (as the game's free would, without its calls), and the
// heap set up again.
Run run(bool enabled, bool checking, unsigned seed, bool foreign) {
    rr7::heap_index_configure(enabled, checking);
    Guest g;
    heap_init(g, kHeap, kBase, kSize);
    std::mt19937 random(seed);
    std::vector<uint32_t> live;
    Run out;
    for (int op = 0; op < 30000; ++op) {
        const unsigned roll = random() % 100;
        if (op % 1000 == 500) {
            // A block of no bytes, then one at the same address (the free block they're cut from starts there): the
            // address is in the list twice until both go.
            const Regs none = heap_alloc(g, kHeap, 0), next = heap_alloc(g, kHeap, 100);
            out.results.push_back(none);
            out.results.push_back(next);
            check(none.r3 && none.r3 == next.r3, "two blocks at one address");
            for (int k = 0; k < 40; ++k) {
                const Regs r = heap_alloc(g, kHeap, random() % 70000);
                out.results.push_back(r);
                if (r.r3) live.push_back(static_cast<uint32_t>(r.r3));
            }
            out.results.push_back(heap_free(g, kHeap, none.r3));
            out.results.push_back(heap_free(g, kHeap, next.r3));
        } else if (roll < 55 || live.empty()) {
            const uint64_t bytes = random() % 70000;
            const Regs r = heap_alloc(g, kHeap, bytes);
            out.results.push_back(r);
            if (r.r3) live.push_back(static_cast<uint32_t>(r.r3));
        } else if (roll < 99 || !foreign) {
            const size_t which = random() % live.size();
            out.results.push_back(heap_free(g, kHeap, live[which]));
            live[which] = live.back();
            live.pop_back();
        } else {
            // Another writer: a used node unlinked by hand (the block's left out of both lists).
            const size_t which = random() % live.size();
            uint32_t node = g.rd(kHeap + 16);
            for (size_t n = 0; n < 1000 && node != kHeap + 16 && g.rd(node + 12) != live[which]; ++n) node = g.rd(node);
            if (node != kHeap + 16 && g.rd(node + 12) == live[which]) {
                const uint32_t prev = g.rd(node + 4), next = g.rd(node);
                g.wr(prev, next);
                g.wr(next + 4, prev);
                live[which] = live.back();
                live.pop_back();
            }
        }
        if (op == 15000) {
            heap_init(g, kHeap, kBase, kSize);
            live.clear();
        }
    }
    out.memory = g.mem;
    out.stats = rr7::heap_index_stats();
    return out;
}

}  // namespace

int main() {
    for (const bool foreign : {false, true}) {
        for (const unsigned seed : {1u, 7u, 1234u}) {
            const Run walked = run(false, false, seed, foreign), indexed = run(true, false, seed, foreign), checked = run(true, true, seed, foreign);
            check(walked.results.size() == indexed.results.size() && walked.results.size() == checked.results.size(), "the same operations");
            for (size_t i = 0; i < walked.results.size(); ++i) {
                if (walked.results[i] == indexed.results[i] && walked.results[i] == checked.results[i]) continue;
                std::fprintf(stderr, "heap_index_test: seed %u%s, operation %zu: r3 %llx / %llx / %llx\n", seed, foreign ? " (another writer)" : "", i,
                             static_cast<unsigned long long>(walked.results[i].r3), static_cast<unsigned long long>(indexed.results[i].r3),
                             static_cast<unsigned long long>(checked.results[i].r3));
                check(false, "a result or a register differs from the walk's");
            }
            check(walked.memory == indexed.memory && walked.memory == checked.memory, "the guest memory differs from the walk's");
            check(walked.stats.started == 0 && walked.stats.built == 0, "RR7_HEAP_INDEX=0 leaves every walk alone");
            // Most walks start at the index (blocks of no bytes put an address in twice, and the list is walked until
            // they're freed).
            check(indexed.stats.started * 2 > indexed.results.size(), "the index used for most walks");
            check(indexed.stats.built >= 2 && indexed.stats.dropped >= 1 && indexed.stats.refused >= 1, "built, dropped and refused, and built again");
            check(checked.stats.checked > 0, "RR7_HEAP_CHECK compares");
            if (!foreign) check(checked.stats.differed == 0, "the index and the walk agree");
            std::printf("seed %u%s: %zu operations, %llu walks from the index, %llu from the start, %llu built, %llu dropped, %llu refused; checked %llu, %llu differed\n",
                        seed, foreign ? " (another writer)" : "", indexed.results.size(), static_cast<unsigned long long>(indexed.stats.started),
                        static_cast<unsigned long long>(indexed.stats.walked), static_cast<unsigned long long>(indexed.stats.built),
                        static_cast<unsigned long long>(indexed.stats.dropped), static_cast<unsigned long long>(indexed.stats.refused),
                        static_cast<unsigned long long>(checked.stats.checked), static_cast<unsigned long long>(checked.stats.differed));
        }
    }
    {
        // RR7_HEAP_WALKS: ten blocks, every other one given back (0, 1, 2, 3 and 4 free blocks below each), then one
        // that fits none of the five holes and is cut from the space after them.
        rr7::heap_index_configure(true, false, true);
        Guest g;
        heap_init(g, kHeap, kBase, kSize);
        std::vector<uint64_t> blocks;
        for (int i = 0; i < 10; ++i) blocks.push_back(heap_alloc(g, kHeap, 128).r3);
        for (size_t i = 0; i < blocks.size(); i += 2) heap_free(g, kHeap, blocks[i]);
        const rr7::HeapWalks frees = rr7::heap_walks(false);
        check(frees.calls == 5 && frees.blocks == 10 && frees.longest == 4, "the frees' walks counted");
        heap_alloc(g, kHeap, 256);
        const rr7::HeapWalks allocations = rr7::heap_walks(true);
        check(allocations.blocks == 5 && allocations.longest == 5, "the allocations' walks counted");
    }
    std::printf("heap_index_test: passed\n");
    return 0;
}
