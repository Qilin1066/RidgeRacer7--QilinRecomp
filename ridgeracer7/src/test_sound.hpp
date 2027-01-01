// The notes that play_test_sound plays (sound_calls.hpp): pure, for ridgeracer7_audio_test.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rr7::audio {

class TestSound {
public:
    static constexpr uint32_t kRate = 48000, kNote = kRate * 3 / 10, kGap = kRate / 20, kLength = 3 * kNote + 2 * kGap, kRamp = kRate / 100;
    void start() { at_ = 0; }
    void stop() { at_ = kLength; }
    bool playing() const { return at_ < kLength; }
    // Adds the next `frames` left-right pairs to `lr`, at a quarter of full scale.
    void add(int16_t* lr, size_t frames) {
        static constexpr float kPitch[3] = {523.25f, 659.26f, 783.99f};
        for (size_t i = 0; i < frames && playing(); ++i, ++at_) {
            const uint32_t note = at_ / (kNote + kGap), within = at_ % (kNote + kGap);
            if (within >= kNote) continue;
            const float edge = std::min(1.0f, float(std::min(within + 1, kNote - within)) / float(kRamp));
            const float v = 8192.0f * edge * std::sin(6.2831853f * kPitch[note] * float(within) / float(kRate));
            for (uint32_t side = 0; side < 2; ++side)
                if (note == side || note == 2)
                    lr[2 * i + side] = static_cast<int16_t>(std::clamp(static_cast<int32_t>(lr[2 * i + side]) + static_cast<int32_t>(std::lrint(v)), -32768, 32767));
        }
    }

private:
    uint32_t at_ = kLength;
};

}  // namespace rr7::audio
