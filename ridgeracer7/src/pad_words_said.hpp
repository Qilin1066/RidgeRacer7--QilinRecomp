// What is said over the picture of the controllers (qilin/host/pad_rules.hpp's PadNews), and whether the game is paused for
// it. main.cpp hands it to the menu, which says it in the player's language.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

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

// Two of the same kind numbered, (1) and (2): they read the same, with nothing to tell them apart.
inline std::vector<std::string> numbered(const std::vector<std::string>& names) {
    std::vector<std::string> out = names;
    for (size_t i = 0; i < names.size(); ++i) {
        size_t same = 0, place = 0;
        for (size_t j = 0; j < names.size(); ++j)
            if (names[j] == names[i] && (++same, j <= i)) place = same;
        if (same > 1) out[i] += " (" + std::to_string(place) + ")";
    }
    return out;
}

// Whose controller is whose, as two begin to play: each player's own name for it, for "Player one: {0}. Player two: {1}."
// (numbered() first). `players`: 1, 2 or 0 (nobody's yet), a place for each name. Empty second: nothing to say.
struct TwoSeats {
    std::string first, second;
};
inline TwoSeats two_seats(const std::vector<std::string>& names, const std::vector<int>& players, bool wheel, bool touch) {
    TwoSeats seats{wheel ? "the steering wheel" : touch ? "the touch controls" : "the keyboard", ""};
    for (size_t i = names.size(); i-- > 0;) {
        if (players[i] == 1) seats.first = names[i];
        if (players[i] == 2) seats.second = names[i];
    }
    return seats;
}

}  // namespace rr7
