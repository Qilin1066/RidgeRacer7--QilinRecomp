// Blocks of the C library's heap whose marks were written over (heap_guard.hpp).
#include "heap_guard.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "kernel.hpp"
#include "load_hold.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {
constinit std::atomic<uint64_t> g_left;

// For the log: who gives the block back (the return addresses up the stack's back chain) and what lies around its mark, so
// that a report says whose block it is and what was written over it.
std::string callers() {
    const Cpu* const cpu = current_cpu();
    if (!cpu) return {};
    char text[16];
    std::snprintf(text, sizeof text, "%08x", static_cast<uint32_t>(cpu->lr));
    std::string out = text;
    // (Each frame begins with the place of its caller's, and that has its return address 16 bytes in. A stack is 1 MB at most.)
    const uint32_t first = static_cast<uint32_t>(cpu->r[1]);
    uint32_t at = first;
    for (int i = 0; i < 10 && at && !(at & 7); ++i) {
        const uint32_t next = load32(at + 4);
        if (next <= at || next - first > (1u << 20)) break;
        std::snprintf(text, sizeof text, " %08x", load32(next + 20));
        out += text, at = next;
    }
    return out;
}
std::string words(uint32_t from, int count) {
    std::string out;
    char text[16];
    for (int i = 0; i < count; ++i) std::snprintf(text, sizeof text, i ? " %08x" : "%08x", load32(from + 4 * static_cast<uint32_t>(i))), out += text;
    return out;
}
}  // namespace

bool heap_block_left(uint64_t chunk) {
    // (A development aid: RR7_HEAP_GUARD=<n> leaves n blocks and lets the library end the game at the next, as on a console.)
    static const uint64_t most = [] {
        const char* const v = std::getenv("RR7_HEAP_GUARD");
        return v && *v >= '0' && *v <= '9' ? std::strtoull(v, nullptr, 10) : UINT64_MAX;
    }();
    const uint64_t before = g_left.load(std::memory_order_relaxed);
    if (before >= most) return false;
    if (g_left.fetch_add(1, std::memory_order_relaxed) < 8) {
        const auto at = static_cast<uint32_t>(chunk);
        qilin::rt::log("(memory) the mark of the game's block at %08x or of the next one was written over: the block is left as it is, and the game goes on (given back by %s)",
                       at + 8, callers().c_str());
        // (The heap's places are the game's own memory: the block's 32 bytes before and 64 after are as well.)
        if (at >= 32) qilin::rt::log("(memory) there, from %08x: %s", at - 32, words(at - 32, 24).c_str());
    }
    return true;
}

void heap_marks_look(uint64_t flip) {
    static const uint32_t cell = [] {
        const char* const v = std::getenv("RR7_HEAP_MARKS");
        return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 16)) : 0u;
    }();
    if (!cell) return;
    // (The library's state: the least place at 16, the last block, of what isn't given yet, at 24. A block: its size at 4, with
    // bit 0 the one before it in use and bit 1 itself in use; the size of the one before at 0 where that is free.)
    const uint32_t state = load32(cell);
    if (!state) return;
    static uint32_t bad = 0, seen = 0;
    static uint64_t told = 0;
    const uint32_t top = load32(state + 24);
    uint32_t at = load32(state + 16), before = 0, count = 0;
    if (!at || !top || at >= top) return;
    while (at < top) {
        const uint32_t mark = load32(at + 4), size = mark & ~3u;
        const uint32_t next = at + size;
        if (size < 16 || size % 8 || next > top || (next < top && !(load32(next + 4) & 1) != !(mark & 2))) break;
        before = at, at = next, ++count;
    }
    if (at >= top) {
        bad = 0;
        return;
    }
    // (Seen at the same place at two looks: not a change that was being made.)
    if (at != bad) {
        bad = at, seen = 0;
        return;
    }
    if (++seen != 2 || ++told > 6) return;
    qilin::rt::log("(heap) at flip %llu the chain of marks breaks at block %08x (%u before it, the last at %08x)", static_cast<unsigned long long>(flip), at + 8, count, before + 8);
    qilin::rt::log("(heap) from %08x: %s", before, words(before, 40).c_str());
}

uint64_t heap_blocks_left() { return g_left.load(std::memory_order_relaxed); }

void lifted_places(bool cars_mended, const char* found) {
    qilin::rt::log("the program's places known: %s", found);
    // (A development aid: RR7_CAR_SCENE=unknown runs a known disc as one whose places weren't found.)
    const char* const v = std::getenv("RR7_CAR_SCENE");
    if (cars_mended && !(v && std::string_view(v) == "unknown")) return;
    load_hold::g_on.store(true, std::memory_order_relaxed);
    qilin::rt::log("(cars) this disc's program is another one than those known: each load begins a tenth of a second later, so that the menus' last car is gone before the next is there. Please report this log.");
}

}  // namespace rr7
