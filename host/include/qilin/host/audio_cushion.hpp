// More sound queued ahead while the usual amount proves too short. No SDL here: audio_cushion_test.cpp.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace qilin::host {

// A queue that keeps running dry, because the system wakes the threads later than it did (a power plan's change, a
// laptop put on its charger, a busy computer), crackled for as long as that lasted. Three dry moments within ten seconds
// add 10 ms, at most 40; a minute without one takes 10 ms off again, and longer each time that proves too soon. The queue
// follows by the producer's pacing, or at the dry moment by the silence that is put there anyway.
class AudioCushion {
public:
    static constexpr int kStepMs = 10, kMostMs = 40;
    static constexpr uint64_t kWindowMs = 10'000, kCalmMs = 60'000, kLongestCalmMs = 16 * kCalmMs;
    // The game's sound this late is a stall (a load, the computer asleep): no cushion covers it.
    static constexpr double kStallMs = 150;

    // The queue ran dry at `now` (ms), the game's sound having come `waited_ms` after the block before.
    // True: the cushion grew.
    bool dry(uint64_t now, double waited_ms) {
        if (waited_ms > kStallMs) return false;
        calm_since_ = now;
        const uint64_t third = at_[1];  // (the dry moment two before this one; +1 as kept)
        at_ = {now + 1, at_[0]};
        if (ms_ >= kMostMs || third == 0 || now + 1 - third > kWindowMs) return false;
        ms_ += kStepMs;
        at_ = {};
        if (shrunk_) calm_ = std::min(2 * calm_, kLongestCalmMs), shrunk_ = false;
        return true;
    }
    int ms(uint64_t now) {
        if (ms_ > 0 && now - calm_since_ >= calm_) ms_ -= kStepMs, calm_since_ = now, shrunk_ = true;
        return ms_;
    }

private:
    int ms_ = 0;
    bool shrunk_ = false;
    uint64_t calm_ = kCalmMs, calm_since_ = 0;
    std::array<uint64_t, 2> at_{};  // the last two dry moments, plus 1 (0: none)
};

}  // namespace qilin::host
