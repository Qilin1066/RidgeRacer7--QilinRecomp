// The vertical blanks' times, in whole nanoseconds from the first (gcm.cpp): nothing is added up, so the clock is as exact
// after a week as at the start (long_play_test.cpp).
#pragma once

#include <cstdint>

namespace rr7 {

// Three blanks take exactly 50,050,000 ns. Round each timestamp up so the clock reaches it
// at the same nanosecond that next_vertical_blank() advances past it.
inline constexpr int64_t kVblankCycleNs = 50'050'000;
inline constexpr int64_t kBlanksPerCycle = 3;
constexpr int64_t vblank_offset_ns(int64_t n, int64_t cycle = kVblankCycleNs) {
    const int64_t cycles = n / kBlanksPerCycle;
    const int64_t remainder = n % kBlanksPerCycle;
    return cycles * cycle + (remainder * cycle + kBlanksPerCycle - 1) / kBlanksPerCycle;
}
constexpr uint64_t blank_after_ns(int64_t elapsed, int64_t cycle = kVblankCycleNs) {
    const int64_t cycles = elapsed / cycle;
    const int64_t remainder = elapsed % cycle;
    return static_cast<uint64_t>(cycles * kBlanksPerCycle + remainder * kBlanksPerCycle / cycle + 1);
}
// The next look at the controllers after `now`: `before` a blank, the one to come (`next`, whose times `at` gives) or, where
// that look is past, the one after it.
template <class Time, class Duration, class At>
constexpr Time look_before_blank(Time now, uint64_t next, Duration before, At at) {
    const Time look = at(next) - before;
    return look > now ? look : at(next + 1) - before;
}
static_assert(blank_after_ns(vblank_offset_ns(1) - 1) == 1 && blank_after_ns(vblank_offset_ns(1)) == 2);
static_assert(blank_after_ns(vblank_offset_ns(2) - 1) == 2 && blank_after_ns(vblank_offset_ns(2)) == 3);
static_assert(blank_after_ns(vblank_offset_ns(3) - 1) == 3 && blank_after_ns(vblank_offset_ns(3)) == 4);
static_assert(blank_after_ns(vblank_offset_ns(2, kVblankCycleNs / 2) - 1, kVblankCycleNs / 2) == 2 &&
              blank_after_ns(vblank_offset_ns(2, kVblankCycleNs / 2), kVblankCycleNs / 2) == 3);

}  // namespace rr7
