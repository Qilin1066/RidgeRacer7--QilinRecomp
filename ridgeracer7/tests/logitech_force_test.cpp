// The game's force commands for a Logitech wheel, as its driver encodes them (logitech_force.hpp).
#include "logitech_force.hpp"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace {
rr7::LogitechForces wheel;

void expect(bool passed, const char* what) {
    if (passed) return;
    std::fprintf(stderr, "%s\n", what);
    std::exit(1);
}
bool send(std::initializer_list<uint8_t> bytes) { return wheel.command({bytes.begin(), bytes.size()}); }
bool near(float a, float b) { return std::fabs(a - b) < 0.01f; }
}  // namespace

int main() {
    expect(!wheel.forces().any(), "nothing at first");
    // The start: all stopped, the wheel's own centring on and off, its range.
    expect(send({0xf3, 0, 0, 0, 0, 0, 0, 0}) && send({0xf4, 0, 0, 0, 0, 0, 0, 0}) && wheel.forces().spring.on, "its own centring");
    expect(send({0xf5, 0, 0, 0, 0, 0, 0, 0}) && send({0xf8, 0x02, 0, 0, 0, 0, 0, 0}) && !wheel.forces().any(), "off again, and the range");
    // A push in the first slot, its other level (another axis's) apart.
    expect(send({0x11, 0x08, 0xff, 0x00, 0, 0, 0, 0}) && near(wheel.forces().push, 1), "all the way right");
    expect(send({0x11, 0x08, 0x00, 0x80, 0, 0, 0, 0}) && near(wheel.forces().push, -1), "all the way left");
    expect(send({0x11, 0x08, 0x80, 0x80, 0, 0, 0, 0}) && wheel.forces().push == 0, "0x80 is no force");
    expect(send({0x51, 0x08, 0xc0, 0x80, 0, 0, 0, 0}) && near(wheel.forces().push, 1), "in two slots: both, and no more than all");
    expect(send({0x43, 0, 0, 0, 0, 0, 0, 0}) && near(wheel.forces().push, 0.5f), "one of them stopped");
    expect(send({0x13}) && !wheel.forces().any(), "and the other");
    // The spring: 11 bits of each place, four of each steepness, its most.
    expect(send({0x21, 0x0b, 0x7f, 0x80, 0xff, 0x0e, 0x8c, 0}), "a spring");
    const auto spring = wheel.forces().spring;
    expect(spring.on && near(spring.from, 0) && near(spring.to, 0) && spring.left == 1 && spring.right == 1 && near(spring.most_left, 0.549f), "its numbers");
    expect(send({0x2c, 0x0b, 0x7f, 0x80, 0x33, 0x11, 0xff, 0}) && near(wheel.forces().spring.left, -0.2f) && near(wheel.forces().spring.right, -0.2f),
           "changed while it plays, and the other way round");
    expect(send({0x40, 0x0c, 0x0f, 0, 0x0f, 0, 0xff, 0}) && !wheel.forces().damper.on, "a damper loaded doesn't play yet");
    expect(send({0x42}) && wheel.forces().damper.on && wheel.forces().damper.left == 1, "until it is started");
    expect(send({0x81, 0x0e, 0xff, 0x80, 0xff, 0x10, 0, 0}) && wheel.forces().friction.left == 1 && near(wheel.forces().friction.right, -0.5f), "friction");
    expect(!send({0x11, 0x7a, 0, 0, 0, 0, 0, 0}) && !send({0x17}) && !wheel.command({}), "what isn't known is refused");
    expect(send({0xf3}) && !wheel.forces().any(), "all stopped");
    std::puts("ok");
}
