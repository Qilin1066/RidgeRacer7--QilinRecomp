// The menus' next car held back until the last one is gone, on a disc whose program isn't known (GitHub issues 49 and 54).
//
// The game destroys a car's scene four of its frames after the menu lets go of it, and goes wrong where the next car is put
// in sooner (car_scene.hpp). The mend there needs six functions of the game's, known by their code. A disc whose program is
// another one has the same fault and no mend. What every one of them must do first is read the car: 2 MB at a time, and
// nothing of that size in the tenth of a second before, as the last car has turned into view meanwhile. So there the first
// large read of a load isn't answered until the game has shown kFlips pictures more, as a console's drive took that long to
// find the place. Only time passes: nothing of the game's is looked at or changed, and a load costs a tenth of a second more.
//
// The scene's countdown runs once a frame, shown or not, so it is never behind the pictures; two may be on their way when the
// read begins, and four are needed. A game that shows none (a load behind a still picture) isn't waited for.
// Runtime code: no std::format.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace rr7::load_hold {

inline constexpr uint64_t kLarge = 1024 * 1024;
inline constexpr uint64_t kFlips = 8;
inline constexpr std::chrono::milliseconds kApart{100};  // since the last large read: another load
inline constexpr std::chrono::milliseconds kStill{250};  // without a picture: nothing is waited for

inline constinit std::atomic<bool> g_on{false};
inline constinit std::atomic<uint64_t> g_flips{0};
inline constinit std::atomic<uint64_t> g_held{0};
inline constinit std::atomic<int64_t> g_last_end{INT64_MIN};  // of a large read, on the steady clock

inline void flipped() { g_flips.fetch_add(1, std::memory_order_release); }

// Whether a read of so many bytes, begun `since_last` after the last large one ended, begins a load.
constexpr bool begins_load(uint64_t bytes, std::chrono::nanoseconds since_last) { return bytes >= kLarge && since_last >= kApart; }

// Around a read of the disc's, its bytes in the game's memory but the game not told: no lock another thread needs is held.
class Hold {
public:
    explicit Hold(uint64_t bytes) : large_(g_on.load(std::memory_order_relaxed) && bytes >= kLarge) {
        if (!large_) return;
        const int64_t last = g_last_end.load(std::memory_order_acquire);
        first_ = last == INT64_MIN || begins_load(bytes, std::chrono::nanoseconds(now() - last));
        flips_ = g_flips.load(std::memory_order_acquire);
    }
    ~Hold() {
        if (!large_) return;
        if (first_) wait();
        g_last_end.store(now(), std::memory_order_release);
    }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;

private:
    static int64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void wait() const {
        g_held.fetch_add(1, std::memory_order_relaxed);
        uint64_t seen = g_flips.load(std::memory_order_acquire);
        auto still = std::chrono::steady_clock::now() + kStill;
        while (seen - flips_ < kFlips && std::chrono::steady_clock::now() < still) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const uint64_t flips = g_flips.load(std::memory_order_acquire);
            if (flips != seen) seen = flips, still = std::chrono::steady_clock::now() + kStill;
        }
    }

    bool large_ = false, first_ = false;
    uint64_t flips_ = 0;
};

}  // namespace rr7::load_hold
