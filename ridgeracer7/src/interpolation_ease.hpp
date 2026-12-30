#pragma once

#include <algorithm>
#include <cmath>

namespace rr7 {

// How many pictures to put between the game's own (interpolation_cadence.hpp) where drawing them all makes the game itself
// late: its frames drawn again for each took a 240 Hz display four times the work, and a race ran slower than with none.
// The display's rate is divided by whole numbers, so what is left stays evenly spaced; none at all below the game's rate.
// Asked once a second of play. Tried again after ten seconds in time, and twice as long after each time that failed.
class InterpolationEase {
public:
    // `hz`: the rate wanted now, 60.5 or less for none; `flips`: the game's own frames in the last second;
    // `film`: a film's pictures were made in it.
    double next(double hz, double flips, bool film = false) {
        if (hz != hz_) *this = {}, hz_ = hz;
        if (!(hz > kNone)) return hz;
        // (Hardly any: it loads. Thirty with a film: the film's own. Without one, thirty or twenty is a game that takes two or
        // three refreshes for each frame, the latest of all.)
        if (!(flips >= 10) || (film && std::fabs(flips - 30) <= 1.5)) return rate();
        if (flips < 57) {
            good_ = 0;
            if (++late_ < 2 || rate() == 0) return rate();  // (one late second alone: something being made)
            late_ = 0, ++share_;
            if (trying_) wait_ = std::min(wait_ * 2, 160);
            trying_ = false;
            return rate();
        }
        late_ = 0;
        if (++good_ < wait_) return rate();
        good_ = 0;
        if (share_ > 1) --share_, trying_ = true;
        else trying_ = false, wait_ = kFirstWait;
        return rate();
    }
    double rate() const {
        const double r = hz_ / share_;
        return r > kNone ? r : 0;
    }

private:
    static constexpr double kNone = 60.5;
    static constexpr int kFirstWait = 10;
    double hz_ = 0;
    int share_ = 1, late_ = 0, good_ = 0, wait_ = kFirstWait;
    bool trying_ = false;
};

}  // namespace rr7
