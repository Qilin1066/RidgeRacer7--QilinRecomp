// Two players at one machine: Multi Battle and Pair Time Attack, on a split screen (the game takes two controllers, no more).
//
// The game reads its second controller there only, while everywhere else player one alone has the car. So that a player with
// two controllers connected notices nothing of the second player (player_places.hpp says which controller is whose), every
// controller is player one's until the game is in one of those two: the game keeps what it is in, a word its save begins
// with, from the choice of the course to the way back to the menus. qilin lift finds that word in the disc's program
// (recomp/src/main.cpp) and says it as the program starts. On a disc where it isn't found, every controller stays player
// one's until the player says on the settings menu's Controls page that two play: one player alone never loses a controller.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

#include "machine.hpp"
#include "qilin/host/player_places.hpp"

namespace rr7 {

// The word's values, seen in the USA's game (December 2026): 0xB a time attack, 0xC Pair Time Attack, 0xD a race of
// Arcade's, 0xE Multi Battle, 0x14 the menus.
constexpr bool for_two(uint32_t mode) { return mode == 0xC || mode == 0xE; }

// As the program starts: where the word is (0: not found in this disc's program).
void game_mode_at(uint32_t address);
bool game_mode_known();
// The player's own word for it, where the game's isn't known (not kept for the next start).
void say_two_play(bool two);
bool said_two_play();
// Whether two play: the game is in one of the two, or the player said so.
bool two_players_now();

constexpr uint16_t kStart = 0x08;  // in digital1

// Whose the controllers are from one look of the window's loop to the next.
class TwoPlay {
public:
    struct Now {
        bool split = false;        // each player has their own; else every controller is player one's
        bool second_port = false;  // the game is shown a second controller
        bool changed = false;      // controllers changed hands: what is held isn't to be pressed by the other player
        bool first_lost = false, second_lost = false;  // that player's controller has just gone, while two play
    };
    // `two`: two_players_now(); `who`: the setting; `there`: player two has a controller; `first_away`: player one had one, and
    // it is unplugged.
    Now look(bool two, qilin::host::SecondPlayer who, bool there, bool first_away) {
        Now now;
        // (Once two play they do until the game leaves for its menus: with player two's controller gone, player one's goes on as
        // it is held, and the game is still shown a second one, at rest, for stand_in.)
        now.split = two && who != qilin::host::SecondPlayer::none && (there || split_);
        now.second_port = there || now.split;
        now.changed = now.split != split_ || (now.split && who != who_);
        const bool same = now.split && split_ && who == who_;  // (another setting isn't a controller gone)
        now.second_lost = same && there_ && !there;
        now.first_lost = same && !first_away_ && first_away;
        split_ = now.split, who_ = who, there_ = there, first_away_ = first_away;
        return now;
    }

private:
    bool split_ = false, there_ = false, first_away_ = false;
    qilin::host::SecondPlayer who_ = qilin::host::SecondPlayer::none;
};

// The game's pause ends only by the player who opened it. With their controller gone, a battery empty, nobody could: while two
// play and one's is away, the other's Start is theirs too.
inline void stand_in(PadState& first, PadState& second, bool first_away, bool second_away) {
    const uint16_t one = first.digital1 & kStart, two = second.digital1 & kStart;
    if (second_away) second.digital1 = static_cast<uint16_t>(second.digital1 | one);
    if (first_away) first.digital1 = static_cast<uint16_t>(first.digital1 | two);
}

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
