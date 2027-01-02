// The controls drawn on the screen (touch_controls.hpp) and the menu under a finger (menu_touch.hpp).
#include "touch_controls.hpp"

#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include "menu_touch.hpp"

namespace rr7 {
uint32_t current_thread() { return 0; }  // (the kernel's, for kernel_sched.cpp)
}  // namespace rr7

namespace {

int g_failures = 0;

void check(bool ok, const char* what, int line) {
    if (ok) return;
    std::printf("FAIL line %d: %s\n", line, what);
    ++g_failures;
}
#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

bool close_to(double a, double b) { return std::fabs(a - b) < 0.01; }

using namespace rr7;
using Show = TouchControls::Show;

// All of them inside the safe area and none over another, on phones, tablets and small or odd
// windows, at every size, for either hand; the triggers the largest.
void layouts() {
    struct Screen {
        float w, h, unit;
        TouchArea safe;
    };
    const Screen screens[] = {{2400, 1080, 2.625f, {90, 0, 2220, 1040}}, {844, 390, 1, {47, 0, 750, 369}}, {1024, 768, 1, {0, 0, 1024, 748}},
                              {2560, 1600, 2, {0, 0, 2560, 1600}},      {640, 480, 1, {0, 0, 640, 480}},  {320, 240, 1, {0, 0, 320, 240}},
                              {3440, 1440, 1, {0, 0, 3440, 1440}},      {1080, 1200, 2.6f, {20, 60, 1040, 1100}}};
    for (const Screen& screen : screens)
        for (const unsigned size : {50u, 100u, 150u, 900u})
            for (const bool left : {false, true}) {
                const TouchLayout l = touch_layout(screen.safe, screen.unit, size, left);
                std::vector<TouchSpot> all(l.spots.begin(), l.spots.end());
                all.push_back(l.stick);
                bool inside = true, apart = true;
                for (size_t i = 0; i < all.size(); ++i) {
                    const TouchSpot& a = all[i];
                    inside &= a.w > 0 && a.x - a.w >= screen.safe.x && a.x + a.w <= screen.safe.x + screen.safe.w && a.y - a.h >= screen.safe.y &&
                              a.y + a.h <= screen.safe.y + screen.safe.h;
                    for (size_t j = i + 1; j < all.size(); ++j) {
                        const TouchSpot& b = all[j];
                        apart &= i < 4 && j < 4 ? std::hypot(a.x - b.x, a.y - b.y) >= a.w + b.w
                                                : std::fabs(a.x - b.x) >= a.w + b.w || std::fabs(a.y - b.y) >= a.h + b.h;
                    }
                }
                CHECK(inside);
                CHECK(apart);
                CHECK(l.at(TouchKey::Gas).w > l.at(TouchKey::Cross).w && (size < 100 || l.at(TouchKey::Cross).w > l.at(TouchKey::Settings).w));
                CHECK(l.at(TouchKey::Settings).w >= touch_layout(screen.safe, screen.unit, 100, left).at(TouchKey::Settings).w);  // never too small to hit
                CHECK((l.stick.x < l.middle) != left && (l.at(TouchKey::Gas).x > l.middle) != left);
                CHECK(l.at(TouchKey::Square).x < l.at(TouchKey::Circle).x && l.at(TouchKey::Triangle).y < l.at(TouchKey::Cross).y);  // the diamond isn't turned round
            }
}

void fingers() {
    const TouchLayout l = touch_layout({0, 0, 900, 420}, 1, 100, false);
    const auto ready = [&](TouchControls& t) {
        t.place(l);
        t.update(TouchMode::always, true, false, 0);
    };
    const auto on = [&](TouchControls& t, uint64_t id, TouchKey k, uint64_t now = 0) { t.down(id, l.at(k).x, l.at(k).y, now); };
    const auto top = [&](TouchKey k) { return l.at(k).y - l.at(k).h; };
    const auto foot = [&](TouchKey k) { return l.at(k).y + l.at(k).h; };
    {  // Each button is its own, and let go with its finger.
        constexpr struct {
            TouchKey key;
            uint32_t button;
        } kKeys[] = {{TouchKey::Cross, (1u << unsigned(kCtlCross))}, {TouchKey::Circle, (1u << unsigned(kCtlCircle))}, {TouchKey::Square, (1u << unsigned(kCtlSquare))}, {TouchKey::Triangle, (1u << unsigned(kCtlTriangle))}, {TouchKey::Start, (1u << unsigned(kCtlStart))},
                     {TouchKey::Select, (1u << unsigned(kCtlSelect))}};
        for (const auto& k : kKeys) {
            TouchControls t;
            ready(t);
            on(t, 1, k.key);
            TouchState want;
            want.controls = k.button;
            CHECK(t.state() == want);
            t.up(1, true, 500);
            CHECK(t.state() == TouchState{});
        }
        TouchControls t;
        ready(t);
        on(t, 1, TouchKey::Start);
        t.move(1, l.at(TouchKey::Cross).x, l.at(TouchKey::Cross).y);  // Start doesn't slide onto the others
        CHECK(t.state() == TouchState{});
    }
    {  // A tap is pressed long enough for a game to read, a cancelled one not.
        TouchControls t;
        ready(t);
        on(t, 1, TouchKey::Cross, 1000);
        t.up(1, true, 1010);
        CHECK(t.state().controls == (1u << unsigned(kCtlCross)));
        t.update(TouchMode::always, true, false, 1000 + TouchControls::kTapMs - 1);
        CHECK(t.state().controls == (1u << unsigned(kCtlCross)));
        t.update(TouchMode::always, true, false, 1000 + TouchControls::kTapMs);
        CHECK(t.state() == TouchState{});
        on(t, 1, TouchKey::Cross, 2000);
        t.up(1, false, 2010);
        CHECK(t.state() == TouchState{});
        on(t, 1, TouchKey::Cross, 3000);
        t.up(1, true, 3010);
        t.release();  // the menu opened
        CHECK(t.state() == TouchState{});
    }
    {  // A second thumb on a button the first holds: let go of for a moment and pressed again, also as a short tap.
        TouchControls t;
        ready(t);
        constexpr uint32_t cross = 1u << unsigned(kCtlCross);
        on(t, 1, TouchKey::Cross, 1000);
        on(t, 4, TouchKey::Gas, 1000);
        t.update(TouchMode::always, true, false, 2000);
        CHECK(t.state().controls == cross);
        on(t, 2, TouchKey::Cross, 2000);
        t.down(5, l.at(TouchKey::Gas).x, l.at(TouchKey::Gas).y, 2000);
        CHECK(t.state().controls == 0 && t.state().gas > 0.7f);  // (the gas isn't let go of)
        t.update(TouchMode::always, true, false, 2000 + TouchControls::kAgainMs);
        CHECK(t.state().controls == cross);
        t.up(2, true, 2500);
        CHECK(t.state().controls == cross);
        t.update(TouchMode::always, true, false, 3000);
        on(t, 3, TouchKey::Cross, 3000);
        t.up(3, true, 3010), t.up(1, true, 3010);
        CHECK(t.state().controls == 0);
        t.update(TouchMode::always, true, false, 3000 + TouchControls::kAgainMs);
        CHECK(t.state().controls == cross);
        t.update(TouchMode::always, true, false, 3000 + TouchControls::kAgainMs + TouchControls::kTapMs);
        CHECK(t.state().controls == 0);
    }
    {  // A thumb that trembles at a button's edge holds it; one that only comes that near doesn't press it.
        TouchControls t;
        ready(t);
        const TouchSpot& a = l.at(TouchKey::Nitrous);
        t.down(1, a.x, a.y - a.w - 11 * l.unit, 0);
        CHECK(t.state().nitrous);
        for (const float past : {14.0f, 11.0f, 17.0f}) {
            t.move(1, a.x, a.y - a.w - past * l.unit);
            CHECK(t.state().nitrous);
        }
        t.move(1, a.x, a.y - a.w - 20 * l.unit);
        CHECK(!t.state().nitrous);
        t.move(1, a.x, a.y - a.w - 14 * l.unit);
        CHECK(!t.state().nitrous);
    }
    {  // The triggers: further the higher the thumb is; held as it slides onto a button, past the edge, or to the other.
        TouchControls t;
        ready(t);
        const TouchSpot &r = l.at(TouchKey::Gas), &brake = l.at(TouchKey::Brake), &a = l.at(TouchKey::Nitrous);
        t.down(1, r.x, foot(TouchKey::Gas), 0);
        CHECK(close_to(t.state().gas, 0.25) && t.state().brake == 0);
        t.move(1, r.x, r.y);
        CHECK(t.state().gas > 0.7f && t.state().gas < 0.9f);
        t.move(1, r.x, top(TouchKey::Gas));
        CHECK(t.state().gas == 1 && t.state().controls == 0);
        t.move(1, a.x, a.y);
        CHECK(t.state().gas == 1 && t.state().nitrous && !t.state().nitrous2 && t.state().controls == 0);
        t.move(1, r.x, top(TouchKey::Gas));
        CHECK(t.state().gas == 1 && !t.state().nitrous);
        t.move(1, r.x + 2 * r.w, r.y);
        CHECK(t.state().gas > 0.7f);
        t.move(1, brake.x, top(TouchKey::Brake));
        CHECK(t.state().gas == 0 && t.state().brake == 1);
        t.down(2, r.x, top(TouchKey::Gas), 0);
        CHECK(t.state().gas == 1 && t.state().brake == 1);
        t.up(1, true, 10);
        CHECK(t.state().gas == 1 && t.state().brake == 0);
        // One that began on a button takes the trigger it slides onto, not before.
        t.up(2, true, 500);
        on(t, 3, TouchKey::Cross);
        CHECK(t.state().gas == 0 && t.state().brake == 0);
        t.move(3, r.x, r.y);
        CHECK(t.state().gas > 0.7f && t.state().controls == 0);
    }
    {  // Several at once: steering, the gas and a button; a thumb between two buttons presses both.
        TouchControls t;
        ready(t);
        t.down(1, 160, 300, 0);
        on(t, 2, TouchKey::Gas);
        on(t, 3, TouchKey::Cross);
        t.move(1, 160 + l.stick.w, 300);
        CHECK(t.state().x == 1 && t.state().y == 0 && t.state().gas > 0.7f && t.state().controls == (1u << unsigned(kCtlCross)));
        const auto &a = l.at(TouchKey::Cross), &b = l.at(TouchKey::Circle);
        t.move(3, (a.x + b.x) / 2, (a.y + b.y) / 2);
        CHECK(t.state().controls == ((1u << unsigned(kCtlCross)) | (1u << unsigned(kCtlCircle))));
        t.move(3, l.face.x - 200, l.face.y);
        CHECK(t.state().controls == 0);
        t.release();
        CHECK(t.state() == TouchState{});
        t.move(1, 200, 200);  // still down: nobody's until it lands again
        CHECK(t.state() == TouchState{});
    }
    {  // The stick: where the thumb lands is its middle; down is positive; a thumb gone too far turns back at once.
        TouchControls t;
        ready(t);
        t.down(1, 200, 250, 0);
        t.move(1, 202, 250);
        CHECK(t.state().x == 0);  // at rest
        t.move(1, 200, 250 - l.stick.w / 2);
        CHECK(t.state().y < -0.4f && t.state().y > -0.5f);
        t.move(1, 200, 250 - 3 * l.stick.w);
        CHECK(t.state().y == -1);
        t.move(1, 200, 250 - 2 * l.stick.w);
        CHECK(t.state().y == 0);
        t.down(2, 180, 330, 0);  // a second finger on that side doesn't take it
        t.move(2, 0, 330);
        CHECK(t.state().x == 0);
        t.down(3, 500, 250, 0);  // the other side steers nothing
        t.move(3, 600, 250);
        CHECK(t.state().x == 0);
    }
    {  // A thumb that wanders up as it steers still steers all the way, and back at once.
        TouchControls t;
        ready(t);
        t.down(1, 200, 250, 0);
        t.move(1, 200 + l.stick.w, 250 - l.stick.w);
        CHECK(t.state().x == 1 && t.state().y == -1);
        t.move(1, 200 + 2 * l.stick.w, 250 - l.stick.w / 2);
        CHECK(t.state().x == 1);
        t.move(1, 200 + l.stick.w, 250);
        CHECK(t.state().x == 0);
    }
    {  // A thumb that lands beside the gas takes it as it slides there; the one that brings the controls up doesn't.
        TouchControls t;
        ready(t);
        const TouchSpot& gas = l.at(TouchKey::Gas);
        const float beside = gas.x + gas.w + 6 * l.unit;
        t.down(1, beside, gas.y, 0);
        CHECK(t.state() == TouchState{});
        for (const TouchKey k : {TouchKey::Cross, TouchKey::Circle, TouchKey::Nitrous, TouchKey::Nitrous2}) {
            t.move(1, l.at(k).x, l.at(k).y);
            CHECK(t.state() == TouchState{});
        }
        t.move(1, gas.x, gas.y);
        CHECK(t.state().gas > 0.7f);
        t.move(1, l.at(TouchKey::Nitrous).x, l.at(TouchKey::Nitrous).y);
        CHECK(t.state().gas > 0.7f && !t.state().nitrous && t.state().controls == 0);
        t.up(1, true, 500);
        CHECK(t.state() == TouchState{});
        t.update(TouchMode::automatic, true, true, 1000);
        t.update(TouchMode::automatic, true, false, 1016);
        t.down(2, beside, gas.y, 1020);
        t.move(2, gas.x, gas.y);
        CHECK(t.show() == Show::All && t.state() == TouchState{});
    }
    {  // The D-pad: eight ways, and none in the middle.
        TouchControls t;
        ready(t);
        const auto& p = l.at(TouchKey::Pad);
        t.down(1, p.x, p.y, 0);
        CHECK(t.state().controls == 0);
        t.move(1, p.x, p.y - 40);
        CHECK(t.state().controls == (1u << unsigned(kCtlUp)));
        t.move(1, p.x + 30, p.y + 30);
        CHECK(t.state().controls == ((1u << unsigned(kCtlDown)) | (1u << unsigned(kCtlRight))));
        t.move(1, p.x - 200, p.y + 10);  // slid well past its edge
        CHECK(t.state().controls == (1u << unsigned(kCtlLeft)));
    }
    {  // Steering on the right, for the left-handed.
        TouchControls t;
        t.place(touch_layout({0, 0, 900, 420}, 1, 100, true));
        t.update(TouchMode::always, true, false, 0);
        t.down(1, 700, 300, 0);
        t.move(1, 600, 300);
        CHECK(t.state().x == -1);
    }
    {  // By themselves: none until a phone is touched, by a touch that presses nothing; gone with a controller.
        TouchControls t;
        t.place(l);
        t.update(TouchMode::automatic, true, false, 0);
        CHECK(t.show() == Show::None);
        on(t, 1, TouchKey::Cross);
        CHECK(t.show() == Show::All && t.state() == TouchState{});
        t.up(1, true, 0);
        t.update(TouchMode::automatic, true, false, 60000);
        CHECK(t.show() == Show::All);
        on(t, 1, TouchKey::Cross);
        CHECK(t.state().controls == (1u << unsigned(kCtlCross)));
        t.update(TouchMode::automatic, true, true, 60016);
        CHECK(t.show() == Show::None && t.state() == TouchState{});
        // With one connected a touch brings up the settings button alone, for a while.
        t.down(2, 300, 300, 61000);
        t.update(TouchMode::automatic, true, true, 61016);
        CHECK(t.show() == Show::SettingsOnly && t.state() == TouchState{});
        on(t, 3, TouchKey::Cross);
        CHECK(t.state() == TouchState{} && !t.take_settings());
        t.down(4, l.at(TouchKey::Settings).x, l.at(TouchKey::Settings).y, 62000);
        CHECK(!t.take_settings());
        t.up(4, true, 62010);
        CHECK(t.take_settings() && !t.take_settings());
        t.update(TouchMode::automatic, true, true, 70000);
        CHECK(t.show() == Show::None);
        // The controller gone, they wait for the next touch.
        t.update(TouchMode::automatic, true, false, 70016);
        CHECK(t.show() == Show::None);
        // Off: the settings button all the same, on a phone.
        t.update(TouchMode::off, true, false, 80000);
        t.down(5, 300, 300, 80000);
        CHECK(t.show() == Show::SettingsOnly);
    }
    {  // On a desktop: never by themselves, whatever touches it; there with Always.
        TouchControls t;
        t.place(l);
        for (const TouchMode mode : {TouchMode::automatic, TouchMode::off}) {
            t.update(mode, false, false, 1000);
            on(t, 1, TouchKey::Settings);
            t.up(1, true, 0);
            CHECK(t.show() == Show::None && !t.take_settings());
        }
        t.update(TouchMode::always, false, true, 2000);
        CHECK(t.show() == Show::All);
        on(t, 1, TouchKey::Settings);
        t.move(1, 300, 300);  // off it before it is let go
        t.up(1, true, 0);
        CHECK(!t.take_settings());
        on(t, 1, TouchKey::Settings);
        t.up(1, false, 0);  // cancelled
        CHECK(!t.take_settings());
    }
}

// What the game's controller gets: gas, brake, nitrous and gears on the buttons of each configuration.
void pad() {
    HostInput in;
    TouchState t;
    t.gas = 1, t.brake = 0.5f, t.x = 1, t.y = -1, t.nitrous = t.gear_up = true;
    touch_input(in, t);
    CHECK(in.gas == 1 && in.brake == 0.5f && in.left_x == 1 && in.left_y == 1);
    in.game_config = 1;  // A: cross, square, R2, R1
    const PadState a = compose({}, in);
    CHECK(a.digital2 == (0x40 | 0x80 | 0x02 | 0x08) && a.pressure[6] == 255 && a.pressure[7] == 128 && a.left_x == 255 && a.left_y == 0);
    in.game_config = 4;  // D: R2, L2, R1, square
    CHECK(compose({}, in).digital2 == (0x02 | 0x01 | 0x08 | 0x80));
    HostInput menus;
    t = {};
    t.controls = 1u << unsigned(kCtlStart) | 1u << unsigned(kCtlCircle);
    touch_input(menus, t);
    CHECK(compose({}, menus).digital1 == 0x08 && compose({}, menus).digital2 == 0x20);
}

// The menu under a finger: taps press, drags up and down scroll and press
// nothing, drags sideways and long presses move sliders.
void menu_touch() {
    using rr7::MenuTouch;
    {
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        CHECK(!t.step(1000).pointer);
        t.move(1, 103, 104);
        t.up(1);
        auto s = t.step(1016);
        CHECK(s.pointer && s.button && close_to(s.x, 100) && close_to(s.y, 100));
        s = t.step(1032);
        CHECK(s.pointer && !s.button && close_to(s.x, 100) && close_to(s.y, 100));
        CHECK(t.step(1048).leave);
        s = t.step(1064);
        CHECK(!s.pointer && !s.leave && !s.scrolls);
    }
    {  // Scrolled, and running on after; another touch stops it and presses nothing.
        MenuTouch t;
        t.down(1, 100, 300, 10, 1000);
        uint64_t now = 1000;
        float moved = 0;
        for (int k = 1; k <= 10; ++k) {
            t.move(1, 100, 300 - 12.0f * float(k));
            const auto s = t.step(now += 16);
            CHECK(!s.pointer);
            moved += s.scroll;
        }
        CHECK(close_to(moved, -120));
        t.up(1);
        const auto s = t.step(now += 16);
        CHECK(s.scrolls && s.scroll < -3);
        t.down(2, 50, 50, 10, now);
        t.up(2);
        for (int k = 0; k < 4; ++k) {
            const auto after = t.step(now += 16);
            CHECK(!after.pointer && close_to(after.scroll, 0));
        }
        // Left alone, it ends by itself.
        t.down(1, 100, 300, 10, now);
        t.move(1, 100, 200);
        t.step(now += 16);
        t.up(1);
        for (int k = 0; k < 400; ++k) t.step(now += 16);
        CHECK(!t.step(now).scrolls);
    }
    {  // A slider: pressed where the finger landed, then dragged.
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        t.move(1, 130, 105);
        auto s = t.step(1016);
        CHECK(s.pointer && s.button && close_to(s.x, 100));
        s = t.step(1032);
        CHECK(s.button && close_to(s.x, 130));
        t.down(2, 500, 500, 10, 1040);  // a second finger does nothing
        t.move(2, 600, 500);
        CHECK(close_to(t.step(1048).x, 130));
        t.cancel();
        s = t.step(1064);  // taken by the system: let go where nothing is
        CHECK(s.pointer && !s.button && s.x < -1000);
        CHECK(t.step(1080).leave);
    }
    {  // Held still: pressed too.
        MenuTouch t;
        t.down(1, 100, 100, 10, 1000);
        CHECK(!t.step(1000 + MenuTouch::kHoldMs - 1).pointer && t.step(1000 + MenuTouch::kHoldMs).button);
    }
}

// The controls the player moved.
void moved() {
    const TouchArea safe{40, 0, 800, 400};
    const TouchLayout usual = touch_layout(safe, 1, 100, false);
    TouchLayout l = usual;
    move_touch_parts(l, safe, "");
    CHECK(l == usual);
    CHECK(touch_part_at(l, l.at(TouchKey::Gas).x, l.at(TouchKey::Gas).y) == 4 && touch_part_at(l, l.face.x, l.face.y) == 0);
    CHECK(touch_part_at(l, l.stick.x, l.stick.y + l.stick.h * 0.9f) == kTouchPartCount);
    std::string places = touch_places_with("", "Faces", 0.5f, 0.5f);
    places = touch_places_with(places, "Gas", 0.25f, 0.5f);
    places = touch_places_with(places, "Faces", 0.6f, 0.5f);  // (moved again: one place each)
    CHECK(places == "Gas=0.2500,0.5000;Faces=0.6000,0.5000;" && good_touch_places(places) && !good_touch_places("Gas=0.5"));
    move_touch_parts(l, safe, places);
    CHECK(close_to(l.at(TouchKey::Gas).x, 40 + 200) && close_to(l.at(TouchKey::Gas).y, 200) && l.at(TouchKey::Brake) == usual.at(TouchKey::Brake));
    CHECK(close_to(l.face.x, 40 + 480) && close_to(l.at(TouchKey::Cross).x, l.face.x) &&
          close_to(l.at(TouchKey::Circle).x - l.face.x, usual.at(TouchKey::Circle).x - usual.face.x));
    // None past the edge.
    l = usual;
    move_touch_parts(l, safe, "Pad=0,1;");
    const TouchSpot& pad = l.at(TouchKey::Pad);
    CHECK(close_to(pad.x, 40 + pad.w) && close_to(pad.y, 400 - pad.h));
}

}  // namespace

int main() {
    layouts();
    moved();
    fingers();
    pad();
    menu_touch();
    if (g_failures) std::printf("%d failed\n", g_failures);
    else std::printf("all passed\n");
    return g_failures ? 1 : 0;
}
