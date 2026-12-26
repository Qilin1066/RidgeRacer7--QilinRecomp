// The game's table of textures by id under two threads (ridgeracer7/src/resource_table.hpp). Its look-up, insertion and
// removal are written out here with the calls qilin lift puts in at the same places. First the fault itself, step by
// step and without the lock: a second look-up between a first one's write of its id and its walk's end sends the first
// through the end node's links to address 0. Then two threads at once with the lock: no walk may leave the table, and
// every look-up finds what its own thread put in, and nothing it took out.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

#include "resource_table.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "resource_table_test: %s\n", message);
    std::exit(1);
}

constexpr uint32_t kTable = 0x100, kEnd = kTable + 16, kWanted = kTable + 24, kTrees = kTable + 32, kNodes = 0x400, kCount = 512;
constexpr uint32_t kGreater = 0, kOther = 4, kId = 8, kValue = 12;

// (Words that two threads may touch at once, as the guest's are: relaxed atomics, so that the test itself has no race.)
struct Table {
    std::unique_ptr<std::atomic<uint32_t>[]> words = std::make_unique<std::atomic<uint32_t>[]>((kNodes + kCount * 16) / 4);

    uint32_t rd(uint32_t at) const { return words[at / 4].load(std::memory_order_relaxed); }
    void wr(uint32_t at, uint32_t v) { words[at / 4].store(v, std::memory_order_relaxed); }

    Table() {  // (000C0414: the end node's links aren't written)
        wr(kTable, kNodes), wr(kTable + 4, kNodes), wr(kTable + 8, kCount), wr(kTable + 12, 0);
        for (uint32_t n = 0; n + 1 < kCount; ++n) wr(kNodes + n * 16, kNodes + (n + 1) * 16);
        for (uint32_t n = 0; n < 101; ++n) wr(kTrees + n * 4, kEnd);
    }
    static uint32_t tree(uint32_t id) { return kTrees + id % 101 * 4; }
    // One walk to the node with the id, or the end; `link` is where that node hangs. 0: it left the table.
    uint32_t walk(uint32_t id, uint32_t& link) const {
        link = tree(id);
        for (;;) {
            const uint32_t node = rd(link);
            if (!node) return 0;
            const uint32_t has = rd(node + kId);
            if (has == id) return node;
            link = node + (id > has ? kGreater : kOther);
        }
    }
    uint32_t find(uint32_t id) {
        rr7::resource_table_enter();
        wr(kWanted, id);
        uint32_t link = 0;
        const uint32_t node = walk(id, link);
        rr7::resource_table_leave();
        check(node != 0, "a look-up left the table");
        return node == kEnd ? 0 : rd(node + kValue);
    }
    bool insert(uint32_t id, uint32_t value) {
        rr7::resource_table_enter();
        bool done = false;
        if (rd(kTable + 12) <= rd(kTable + 8)) {
            wr(kWanted, id);
            uint32_t link = 0;
            const uint32_t node = walk(id, link);
            check(node != 0, "an insertion left the table");
            const uint32_t fresh = rd(kTable + 4), next = rd(fresh);
            if (node == kEnd && next) {
                wr(fresh + kId, id), wr(kTable + 4, next);
                wr(fresh + kGreater, kEnd), wr(fresh + kOther, kEnd), wr(fresh + kValue, value);
                wr(kTable + 12, rd(kTable + 12) + 1);
                wr(link, fresh);
                done = true;
            }
        }
        rr7::resource_table_leave();
        return done;
    }
    bool remove(uint32_t id) {
        rr7::resource_table_enter();
        wr(kWanted, id);
        uint32_t link = 0;
        const uint32_t node = walk(id, link);
        check(node != 0, "a removal left the table");
        if (node != kEnd) {
            const uint32_t greater = rd(node + kGreater), other = rd(node + kOther);
            if (greater == kEnd) {
                wr(link, other);
            } else if (other == kEnd) {
                wr(link, greater);
            } else {  // (the greatest of the lesser ones takes its place)
                uint32_t from = node + kOther, last = other;
                while (rd(last + kGreater) != kEnd) from = last + kGreater, last = rd(from);
                wr(from, rd(last + kOther));
                wr(last + kGreater, rd(node + kGreater)), wr(last + kOther, rd(node + kOther));
                wr(link, last);
            }
            wr(node, rd(kTable + 4)), wr(kTable + 12, rd(kTable + 12) - 1), wr(kTable + 4, node);
        }
        rr7::resource_table_leave();
        return node != kEnd;
    }
};

}  // namespace

int main() {
    {
        Table t;
        uint32_t link = 0;
        t.wr(kWanted, 5000);  // the first thread's look-up begins,
        t.wr(kWanted, 7000);  // the second's too,
        check(t.walk(5000, link) == 0, "the fault this lock is for no longer shows: the table here isn't the game's");
        t.wr(kWanted, 5000);
        check(t.walk(5000, link) == kEnd, "a look-up alone ends at the end node");
    }
    Table t;
    std::atomic<int> ready{0};
    // Each thread has ids of its own, in the same trees as the other's.
    const auto run = [&](uint32_t first) {
        ready.fetch_add(1);
        while (ready.load() < 2) std::this_thread::yield();
        for (uint32_t round = 0; round < 300; ++round) {
            for (uint32_t n = 0; n < 150; ++n) check(t.insert(first + n * 2, first + n), "an insertion refused");
            for (uint32_t n = 0; n < 150; ++n) check(t.find(first + n * 2) == first + n, "a texture put in isn't found");
            for (uint32_t n = 0; n < 150; ++n) check(t.remove(first + (n * 7 % 150) * 2), "a texture put in can't be taken out");
            for (uint32_t n = 0; n < 150; ++n) check(t.find(first + n * 2) == 0, "a texture taken out is still found");
        }
    };
    std::thread other(run, 1001u);
    run(1000u);
    other.join();
    check(t.rd(kTable + 12) == 0, "nodes left in the table");
    std::puts("resource_table_test: ok");
    return 0;
}
