// What Display decides of the controllers without SDL (pad_rules_test.cpp): one that couldn't be opened is tried again; two
// that are one in the player's hands; a battery that runs out; and what the game's window is told of them.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "qilin/host/pad.hpp"

namespace qilin::host {

// Controllers and wheels that couldn't be opened (another program has one, a driver still starts): tried again after a second,
// then ever less often, half a minute apart at most. They stayed dead until they were unplugged.
class OpenRetries {
public:
    // True the first time it fails, to be said once.
    bool failed(uint32_t id, uint64_t now) {
        for (One& one : all_)
            if (one.id == id) {
                one.wait = std::min<uint64_t>(one.wait * 2, 30000), one.at = now + one.wait;
                return false;
            }
        all_.push_back({id, now + 1000, 1000});
        return true;
    }
    void gone(uint32_t id) {  // opened, or unplugged
        std::erase_if(all_, [&](const One& one) { return one.id == id; });
    }
    // One whose time has come, or 0.
    uint32_t due(uint64_t now) const {
        for (const One& one : all_)
            if (now >= one.at) return one.id;
        return 0;
    }
    bool waits(uint32_t id) const {
        return std::any_of(all_.begin(), all_.end(), [&](const One& one) { return one.id == id; });
    }

private:
    struct One {
        uint32_t id;
        uint64_t at, wait;
    };
    std::vector<One> all_;
};

// A controller listed twice, itself and the virtual one that a mapping program makes of it: one person drove both cars of the
// split screen, and the game was told of a second controller. Two whose buttons go down and up at the same times, six times
// over and never one alone, are one; a single press of one alone and they are two again.
class PadTwins {
public:
    static constexpr uint64_t kApartMs = 80;  // (the virtual one comes a little later)
    static constexpr unsigned kTimes = 6;
    struct Held {
        uint32_t id = 0, buttons = 0;
    };
    // At each poll, all of them in the order they were connected (no wheels). True if of() has changed.
    bool look(const std::vector<Held>& pads, uint64_t now) {
        // (What only one of the two may have: the virtual one is an Xbox 360 pad as a rule.)
        constexpr uint32_t kOwn = kPadMisc | kPadP1 | kPadP2 | kPadP3 | kPadP4 | kPadTouchpad | kPadGuide;
        std::erase_if(pairs_, [&](const Pair& p) {
            const auto there = [&](uint32_t id) { return std::any_of(pads.begin(), pads.end(), [&](const Held& h) { return h.id == id; }); };
            return !there(p.first) || !there(p.second);
        });
        bool changed = false;
        for (size_t i = 0; i < pads.size(); ++i)
            for (size_t j = i + 1; j < pads.size(); ++j) {
                Pair& p = pair(pads[i].id, pads[j].id);
                const uint32_t a = pads[i].buttons & ~kOwn, b = pads[j].buttons & ~kOwn;
                if (p.new_here) p.a = a, p.b = b, p.new_here = false;
                const bool waited = p.ahead != 0;
                p.ahead += (a != p.a) - (b != p.b);
                if ((a != p.a || b != p.b) && p.ahead == 0) ++p.together;
                p.a = a, p.b = b;
                if (p.ahead && !waited) p.since = now;
                if (p.ahead && now - p.since > kApartMs) p.ahead = 0, p.together = 0;
                const bool one = p.together >= kTimes || (p.one && p.together > 0);
                changed = changed || one != p.one;
                p.one = one;
            }
        return changed;
    }
    // The controller `id` is another view of, the first connected of them; 0: of none.
    uint32_t of(uint32_t id) const {
        for (const Pair& p : pairs_)
            if (p.one && p.second == id) return p.first;
        return 0;
    }

private:
    struct Pair {
        uint32_t first = 0, second = 0, a = 0, b = 0;
        int ahead = 0;  // how many more changes the first has had than the second
        unsigned together = 0;
        uint64_t since = 0;
        bool one = false, new_here = true;
    };
    Pair& pair(uint32_t first, uint32_t second) {
        for (Pair& p : pairs_)
            if (p.first == first && p.second == second) return p;
        Pair made;
        made.first = first, made.second = second;
        return pairs_.emplace_back(made);
    }
    std::vector<Pair> pairs_;
};

// Whether a controller's battery is to be spoken of now: once when it is down to a tenth, and again only after it has been
// charged.
class BatteryWatch {
public:
    bool low(bool on_battery, int percent) {
        if (!on_battery || percent >= 25) said_ = false;
        if (!on_battery || percent < 0 || percent > 10 || said_) return false;
        return said_ = true;
    }

private:
    bool said_ = false;
};

// Something about a controller that the player should be told (Display::take_pad_news).
struct PadNews {
    enum class Kind : uint8_t {
        lost,     // disconnected
        battery,  // its battery is nearly empty
        refused,  // Linux: connected, and this account may not read it
        unknown,  // connected just now, and its buttons aren't known
    };
    static constexpr uint64_t kNeverUsed = UINT64_MAX;
    Kind kind = Kind::lost;
    std::string name;
    uint64_t idle_ms = kNeverUsed;  // since it was last used
    int percent = 0;                // the battery's
};

}  // namespace qilin::host
