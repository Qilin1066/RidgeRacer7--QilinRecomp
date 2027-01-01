// What Display decides of the controllers without SDL (pad_rules_test.cpp): one that couldn't be opened is tried again; a
// battery that runs out; and what the game's window is told of them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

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
