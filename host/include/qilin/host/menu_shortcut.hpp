// Back and Start belong to the same controller and trigger once per press.
#pragma once

#include <cstdint>
#include <map>

namespace qilin {

class MenuShortcut {
public:
    bool button(uint32_t id, bool start, bool down, bool menu_open, bool allowed) {
        const unsigned bit = start ? kStart : kBack;
        if (!down) {
            const auto at = held_.find(id);
            if (at != held_.end()) {
                at->second &= ~(bit | kHandled);
                if (at->second == 0) held_.erase(at);
            }
            return false;
        }

        auto& held = held_[id];
        if (held & bit) return false;
        held |= bit;
        if (held & kHandled) return false;
        if (!allowed) {
            held |= kHandled;
            return false;
        }
        if (held != (kBack | kStart) && !(menu_open && start)) return false;
        held |= kHandled;
        return true;
    }

    void remove(uint32_t id) { held_.erase(id); }
    void clear() { held_.clear(); }

private:
    static constexpr unsigned kBack = 1;
    static constexpr unsigned kStart = 2;
    static constexpr unsigned kHandled = 4;
    std::map<uint32_t, unsigned> held_;
};

}  // namespace qilin
