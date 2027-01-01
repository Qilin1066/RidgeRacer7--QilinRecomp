// The controllers' rules without SDL (pad_rules.hpp), and what the player is told of them (the game's pad_words_said.hpp).
#include "qilin/host/pad_rules.hpp"
#include "qilin/host/player_places.hpp"

#include <cstdio>

#include "pad_words_said.hpp"

using namespace qilin::host;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

int main() {
    {
        OpenRetries r;
        check(!r.due(0) && r.failed(5, 100) && !r.due(1099) && r.due(1100) == 5 && r.waits(5), "one that couldn't be opened is tried again after a second");
        check(!r.failed(5, 1100) && !r.due(3099) && r.due(3100) == 5, "then after two, said only the first time");
        unsigned tries = 2;
        for (uint64_t now = 3100; now < 3600000; now += 16)
            if (r.due(now)) ++tries, r.failed(5, now);
        check(tries == OpenRetries::kTries && r.waits(5), "five tries, and no more in an hour's play");
        tries = 0;
        for (uint64_t now = 3600000; now < 3620000; now += 16) {
            r.looked_at(now);
            if (r.due(now)) ++tries, r.failed(5, now);
        }
        check(tries == 4 && !r.due(3700000), "again every five seconds while the list of them is on the screen");
        r.gone(5);
        r.looked_at(3800000);
        check(!r.due(3800000) && !r.waits(5), "opened or unplugged: no more");
    }
    {
        // Two people at two controllers, tapping quickly, the same buttons or others, are always two: a thousand pairs of them.
        // (A rule that took two whose presses came together for one controller listed twice was wrong for nearly all.)
        uint32_t seed = 1;
        const auto dice = [&](uint32_t sides) { return (seed = seed * 1664525 + 1013904223) / 65536 % sides; };
        unsigned wrong = 0;
        for (int run = 0; run < 1000; ++run) {
            PlayerPlaces p;
            p.set(SecondPlayer::second_controller);
            p.connected(1, "xbox", "port 1", false), p.connected(2, "xbox", "port 2", false);
            p.used(1), p.used(2);
            bool held[2]{};
            uint32_t next[2]{dice(200), dice(200)};
            bool right = true;
            for (uint32_t now = 0; now < 5000; now += 16) {
                for (uint32_t i = 0; i < 2; ++i) {
                    if (now >= next[i]) held[i] = !held[i], next[i] = now + 40 + dice(160);
                    if (held[i]) p.used(i + 1);
                }
                right = right && p.player(1) == 1 && p.player(2) == 2 && p.second_there();
            }
            wrong += !right;
        }
        check(wrong == 0, "two controllers stay two, and each its player's");
    }
    {
        const PadShown pad = shown_controller(3, {0.3f, 0}, {0, -1}, {0, 1}, 25);
        check(pad.sticks == 2 && pad.x[0] == 0.3f && pad.y[1] == -1 && pad.bars[1] == 1 && pad.ring == 0.25f, "a controller as it is, a stick resting outside its dead zone to be seen");
        const PadShown wheel = shown_wheel(4, 0.3f, 1, 0.5f);
        check(wheel.wheel && wheel.sticks == 1 && wheel.x[0] == 0.3f && wheel.bars[0] == 0.5f && wheel.bars[1] == 1 && wheel.ring == 0, "a wheel's turn and pedals, with no dead zone to lie outside of");
        const PadShown own = shown_pedals(1, 0);
        check(own.id == 0 && own.sticks == 0 && own.bars[1] == 1 && own.ring == 0, "pedals alone");
    }
    {
        BatteryWatch b;
        check(!b.low(true, 40) && !b.low(true, -1) && b.low(true, 10) && !b.low(true, 5), "the battery is spoken of once, at a tenth");
        check(!b.low(true, 15) && !b.low(true, 10), "not again as it wavers");
        check(!b.low(false, 10) && b.low(true, 9), "again once it has been charged");
    }
    {
        PadNews lost{PadNews::Kind::lost, "DualSense", 5000, 0};
        check(rr7::pad_words(lost, true, false).pauses && rr7::pad_words(lost, true, true).pauses, "the one played with, and the setting: paused");
        const rr7::PadWords said = rr7::pad_words(lost, false, false);
        check(!said.pauses && said.text == "DualSense was disconnected. Connect it again to go on.", "without the setting: said");
        check(rr7::pad_words(lost, false, true).text.empty(), "two play: their own notice says whose it was");
        lost.idle_ms = PadNews::kNeverUsed;
        check(rr7::pad_words(lost, true, false).text.empty(), "a spare that was never used: nothing");
        lost.idle_ms = 4 * 60 * 1000;
        check(rr7::pad_words(lost, true, false).text.empty(), "nor one long put down");
        lost.idle_ms = 5000;
        check(rr7::pad_words(lost, false, false, true).text == "DualSense was disconnected.", "played on with another or the keyboard: nothing to go on for");
        rr7::PadsAway away;
        away.lost("DualSense", 1000, lost);
        check(away.due(1900, false, false, false).empty() && away.back("DualSense").empty() && away.due(9000, false, false, false).empty(), "back within a second (Steam Input made it anew): nothing");
        away.lost("DualSense", 10000, lost);
        check(away.due(11000, false, false, false).size() == 1 && away.due(11016, false, false, false).empty(), "away for a second: said, once");
        check(away.back("Xbox").empty() && away.back("DualSense") == said.text && away.back("DualSense").empty(), "over as it is back, and not as another comes");
        away.lost("DualSense", 20000, lost);
        const auto paused = away.due(20000, true, false, false);
        check(paused.size() == 1 && paused[0].pauses && away.due(20016, true, false, false).empty(), "the setting that pauses: at once, and once");
        check(away.back("DualSense").empty() && away.due(29000, true, false, false).empty(), "back a moment later: it stays paused, with its words");
        away.lost("player two's", 30000, {}, "theirs");
        check(away.due(31000, true, true, false).at(0).text == "theirs" && away.back("player two's") == "theirs", "a player's own notice the same way");
        check(!rr7::pad_words({PadNews::Kind::battery, "", 0, 9}, true, false).pauses, "a battery doesn't pause");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
