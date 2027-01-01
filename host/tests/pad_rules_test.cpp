// The controllers' rules without SDL (pad_rules.hpp), and what the player is told of them (the game's pad_words_said.hpp).
#include "qilin/host/pad_rules.hpp"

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
        uint64_t now = 3100;
        for (int i = 0; i < 20; ++i) r.failed(5, now), now += 30000;
        check(r.due(now) == 5, "never more than half a minute apart");
        r.gone(5);
        check(!r.due(now + 100000) && !r.waits(5), "opened or unplugged: no more");
    }
    {
        PadTwins t;
        uint64_t now = 0;
        const auto both = [&](uint32_t x, uint32_t y) { return t.look({{1, x}, {2, y}}, now += 16); };
        both(0, 0);
        for (int i = 0; i < 2; ++i) both(kPadA, 0), both(kPadA, kPadA), both(0, kPadA), both(0, 0);  // (one poll later)
        check(!t.of(2) && !t.of(1), "twice together may be chance");
        both(kPadB, kPadB), both(0, 0);
        check(t.of(2) == 1 && !t.of(1), "three presses at the same times: one controller");
        for (int i = 0; i < 20; ++i) both(kPadA, kPadA);
        check(t.of(2) == 1, "held for long");
        both(kPadA | kPadTouchpad, kPadA);
        for (int i = 0; i < 20; ++i) both(kPadA | kPadTouchpad, kPadA);
        check(t.of(2) == 1, "a button that only the real one has says nothing");
        bool changed = false;
        for (int i = 0; i < 20; ++i) changed = both(kPadA | kPadX, kPadA) || changed;
        check(changed && !t.of(2), "a button of one alone: two controllers");
    }
    {
        // Two people who race: both on the gas at the start, each letting go in their own time.
        PadTwins t;
        uint64_t now = 0;
        for (int i = 0; i < 2000; ++i) {
            now += 16;
            t.look({{1, i % 50 < 25 ? uint32_t(kPadA) : 0u}, {2, i % 57 < 25 ? uint32_t(kPadA) : 0u}}, now);
            if (t.of(2)) break;
        }
        check(!t.of(2), "two people aren't one");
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
        check(!rr7::pad_words({PadNews::Kind::battery, "", 0, 9}, true, false).pauses, "a battery doesn't pause");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
