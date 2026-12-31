// Blocks of the C library's heap whose marks were written over (heap_guard.hpp).
#include "heap_guard.hpp"

#include <atomic>
#include <cstdlib>
#include <string_view>

#include "load_hold.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {
constinit std::atomic<uint64_t> g_left;
}  // namespace

bool heap_block_left(uint64_t chunk) {
    // (A development aid: RR7_HEAP_GUARD=<n> leaves n blocks and lets the library end the game at the next, as on a console.)
    static const uint64_t most = [] {
        const char* const v = std::getenv("RR7_HEAP_GUARD");
        return v && *v >= '0' && *v <= '9' ? std::strtoull(v, nullptr, 10) : UINT64_MAX;
    }();
    const uint64_t before = g_left.load(std::memory_order_relaxed);
    if (before >= most) return false;
    if (g_left.fetch_add(1, std::memory_order_relaxed) < 8)
        qilin::rt::log("(memory) the mark of the game's block at %08x or of the next one was written over: the block is left as it is, and the game goes on",
                       static_cast<uint32_t>(chunk) + 8);
    return true;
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
