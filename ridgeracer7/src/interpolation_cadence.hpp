#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numeric>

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
    // The pictures a second to make for a display: as many as it shows, and for one past the 240 that can be made a whole share
    // of its refreshes (360 Hz: 180). At 240 on a 360 Hz display they stood for one refresh, two, one, two.
    static double for_display(double hz) {
        constexpr double kMost = 240.0;
        if (!std::isfinite(hz) || hz <= kMost + 0.6) return std::min(hz, kMost);
        return hz / std::ceil(hz / kMost - 0.0025);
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
