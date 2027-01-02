// The DualShock 3 drawn on the screen of a phone or tablet as a race needs it: where each control is, which finger is on
// what, and what they make of the controller. No window and no drawing here: the settings menu (menu.cpp) passes the
// fingers in and draws what this says; main.cpp gives the state to compose() (settings.hpp). (From Toy Commander's.)
//
// Gas, brake, nitrous and the gears are named for what they do: compose() presses the buttons that the game's own
// controller configuration, A to E, has for each. Gas and brake are the largest, upright bars under the right thumb,
// pressed further the higher the thumb is on them; the nitrous lies just above, so a thumb that slides from the gas onto
// it holds both. The stick is under the other thumb, wherever it lands. The four faces, for the game's menus, are beside
// the pedals; the D-pad above the stick; Start, SELECT, the settings and the gears small at the top.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "settings.hpp"
#include "touch_places.hpp"

namespace rr7 {

enum class TouchKey : uint8_t { Cross, Circle, Square, Triangle, Nitrous, Nitrous2, Brake, Gas, Start, Select, GearDown, GearUp, Pad, Settings, Count };
inline constexpr size_t kTouchKeys = size_t(TouchKey::Count);

struct TouchArea {
    float x = 0, y = 0, w = 0, h = 0;
};

// A control's middle and half its size; round where the two halves are the same.
struct TouchSpot {
    float x = 0, y = 0, w = 0, h = 0;
    bool operator==(const TouchSpot&) const = default;
};

struct TouchLayout {
    std::array<TouchSpot, kTouchKeys> spots{};
    float unit = 1;     // a hundred and sixtieth of an inch, at 100%, in the window's units
    TouchSpot face;     // the four faces' circle: a finger in it is always on one of them
    TouchSpot stick;    // the stick's place while nobody holds it (w: how far it goes)
    float middle = 0;   // the steering's side of the window ends here
    bool left_handed = false;
    const TouchSpot& at(TouchKey k) const { return spots[size_t(k)]; }
    bool operator==(const TouchLayout&) const = default;
};

// What the fingers make of the controller: the controls pressed (bit c: Control c), what the configuration places, the
// left stick (-1 to 1, right and down positive) and the pedals, 0 to 1.
struct TouchState {
    uint32_t controls = 0;
    bool nitrous = false, nitrous2 = false, gear_down = false, gear_up = false;
    float x = 0, y = 0, brake = 0, gas = 0;
    bool operator==(const TouchState&) const = default;
};

// The same, for compose().
inline void touch_input(HostInput& in, const TouchState& t) {
    in.controls = t.controls;
    in.nitrous = t.nitrous, in.nitrous2 = t.nitrous2, in.gear_down = t.gear_down, in.gear_up = t.gear_up;
    if (t.x != 0 || t.y != 0) in.left_x = t.x, in.left_y = -t.y;
    in.gas = std::max(in.gas, t.gas), in.brake = std::max(in.brake, t.brake);
}

// The layout in `safe` (the window less its cut-out, rounded corners and the
// edges the system's gestures start from). `unit`: a 160th of an inch in the
// window's units (Android's dp, iOS's point). `size`: the settings'
// percentage, as far as the whole still fits.
inline TouchLayout touch_layout(const TouchArea& safe, float unit, unsigned size, bool left_handed) {
    TouchLayout l;
    l.left_handed = left_handed;
    // What the controls take at 1: 480 across, 330 down.
    const float most = std::min(safe.w / 480.0f, safe.h / 330.0f);
    const float u = std::max(0.05f, std::min(unit * float(std::clamp(size, Settings::kTouchSizeLeast, Settings::kTouchSizeMost)) / 100.0f, most));
    l.unit = u;
    l.middle = safe.x + safe.w / 2;
    // A tablet is held further up its sides than its corners.
    const float lift = std::clamp((safe.h / u - 420.0f) * 0.25f, 0.0f, 120.0f);
    const float bottom = safe.y + safe.h - lift * u;
    // From the steering's side (the left) or the other, in u; from the bottom.
    const auto put = [&](bool steering, float in, float up, float w, float h) {
        const bool left = steering != left_handed;
        return TouchSpot{left ? safe.x + in * u : safe.x + safe.w - in * u, bottom - up * u, w * u, h * u};
    };
    const auto set = [&](TouchKey k, const TouchSpot& s) { l.spots[size_t(k)] = s; };
    set(TouchKey::Gas, put(false, 50, 86, 40, 72));
    set(TouchKey::Brake, put(false, 138, 86, 40, 72));
    set(TouchKey::Nitrous, put(false, 50, 194, 34, 30));
    set(TouchKey::Nitrous2, put(false, 138, 194, 34, 30));
    l.face = put(false, 242, 74, 58, 58);
    const auto face = [&](TouchKey k, float x, float y) { set(k, {l.face.x + x * 36 * u, l.face.y + y * 36 * u, 22 * u, 22 * u}); };
    face(TouchKey::Cross, 0, 1);
    face(TouchKey::Circle, 1, 0);
    face(TouchKey::Square, -1, 0);
    face(TouchKey::Triangle, 0, -1);
    l.stick = put(true, 104, 96, 66, 66);
    set(TouchKey::Pad, put(true, 66, 214, 44, 44));
    // At the top, in the middle: the settings, SELECT and Start, no smaller than at 100%.
    const float v = std::max(u, std::min(unit, most)), y = safe.y + 24 * v;
    set(TouchKey::Settings, {l.middle - 72 * v, y, 18 * v, 18 * v});
    set(TouchKey::Select, {l.middle - 14 * v, y, 32 * v, 16 * v});
    set(TouchKey::Start, {l.middle + 58 * v, y, 32 * v, 16 * v});
    set(TouchKey::GearDown, {safe.x + 38 * v, y, 34 * v, 18 * v});
    set(TouchKey::GearUp, {safe.x + safe.w - 38 * v, y, 34 * v, 18 * v});
    return l;
}

// The middle and half the size of one of kTouchParts, as a player takes hold of it.
inline TouchSpot touch_part(const TouchLayout& l, unsigned part) {
    static constexpr TouchKey kKeys[] = {TouchKey::Cross, TouchKey::Nitrous, TouchKey::Nitrous2, TouchKey::Brake, TouchKey::Gas,
                                         TouchKey::Start, TouchKey::Select, TouchKey::GearDown, TouchKey::GearUp, TouchKey::Pad};
    static_assert(std::size(kKeys) == kTouchPartCount);
    return part == 0 ? l.face : l.at(kKeys[part]);
}
// The part under a point, kTouchPartCount for none.
inline unsigned touch_part_at(const TouchLayout& l, float x, float y) {
    for (unsigned p = 0; p < kTouchPartCount; ++p)
        if (const TouchSpot s = touch_part(l, p); std::fabs(x - s.x) <= s.w && std::fabs(y - s.y) <= s.h) return p;
    return kTouchPartCount;
}
// The parts the player moved, put where they are to be; none past the edge of what is free.
inline void move_touch_parts(TouchLayout& l, const TouchArea& safe, std::string_view places) {
    if (places.empty()) return;
    const auto inside = [](float at, float from, float length, float half) {
        return length < 2 * half ? from + length / 2 : std::clamp(at, from + half, from + length - half);
    };
    for (unsigned p = 0; p < kTouchPartCount; ++p) {
        float x = 0, y = 0;
        if (!touch_place_of(places, kTouchParts[p], x, y)) continue;
        const TouchSpot was = touch_part(l, p);
        x = inside(safe.x + x * safe.w, safe.x, safe.w, was.w), y = inside(safe.y + y * safe.h, safe.y, safe.h, was.h);
        const auto move = [&](TouchSpot& s) { s.x += x - was.x, s.y += y - was.y; };
        if (p == 0) {
            for (const TouchKey k : {TouchKey::Cross, TouchKey::Circle, TouchKey::Square, TouchKey::Triangle}) move(l.spots[size_t(k)]);
            move(l.face);
        } else {
            for (const TouchKey k : {TouchKey::Nitrous, TouchKey::Nitrous2, TouchKey::Brake, TouchKey::Gas, TouchKey::Start, TouchKey::Select,
                                     TouchKey::GearDown, TouchKey::GearUp, TouchKey::Pad})
                if (l.at(k) == was) {
                    move(l.spots[size_t(k)]);
                    break;
                }
        }
    }
}

class TouchControls {
public:
    enum class Show : uint8_t { None, SettingsOnly, All };
    struct Stick {
        bool held = false;
        float x = 0, y = 0;        // its middle: where the finger landed
        float at_x = 0, at_y = 0;  // the finger, never further than it goes each way
        bool operator==(const Stick&) const = default;
    };
    static constexpr uint64_t kSettingsShownMs = 4000;
    static constexpr uint64_t kTapMs = 80;  // a tap presses at least this long: a game that reads 30 times a second sees it
    static constexpr uint64_t kAgainMs = 50;  // a button pressed by a second finger while one holds it is let go of for this long first

    void place(const TouchLayout& layout) { layout_ = layout; }
    const TouchLayout& layout() const { return layout_; }

    // Once a picture. `touch_device`: a phone or tablet; elsewhere they are
    // there only with Always. `controller`: one is connected.
    void update(TouchMode mode, bool touch_device, bool controller, uint64_t now) {
        mode_ = mode, touch_device_ = touch_device, controller_ = controller;
        if (mode != TouchMode::automatic || controller || !touch_device) touched_ = false;
        std::erase_if(taps_, [&](const Tap& t) { return now >= t.until; });
        std::erase_if(gaps_, [&](const Tap& t) { return now >= t.until; });
        const Show was = show_;
        if (mode == TouchMode::always || touched_) show_ = Show::All;
        else show_ = touch_device && now < settings_until_ ? Show::SettingsOnly : Show::None;
        if (was == Show::All && show_ != Show::All) release();
    }
    Show show() const { return show_; }

    // A finger, in the window's units. The one that brings the controls up
    // presses none of them: nobody has seen yet where they are. With a
    // controller connected, or the controls off, a touch brings up the
    // settings button alone for a moment, so the menu is never out of reach
    // (some phones list a controller that isn't one).
    void down(uint64_t id, float x, float y, uint64_t now) {
        up(id, false, now);
        if (show_ != Show::All) {
            const bool on_settings = show_ == Show::SettingsOnly && within(TouchKey::Settings, x, y, 14);
            if (!touch_device_) return;
            if (mode_ == TouchMode::automatic && !controller_) touched_ = true, show_ = Show::All;
            else settings_until_ = now + kSettingsShownMs, show_ = Show::SettingsOnly;
            if (!on_settings) return;
        }
        Finger f{id, Use::None, TouchKey::Count, TouchKey::Count, 0, x, y, x, y, now, 0};
        for (const TouchKey k : {TouchKey::Settings, TouchKey::Start, TouchKey::Select, TouchKey::GearDown, TouchKey::GearUp})
            if (within(k, x, y, 8)) f.use = Use::Alone, f.key = k;
        if (f.use == Use::None && show_ == Show::All) {
            const TouchSpot& cross = layout_.at(TouchKey::Pad);
            if (trigger_under(x, y) != TouchKey::Count || buttons_under(x, y)) {
                f.use = Use::Buttons;
                f.on = buttons_under(x, y);
                pull(f);
            } else if (std::fabs(x - cross.x) <= cross.w && std::fabs(y - cross.y) <= cross.h) {
                f.use = Use::Pad;
            } else if ((x < layout_.middle) != layout_.left_handed &&
                       std::none_of(fingers_.begin(), fingers_.end(), [](const Finger& o) { return o.use == Use::Stick; })) {
                f.use = Use::Stick;  // (one finger: a second on that side is nobody's)
            }
        }
        // A second thumb on a button the first still holds is a press of its own: the game saw the button held on, and nothing new.
        uint32_t keys = 0, pad = 0;
        press(f, keys, pad);
        if (keys &= held().keys & ~held_on()) gaps_.push_back({now + kAgainMs, keys, 0});
        fingers_.push_back(f);
    }
    void move(uint64_t id, float x, float y) {
        for (Finger& f : fingers_) {
            if (f.id != id) continue;
            f.x = x, f.y = y;
            // (A thumb that came down a little beside the gas takes it as it slides there. It did nothing until it was lifted.
            // The pedals alone: a hand that rests there or brushes past presses no button.)
            if (f.use == Use::None && f.key == TouchKey::Count && trigger_under(x, y) != TouchKey::Count) f.use = Use::Pedal;
            if (f.use == Use::Buttons) f.on = buttons_under(x, y, f.on);
            if (f.use == Use::Buttons || f.use == Use::Pedal) pull(f);
            if (f.use != Use::Stick) continue;
            // Past the stick's edge its middle comes along, so turning back
            // answers at once however far the thumb has wandered. Across and
            // up and down each by itself: a thumb that wanders up while it
            // steers still steers all the way.
            const float reach = layout_.stick.w;
            f.from_x = std::clamp(f.from_x, x - reach, x + reach), f.from_y = std::clamp(f.from_y, y - reach, y + reach);
        }
    }
    // `lifted`: by the player. Not lifted, it was cancelled (the system took
    // it for a gesture of its own): the settings button isn't pressed.
    void up(uint64_t id, bool lifted, uint64_t now) {
        for (const Finger& f : fingers_) {
            if (f.id != id || !lifted) continue;
            if (f.key == TouchKey::Settings && within(f.key, f.x, f.y, 14)) settings_ = true;
            // (One that began by letting go of its button, kAgainMs, is there as long after that.)
            uint64_t from = f.since;
            for (const Tap& gap : gaps_)
                if (gap.until == f.since + kAgainMs) from = gap.until;
            if (now < from + kTapMs) {
                Tap tap{from + kTapMs, 0, 0};
                press(f, tap.keys, tap.pad);
                tap.keys &= ~(bit(TouchKey::Brake) | bit(TouchKey::Gas) | bit(TouchKey::Settings));
                if (tap.keys) taps_.push_back(tap);
            }
        }
        std::erase_if(fingers_, [&](const Finger& f) { return f.id == id; });
    }
    // Everything let go: the app left, the menu open. A finger still down is
    // nobody's until it comes down again.
    void release() { fingers_.clear(), taps_.clear(), gaps_.clear(); }
    // The settings button was pressed since the last call.
    bool take_settings() {
        const bool was = settings_;
        settings_ = false;
        return was;
    }

    // Bit k: TouchKey k is pressed (the D-pad's: a finger is on it).
    uint32_t pressed() const { return held().keys; }
    // The D-pad's directions (bit c: Control c).
    uint32_t pad() const { return held().pad; }
    // How far a trigger is pressed, 0 to 1.
    float trigger(TouchKey k) const {
        float most = 0;
        for (const Finger& f : fingers_)
            if (f.trigger == k) most = std::max(most, f.pressure);
        return most;
    }
    Stick stick() const {
        for (const Finger& f : fingers_)
            if (f.use == Use::Stick) return {true, f.from_x, f.from_y, f.x, f.y};
        return {};
    }
    TouchState state() const {
        TouchState s;
        const Held now = held();
        s.controls = now.pad;
        constexpr struct {
            TouchKey key;
            Control control;
        } kButtons[] = {{TouchKey::Cross, kCtlCross}, {TouchKey::Circle, kCtlCircle}, {TouchKey::Square, kCtlSquare},
                        {TouchKey::Triangle, kCtlTriangle}, {TouchKey::Start, kCtlStart}, {TouchKey::Select, kCtlSelect}};
        for (const auto& b : kButtons)
            if (now.keys & bit(b.key)) s.controls |= 1u << unsigned(b.control);
        const auto on = [&](TouchKey k) { return (now.keys & bit(k)) != 0; };
        s.nitrous = on(TouchKey::Nitrous), s.nitrous2 = on(TouchKey::Nitrous2);
        s.gear_down = on(TouchKey::GearDown), s.gear_up = on(TouchKey::GearUp);
        s.brake = trigger(TouchKey::Brake), s.gas = trigger(TouchKey::Gas);
        // A finger never rests quite still: the first twelfth of the way is the middle, each way by itself.
        const Stick at = stick();
        const float reach = std::max(layout_.stick.w, 1e-3f);
        constexpr float kRest = 1.0f / 12;
        const auto way = [&](float from, float to) {
            const float gone = (to - from) / reach, past = std::fabs(gone) - kRest;
            return past <= 0 ? 0.0f : std::copysign(std::min(1.0f, past / (1 - kRest)), gone);
        };
        if (at.held) s.x = way(at.x, at.at_x), s.y = way(at.y, at.at_y);
        return s;
    }

private:
    enum class Use : uint8_t { None, Stick, Buttons, Pedal, Pad, Alone };  // Pedal: slid onto a trigger from beside it; Alone: the small ones at the top: never slid onto
    struct Finger {
        uint64_t id;
        Use use;
        TouchKey key;      // Alone's
        TouchKey trigger;  // the one it holds, also once it has slid off it, until it is on the other
        float pressure;
        float x, y, from_x, from_y;
        uint64_t since;  // when it landed
        uint32_t on;     // Buttons': those it presses
    };
    struct Tap {  // a short one, pressed for a little after its finger has gone
        uint64_t until;
        uint32_t keys;
        uint32_t pad;
    };
    struct Held {
        uint32_t keys = 0;
        uint32_t pad = 0;
    };

    static constexpr uint32_t bit(TouchKey k) { return 1u << unsigned(k); }
    // (What is no press of a button: the pedals, how far they are down; the D-pad, which has ways of its own.)
    static constexpr uint32_t held_on() { return bit(TouchKey::Gas) | bit(TouchKey::Brake) | bit(TouchKey::Pad) | bit(TouchKey::Settings); }
    bool within(TouchKey k, float x, float y, float slack) const {
        const TouchSpot& s = layout_.at(k);
        return std::fabs(x - s.x) <= s.w + slack * layout_.unit && std::fabs(y - s.y) <= s.h + slack * layout_.unit;
    }
    TouchKey trigger_under(float x, float y) const {
        for (const TouchKey k : {TouchKey::Gas, TouchKey::Brake})
            if (within(k, x, y, 3)) return k;
        return TouchKey::Count;
    }
    // A finger on a trigger, or slid off the one it holds: pressed as far as
    // it is up the bar, a quarter at its foot, all the way from two thirds up.
    void pull(Finger& f) const {
        if (const TouchKey on = trigger_under(f.x, f.y); on != TouchKey::Count) f.trigger = on;
        if (f.trigger == TouchKey::Count) return;
        const TouchSpot& s = layout_.at(f.trigger);
        const float up = (s.y + s.h - f.y) / (2 * s.h);
        f.pressure = std::clamp(0.25f + up * 1.125f, 0.25f, 1.0f);
    }
    // The buttons a finger that slides over them presses there. Each reaches
    // a little past its edge, so a thumb between two presses both, and those it presses already (`on`) a little further: a
    // thumb trembles, and at the very edge each tremble let go and pressed again.
    uint32_t buttons_under(float x, float y, uint32_t on = 0) const {
        uint32_t bits = 0;
        TouchKey nearest = TouchKey::Cross;
        float least = 1e9f;
        for (const TouchKey k : {TouchKey::Cross, TouchKey::Circle, TouchKey::Square, TouchKey::Triangle, TouchKey::Nitrous, TouchKey::Nitrous2}) {
            const TouchSpot& s = layout_.at(k);
            const float past = std::hypot(x - s.x, y - s.y) - s.w;
            if (past <= (on & bit(k) ? 18 : 12) * layout_.unit) bits |= bit(k);
            if (past < least) least = past, nearest = k;
        }
        if (trigger_under(x, y) != TouchKey::Count) return 0;  // (the triggers come first where the two are close)
        if (!bits && std::hypot(x - layout_.face.x, y - layout_.face.y) <= layout_.face.w) bits = bit(nearest);
        return bits;
    }
    void press(const Finger& f, uint32_t& keys, uint32_t& ways) const {
        if (f.use == Use::Buttons) {
            keys |= f.on;
            if (f.trigger != TouchKey::Count) keys |= bit(f.trigger);
        } else if (f.use == Use::Pedal) {
            keys |= bit(f.trigger);
        } else if (f.use == Use::Alone) {
            if (within(f.key, f.x, f.y, 14)) keys |= bit(f.key);
        } else if (f.use == Use::Pad) {
            keys |= bit(TouchKey::Pad);
            const TouchSpot& s = layout_.at(TouchKey::Pad);
            const float dx = f.x - s.x, dy = f.y - s.y, ax = std::fabs(dx), ay = std::fabs(dy);
            if (std::max(ax, ay) < s.w * 0.2f) return;
            // (Eight ways: both where neither is much the larger, 22.5 degrees either side of the slope.)
            if (ax > ay * 0.4142f) ways = (ways | (dx < 0 ? (1u << unsigned(kCtlLeft)) : (1u << unsigned(kCtlRight))));
            if (ay > ax * 0.4142f) ways = (ways | (dy < 0 ? (1u << unsigned(kCtlUp)) : (1u << unsigned(kCtlDown))));
        }
    }
    Held held() const {
        Held h;
        for (const Finger& f : fingers_) press(f, h.keys, h.pad);
        for (const Tap& t : taps_) h.keys |= t.keys, h.pad = h.pad | t.pad;
        for (const Tap& gap : gaps_) h.keys &= ~gap.keys;
        return h;
    }

    TouchLayout layout_;
    std::vector<Finger> fingers_;
    std::vector<Tap> taps_, gaps_;  // gaps_: keys let go of until then, though a finger is on them
    TouchMode mode_ = TouchMode::automatic;
    Show show_ = Show::None;
    bool touch_device_ = false, controller_ = false, touched_ = false, settings_ = false;
    uint64_t settings_until_ = 0;
};

}  // namespace rr7
