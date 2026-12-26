// The game's lists of textures under two threads (ridgeracer7/src/texture_lists.hpp). The lists' functions are written
// out here with the calls qilin lift puts in at the same places. First each fault itself, step by step and without the
// locks; then two threads at once with them: no cell may be handed out twice, and no group may lose or gain an entry.
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "texture_lists.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "texture_lists_test: %s\n", message);
    std::exit(1);
}

// (Words that two threads may touch at once, as the guest's are: relaxed atomics, so that the test itself has no race.)
struct Word {
    std::atomic<uint32_t> v{0};
    operator uint32_t() const { return v.load(std::memory_order_relaxed); }
    void operator=(uint32_t x) { v.store(x, std::memory_order_relaxed); }
    void operator=(const Word& o) { *this = static_cast<uint32_t>(o); }
};

constexpr uint32_t kCells = 400, kFree = kCells, kUsed = kCells + 1;

// Cells {next, before} in two rings, each with an end of its own (000BFBD4 at 000BFBF4, 000BF8A4 at 000BF938).
struct Cells {
    std::array<Word, kCells + 2> next, before;
    Word count;

    Cells() {
        for (uint32_t n = 0; n < kCells; ++n) next[n] = n + 1, before[n] = n ? n - 1 : kFree;
        next[kFree] = 0, before[kFree] = kCells - 1;
        next[kUsed] = kUsed, before[kUsed] = kUsed;
    }
    void move(uint32_t cell, uint32_t to) {
        const uint32_t n = next[cell], b = before[cell];
        next[b] = n, before[n] = b;
        const uint32_t last = before[to];
        next[cell] = to, before[cell] = last;
        before[to] = cell, next[last] = cell;
    }
    uint32_t take() {
        rr7::texture_cells_enter();
        const uint32_t cell = next[kFree];
        check(cell < kCells, "no free cell where there must be one");
        count = count + 1;
        move(cell, kUsed);
        rr7::texture_cells_leave();
        return cell;
    }
    void give(uint32_t cell) {
        rr7::texture_cells_enter();
        uint32_t at = next[kUsed];
        for (uint32_t walked = 0; at != cell; at = next[at]) check(at != kUsed && ++walked <= kCells, "a cell in use isn't in the list");
        count = count - 1;
        move(cell, kFree);
        rr7::texture_cells_leave();
        rr7::texture_cells_leave();  // (an exit it shares with a way that never went in)
    }
};

// The packed array of {group, id} and each group's start and count (002C9FA4, 002CA2A0, 002CA408).
struct Groups {
    static constexpr uint32_t kGroups = 15;
    std::array<Word, 1024> group, id;
    std::array<Word, kGroups> start, size;
    Word total;

    void move_up(uint32_t at, uint32_t end) {
        for (uint32_t n = end; n > at; --n) group[n] = group[n - 1], id[n] = id[n - 1];
    }
    void put(uint32_t at, uint32_t g, uint32_t what) {
        group[at] = g, id[at] = what;
        size[g] = size[g] + 1, total = total + 1;
        for (uint32_t n = g + 1; n < kGroups; ++n) start[n] = start[n] + 1;
    }
    void insert(uint32_t g, uint32_t what) {
        rr7::texture_groups_enter();
        const uint32_t at = start[g] + size[g];
        move_up(at, total);
        put(at, g, what);
        rr7::texture_groups_leave();
    }
    uint32_t nth(uint32_t g, uint32_t n) {
        rr7::texture_groups_enter();
        const uint32_t what = n < size[g] ? static_cast<uint32_t>(id[start[g] + n]) : 0;
        rr7::texture_groups_leave();
        return what;
    }
    void remove(uint32_t g) {
        rr7::texture_groups_enter();
        const uint32_t from = start[g], gone = size[g], end = total;
        for (uint32_t n = from; n + gone < end; ++n) group[n] = group[n + gone], id[n] = id[n + gone];
        total = end - gone, size[g] = 0;
        for (uint32_t n = g + 1; n < kGroups; ++n) start[n] = start[n] - gone;
        rr7::texture_groups_leave();
    }
};

template <typename F>
void two_threads(const F& run) {
    std::atomic<int> ready{0};
    const auto body = [&](uint32_t who) {
        ready.fetch_add(1);
        while (ready.load() < 2) std::this_thread::yield();
        run(who);
    };
    std::thread other(body, 1u);
    body(0u);
    other.join();
}

}  // namespace

int main() {
    {
        Cells c;  // two threads read the free list's first cell before either takes it out
        const uint32_t first = c.next[kFree], second = c.next[kFree];
        c.move(first, kUsed);
        c.move(second, kUsed);
        check(first == second && c.next[kUsed] == first && c.next[first] != 1, "the cells' fault no longer shows");
    }
    {
        Groups g;  // both find their places, then both move and write
        const uint32_t low = g.start[2] + g.size[2], high = g.start[14] + g.size[14];
        g.move_up(low, g.total), g.put(low, 2, 0x20);
        g.move_up(high, g.total), g.put(high, 14, 0xE0);
        check(g.start[14] == 1 && g.id[g.start[14]] != 0xE0, "the groups' fault no longer shows");
    }

    static Cells cells;
    static std::array<Word, kCells> owner;
    two_threads([&](uint32_t who) {
        std::array<uint32_t, 100> mine{};
        for (uint32_t round = 0; round < 300; ++round) {
            for (uint32_t& cell : mine) {
                cell = cells.take();
                check(owner[cell] == 0, "one cell handed out twice");
                owner[cell] = who + 1;
            }
            for (const uint32_t cell : mine) {
                check(owner[cell] == who + 1, "a cell changed hands");
                owner[cell] = 0;
                cells.give(cell);
            }
        }
    });
    check(cells.count == 0 && cells.next[kUsed] == kUsed, "cells left in use");
    uint32_t free = 0;
    for (uint32_t at = cells.next[kFree]; at != kFree && free <= kCells; at = cells.next[at]) ++free;
    check(free == kCells, "free cells lost");

    static Groups groups;
    two_threads([&](uint32_t who) {
        const uint32_t g = who ? 2 : 14;
        for (uint32_t round = 0; round < 300; ++round) {
            for (uint32_t n = 1; n <= 200; ++n) groups.insert(g, g << 16 | n);
            for (uint32_t n = 1; n <= 200; ++n) check(groups.nth(g, n - 1) == (g << 16 | n), "a group's entry is lost or another's");
            groups.remove(g);
        }
    });
    check(groups.total == 0 && groups.start[14] == 0, "entries left in the groups");

    rr7::texture_id_mark_set(0x30000000);
    two_threads([&](uint32_t who) {
        if (who) check(rr7::texture_id_mark() == 0, "one thread's mark is another's");
        for (uint32_t n = 0; n < 1000; ++n) {
            const uint64_t mark = uint64_t{who ? n & 7 : 8 + (n & 7)} << 28;
            rr7::texture_id_mark_set(mark);
            check(rr7::texture_id_mark() == mark, "a thread doesn't read back its own mark");
        }
    });
    std::puts("texture_lists_test: ok");
    return 0;
}
