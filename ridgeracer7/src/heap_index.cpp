// The game's heap's used lists, indexed (heap_index.hpp).
#include "heap_index.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {

bool env_is(const char* name, std::string_view value) {
    const char* const v = std::getenv(name);
    return v && value == v;
}

struct Index {
    std::map<uint32_t, uint32_t> used;  // address -> node, as the list holds them
    bool valid = false;
    uint32_t wait = 0;  // uses left before trying to build a list that wouldn't again
};

constexpr uint32_t kNext = 0, kPrevious = 4, kAddress = 12;
constexpr uint32_t kUsed = 16;               // the used list's sentinel, in the heap
constexpr size_t kMostNodes = size_t{1} << 22;  // (a list longer than this is not the game's: not built)
constexpr uint32_t kWaitAfterRefusal = 256;

std::mutex g_mutex;
std::unordered_map<uint32_t, Index> g_heaps;  // by the used list's sentinel
HeapIndexStats g_stats;
// Where the last search ended: the lifted code changes the list right after it asks, at the same place, so the change
// needn't search again. (Under g_mutex; forgotten at any change of any index.)
struct Found {
    const Index* index = nullptr;
    uint32_t address = 0;
    bool before = false;  // `place` is the first node past the address (an allocation's), not the one at it (a free's)
    std::map<uint32_t, uint32_t>::iterator place;
};
Found g_found;
std::atomic<bool> g_enabled{!env_is("RR7_HEAP_INDEX", "0")};  // (read before the lock: set only by the tests)
bool g_check = env_is("RR7_HEAP_CHECK", "1");
unsigned g_told = 0;  // differences and refusals logged (the first few)

uint32_t word(const uint8_t* m, uint32_t at) {
    const uint8_t* const p = m + at;
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
}

void drop(Index& x) {
    g_found.index = nullptr;
    if (x.valid) ++g_stats.dropped;
    x.used.clear();
    x.valid = false;
    x.wait = 0;
}

// The index from the list itself: every node linked back to the one before, the addresses strictly rising.
void build(const uint8_t* m, uint32_t sentinel, Index& x) {
    g_found.index = nullptr;
    x.used.clear();
    x.valid = false;
    uint32_t previous = sentinel, node = word(m, sentinel + kNext), last = 0;
    size_t count = 0;
    bool ok = true;
    while (node != sentinel) {
        if (node == 0 || node > 0xFFFFFFF0u || ++count > kMostNodes || word(m, node + kPrevious) != previous) {
            ok = false;
            break;
        }
        const uint32_t address = word(m, node + kAddress);
        if (count > 1 && address <= last) {
            ok = false;
            break;
        }
        x.used.emplace_hint(x.used.end(), address, node);
        last = address;
        previous = node;
        node = word(m, node + kNext);
    }
    if (ok && word(m, sentinel + kPrevious) != previous) ok = false;
    if (!ok) {
        x.used.clear();
        x.wait = kWaitAfterRefusal;
        ++g_stats.refused;
        if (g_told < 8) {
            ++g_told;
            qilin::rt::log("heap index: the used list at %08X is not in rising address order (or not linked both ways): walked from its start", sentinel);
        }
        return;
    }
    x.valid = true;
    ++g_stats.built;
}

// The node at `it` agrees with the list: its address, its links to its neighbours in the index, and theirs back to it
// (so a node another writer took out is seen: its neighbours no longer lead to it).
bool linked(const uint8_t* m, uint32_t sentinel, const Index& x, std::map<uint32_t, uint32_t>::const_iterator it) {
    const uint32_t node = it->second;
    const uint32_t previous = it == x.used.begin() ? sentinel : std::prev(it)->second;
    const auto after = std::next(it);
    const uint32_t next = after == x.used.end() ? sentinel : after->second;
    return word(m, node + kAddress) == it->first && word(m, node + kPrevious) == previous && word(m, node + kNext) == next &&
           word(m, previous + kNext) == node && word(m, next + kPrevious) == node;
}

bool ends_agree(const uint8_t* m, uint32_t sentinel, const Index& x) {
    const uint32_t first = x.used.empty() ? sentinel : x.used.begin()->second;
    const uint32_t last = x.used.empty() ? sentinel : x.used.rbegin()->second;
    return word(m, sentinel + kNext) == first && word(m, sentinel + kPrevious) == last;
}

// The heap's index, valid and agreeing with the list's ends, or null (the walk starts at the list's start).
Index* ready(const uint8_t* m, uint32_t sentinel) {
    Index& x = g_heaps[sentinel];
    if (!x.valid) {
        if (x.wait) {
            --x.wait;
            return nullptr;
        }
        build(m, sentinel, x);
        return x.valid ? &x : nullptr;
    }
    if (ends_agree(m, sentinel, x)) return &x;
    drop(x);
    build(m, sentinel, x);
    return x.valid ? &x : nullptr;
}

void differed(uint32_t sentinel, const char* what, uint32_t address, uint32_t index_says, uint32_t walk_says) {
    ++g_stats.differed;
    if (g_told < 8) {
        ++g_told;
        qilin::rt::log("heap index: RR7_HEAP_CHECK: the %s of %08X in the used list at %08X is %08X by the index, %08X by the walk (the walk's taken)", what,
                       address, sentinel, index_says, walk_says);
    }
}

void checked() {
    if (++g_stats.checked % 65536 == 0)
        qilin::rt::log("heap index: RR7_HEAP_CHECK: %llu answers compared with the full walk, %llu differed", static_cast<unsigned long long>(g_stats.checked),
                       static_cast<unsigned long long>(g_stats.differed));
}

std::atomic<bool> g_count_walks{env_is("RR7_HEAP_WALKS", "1")};
HeapWalks g_walks[2];  // the frees', the allocations' (under g_mutex)

// The free list's blocks below `address`: those the game's walk goes through before the place, or before the block an
// allocation has just taken (a block split there leaves its rest above it). Timed before the game's own walk, so with
// the list as cold as the game would find it. (The game holds the heap's lock.)
void count_walk(const uint8_t* m, uint32_t heap, uint32_t address, bool allocation) {
    const std::lock_guard lock(g_mutex);
    const auto from = std::chrono::steady_clock::now();
    uint64_t blocks = 0;
    for (uint32_t node = word(m, heap + kNext); node != heap && blocks < kMostNodes && word(m, node + kAddress) < address; node = word(m, node + kNext)) ++blocks;
    const auto took = std::chrono::steady_clock::now() - from;
    HeapWalks& w = g_walks[allocation];
    ++w.calls;
    w.blocks += blocks;
    if (blocks > w.longest) w.longest = blocks;
    w.ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count());
    if (g_walks[0].calls + g_walks[1].calls < 8192) return;
    qilin::rt::log("heap walks: %llu frees went through %llu free blocks (at most %llu) in %.2f ms, %llu allocations through %llu (at most %llu) in %.2f ms; the last in the heap at %08X",
                   static_cast<unsigned long long>(g_walks[0].calls), static_cast<unsigned long long>(g_walks[0].blocks), static_cast<unsigned long long>(g_walks[0].longest),
                   static_cast<double>(g_walks[0].ns) / 1e6, static_cast<unsigned long long>(g_walks[1].calls), static_cast<unsigned long long>(g_walks[1].blocks),
                   static_cast<unsigned long long>(g_walks[1].longest), static_cast<double>(g_walks[1].ns) / 1e6, heap);
    g_walks[0] = g_walks[1] = {};
}

}  // namespace

void heap_reset(uint8_t*, uint64_t heap) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_heaps.find(static_cast<uint32_t>(heap) + kUsed);
    if (it == g_heaps.end()) return;
    drop(it->second);
    g_heaps.erase(it);
}

// The allocation's walk: it inserts `node` before the first node whose address is greater than its own, and starts at
// `first`. The node just before that place (the last with an address no greater) gives the same place in one step.
uint64_t heap_used_from(uint8_t* m, uint64_t heap, uint64_t node, uint64_t first) {
    if (g_count_walks.load(std::memory_order_relaxed)) count_walk(m, static_cast<uint32_t>(heap), word(m, static_cast<uint32_t>(node) + kAddress), true);
    if (!g_enabled.load(std::memory_order_relaxed)) return first;
    const uint32_t sentinel = static_cast<uint32_t>(heap) + kUsed;
    const uint32_t address = word(m, static_cast<uint32_t>(node) + kAddress);
    const std::lock_guard lock(g_mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
        Index* const x = ready(m, sentinel);
        if (!x) break;
        const auto place = x->used.upper_bound(address);
        g_found = {x, address, true, place};
        if (place == x->used.begin()) {
            ++g_stats.started;  // (it goes first: the walk's first compare finds that)
            return first;
        }
        const auto before = std::prev(place);
        if (!linked(m, sentinel, *x, before) || (place != x->used.end() && !linked(m, sentinel, *x, place))) {
            drop(*x);
            continue;
        }
        if (g_check) {
            uint32_t walk = static_cast<uint32_t>(first);
            for (size_t n = 0; walk != sentinel && word(m, walk + kAddress) <= address && n < kMostNodes; ++n) walk = word(m, walk + kNext);
            const uint32_t says = place == x->used.end() ? sentinel : place->second;
            checked();
            if (walk != says) {
                differed(sentinel, "place", address, says, walk);
                drop(*x);
                break;
            }
        }
        ++g_stats.started;
        return before->second;
    }
    ++g_stats.walked;
    return first;
}

void heap_used_insert(uint8_t* m, uint64_t heap, uint64_t node, uint64_t before) {
    if (!g_enabled.load(std::memory_order_relaxed)) return;
    const uint32_t sentinel = static_cast<uint32_t>(heap) + kUsed;
    const std::lock_guard lock(g_mutex);
    const auto found = g_heaps.find(sentinel);
    if (found == g_heaps.end() || !found->second.valid) return;
    Index& x = found->second;
    const uint32_t at = static_cast<uint32_t>(node), address = word(m, at + kAddress);
    // (The first at or past the address: the search's own, but where a node has this very address.)
    auto place = g_found.index == &x && g_found.address == address && g_found.before ? g_found.place : x.used.lower_bound(address);
    if (place != x.used.begin() && std::prev(place)->first == address) --place;
    g_found.index = nullptr;
    const uint32_t expected = place == x.used.end() ? sentinel : place->second;
    const uint32_t previous = place == x.used.begin() ? sentinel : std::prev(place)->second;
    // (An address already in the list, as a block of no bytes leaves, has no strict order: the list is walked.)
    if ((place != x.used.end() && place->first == address) || static_cast<uint32_t>(before) != expected ||
        word(m, static_cast<uint32_t>(before) + kPrevious) != previous) {
        drop(x);
        return;
    }
    x.used.emplace_hint(place, address, at);
}

// The free's walk: the first node whose address is `address`, from `first`.
uint64_t heap_used_find(uint8_t* m, uint64_t heap, uint64_t address, uint64_t first) {
    if (g_count_walks.load(std::memory_order_relaxed)) count_walk(m, static_cast<uint32_t>(heap), static_cast<uint32_t>(address), false);
    if (!g_enabled.load(std::memory_order_relaxed)) return first;
    const uint32_t sentinel = static_cast<uint32_t>(heap) + kUsed, wanted = static_cast<uint32_t>(address);
    const std::lock_guard lock(g_mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
        Index* const x = ready(m, sentinel);
        if (!x) break;
        const auto it = x->used.find(wanted);
        g_found = {x, wanted, false, it};
        if (it == x->used.end()) break;  // (not in the list: the walk goes to its end, and heap_used_lost follows)
        if (!linked(m, sentinel, *x, it)) {
            drop(*x);
            continue;
        }
        if (g_check) {
            uint32_t walk = static_cast<uint32_t>(first);
            for (size_t n = 0; walk != sentinel && word(m, walk + kAddress) != wanted && n < kMostNodes; ++n) walk = word(m, walk + kNext);
            checked();
            if (walk != it->second) {
                differed(sentinel, "node", wanted, it->second, walk);
                drop(*x);
                break;
            }
        }
        ++g_stats.started;
        return it->second;
    }
    ++g_stats.walked;
    return first;
}

void heap_used_remove(uint8_t* m, uint64_t heap, uint64_t node) {
    if (!g_enabled.load(std::memory_order_relaxed)) return;
    const uint32_t sentinel = static_cast<uint32_t>(heap) + kUsed;
    const std::lock_guard lock(g_mutex);
    const auto found = g_heaps.find(sentinel);
    if (found == g_heaps.end() || !found->second.valid) return;
    Index& x = found->second;
    const uint32_t at = static_cast<uint32_t>(node);
    const uint32_t address = word(m, at + kAddress);
    const auto it = g_found.index == &x && g_found.address == address && !g_found.before ? g_found.place : x.used.find(address);
    g_found.index = nullptr;
    if (it == x.used.end() || it->second != at || !linked(m, sentinel, x, it)) {
        drop(x);
        return;
    }
    x.used.erase(it);
}

void heap_used_lost(uint8_t*, uint64_t heap) {
    if (!g_enabled.load(std::memory_order_relaxed)) return;
    const std::lock_guard lock(g_mutex);
    const auto found = g_heaps.find(static_cast<uint32_t>(heap) + kUsed);
    if (found != g_heaps.end()) drop(found->second);
}

HeapIndexStats heap_index_stats() {
    const std::lock_guard lock(g_mutex);
    return g_stats;
}

HeapWalks heap_walks(bool allocations) {
    const std::lock_guard lock(g_mutex);
    return g_walks[allocations];
}

void heap_index_configure(bool enabled, bool check, bool walks) {
    const std::lock_guard lock(g_mutex);
    g_enabled.store(enabled, std::memory_order_relaxed);
    g_check = check;
    g_count_walks.store(walks, std::memory_order_relaxed);
    g_walks[0] = g_walks[1] = {};
    g_found.index = nullptr;
    g_heaps.clear();
    g_stats = {};
    g_told = 0;
}

}  // namespace rr7
