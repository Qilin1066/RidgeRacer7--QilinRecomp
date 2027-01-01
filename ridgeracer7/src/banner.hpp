// What the menu says over the running game: something to know, for a while, and why the game stands still, for as long
// as it does. Apart, so that a pause and its end take no other word away (a save that couldn't be written).
#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace rr7 {

class Banner {
public:
    void say(std::string text, uint64_t now_ms, uint64_t ms) { note_ = std::move(text), until_ = now_ms + ms; }
    // `text` is over, if it is what stands there: another said since stays.
    void unsay(const std::string& text) {
        if (note_ == text) until_ = 0;
    }
    // Until the next: "" for a game that goes on.
    void pause(std::string why) { pause_ = std::move(why); }
    // "" for none, now.
    const char* note(uint64_t now_ms) const { return now_ms < until_ ? note_.c_str() : ""; }
    const char* paused() const { return pause_.c_str(); }
    bool any(uint64_t now_ms) const { return *note(now_ms) || *paused(); }

private:
    std::string note_, pause_;
    uint64_t until_ = 0;
};

}  // namespace rr7
