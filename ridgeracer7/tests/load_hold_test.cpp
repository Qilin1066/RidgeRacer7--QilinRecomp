// The menus' next car held back on a disc whose program isn't known (ridgeracer7/src/load_hold.hpp): a game that shows a
// picture every 5 ms lets go of its car, reads the next one at once and counts its frames until it is there.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "load_hold.hpp"

namespace {

namespace hold = rr7::load_hold;
using Clock = std::chrono::steady_clock;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "load_hold_test: %s\n", message);
    std::exit(1);
}

// How many pictures were shown while reads of so many bytes were answered.
uint64_t flips_during(uint64_t bytes, int reads = 1) {
    const uint64_t before = hold::g_flips.load();
    for (int i = 0; i < reads; ++i) const hold::Hold held(bytes);
    return hold::g_flips.load() - before;
}

}  // namespace

int main() {
    using std::chrono::milliseconds;
    constexpr uint64_t kCar = 2 * 1024 * 1024;
    std::atomic<bool> showing{true};
    std::thread game([&] {
        while (showing) std::this_thread::sleep_for(milliseconds(5)), hold::flipped();
    });
    (void)flips_during(kCar);
    check(hold::g_held.load() == 0, "held though the disc's program is known");
    hold::g_on = true;
    // (Without the hold a car is there within the four frames the last one still lives.)
    check(flips_during(kCar) >= hold::kFlips, "the first car isn't held back");
    check(hold::g_held.load() == 1, "it isn't counted");
    (void)flips_during(kCar, 3);
    check(hold::g_held.load() == 1, "the rest of a load is held too");
    std::this_thread::sleep_for(hold::kApart + milliseconds(20));
    (void)flips_during(64 * 1024);
    check(hold::g_held.load() == 1, "a short read is held");
    check(flips_during(kCar) >= hold::kFlips, "the next car isn't held back");
    showing = false;
    game.join();
    std::this_thread::sleep_for(hold::kApart + milliseconds(20));
    const auto began = Clock::now();
    check(flips_during(kCar) == 0, "a picture from nowhere");
    check(Clock::now() - began < milliseconds(2000), "a game that shows no picture is waited for");
    std::puts("load_hold_test: ok");
    return 0;
}
