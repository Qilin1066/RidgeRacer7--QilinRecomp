#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>

#include "machine.hpp"

namespace rr7 {

// After the menu the game gets no button until all are let go: "Close" chosen with Cross was a Cross in the game too, which
// confirmed in its menus and accelerated in a race. The sticks are the game's at once. What is still held after a second and
// a half counts as it is: a pedal that never rests, a key held for another program.
class LetGo {
public:
    static constexpr uint64_t kMostMs = 1500;
    void ask() { waiting_ = true, since_ = 0; }  // (at each pass with the menu open)
    PadState look(PadState pad, uint64_t now_ms) {
        if (!waiting_) return pad;
        if (since_ == 0) since_ = std::max<uint64_t>(now_ms, 1);
        const bool held = pad.digital1 || pad.digital2 || std::any_of(std::begin(pad.pressure), std::end(pad.pressure), [](uint16_t p) { return p != 0; });
        if (!held || now_ms >= since_ + kMostMs) {
            waiting_ = false;
            return pad;
        }
        pad.digital1 = pad.digital2 = 0;
        std::fill(std::begin(pad.pressure), std::end(pad.pressure), uint16_t{0});
        return pad;
    }

private:
    bool waiting_ = false;
    uint64_t since_ = 0;
};

}  // namespace rr7
