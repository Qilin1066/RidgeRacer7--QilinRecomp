// Two players at one machine: Multi Battle and Pair Time Attack, on a split screen (the game takes two controllers, no more).
//
// The game reads its second controller there only, while everywhere else player one alone has the car. So that a player with
// two controllers connected notices nothing of the second player (player_places.hpp says which controller is whose), every
// controller is player one's until the game is in one of those two: the game keeps what it is in, a word its save begins
// with, from the choice of the course to the way back to the menus. qilin lift finds that word in the disc's program
// (recomp/src/main.cpp) and says it as the program starts.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>

#include "machine.hpp"

namespace rr7 {

// The word's values, seen in the USA's game (December 2026): 0xB a time attack, 0xC Pair Time Attack, 0xD a race of
// Arcade's, 0xE Multi Battle, 0x14 the menus.
constexpr bool for_two(uint32_t mode) { return mode == 0xC || mode == 0xE; }

// As the program starts: where the word is (0: not found in this disc's program).
void game_mode_at(uint32_t address);
// Whether the game is in one of the two; none where the word isn't known.
std::optional<bool> two_players_now();

// What the two of them press, as the game is given it. `split`: each has their own; else both are player one's, and the
// second controller, there or not, does nothing.
struct PlayersPads {
    PadState first, second;
};
inline PlayersPads players_pads(const PadState& one, const PadState& two, bool split) {
    if (split) return {one, two};
    PlayersPads out{one, {}};
    out.first.digital1 |= two.digital1, out.first.digital2 |= two.digital2;
    for (size_t i = 0; i < std::size(out.first.pressure); ++i) out.first.pressure[i] = std::max(out.first.pressure[i], two.pressure[i]);
    const auto stick = [](uint16_t& x, uint16_t& y, uint16_t other_x, uint16_t other_y) {
        const auto pushed = [](int h, int v) { return (h - 128) * (h - 128) + (v - 128) * (v - 128); };
        if (pushed(other_x, other_y) > pushed(x, y)) x = other_x, y = other_y;
    };
    stick(out.first.left_x, out.first.left_y, two.left_x, two.left_y);
    stick(out.first.right_x, out.first.right_y, two.right_x, two.right_y);
    return out;
}

}  // namespace rr7
