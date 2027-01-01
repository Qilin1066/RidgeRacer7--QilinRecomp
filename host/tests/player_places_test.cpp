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
    {
        // The same controller listed twice (a mapping program's).
        PlayerPlaces p = two();
        p.used(a), p.used(b);
        p.twin(b, a);
        check(p.player(a) == 1 && p.player(b) == 1 && !p.second_there(), "one listed twice: one player's, and no second player");
        p.used(b);
        check(!p.second_there(), "... whatever is pressed on it");
        p.connected(c, "xbox", "port 3", false), p.used(c);
        check(p.second_there() && p.player(c) == 2, "a real second one is player two's");
        p.disconnected(a), p.used(b);
        check(p.player(b) == 1 && p.player(c) == 2, "the one unplugged: the other takes its place");
    }
    {
        PlayerPlaces p = two();
        p.used(b), p.used(a), p.twin(b, a);
        check(p.player(a) == 1 && p.player(b) == 1 && !p.second_there(), "the one used first, found to be the other: still player one's");
        p.twin(b, 0), p.used(b);
        check(p.player(a) == 1 && p.player(b) == 2, "two after all");
    }
    std::printf("player places: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
