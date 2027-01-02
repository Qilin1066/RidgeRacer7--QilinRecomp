// A steering wheel's pedals (display.cpp): which axis each is, where it rests, and how far down it is. Found from where the
// axes rest, as wheel.hpp's layout says it, or set by the player, pedal by pedal, where the wheel's order is another one (a
// clutch before the accelerator) or the pedals have a plug of their own.
//
// No SDL here: wheel_test.cpp.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::host {

// One joystick's axes as it reports them, and the pedals among them by where they rest.
class PedalAxes {
public:
    PedalAxes() = default;
    // Where each axis is as it is opened. `known`: whether SDL has a first value of its driver's (rests() gives it later).
    explicit PedalAxes(const std::vector<int16_t>& start, const std::vector<bool>& known = {}) {
        for (size_t i = 0; i < start.size(); ++i) axes_.push_back({start[i], start[i], start[i], i >= known.size() || known[i]});
    }
    bool knows(size_t axis) const { return axis >= axes_.size() || axes_[axis].known; }
    // SDL's first value of an axis that had none as it was opened.
    void rests(size_t axis, int value) {
        if (axis >= axes_.size() || axes_[axis].known) return;
        Axis& a = axes_[axis];
        a.rest = a.heard = value, a.known = true;
        if (!a.reported) a.now = value;
    }
    // Every report of an axis, in order.
    void moved(int axis, int value) {
        if (axis < 0 || static_cast<size_t>(axis) >= axes_.size()) return;
        Axis& a = axes_[static_cast<size_t>(axis)];
        if (value == a.now) return;
        a.jumped = axis > 0 && a.known && !a.reported && std::abs(value) > 29000 && std::abs(value - a.rest) > 24000;
        if (a.jumped) a.first = value;
        a.reported = true, a.now = value;
        if (std::abs(value) < 29000 && std::abs(value - a.heard) > 1500) a.stepped = true;
    }
    // After each poll's reports. A wheel that hasn't sent any yet has values of its driver's own: the middle, or (Linux) the
    // bottom of each axis, which for pedals that rest at the top is all the way down. Its first report then puts all its
    // pedals at their ends at once, just after it was opened, and that is where they rest. One axis alone is never taken so:
    // that is a foot, however fast.
    void polled(uint64_t now) {
        if (!since_) since_ = now + 1;
        const bool first_report = now < since_ + 1000 && std::count_if(axes_.begin(), axes_.end(), [](const Axis& a) { return a.jumped; }) > 1;
        for (Axis& a : axes_) {
            if (first_report && a.jumped) a.rest = a.heard = a.first;
            a.jumped = false;
        }
        for (size_t i = 1; i < axes_.size(); ++i) doubt(i, now);
        weigh(now);
    }
    size_t size() const { return axes_.size(); }
    int value(size_t axis) const { return axis < axes_.size() ? axes_[axis].now : 0; }
    // Whether its driver has said anything of it yet: until then value() is the middle, or a bottom, that nobody pressed.
    bool told(size_t axis) const { return axis < axes_.size() && (axes_[axis].known || axes_[axis].reported); }
    float gas() const { return pedal(0); }
    float brake() const { return pedal(1); }

private:
    struct Axis {
        int rest = 0, now = 0, first = 0;
        bool known = true, reported = false, jumped = false;
        // (doubt())
        int heard = rest, still = rest;  // the first value heard of it; where it has been since `still_at`
        uint64_t still_at = 0;
        bool stepped = false;            // it was somewhere between: a lever that knows only its ends never is
        bool settled = false;
    };
    static bool at_end(int value) { return std::abs(value) > 16384; }
    // The end where all the other pedals rest: 1 the top, -1 the bottom, 0 none or not the same.
    int others_rest(size_t axis) const {
        int end = 0;
        for (size_t i = 1; i < axes_.size(); ++i) {
            const Axis& a = axes_[i];
            if (i == axis || !a.known || !at_end(a.rest)) continue;
            const int its = a.rest > 0 ? 1 : -1;
            if (end && end != its) return 0;
            end = its;
        }
        return end;
    }
    // A foot may be on a pedal as the wheel is opened: the first value heard of it is then not where it rests. Doubtful is
    // one that doesn't rest where all the others do; once it has gone to their end and stayed for half a second, that is
    // where it rests. Only until it has been still for five seconds: pedals that do rest at different ends are left so, and
    // full throttle later on is never a pedal let go.
    void doubt(size_t axis, uint64_t now) {
        Axis& a = axes_[axis];
        if (a.settled || !a.known) return;
        if (!a.still_at || std::abs(a.now - a.still) > (std::abs(a.now) > 29000 ? 1500 : 300)) a.still = a.now, a.still_at = now + 1;
        const uint64_t still_for = now + 1 - a.still_at;
        const int others = others_rest(axis);
        const bool middle = !at_end(a.rest);
        if (others && a.now * others > 29000 && (middle ? a.stepped : a.rest * others < 0)) {
            if (still_for >= 500) {
                const int was = a.rest;
                a.rest = a.now, a.settled = true;
                if (!middle) in_question(axis, was);
            }
            return;
        }
        // (All the way down from half way: held, wherever it rests.)
        if (middle && a.stepped && others && a.now * others < -29000) return;
        a.settled = still_for >= 5000;
    }
    // Two pedals alone, one of them found at its other end and gone to where the other is: let go; or the other is the one held
    // down since the wheel was opened, and this one has been floored beside it. The axes say the same in both. What tells
    // them apart comes later: pedals are both let go (a menu, a start, a bend) for longer than both are on the floor. So the
    // time at each of the two ends is kept, and where it speaks for the other one, both rest there. (At the other end in one go:
    // a driver brakes with the gas held, again and again, and seldom lets go of both in a race.)
    void in_question(size_t axis, int was) {
        size_t other = 0, ends = 0;
        for (size_t i = 1; i < axes_.size(); ++i)
            if (i != axis && axes_[i].known && at_end(axes_[i].rest)) other = i, ++ends;
        if (ends == 1) question_ = {axis, other, was, 0, 0, 0};
    }
    void weigh(uint64_t now) {
        Question& q = question_;
        if (!q.one) return;
        const uint64_t passed = q.at ? std::min<uint64_t>(now + 1 - q.at, 100) : 0;
        q.at = now + 1;
        Axis &one = axes_[q.one], &other = axes_[q.other];
        const int end = one.rest > 0 ? 1 : -1;
        if (one.now * end > 29000 && other.now * end > 29000) q.here += passed;
        q.there = one.now * end < -29000 && other.now * end < -29000 ? q.there + passed : 0;
        if (q.there >= std::max<uint64_t>(q.here + 1500, 2500)) one.rest = q.was, other.rest = other.now, other.settled = true, q = {};
        else if (q.here >= q.there + 15000) q = {};
    }
    // May yet be a pedal, so that the one after it isn't taken for it: nothing heard of it, or held part way down. (One in
    // the very middle that never was anywhere else is no pedal.)
    static bool open(const Axis& a) { return !a.known || (!a.settled && (a.stepped || std::abs(a.heard) > 1500)); }
    // The axes after the wheel's own that rest at an end, in order: the first is the accelerator, the second the brake. None:
    // both share the axis after the wheel's, which rests in the middle.
    float pedal(size_t which) const {
        size_t found = 0;
        const bool apart = std::any_of(axes_.begin() + (axes_.empty() ? 0 : 1), axes_.end(), [](const Axis& a) { return at_end(a.rest); });
        for (size_t i = 1; apart && i < axes_.size(); ++i) {
            const Axis& a = axes_[i];
            if (!at_end(a.rest) && !open(a)) continue;
            if (found++ != which) continue;
            if (!at_end(a.rest)) return 0;
            return std::clamp(static_cast<float>(a.rest > 0 ? 32767 - a.now : a.now + 32768) / 65535.0f, 0.0f, 1.0f);
        }
        if (found || axes_.size() < 2) return 0;
        return std::clamp(static_cast<float>(which == 0 ? -axes_[1].now : axes_[1].now) / 32767.0f, 0.0f, 1.0f);
    }
    std::vector<Axis> axes_;
    struct Question {
        size_t one = 0, other = 0;     // the axes (0: nothing in question)
        int was = 0;                   // where `one` was found
        uint64_t here = 0, there = 0;  // how long both have been where they are taken to rest, and at the other end, ms
        uint64_t at = 0;
    } question_;
    uint64_t since_ = 0;  // the first poll after it was opened
};

// A pedal the player set: the kind of device it is on (SDL's GUID of it, as text), its axis, and where it was let go and all
// the way down.
struct PedalPlace {
    std::string device;
    int axis = -1, rest = 0, down = 0;
    bool operator==(const PedalPlace&) const = default;
    // (A little at each end is the end: a pedal doesn't come back to the very same place.)
    float pressed(int value) const {
        if (rest == down) return 0;
        const float way = static_cast<float>(value - rest) / static_cast<float>(down - rest);
        return std::clamp((way - 0.03f) / 0.94f, 0.0f, 1.0f);
    }
};
struct PedalPlaces {
    PedalPlace gas, brake;
    // How far down one is on the joystick whose axes these are; not at all while nothing has been heard of its axis.
    static float pressed(const PedalPlace& p, const PedalAxes& axes) {
        const auto axis = static_cast<size_t>(p.axis);
        return p.axis >= 0 && axes.told(axis) ? p.pressed(axes.value(axis)) : 0.0f;
    }
    bool set() const { return gas.axis >= 0 && brake.axis >= 0; }
    bool operator==(const PedalPlaces&) const = default;
};

// As the settings keep them: "<device> <axis> <let go> <down>" for the accelerator, then the brake. Nothing for none.
inline std::string pedals_text(const PedalPlaces& p) {
    if (!p.set()) return {};
    const auto one = [](const PedalPlace& place) {
        return place.device + ' ' + std::to_string(place.axis) + ' ' + std::to_string(place.rest) + ' ' + std::to_string(place.down);
    };
    return one(p.gas) + ' ' + one(p.brake);
}
// False for anything pedals_text doesn't write; nothing at all is no pedals set.
inline bool read_pedals(std::string_view text, PedalPlaces& out) {
    std::vector<std::string> words;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(' ', at), text.size());
        if (end > at) words.emplace_back(text.substr(at, end - at));
        at = end + 1;
    }
    PedalPlaces read;
    if (words.empty()) return out = read, true;
    if (words.size() != 8) return false;
    const auto number = [](const std::string& word, int least, int most, int& to) {
        if (word.empty() || word.size() > 6) return false;
        char* end = nullptr;
        const long v = std::strtol(word.c_str(), &end, 10);
        if (*end || v < least || v > most) return false;
        return to = static_cast<int>(v), true;
    };
    for (size_t i = 0; i < 2; ++i) {
        PedalPlace& p = i ? read.brake : read.gas;
        p.device = words[i * 4];
        if (p.device.size() != 32 || p.device.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
        if (!number(words[i * 4 + 1], 0, 255, p.axis) || !number(words[i * 4 + 2], -32768, 32767, p.rest) ||
            !number(words[i * 4 + 3], -32768, 32767, p.down) || std::abs(p.down - p.rest) < 8000) return false;
    }
    return out = std::move(read), true;
}

// What the player is asked for while they set the pedals.
enum class PedalStep : uint8_t {
    off,
    let_go,     // every pedal pressed once (an axis that never reported says nothing of where it rests), then let go
    gas,        // the accelerator, all the way
    gas_off,    // and let go of it
    brake,      // the brake, and let go
    done,
    failed,     // nothing moved for too long
};

class PedalLearner {
public:
    static constexpr uint64_t kSteadyMs = 1000, kMostMs = 20000;
    // One axis of a joystick that may have pedals (a wheel's own steering axis left out).
    struct Axis {
        uint32_t id = 0;  // the joystick's, this run
        std::string device;
        int axis = 0, value = 0;
    };
    void start() { *this = {}, step_ = PedalStep::let_go; }
    void stop() { step_ = PedalStep::off; }
    PedalStep step() const { return step_; }
    bool running() const { return step_ != PedalStep::off && step_ != PedalStep::done && step_ != PedalStep::failed; }
    const PedalPlaces& places() const { return places_; }

    // Once a poll, with every such axis.
    void look(const std::vector<Axis>& axes, uint64_t now) {
        if (!running()) return;
        if (!since_) since_ = now + 1, steady_ = now;
        for (const Axis& a : axes) {  // (a joystick connected meanwhile, too)
            Seen& s = seen(a);
            if (std::abs(a.value - s.still) > 1500) s.still = a.value, steady_ = now, moved_ = true;
        }
        if (step_ == PedalStep::let_go) {
            if (moved_ && now - steady_ >= kSteadyMs) {
                for (const Axis& a : axes) {
                    Seen& s = seen(a);
                    s.rest = s.furthest = a.value;
                }
                return next(PedalStep::gas, now);
            }
        } else {
            // The one furthest from where it rests is the one pressed; back near there, it has been let go.
            const Axis* pressed = nullptr;
            int most = 12000;
            for (const Axis& a : axes) {
                Seen& s = seen(a);
                // (The accelerator's side of an axis the two share isn't the brake; but let go, the brake comes to rest at the middle or a little over it.)
                const bool gas_side = step_ == PedalStep::brake && a.id == gas_id_ && a.axis == places_.gas.axis && (a.value > s.rest) == (places_.gas.down > places_.gas.rest);
                if (!gas_side && std::abs(a.value - s.rest) > std::abs(s.furthest - s.rest)) s.furthest = a.value;
                if (std::abs(s.furthest - s.rest) > most) most = std::abs(s.furthest - s.rest), pressed = &a;
            }
            if (pressed) {
                const Seen& s = seen(*pressed);
                if (std::abs(pressed->value - s.rest) * 4 < most) {
                    const PedalPlace place{pressed->device, pressed->axis, s.rest, s.furthest};
                    if (step_ == PedalStep::brake) return places_.brake = place, next(PedalStep::done, now);
                    places_.gas = place, gas_id_ = pressed->id;
                    for (Seen& other : seen_) other.furthest = other.rest;
                    return next(PedalStep::brake, now);
                }
                if (step_ == PedalStep::gas && std::abs(pressed->value - s.furthest) * 20 < most && most > 20000) step_ = PedalStep::gas_off;
            }
        }
        if (now + 1 - since_ > kMostMs) step_ = PedalStep::failed, places_ = {};
    }

private:
    struct Seen {
        uint32_t id = 0;
        int axis = 0, still = 0, rest = 0, furthest = 0;
    };
    Seen& seen(const Axis& a) {
        for (Seen& s : seen_)
            if (s.id == a.id && s.axis == a.axis) return s;
        return seen_.emplace_back(Seen{a.id, a.axis, a.value, a.value, a.value});
    }
    void next(PedalStep step, uint64_t now) { step_ = step, since_ = now + 1; }
    PedalStep step_ = PedalStep::off;
    PedalPlaces places_;
    std::vector<Seen> seen_;
    uint32_t gas_id_ = 0;
    uint64_t since_ = 0, steady_ = 0;
    bool moved_ = false;
};

// How far the wheel is turned, where only `percent` of its turn is full lock in the game.
inline float wheel_turned(float turn, unsigned percent) {
    return std::clamp(turn * 100.0f / static_cast<float>(std::clamp(percent, 10u, 100u)), -1.0f, 1.0f);
}

}  // namespace qilin::host
