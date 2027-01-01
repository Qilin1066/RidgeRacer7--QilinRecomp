// A PC steering wheel's layout (qilin/host/wheel.hpp).
#include "qilin/host/wheel.hpp"
#include "qilin/host/wheel_pedals.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

int main() {
    using qilin::host::wheel_mapping;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const auto has = [](const std::string& line, const char* part) { return line.find(part) != std::string::npos; };
    const std::string guid = "030000006d0400004fc2000000000000";

    // Wheel, gas resting at the top, brake at the top, clutch at the top; 25 buttons, a hat.
    const std::vector<int16_t> up{0, 32767, 32767, 32767};
    std::string m = wheel_mapping(guid, "G29 Driving Force Racing Wheel", 4, 25, 1, up);
    check(m.rfind(guid + ",G29 Driving Force Racing Wheel,", 0) == 0, "the line starts with the GUID and the name");
    check(has(m, "leftx:a0,"), "the wheel steers the left stick");
    check(has(m, "righttrigger:~a1,") && has(m, "lefttrigger:~a2,"), "pedals resting at the top are read the other way up");
    check(!has(m, "a3"), "a third pedal (the clutch) is left out");
    check(has(m, "a:b0,") && has(m, "b:b1,") && has(m, "x:b2,") && has(m, "y:b3,"), "the four face buttons");
    check(has(m, "rightshoulder:b4,") && has(m, "leftshoulder:b5,"), "the paddles are the shoulders");
    check(has(m, "back:b8,") && has(m, "start:b9,"), "back and start");
    check(has(m, "misc3:b6,") && has(m, "misc2:b7,"), "buttons 6 and 7 are R2 and L2 (the nitrous), by the names Display reads on a wheel");
    check(has(m, "rightstick:b10,") && has(m, "leftstick:b11,") && has(m, "paddle1:b12,") && has(m, "touchpad:b17,") && !has(m, ":b18,"), "those after them can be bound");
    check(has(m, "dpup:h0.1,") && has(m, "dpleft:h0.8,"), "the hat is the D-pad");

    // Pedals resting at the bottom are read as they are.
    const std::vector<int16_t> down{-3, -32768, -32768};
    m = wheel_mapping(guid, "Wheel", 3, 8, 0, down);
    check(has(m, "righttrigger:a1,") && has(m, "lefttrigger:a2,"), "pedals resting at the bottom are read as they are");
    check(!has(m, "dpup"), "no hat, no D-pad");
    check(!has(m, "start:"), "only buttons it has");

    // One combined pedal axis, resting in the middle: its two halves.
    const std::vector<int16_t> middle{0, 0};
    m = wheel_mapping(guid, "Momo, combined", 2, 6, 1, middle);
    check(has(m, "righttrigger:-a1,") && has(m, "lefttrigger:+a1,"), "a combined pedal axis gives both halves");
    check(has(m, ",Momo  combined,"), "a comma in the name doesn't end it");

    // The steering axis at an end isn't taken for a pedal; a centred axis between pedals is passed over.
    const std::vector<int16_t> mixed{-32768, 0, 32767, -32768};
    m = wheel_mapping(guid, "", 4, 0, 0, mixed);
    check(has(m, ",Steering wheel,") && has(m, "righttrigger:~a2,") && has(m, "lefttrigger:a3,"), "pedals found past a centred axis");

    // Missing rest values count as the middle: a two-axis wheel without them has the combined axis.
    m = wheel_mapping(guid, "Wheel", 2, 0, 0, {});
    check(has(m, "righttrigger:-a1,"), "missing rest values count as the middle");

    using namespace qilin::host;
    const auto near = [](float a, float b) { return std::fabs(a - b) < 0.02f; };
    {
        // The pedals as they were: found where they rest, both ways up, and two on one axis.
        PedalAxes a(up);
        check(a.gas() == 0 && a.brake() == 0, "pedals at rest at the top: nothing pressed");
        a.moved(1, 30000), a.moved(1, 0), a.moved(1, -32768), a.moved(2, 20000);
        check(near(a.gas(), 1) && near(a.brake(), 0.195f), "the gas all the way, the brake a little");
        PedalAxes one(middle);
        one.moved(1, -3000), one.moved(1, -32768);
        check(near(one.gas(), 1) && one.brake() == 0, "a combined axis the one way");
        one.moved(1, 16384);
        check(one.gas() == 0 && near(one.brake(), 0.5f), "and the other");
    }
    {
        // The first report of a wheel whose driver had only values of its own until then: all its pedals go to where they rest.
        PedalAxes a({0, 0, 0});
        a.moved(0, 120), a.moved(1, 32767), a.moved(2, 32767), a.polled(5000);
        check(a.gas() == 0 && a.brake() == 0, "said to be in the middle, really at the top: nothing pressed");
        a.moved(1, 20000), a.moved(1, -32768), a.polled(5016);
        check(near(a.gas(), 1) && a.brake() == 0, "and each pedal by itself");
        PedalAxes b({0, -32768, -32768});
        b.polled(5000), b.moved(1, 32767), b.moved(2, 32767), b.polled(5900);
        check(b.gas() == 0 && b.brake() == 0, "said to be at the bottom, really at the top: nothing pressed");
        b.moved(2, -32768), b.polled(6000);
        check(b.gas() == 0 && near(b.brake(), 1), "and the brake all the way");
    }
    {
        // A foot all the way down in one report is a foot.
        PedalAxes one({0, 32767, 32767});
        one.polled(1000), one.moved(1, -32768), one.polled(1016);
        check(near(one.gas(), 1) && one.brake() == 0, "the gas from its rest to its end in one step: pressed");
        one.moved(1, 32767), one.polled(1032);
        check(one.gas() == 0, "and let go");
        PedalAxes both({0, 0});
        both.polled(1000), both.moved(1, -32768), both.polled(1016);
        check(near(both.gas(), 1) && both.brake() == 0, "a combined axis from its middle to its end in one step: the gas");
        both.moved(1, 0), both.polled(1032);
        check(both.gas() == 0 && both.brake() == 0, "and let go");
        PedalAxes ends({0, 0, 32767, 32767});  // (a lever that knows only its ends, before the pedals)
        ends.polled(1000), ends.moved(1, 32767), ends.polled(1016);
        check(ends.gas() == 0 && ends.brake() == 0, "an axis that knows only its ends isn't a pedal");
        ends.moved(2, -32768), ends.polled(1032);
        check(near(ends.gas(), 1) && ends.brake() == 0, "and the pedals after it stay the pedals");
        PedalAxes late({0, 32767, 32767});
        late.polled(1000), late.moved(1, -32768), late.moved(2, -32768), late.polled(3000);
        check(near(late.gas(), 1) && near(late.brake(), 1), "both stamped on at once later: both pressed");
    }
    {
        // No first value of the driver's as it was opened: SDL's own, once it has one.
        PedalAxes a({0, 0, 0}, {true, false, false});
        check(a.knows(0) && !a.knows(1), "what isn't known yet");
        a.rests(1, 32767), a.rests(2, -32768), a.rests(0, 32767), a.polled(9000);
        check(a.gas() == 0 && a.brake() == 0 && a.value(0) == 0 && a.knows(1), "where SDL says they rest");
        a.moved(1, -32768), a.polled(9016);
        check(near(a.gas(), 1) && a.brake() == 0, "and pressed from there");
    }
    const std::string other = "03000000000000000000000000000001";
    {
        // The settings' text, and what isn't one.
        const PedalPlaces set{{guid, 2, 32767, -32000}, {other, 0, -32768, 30000}};
        PedalPlaces back;
        check(read_pedals(pedals_text(set), back) && back == set, "the pedals set come back from their text");
        check(read_pedals("", back) && !back.set() && pedals_text(back).empty(), "nothing is none set");
        for (const std::string& bad : {guid + " 2 0 0 " + other + " 0 0 32767", guid + " 2 0 32767", "x 2 0 32767 " + other + " 0 0 32767",
                                       guid + " 2 0 32768 " + other + " 0 0 32767", guid + " 2 0 9x " + other + " 0 0 32767"})
            check(!read_pedals(bad, back), "what isn't two pedals is refused");
        check(set.gas.pressed(32767) == 0 && set.gas.pressed(32000) == 0 && set.gas.pressed(-32000) == 1 && near(set.gas.pressed(383), 0.5f), "how far one is pressed");
    }
    {
        // Shown by the player: a wheel with its clutch first, its brake on a set of pedals with a plug of their own.
        PedalLearner l;
        std::vector<PedalLearner::Axis> axes{{7, guid, 1, 32767}, {7, guid, 2, 32767}, {7, guid, 3, 0}, {8, other, 0, -32768}};
        uint64_t now = 0;
        const auto run = [&](size_t axis, int to, int ms = 300) {
            const int from = axes[axis].value;
            for (int t = 20; t <= ms; t += 20) axes[axis].value = from + (to - from) * t / ms, l.look(axes, now += 20);
        };
        const auto wait = [&](int ms) { for (int t = 0; t < ms; t += 20) l.look(axes, now += 20); };
        l.start();
        wait(3000);
        check(l.step() == PedalStep::let_go, "no pedal has moved yet: still waiting for it");
        run(1, -32768), run(1, 32767), run(3, 32767), run(3, -32768);
        check(l.step() == PedalStep::let_go, "pressed once: until they are still");
        wait(1200);
        check(l.step() == PedalStep::gas, "then the accelerator is asked for");
        run(1, -32768);
        check(l.step() == PedalStep::gas_off, "all the way down: to be let go");
        run(1, 32767);
        check(l.step() == PedalStep::brake, "then the brake");
        run(1, -32768), run(1, 32767);
        check(l.step() == PedalStep::brake, "the accelerator again isn't the brake");
        run(3, 31000), run(3, -32768);
        check(l.step() == PedalStep::done && l.places() == PedalPlaces{{guid, 2, 32767, -32768}, {other, 0, -32768, 31000}}, "each where it was shown");
        l.start();
        run(1, -32768), run(1, 32767), wait(1200);
        check(l.step() == PedalStep::gas, "once more");
        wait(21000);
        check(l.step() == PedalStep::failed && !l.places().set(), "nothing pressed for too long: nothing set");
        // Both on one axis.
        axes = {{7, guid, 1, 0}};
        l.start();
        run(0, -32768), run(0, 0), wait(1200), run(0, -32768), run(0, 0), run(0, 32767), run(0, 0);
        check(l.step() == PedalStep::done && l.places() == PedalPlaces{{guid, 1, 0, -32768}, {guid, 1, 0, 32767}}, "two on one axis, the one way and the other");
    }
    check(wheel_turned(0.3f, 30) == 1 && near(wheel_turned(-0.15f, 30), -0.5f) && wheel_turned(0.3f, 100) == 0.3f && wheel_turned(-1, 10) == -1, "a part of the turn is full lock");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
