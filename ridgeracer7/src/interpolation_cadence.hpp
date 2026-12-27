#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace rr7 {

// Display samples in a guest-frame interval. Carry the fractional remainder
// so a 90 Hz display samples one extra frame per two 60 Hz guest frames.
class InterpolationCadence {
public:
    static constexpr std::size_t kMaxExtraFrames = 3;
    struct Samples {
        std::array<float, kMaxExtraFrames> phases{};
        std::size_t count = 0;
    };

    Samples next(double hz) {
        Samples samples;
        if (!std::isfinite(hz) || hz <= 60.5) {
            reset();
            return samples;
        }
        const double step = 60.0 / std::min(hz, 240.0);
        if (step != step_) step_ = phase_ = step;
        // A sample on the boundary is supplied by the native frame.
        while (phase_ < 1.0 - 1e-7 && samples.count < samples.phases.size()) {
            samples.phases[samples.count++] = static_cast<float>(phase_);
            phase_ += step_;
        }
        if (phase_ <= 1.0 + 1e-7) phase_ += step_;
        phase_ -= 1.0;
        return samples;
    }

    void reset() { phase_ = step_ = 0.0; }

private:
    double phase_ = 0.0, step_ = 0.0;
};

}  // namespace rr7
