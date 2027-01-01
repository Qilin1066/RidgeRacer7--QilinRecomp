#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <span>

namespace rr7 {

// Display samples in a guest-frame interval. Carry the fractional remainder
// so a 90 Hz display samples one extra frame per two 60 Hz guest frames.
class InterpolationCadence {
public:
    static constexpr std::size_t kMaxExtraFrames = 3;
    struct Samples {
        std::array<float, kMaxExtraFrames> phases{};
        std::size_t count = 0;
        // Whether the game's own frame is one of the display's samples. Else it lies between two of them, and shown as well
        // it takes a refresh that was the next one's.
        bool native = true;
    };
    // The pictures a second to make for a display: as many as it shows, 240 at the most. `in_step` (vsync on a fixed refresh):
    // for a faster one a whole share of its refreshes (360 Hz: 180), where at 240 the pictures stood for one refresh, two, one,
    // two. Else each is shown as it comes, and the more the better. (244 Hz is meant for 240: a refresh missed now and then.)
    static double for_display(double hz, bool in_step) {
        constexpr double kMost = 240.0;
        if (!std::isfinite(hz) || hz <= kMost || !in_step) return std::min(hz, kMost);
        return std::min(kMost, hz / std::ceil(hz / kMost - 0.02));
    }
    // 119.88 Hz is meant for 120: the difference would only drift through the frame.
    static double paced_hz(double hz) {
        hz = std::min(hz, 240.0);
        const double whole = std::round(hz / 60.0) * 60.0;
        return std::fabs(hz - whole) < 0.6 ? whole : hz;
    }
    // The smallest phase a frame's first sample has at this rate.
    static float lead(double hz) {
        const int whole = static_cast<int>(std::lround(paced_hz(hz)));
        return whole > 0 ? static_cast<float>(std::gcd(whole, 60)) / static_cast<float>(whole) : 0.0f;
    }

    // The flips a picture made for the window is left alone for: shown up to one flip's time after it was handed over, and then
    // until the next is due, with the better part of a flip to spare. (The game's own that lies between two samples isn't shown: free again at the next flip.)
    static constexpr std::uint64_t kFlipsKept = 3;
    static std::uint64_t kept_from(std::uint64_t flip, bool shown) { return shown ? flip : flip >= kFlipsKept ? flip - (kFlipsKept - 1) : 0; }
    // The most pictures that takes at a display's rate: those three flips show, and one that isn't shown.
    static unsigned pictures(double hz) {
        if (!(hz > 60.5)) return unsigned{kFlipsKept};
        const double shown = paced_hz(hz) * double{kFlipsKept} / 60.0;
        const unsigned most = static_cast<unsigned>(std::ceil(shown - 1e-9)) + (std::fmod(paced_hz(hz), 60.0) > 1e-9 ? 1u : 0u);
        return std::min(most, static_cast<unsigned>(kFlipsKept * (kMaxExtraFrames + 1)));
    }
    // The picture to make next, by the flip each was last made at (0: none yet): the first left alone for long enough. However the
    // rate changes, none still to be shown is taken; taken in turn round a ring, some were as the ring became smaller.
    static std::size_t next_picture(std::span<const std::uint64_t> made, std::uint64_t flip) {
        std::size_t oldest = 0;
        for (std::size_t i = 0; i < made.size(); ++i) {
            if (!made[i] || flip - made[i] >= kFlipsKept) return i;
            if (made[i] < made[oldest]) oldest = i;
        }
        return oldest;
    }

    Samples next(double hz) {
        Samples samples;
        if (!std::isfinite(hz) || hz <= 60.5) {
            reset();
            return samples;
        }
        const double step = 60.0 / paced_hz(hz);
        if (step != step_) step_ = phase_ = step;
        // A sample on the boundary is supplied by the native frame.
        while (phase_ < 1.0 - 1e-7 && samples.count < samples.phases.size()) {
            samples.phases[samples.count++] = static_cast<float>(phase_);
            phase_ += step_;
        }
        samples.native = phase_ <= 1.0 + 1e-7;
        if (samples.native) phase_ += step_;
        phase_ -= 1.0;
        return samples;
    }

    void reset() { phase_ = step_ = 0.0; }

private:
    double phase_ = 0.0, step_ = 0.0;
};

}  // namespace rr7
