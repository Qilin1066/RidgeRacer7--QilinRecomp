// What Display decides of the controllers without SDL (pad_rules_test.cpp): one that couldn't be opened is tried again; a
// battery that runs out; and what the game's window is told of them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "qilin/host/wheel.hpp"

namespace qilin::host {

// Controllers and wheels that couldn't be opened (another program has one, a driver still starts): tried five times, a second
// after the first and then ever further apart. They stayed dead until they were unplugged. After that only while the player
// looks at the list of them: opening a device can take long enough to be seen in a race.
class OpenRetries {
public:
    static constexpr unsigned kTries = 5;
    // True the first time it fails, to be said once.
    bool failed(uint32_t id, uint64_t now) {
        for (One& one : all_)
            if (one.id == id) {
                ++one.tries;
                one.at = now + (one.tries < kTries ? uint64_t{1000} << (one.tries - 1) : uint64_t{5000});
                return false;
            }
        all_.push_back({id, 1, now + 1000});
        return true;
    }
    void gone(uint32_t id) {  // opened, or unplugged
        std::erase_if(all_, [&](const One& one) { return one.id == id; });
    }
    void looked_at(uint64_t now) { looked_until_ = now + 500; }  // the list of them is on the screen (each picture)
    // One whose time has come, or 0.
    uint32_t due(uint64_t now) const {
        for (const One& one : all_)
            if (now >= one.at && (one.tries < kTries || now < looked_until_)) return one.id;
        return 0;
    }
    bool waits(uint32_t id) const {
        return std::any_of(all_.begin(), all_.end(), [&](const One& one) { return one.id == id; });
    }

private:
    struct One {
        uint32_t id;
        unsigned tries;
        uint64_t at;
    };
    std::vector<One> all_;
    uint64_t looked_until_ = 0;
};

// One controller as a page that tests them draws it. Sticks and triggers as they are, with the dead zone round each stick,
// so that a worn one is seen. Of a wheel what the game is given instead: its turn as part of full lock, and its pedals,
// wherever they are plugged in. It has no dead zone, and left turned it isn't worn.
struct PadShown {
    uint32_t id = 0;       // SDL's; 0: pedals the player set, with no wheel beside them
    bool wheel = false;
    unsigned sticks = 2;   // how many of x and y are to be drawn: a wheel's is its turn
    float x[2]{}, y[2]{};  // -1 to 1, y down
    float bars[2]{};       // 0 to 1: the left and the right trigger; the brake and the gas
    float ring = 0;        // the dead zone, 0 to 1; 0: none
};
inline PadShown shown_controller(uint32_t id, const float (&x)[2], const float (&y)[2], const float (&triggers)[2], unsigned deadzone) {
    return {id, false, 2, {x[0], x[1]}, {y[0], y[1]}, {triggers[0], triggers[1]}, static_cast<float>(deadzone) / 100.0f};
}
inline PadShown shown_wheel(uint32_t id, float turn, float gas, float brake) { return {id, true, 1, {turn, 0}, {}, {brake, gas}, 0}; }
inline PadShown shown_pedals(float gas, float brake) { return {0, true, 0, {}, {}, {brake, gas}, 0}; }

// The axes of a wheel, or of what may be its pedals, as the computer gives them, for a page that shows every one of them: so a
// player sees at once whether anything comes from a pedal at all.
struct AxesShown {
    enum class Is : uint8_t { unused, wheel, gas, brake, both };
    struct One {
        float at = 0;  // 0 to 1, from one end to the other
        Is is = Is::unused;
    };
    std::string name;
    bool wheel = false;
    bool pedal_moved = false;  // any but the wheel's own, since it was connected
    WheelNote note = WheelNote::none;
    std::vector<One> axes;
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
        back,     // connected: again, if one of its name was lost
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
