// Who holds a mutex, in one atomic word: the owner's thread id, whether anybody waits for it, whether it is destroyed.
//
// Nearly every lock the game takes is free, and nearly every one it lets go has nobody waiting. Those two cost one
// compare-and-swap each (take, let_go), without the object's own lock; everything else happens under that lock, as
// before. What makes it safe to mix the two:
//  - a thread waits only after it has marked the word (take_or_wait, under the lock), and a marked word can't be let go
//    by let_go: its owner takes the lock and hands the mutex to the waiter. So one that lets go and takes again at once
//    never gets back a mutex another waits for, and a word with no owner has nobody waiting;
//  - only the owner's own thread, or whoever hands the mutex on for it under the lock, changes a word that has an owner
//    (but for the mark).
#pragma once

#include <atomic>
#include <cstdint>

namespace rr7 {

class OwnerWord {
public:
    // The owner's thread id, 0 if none. (A thread's own id is there as long as it holds the mutex, so a thread can ask
    // whether it is the owner without the lock; any other answer may be old when it is read.)
    uint32_t owner() const { return static_cast<uint32_t>(word_.load(std::memory_order_relaxed)); }
    bool gone() const { return (word_.load(std::memory_order_relaxed) & kGone) != 0; }

    // Free: `me` holds it now.
    bool take(uint32_t me) {
        uint64_t free = 0;
        return word_.compare_exchange_strong(free, me, std::memory_order_acquire, std::memory_order_relaxed);
    }
    // Held by `me`, and nobody waits: free now. False if somebody waits: the lock, then hand.
    bool let_go(uint32_t me) {
        uint64_t mine = me;
        return word_.compare_exchange_strong(mine, 0, std::memory_order_release, std::memory_order_relaxed);
    }

    // ---- with the object's lock held ----

    // `thread` holds it now if it was free (true); else it is marked as waited for, and `thread` is to join the queue.
    bool take_or_wait(uint32_t thread) {
        uint64_t word = word_.load(std::memory_order_relaxed);
        for (;;) {
            const bool free = static_cast<uint32_t>(word) == 0;
            if (word_.compare_exchange_weak(word, free ? uint64_t{thread} : word | kWaited, std::memory_order_acquire, std::memory_order_relaxed)) return free;
        }
    }
    // From its owner to `thread` (0: to nobody), others waiting still or not.
    void hand(uint32_t thread, bool waited) { word_.store(thread | (waited ? kWaited : 0), std::memory_order_release); }
    // The last waiter has given up.
    void nobody_waits() { word_.fetch_and(~kWaited, std::memory_order_relaxed); }
    // Destroyed, if nobody holds it: no one takes it any more.
    bool end() {
        uint64_t free = 0;
        return word_.compare_exchange_strong(free, kGone, std::memory_order_acquire, std::memory_order_relaxed);
    }

private:
    static constexpr uint64_t kWaited = uint64_t{1} << 32, kGone = uint64_t{1} << 33;
    std::atomic<uint64_t> word_{0};
};

}  // namespace rr7
