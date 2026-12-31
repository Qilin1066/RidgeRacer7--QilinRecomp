// The forces on a steering wheel at one moment, as a game asks for them. No SDL here: a game's side fills it in on any
// thread, and wheel_force.hpp's WheelForcePlayer plays it on the window's.
#pragma once

#include <algorithm>
#include <cstdint>

namespace qilin::host {

struct WheelForces {
    // A push, whatever the wheel does: -1 (left) to 1 (right).
    float push = 0;
    // A force that answers the wheel itself: its place (a spring), its speed (a damper) or its turning at all (friction).
    struct Condition {
        bool on = false;
        float from = 0, to = 0;                      // a spring's rest, -1 (full left) to 1: no force between the two
        float left = 0, right = 0;                   // how steeply it answers each way, -1 to 1 (below 0: the other way round)
        float most_left = 1, most_right = 1;         // the most of it each way, 0 to 1
        bool operator==(const Condition&) const = default;
    };
    Condition spring, damper, friction;
    bool operator==(const WheelForces&) const = default;
    bool any() const { return push != 0 || spring.on || damper.on || friction.on; }
};

// Whether a game's forces are played now, and how much of them. None while it is held or shows no new picture (it loads, or
// hangs: the last force it asked for would push on for as long as the window's thread runs), and then from nothing up to all
// of them within a second, so that no wheel is thrown round as a race goes on. A push that stays the same to the last bit
// for seconds is one nobody has taken back: a car that drives never gives one.
class WheelForceGate {
public:
    static constexpr uint64_t kStill = 500, kRise = 1000, kSame = 3000;  // ms

    // The part of the strength, 0 to 1. pictures: a count of those the game has shown. now: ms.
    float look(WheelForces& forces, bool held, uint64_t pictures, uint64_t now) {
        if (!begun_ || pictures != pictures_) moved_ = now;
        if (!begun_ || forces.push != push_) push_ = forces.push, changed_ = now;
        pictures_ = pictures;
        if (now - changed_ > kSame) forces.push = 0;
        if (!begun_ || held || now - moved_ > kStill) {
            begun_ = true;
            from_ = now;
            return 0;
        }
        return std::min(1.0f, static_cast<float>(now - from_) / static_cast<float>(kRise));
    }

private:
    bool begun_ = false;
    uint64_t pictures_ = 0, moved_ = 0, changed_ = 0, from_ = 0;
    float push_ = 0;
};

}  // namespace qilin::host
