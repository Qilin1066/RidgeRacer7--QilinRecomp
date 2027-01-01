#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>

#include "machine.hpp"

namespace rr7 {

// After the menu the game doesn't get the buttons held as it closed until each is let go: "Close" chosen with Cross was a
// Cross in the game too, which confirmed in its menus and accelerated in a race. Every other button is the game's at once, as
// the sticks are: it got none at all while one was held, so the brake did nothing for a player still on the gas. What is
// still held after a second and a half counts as it is: a pedal that never rests, a key held for another program.
class LetGo {
public:
    static constexpr uint64_t kMostMs = 1500;
    void ask() { asked_ = true, held_ = {}; }  // (at each pass with the menu open)
    PadState look(PadState pad, uint64_t now_ms) {
        if (asked_) asked_ = false, held_ = pad, since_ = now_ms;
        if (now_ms >= since_ + kMostMs) held_ = {};
        held_.digital1 &= pad.digital1, held_.digital2 &= pad.digital2;
        pad.digital1 = static_cast<uint16_t>(pad.digital1 & ~held_.digital1), pad.digital2 = static_cast<uint16_t>(pad.digital2 & ~held_.digital2);
        for (size_t i = 0; i < std::size(pad.pressure); ++i) {
            if (pad.pressure[i] == 0) held_.pressure[i] = 0;
            if (held_.pressure[i]) pad.pressure[i] = 0;
        }
        return pad;
    }

private:
    bool asked_ = false;
    PadState held_;  // what is still to be let go
    uint64_t since_ = 0;
};

}  // namespace rr7
