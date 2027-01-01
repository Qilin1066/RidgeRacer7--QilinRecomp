// When a second controller is player two's, and what each player's presses come to (two_players.hpp).
#include "two_players.hpp"

#include <array>
#include <cstdio>

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

static std::array<uint8_t, 16> memory{};
namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
}  // namespace rr7

int main() {
    const auto mode = [](uint8_t value) {
        memory[8 + 3] = value;
        return rr7::two_players_now();
    };
    check(!rr7::game_mode_known() && !rr7::two_players_now(), "the word not known: one plays, whatever is connected");
    rr7::say_two_play(true);
    check(rr7::two_players_now(), "until the player says that two do");
    rr7::game_mode_at(8);
    check(rr7::game_mode_known() && !rr7::two_players_now(), "where the game's word is known, it alone counts");
    rr7::say_two_play(false);
    check(mode(0xE) == true && mode(0xC) == true, "Multi Battle and Pair Time Attack are for two");
    check(mode(0x14) == false && mode(0xD) == false && mode(0xB) == false && mode(0) == false, "the menus, a race alone and a time attack alone aren't");
    rr7::game_mode_at(0);
    check(!rr7::two_players_now(), "a disc whose word isn't found");

    {
        using qilin::host::SecondPlayer;
        constexpr auto second = SecondPlayer::second_controller;
        rr7::TwoPlay play;
        rr7::TwoPlay::Now now = play.look(false, second, true, false);
        check(!now.split && now.second_port && !now.changed, "one plays with two controllers connected: both theirs, the game is shown two");
        now = play.look(false, second, false, false);
        check(!now.split && !now.second_port && !now.second_lost && !now.changed, "one of them unplugged: nothing is said, and nothing held is let go");
        now = play.look(true, second, false, false);
        check(!now.split && !now.second_port, "a mode for two with one controller: it is player one's");
        now = play.look(true, second, true, false);
        check(now.split && now.second_port && now.changed, "two play");
        now = play.look(true, second, false, false);
        check(now.split && !now.changed && now.second_lost, "player two's unplugged: told, and player one's goes on as it is held");
        check(now.second_port, "... and the game still has a second controller, for the other's Start");
        now = play.look(true, second, false, false);
        check(now.split && !now.second_lost, "told once");
        now = play.look(true, second, true, false);
        check(now.split && !now.changed && !now.second_lost, "connected again");
        now = play.look(true, second, true, true);
        check(now.first_lost && !now.second_lost && !now.changed, "player one's unplugged: told too");
        now = play.look(true, SecondPlayer::first_controller, false, false);
        check(now.changed && !now.second_lost, "another choice of who is who isn't a controller unplugged");
        now = play.look(true, SecondPlayer::none, false, false);
        check(!now.split && !now.second_port && now.changed && !now.second_lost, "nor is no second player, in the middle of a race");
        play.look(true, second, true, false);
        now = play.look(false, second, false, false);
        check(!now.split && !now.second_port && now.changed && !now.second_lost, "back in the menus every controller is player one's");
    }
    {
        rr7::StandIn both;
        rr7::PadState first, other;
        const auto look = [&](uint16_t one, uint16_t two, bool first_away, bool second_away, uint64_t ms) {
            first = {}, other = {}, first.digital1 = one, other.digital1 = two;
            both.look(first, other, first_away, second_away, ms);
        };
        look(rr7::kStart, 0, false, false, 100), look(rr7::kStart, 0, false, false, 5000);
        check(other == rr7::PadState{}, "with both there each has their own Start, however long it is held");
        look(0, 0, false, true, 5100), look(rr7::kStart | 0x10, 0, false, true, 5200);
        check(other == rr7::PadState{} && first.digital1 == (rr7::kStart | 0x10), "player two's away: player one's Start is their own, for a pause of theirs");
        look(rr7::kStart | 0x10, 0, false, true, 6199);
        check(other.digital1 == 0, "... until it is held");
        look(rr7::kStart | 0x10, 0, false, true, 6200);
        check(other.digital1 == rr7::kStart, "for a second: then it is player two's too, and nothing else is");
        look(0, 0, false, true, 6300), look(rr7::kStart, 0, false, true, 6400);
        check(other.digital1 == 0, "let go, the next press starts anew");
        look(0, rr7::kStart, true, false, 7000), look(0, rr7::kStart, true, false, 8000);
        check(first.digital1 == rr7::kStart, "and the other way round");
    }

    rr7::PadState one, two;
    one.digital2 = 0x40, one.pressure[6] = 255, one.left_x = 140;
    two.digital1 = 0x08, two.digital2 = 0x80, two.pressure[7] = 90, two.left_x = 20, two.right_y = 255;
    rr7::PlayersPads p = rr7::players_pads(one, two, true);
    check(p.first == one && p.second == two, "two play: each their own");
    p = rr7::players_pads(one, two, false);
    check(p.second == rr7::PadState{}, "one plays: the second controller does nothing as player two's");
    check(p.first.digital1 == 0x08 && p.first.digital2 == 0xC0 && p.first.pressure[6] == 255 && p.first.pressure[7] == 90, "... and presses player one's buttons too");
    check(p.first.left_x == 20 && p.first.right_y == 255 && p.first.right_x == 128, "... and moves their sticks, the one pushed furthest");
    check(rr7::players_pads(one, {}, false).first == one, "lying idle it changes nothing");
    std::printf("two players: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
