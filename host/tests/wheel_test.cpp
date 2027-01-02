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
    {
        // A foot on a pedal as the wheel is opened. Every 16 ms a poll; `hold` is how long an axis stays where it was put.
        struct Feet {
            PedalAxes a;
            uint64_t now = 1000;
            void hold(uint64_t ms) {
                for (const uint64_t end = now + ms; now < end; now += 16) a.polled(now);
            }
            void go(int axis, int to, uint64_t ms) {  // (over six reports)
                for (int from = a.value(static_cast<size_t>(axis)), i = 1; i <= 6; ++i) a.moved(axis, from + (to - from) * i / 6), hold(16);
                hold(ms);
            }
        };
        for (const int top : {32767, -32768}) {
            const int pressed = -1 - top;
            const auto v = [](int value) { return static_cast<int16_t>(value); };
            Feet held{PedalAxes({0, v(pressed), v(top), v(top)})};
            held.hold(1000), held.go(1, top, 600);
            check(held.a.gas() == 0 && held.a.brake() == 0, "the gas held down as the wheel is opened: let go, it is let go");
            held.go(1, pressed, 30000);
            check(near(held.a.gas(), 1) && held.a.brake() == 0, "and half a minute of full throttle stays that");
            held.go(1, top, 1000), held.go(2, pressed, 8000);
            check(held.a.gas() == 0 && near(held.a.brake(), 1), "the brake is the brake");

            Feet brake{PedalAxes({0, v(top), v(pressed)})};
            brake.hold(1000), brake.go(2, top, 600);
            check(brake.a.gas() == 0 && brake.a.brake() == 0, "the brake held down as it is opened, two pedals only");

            brake.hold(3000), brake.go(1, pressed, 100), brake.go(2, pressed, 4000);
            check(near(brake.a.gas(), 1) && near(brake.a.brake(), 1), "both floored at the start line: both pressed");
            brake.go(1, top, 0), brake.go(2, top, 20000), brake.go(1, pressed, 20000), brake.go(2, pressed, 30000);
            check(near(brake.a.gas(), 1) && near(brake.a.brake(), 1), "and for as long as one likes once they have been let go for long");

            // The gas held since before, and the brake floored beside it: the same values as the brake let go.
            Feet floored{PedalAxes({0, v(pressed), v(top)})};
            floored.hold(1000), floored.go(2, pressed, 2000), floored.go(2, top, 500), floored.go(1, top, 4000);
            check(floored.a.gas() == 0 && floored.a.brake() == 0, "the brake floored beside a gas held since the wheel was opened: put right once both are let go");
            floored.go(1, pressed, 20000);
            check(near(floored.a.gas(), 1) && floored.a.brake() == 0, "the gas is the gas");
            floored.go(1, top, 0), floored.go(2, pressed, 20000);
            check(floored.a.gas() == 0 && near(floored.a.brake(), 1), "and the brake the brake");

            // Connected again in a race, the gas held: let go of once, then held with the brake tapped beside it.
            Feet race{PedalAxes({0, v(pressed), v(top)})};
            race.hold(1000), race.go(1, top, 600), race.go(1, pressed, 300);
            for (int tap = 0; tap < 8; ++tap) race.go(2, pressed, 400), race.go(2, top, 500);
            check(near(race.a.gas(), 1) && race.a.brake() == 0, "braking with the gas held doesn't turn the two round");

            Feet half{PedalAxes({0, 3000, v(top), v(top)})};
            half.hold(500), half.a.moved(2, pressed), half.hold(16);
            check(half.a.gas() == 0 && near(half.a.brake(), 1), "the gas first heard of half way: the brake isn't the gas");
            half.a.moved(2, top), half.go(1, pressed, 7000), half.go(1, top, 600);
            check(half.a.gas() == 0 && half.a.brake() == 0, "pressed on and let go");
            half.go(1, pressed, 20000);
            check(near(half.a.gas(), 1) && half.a.brake() == 0, "it is the gas");

            Feet silent{PedalAxes({0, 0, 0}, {true, false, false})};
            silent.a.rests(2, top), silent.hold(20000), silent.go(2, pressed, 1000);
            check(silent.a.gas() == 0 && near(silent.a.brake(), 1), "only the brake heard of: it doesn't drive the gas");
            silent.a.rests(1, top), silent.go(1, pressed, 1000);
            check(near(silent.a.gas(), 1), "and the gas once it is heard of");

            Feet either{PedalAxes({0, v(pressed), v(top)})};
            either.hold(6000), either.go(1, top, 20000);
            check(near(either.a.gas(), 1) && either.a.brake() == 0, "pedals that do rest at different ends stay so");
            either.go(1, pressed, 1000), either.go(2, pressed, 20000);
            check(either.a.gas() == 0 && near(either.a.brake(), 1), "both of them");

            Feet soon{PedalAxes({0, v(top), v(top)})};
            soon.go(1, pressed, 20000);
            check(near(soon.a.gas(), 1) && soon.a.brake() == 0, "full throttle right after it is opened");

            Feet lever{PedalAxes({0, 0, v(top), v(top)})};
            lever.a.moved(1, top), lever.hold(2000), lever.go(2, pressed, 1000);
            check(near(lever.a.gas(), 1) && lever.a.brake() == 0, "a lever that knows only its ends still isn't a pedal");
            Feet dial{PedalAxes({0, 9000, v(top), v(top)})};
            dial.hold(6000), dial.go(2, pressed, 1000);
            check(near(dial.a.gas(), 1) && dial.a.brake() == 0, "nor a dial left part way");
        }
        Feet both{PedalAxes({0, 0})};
        both.go(1, -32768, 20000);
        check(near(both.a.gas(), 1) && both.a.brake() == 0, "a combined axis, held all the way");
        both.go(1, 0, 1000), both.go(1, 32767, 20000);
        check(both.a.gas() == 0 && near(both.a.brake(), 1), "and the other way");
    }
    {
        // The forms a G27 and its like come in (every 16 ms a poll).
        struct Form {
            PedalAxes a;
            uint64_t now = 1000;
            void hold(uint64_t ms) {
                for (const uint64_t end = now + ms; now < end; now += 16) a.polled(now);
            }
            void go(int axis, int to, uint64_t ms = 200) {
                for (int from = a.value(static_cast<size_t>(axis)), i = 1; i <= 6; ++i) a.moved(axis, from + (to - from) * i / 6), hold(16);
                hold(ms);
            }
        };
        for (const int16_t end : {int16_t{32767}, int16_t{-32768}}) {
            // "Combined pedals", with the axes they would have apart still listed and never moving.
            Form joined{PedalAxes({0, 0, end, end})};
            joined.hold(60000);
            check(joined.a.gas() == 0 && joined.a.brake() == 0, "pedals on one axis beside idle ones: at rest");
            joined.go(1, -32768, 6000);
            check(near(joined.a.gas(), 1) && joined.a.brake() == 0 && joined.a.gas_axis() == 1, "the gas is its one half");
            joined.go(1, 0), joined.go(1, 32767, 6000);
            check(joined.a.gas() == 0 && near(joined.a.brake(), 1) && joined.a.brake_axis() == 1, "the brake the other");
            joined.go(1, 0), joined.go(1, -16384);
            check(near(joined.a.gas(), 0.5f) && joined.a.brake() == 0, "and held long it still rests in the middle");

            // The same, none of it known before the first report.
            Form told{PedalAxes({0, 0, 0, 0}, {false, false, false, false})};
            told.hold(5000), told.a.moved(1, 128), told.a.moved(2, end), told.a.moved(3, end);
            told.a.rests(1, 128), told.a.rests(2, end), told.a.rests(3, end), told.hold(100);
            check(told.a.gas() == 0 && told.a.brake() == 0 && !told.a.travelled(2), "heard of late, a little off the middle: at rest");
            told.go(1, -32768);
            check(near(told.a.gas(), 1) && told.a.brake() == 0, "and the gas");

            // A little stick before the pedals isn't them for longer than until one of them moves.
            Form stick{PedalAxes({0, 0, end, end})};
            stick.hold(500), stick.go(1, -20000), stick.go(1, 0), stick.go(2, -1 - end);
            check(near(stick.a.gas(), 1) && stick.a.brake() == 0, "a stick moved before the pedals: they are the pedals once pressed");
            stick.go(1, 20000);
            check(near(stick.a.gas(), 1) && stick.a.brake() == 0, "and it is no pedal any more");

            // Windows: "the middle" of everything until the wheel is first touched, here after a minute.
            Form quiet{PedalAxes({0, 0, 0, 0})};
            quiet.hold(60000), quiet.a.moved(0, 900);
            for (const int axis : {1, 2, 3}) quiet.a.moved(axis, end);
            quiet.hold(100);
            check(quiet.a.gas() == 0 && quiet.a.brake() == 0, "first heard of after a minute: at rest, nothing pressed");
            quiet.go(1, -1 - end);
            check(near(quiet.a.gas(), 1) && quiet.a.brake() == 0, "then the gas");
            quiet.go(1, end), quiet.go(2, -1 - end);
            check(quiet.a.gas() == 0 && near(quiet.a.brake(), 1), "and the brake");

            // The same, woken by the gas itself, part way down; also where there are two pedals only.
            for (const int axes : {3, 4}) {
                Form woken{PedalAxes(std::vector<int16_t>(static_cast<size_t>(axes), 0))};
                woken.hold(60000), woken.a.moved(1, end / 3);
                for (int axis = 2; axis < axes; ++axis) woken.a.moved(axis, end);
                woken.hold(100);
                check(woken.a.brake() == 0, "woken by a pedal: the other one isn't pressed");
                woken.go(1, -1 - end), woken.go(1, end, 1000);
                check(woken.a.gas() == 0 && woken.a.brake() == 0, "let go, it is at rest");
                woken.go(1, -1 - end);
                check(near(woken.a.gas(), 1) && woken.a.brake() == 0, "and the gas from then on");
                woken.go(1, end), woken.go(2, -1 - end);
                check(woken.a.gas() == 0 && near(woken.a.brake(), 1), "and the brake the brake");
            }

            // Said to be at the one end, all three really at the other, long after the wheel was opened.
            const int16_t wrong = static_cast<int16_t>(-1 - end);
            Form turned{PedalAxes({0, wrong, wrong, wrong})};
            turned.hold(60000);
            for (const int axis : {1, 2, 3}) turned.a.moved(axis, end);
            turned.hold(100);
            check(turned.a.gas() == 0 && turned.a.brake() == 0, "three at once from end to end: no feet");

            // Linux, macOS: the clutch first.
            Form clutch{PedalAxes({0, end, end, end})};
            const PedalOrder order = pedal_order(0x046d, 0xc29b, 4, true);
            clutch.a.order(order.gas, order.brake), clutch.hold(100), clutch.go(2, -1 - end);
            check(near(clutch.a.gas(), 1) && clutch.a.brake() == 0, "a G27 as it describes itself: the third axis is the gas");
            clutch.go(2, end), clutch.go(3, -1 - end);
            check(clutch.a.gas() == 0 && near(clutch.a.brake(), 1), "the fourth the brake");
            clutch.go(3, end), clutch.go(1, -1 - end);
            check(clutch.a.gas() == 0 && clutch.a.brake() == 0, "the second, its clutch, neither");
            Form both{PedalAxes({0, 0, end, end})};
            both.a.order(order.gas, order.brake), both.hold(100), both.go(1, -32768);
            check(near(both.a.gas(), 1) && both.a.brake() == 0, "the same one with its pedals joined");
        }
        // Compatibility mode: the wheel and one axis for both, nothing else.
        Form two{PedalAxes({0, 128})};
        two.hold(60000), two.go(1, -32768);
        check(near(two.a.gas(), 1) && two.a.brake() == 0, "two axes only: the gas");
        two.go(1, 128), two.go(1, 32767);
        check(two.a.gas() == 0 && near(two.a.brake(), 1), "and the brake");
        // Joined on a later axis.
        Form later{PedalAxes({0, 0, 0})};
        later.hold(6000), later.go(2, -32768);
        check(near(later.a.gas(), 1) && later.a.brake() == 0, "the axis that moves is the one the two share");

        check(pedal_order(0x046d, 0xc29b, 4, false).gas == 0 && pedal_order(0x046d, 0xc29b, 2, true).gas == 0 && pedal_order(0x046d, 0xc29a, 4, true).gas == 0 &&
                  pedal_order(0x046d, 0xc299, 4, true).gas == 2 && pedal_order(0x046d, 0xc24f, 4, true).brake == 3, "whose order is another one");
        check(wheel_note(0x046d, 0xc294, 2) == WheelNote::compatibility && wheel_note(0x046d, 0xc29b, 4) == WheelNote::none && wheel_note(0x046d, 0xc29b, 1) == WheelNote::no_pedals &&
                  wheel_note(0x046d, 0xc261, 1) == WheelNote::starting && wheel_note(0x044f, 0xb677, 4) == WheelNote::none, "what is said of a wheel");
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
        // A base that reports its pedals late, or not before one is moved: nobody has pressed them yet.
        PedalAxes late({0, 0, 0}, {true, false, false});
        check(PedalPlaces::pressed(set.gas, late) == 0, "nothing heard of the accelerator yet: not half pressed");
        late.moved(2, 383);
        check(near(PedalPlaces::pressed(set.gas, late), 0.5f), "half pressed once it says so");
        late.moved(2, 32767);
        check(PedalPlaces::pressed(set.gas, late) == 0 && PedalPlaces::pressed({other, 7, 0, 32767}, late) == 0, "let go of, and an axis there isn't");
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
        // Let go at once, from all the way down to the middle, or a little past it, whichever side is the accelerator's.
        for (const int gas : {-32768, 32767})
            for (const int let_go_at : {0, 400, -400}) {
                axes = {{7, guid, 1, 0}};
                l.start();
                run(0, gas), run(0, 0), wait(1200), run(0, gas), run(0, 0);
                check(l.step() == PedalStep::brake, "the brake is asked for");
                run(0, -1 - gas), axes[0].value = let_go_at, wait(200);
                check(l.step() == PedalStep::done && l.places() == PedalPlaces{{guid, 1, 0, gas}, {guid, 1, 0, -1 - gas}}, "let go at once");
            }
    }
    check(wheel_turned(0.3f, 30) == 1 && near(wheel_turned(-0.15f, 30), -0.5f) && wheel_turned(0.3f, 100) == 0.3f && wheel_turned(-1, 10) == -1, "a part of the turn is full lock");

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
