// What is said over the picture of the controllers (qilin/host/pad_rules.hpp's PadNews), and whether the game is paused for
// it. main.cpp hands it to the menu, which says it in the player's language.
#pragma once

#include <cstdint>
#include <string>

#include "qilin/host/pad_rules.hpp"

namespace rr7 {

struct PadWords {
    std::string text;     // empty: nothing to say
    bool pauses = false;  // the menu opens with it
};

// `pause`: the setting that pauses as a controller goes. `split`: two play, whose own notices say whose controller went.
inline PadWords pad_words(const qilin::host::PadNews& news, bool pause, bool split) {
    using Kind = qilin::host::PadNews::Kind;
    // A spare one that falls asleep in a drawer is nobody's business: it opened the menu in the middle of a race.
    constexpr uint64_t kInUseMs = 3 * 60 * 1000;
    const std::string name = news.name.empty() ? "Your controller" : news.name;
    switch (news.kind) {
        case Kind::lost:
            if (news.idle_ms >= kInUseMs) return {};
            if (pause) return {name + " was disconnected: the game is paused. Connect it again, then close this menu.", true};
            if (split) return {};
            return {name + " was disconnected. Connect it again to go on.", false};
        case Kind::battery: return {name + "'s battery is nearly empty.", false};
        case Kind::refused: return {name + " is connected, but this account may not read it: the steam-devices package has the rules that allow it.", false};
        case Kind::unknown:
            return {name + " is connected, but its buttons aren't known here: a gamecontrollerdb.txt with a line for it, in the game's data folder, makes it work.", false};
    }
    return {};
}

}  // namespace rr7
