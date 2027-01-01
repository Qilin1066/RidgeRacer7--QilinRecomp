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
    check(!rr7::two_players_now(), "the word not known: said so");
    rr7::game_mode_at(8);
    check(mode(0xE) == true && mode(0xC) == true, "Multi Battle and Pair Time Attack are for two");
    check(mode(0x14) == false && mode(0xD) == false && mode(0xB) == false && mode(0) == false, "the menus, a race alone and a time attack alone aren't");
    rr7::game_mode_at(0);
    check(!rr7::two_players_now(), "a disc whose word isn't found");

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
