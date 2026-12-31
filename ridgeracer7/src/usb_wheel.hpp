// The steering wheel the game sees on its USB bus (usbd.cpp), and the forces it gives it.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <cstdint>

#include "qilin/host/wheel_effects.hpp"

namespace rr7 {

// What the player does with it: the buttons as the console has them (PadState's bits), the wheel from -1 (full left) to
// 1, the pedals from 0 (let go) to 1.
struct WheelState {
    uint16_t digital1 = 0, digital2 = 0;
    float steer = 0, gas = 0, brake = 0;
    bool operator==(const WheelState&) const = default;
};
// A Logitech G25's report of it.
std::array<uint8_t, 11> g25_report(const WheelState& state);

// The window's thread. Plugged in while the player has a wheel that can be given forces.
void set_wheel(bool plugged_in);
void set_wheel_state(const WheelState& state);
// Whether the game reads the wheel: the controller is then not there (hide_pad), since the game would make it the
// second player's.
bool wheel_read();
qilin::host::WheelForces wheel_forces();

// pad.cpp: no controller connected, as the game sees it.
void hide_pad(bool hidden);

}  // namespace rr7
