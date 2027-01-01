// Whose a controller is where two play (player_places.hpp).
#include "qilin/host/player_places.hpp"

#include <cstdio>

using qilin::host::PlayerPlaces;
using qilin::host::SecondPlayer;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

int main() {
    enum : uint32_t { a = 1, b = 2, c = 3, d = 4, wheel = 9 };
    const auto two = [](SecondPlayer who = SecondPlayer::second_controller) {
        PlayerPlaces p;
        p.set(who);
        p.connected(a, "xbox", "port 1", false);
        p.connected(b, "xbox", "port 2", false);
        return p;
    };
    {
        PlayerPlaces p = two(SecondPlayer::none);
        p.used(b), p.used(a);
        check(p.player(a) == 1 && p.player(b) == 1 && !p.second_there(), "off: every controller is player one's, and there is no second");
    }
    {
        PlayerPlaces p;
        p.set(SecondPlayer::second_controller);
        check(!p.second_there(), "no controller: no second player");
        p.connected(a, "xbox", "port 1", false);
        check(!p.second_there(), "one controller: no second player");
        p.used(a);
        check(p.player(a) == 1 && !p.second_there(), "one controller, used: player one's, and no second player");
        p.connected(b, "xbox", "port 2", false);
        check(p.second_there() && p.player(b) == 0, "a second connected: there is a second player before its first button");
        p.used(b);
        check(p.player(b) == 2, "and its first button makes it theirs");
        p.used(a), p.used(b);
        check(p.player(a) == 1 && p.player(b) == 2, "later buttons change nothing");
    }
    {
        PlayerPlaces p = two();
        check(p.second_there(), "two, neither used yet: a second player is there");
        p.used(b), p.used(a);
        check(p.player(b) == 1 && p.player(a) == 2, "the first to have a button pressed is player one's, whichever was connected first");
        p.reset();
        p.used(a), p.used(b);
        check(p.player(a) == 1 && p.player(b) == 2, "the order put back: by the next buttons again");
    }
    {
        PlayerPlaces p = two();
        p.used(a), p.used(b);
        check(!p.first_away(), "both there: nobody is away");
        p.disconnected(a);
        check(p.second_there() && p.player(b) == 2, "player one's unplugged: player two stays player two");
        check(p.first_away(), "... and player one's is known to be away");
        p.used(b);
        check(p.player(b) == 2, "... pressing buttons too");
        p.connected(7, "xbox", "port 5", false);
        check(p.player(7) == 1 && !p.first_away(), "connected again, on another port: player one's as before");
        p.disconnected(b);
        check(!p.second_there(), "player two's unplugged: no second player");
        p.used(7);
        p.connected(8, "xbox", "port 2", false);
        check(p.second_there() && p.player(8) == 2 && p.player(7) == 1, "connected again: player two's as before");
        p.disconnected(7), p.disconnected(8);
        p.connected(11, "xbox", "port 2", false), p.connected(10, "xbox", "port 5", false);
        check(p.player(10) == 1 && p.player(11) == 2, "two of a kind connected again in the other order: each at its place");
    }
    {
        PlayerPlaces p = two();
        p.connected(c, "dualsense", "port 3", false);
        p.used(a), p.used(b), p.used(c);
        check(p.player(c) == 0, "a third controller plays for neither");
        p.disconnected(b);
        check(p.player(c) == 0 && p.second_there(), "player two's unplugged: the third doesn't play by itself, but can");
        p.used(c);
        check(p.player(c) == 2, "a button on it: player two's");
        p.disconnected(a);
        p.used(c);
        check(p.player(c) == 2, "a player's own controller never moves to the other's empty place");
        p.connected(d, "switch", "port 4", false);
        check(p.player(d) == 0, "a new one has none before a button");
        p.used(d);
        check(p.player(d) == 1, "and takes the empty first place by one");
    }
    {
        PlayerPlaces p;
        p.set(SecondPlayer::first_controller);
        check(!p.second_there(), "player one on the keyboard: no second player without a controller");
        p.connected(a, "xbox", "port 1", false);
        check(p.second_there(), "one controller: the second player's");
        p.used(a);
        check(p.player(a) == 2 && !p.first_away(), "by its first button");
        p.connected(b, "xbox", "port 2", false), p.used(b);
        check(p.player(b) == 0 && p.player(a) == 2, "another plays for neither");
        p.connected(wheel, "g25", "port 6", true), p.used(wheel);
        check(p.player(wheel) == 1 && p.player(a) == 2, "a steering wheel is player one's");
        p.disconnected(a), p.used(b);
        check(p.player(b) == 2, "theirs unplugged: the next to press a button");
    }
    {
        PlayerPlaces p;
        p.set(SecondPlayer::second_controller);
        p.connected(wheel, "g25", "port 6", true);
        check(!p.second_there() && p.player(wheel) == 1, "a wheel alone: player one's");
        p.connected(a, "xbox", "port 1", false);
        check(p.second_there(), "a wheel and a controller: two can play");
        p.used(a);
        check(p.player(a) == 1 && p.second_there(), "the controller used first, the wheel not yet: player one's");
        p.used(wheel);
        check(p.player(wheel) == 1 && p.player(a) == 2 && p.second_there(), "the wheel used: it is player one's, the controller player two's");
        p.disconnected(wheel);
        check(p.player(a) == 2, "the wheel unplugged: the controller stays player two's");
        p.connected(19, "g25", "port 7", true);
        check(p.player(19) == 1 && p.player(a) == 2, "and connected again");
        p.connected(20, "t150", "port 8", true), p.used(20);
        check(p.player(20) == 1 && p.player(a) == 2, "a second wheel is player one's too, and moves nobody");
        p.disconnected(19);
        check(p.player(20) == 1 && p.second_there(), "one of two wheels unplugged");
    }
    {
        PlayerPlaces p;
        p.set(SecondPlayer::second_controller);
        p.connected(wheel, "g25", "port 6", true), p.connected(20, "t150", "port 8", true);
        check(!p.second_there(), "two wheels make no second player");
    }
    // One controller that is there twice, as itself and as the one Steam makes of it.
    {
        PlayerPlaces p = two();
        uint64_t now = 1000;
        // `a_late`, `b_late`: when each has the press, ms; each is held for 100 ms.
        const auto press = [&](uint32_t button, int a_late, int b_late) {
            const auto at = [&](int late, int t) { return late >= 0 && t >= late && t < late + 100 ? button : 0u; };
            for (int t = 0; t < 400; t += 8, now += 8) p.held(a, at(a_late, t), now), p.held(b, at(b_late, t), now);
        };
        check(p.second_there(), "two connected: two may play");
        press(1, 0, 10), press(2, 12, 0), press(4, 0, 0);
        check(p.player(a) == 1 && p.player(b) == 0, "one that presses what the other presses isn't player two");
        check(!p.second_there(), "nor is there a second player");
        press(1, 0, 200);
        check(p.player(a) == 1 && p.player(b) == 2 && p.second_there(), "a press of its own makes it theirs");
        press(1, 0, 10);
        check(p.player(b) == 2, "and it stays so");
    }
    {
        PlayerPlaces p = two();
        uint64_t now = 1000;
        for (int t = 0; t < 400; t += 8, now += 8) p.held(a, t < 100 ? 1u : 0u, now), p.held(b, t < 100 ? 2u : 0u, now);
        check(p.player(a) == 1 && p.player(b) == 2, "two players who press at once, each a button of their own");
    }
    {
        // Player two's is there twice, player one has a wheel: one of the two is player two's.
        PlayerPlaces p = two();
        p.connected(wheel, "g25", "port 6", true), p.held(wheel, 1, 900);
        for (uint64_t now = 1000; now < 1200; now += 8) p.held(a, 2, now), p.held(b, now < 1016 ? 0u : 2u, now);
        check(p.player(wheel) == 1 && p.player(a) + p.player(b) == 2, "player two's own two are one player two");
    }
    {
        // (Player one's controller unplugged: what takes its place has no press but its own.)
        PlayerPlaces p = two();
        p.held(a, 1, 1000), p.disconnected(a);
        for (uint64_t now = 2000; now < 2200; now += 8) p.held(b, 1, now);
        check(p.player(b) == 1, "an empty place is taken by a press");
    }
    {
        // The game stands still for a second right after the press (it loads).
        PlayerPlaces p = two();
        p.held(a, 1, 1000), p.held(b, 0, 1000), p.held(a, 0, 1500), p.held(b, 2, 1500);
        p.held(a, 0, 2500), p.held(b, 0, 2500);
        check(p.player(a) == 1 && p.player(b) == 2, "a press before a stall still makes a player");
    }
    {
        PlayerPlaces p = two();
        p.held(a, 1, 1000), p.held(b, 1, 1010);
        p.held(a, 0, 2500), p.held(b, 0, 2500);
        check(p.player(b) == 0, "and one that was another's too still doesn't");
    }
    std::printf("player places: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
