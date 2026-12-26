// When the screen may go off while the game waits (its menu open): a phone left lying with the menu up kept its screen lit
// until the battery was empty, and a monitor never slept. Pure arithmetic, tested; screen_rest.hpp asks the system.
#pragma once

#include <algorithm>
#include <cstdint>

namespace qilin::host {

class PauseRest {
public:
    static constexpr uint64_t kUntouched = 60'000'000'000;  // a minute, in nanoseconds

    // Asked at every pass, on one clock: `paused`, the game and its sound wait; `last_input`, when the player last did
    // anything. A minute after the later of the pause's start and that; never while the game runs.
    bool may(uint64_t now, uint64_t last_input, bool paused) {
        if (!paused) return paused_ = false;
        if (!paused_) paused_ = true, since_ = now;
        const uint64_t from = std::max(since_, last_input);
        return now > from && now - from >= kUntouched;
    }

private:
    uint64_t since_ = 0;
    bool paused_ = false;
};

}  // namespace qilin::host
