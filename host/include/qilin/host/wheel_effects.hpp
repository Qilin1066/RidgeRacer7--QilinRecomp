// The forces on a steering wheel at one moment, as a game asks for them. No SDL here: a game's side fills it in on any
// thread, and wheel_force.hpp's WheelForcePlayer plays it on the window's.
#pragma once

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

}  // namespace qilin::host
