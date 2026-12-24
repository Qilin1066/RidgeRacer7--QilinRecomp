// A PC steering wheel's layout (qilin/host/wheel.hpp).
#include "qilin/host/wheel.hpp"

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
    check(has(m, "back:b8,") && has(m, "start:b9,") && !has(m, ":b6,") && !has(m, ":b7,"), "back and start; 6 and 7 left free");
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

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
