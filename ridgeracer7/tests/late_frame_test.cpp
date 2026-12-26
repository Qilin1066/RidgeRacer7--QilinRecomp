// The game's half-rate countdown (ridgeracer7/src/late_frame.hpp). The part of the game's frame function (000BDB84) that
// decides whether a frame is handed to the RSX is written out here, with the calls qilin lift puts in at the same places,
// against an RSX that takes as many blanks over a frame as the test says.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#include "late_frame.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "late_frame_test: %s\n", message);
    std::exit(1);
}

// One entry a blank: was that frame handed over? `takes(blank)`: the blanks the RSX needs for a frame handed over then.
// `main_late(blank)`: the game's main thread itself took more than 16.6 ms (it sets no countdown then).
std::vector<bool> run(bool own_rule, int blanks, const std::function<int(int)>& takes, const std::function<bool(int)>& main_late = {}) {
    rr7::LateFrames late;
    uint32_t countdown = 0;  // guest 1049CE84
    int done = 0;            // the blank from which label 0x80 is written
    std::vector<bool> handed;
    for (int blank = 0; blank < blanks; ++blank) {
        late.frame();
        const bool held = countdown != 0 && !(countdown & 1);
        const bool hand = blank >= done && !held;
        if (hand) done = blank + takes(blank);
        if (!hand && !(main_late && main_late(blank)) && countdown == 0)
            countdown = static_cast<uint32_t>(own_rule ? 30 : late.late(30));
        if (static_cast<int32_t>(countdown) > 0) --countdown;
        handed.push_back(hand);
    }
    return handed;
}
int64_t dropped(const std::vector<bool>& handed) { return std::ranges::count(handed, false); }

}  // namespace

int main() {
    const auto once = [](int blank) { return blank == 100 ? 2 : 1; };
    const auto never = [](int) { return 1; };
    check(dropped(run(true, 400, never)) == 0 && dropped(run(false, 400, never)) == 0, "frames thrown away though none was late");

    // The rule itself: one late frame, 15 pictures two blanks apart, then every blank again.
    const auto own = run(true, 400, once);
    check(dropped(own) == 15, "the game's own rule doesn't give 15 pictures at half the rate");
    for (int blank = 0; blank < 400; ++blank) check(own[static_cast<size_t>(blank)] == !(blank > 100 && blank < 130 && blank % 2), "the game's own 15 aren't every second blank");
    // And now: that one alone.
    const auto now = run(false, 400, once);
    check(dropped(now) == 1 && !now[101], "one late frame costs more than itself");

    // One late now and then, more than 30 frames apart: each costs itself.
    check(dropped(run(false, 1000, [](int blank) { return blank % 100 == 50 ? 2 : 1; })) == 10, "late frames far apart cost more than themselves");

    // A second within the 30: the game's own countdown, from there.
    const auto pair = run(false, 400, [](int blank) { return blank == 100 || blank == 110 ? 2 : 1; });
    check(dropped(pair) == 16 && !pair[101] && !pair[111] && pair[112] && !pair[113] && !pair[139] && pair[140] && pair[141], "a second late frame soon after doesn't start the game's countdown");

    // An RSX that needs up to two blanks for every frame: the same as with the game's rule from the first frame on.
    const auto slow = [](int) { return 2; };
    check(run(false, 600, slow) == run(true, 600, slow), "a machine that is always late is treated otherwise than by the game");
    // One that is often late (each third frame it is handed): steady at half the rate, as the game has it, after the second.
    const auto often = [](int blank) { return blank % 3 == 0 ? 2 : 1; };
    const auto steady = run(false, 600, often), before = run(true, 600, often);
    int runs = 0, runs_before = 0;
    for (size_t blank = 20; blank + 1 < 600; ++blank) runs += steady[blank] && steady[blank + 1], runs_before += before[blank] && before[blank + 1];
    check(runs <= runs_before + 2, "a machine that is often late flickers between the two rates");

    // The main thread itself late: the game starts no countdown for it, and still doesn't.
    const auto main_late = [](int blank) { return blank == 101; };
    check(dropped(run(true, 400, once, main_late)) == 1 && dropped(run(false, 400, once, main_late)) == 1, "a countdown for the main thread's own lateness");

    std::puts("late_frame_test: ok");
}
