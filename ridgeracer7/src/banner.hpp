// What the menu says over the running game: things to know, each for a while, and why the game stands still, for as long
// as it does. Apart, so that a pause and its end take no other word away (a save that couldn't be written).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rr7 {

class Banner {
public:
    // A word for less than this is an answer to what the player just did (sound off, a screenshot's name): the next such
    // takes its place. The others stay beside each other, each for its time: at the start "ridgeracer7.ini was damaged" was
    // gone unread when a save had something to say too.
    static constexpr uint64_t kPassingMs = 10'000;
    static constexpr size_t kMost = 4, kKept = 12;

    // "": nothing more to say of what was said.
    void say(const std::string& text, uint64_t now_ms, uint64_t ms) {
        if (text.empty()) return notes_.clear();
        const bool passing = ms < kPassingMs;
        std::erase_if(notes_, [&](const Note& n) { return now_ms >= n.until || n.text == text || (passing && n.passing); });
        notes_.push_back({text, now_ms + ms, passing});
        if (notes_.size() > kMost) notes_.erase(notes_.begin());
        if (ms < 3000) return;
        std::erase(said_, text);
        said_.push_back(text);
        if (said_.size() > kKept) said_.erase(said_.begin());
    }
    // `text` is over, if it still stands there: what else was said stays.
    void unsay(const std::string& text) {
        std::erase_if(notes_, [&](const Note& n) { return n.text == text; });
    }
    // Until the next: "" for a game that goes on.
    void pause(std::string why) { pause_ = std::move(why); }
    // "" for none, now; one below the other.
    std::string note(uint64_t now_ms) const {
        std::string all;
        for (const Note& n : notes_)
            if (now_ms < n.until) all += (all.empty() ? "" : "\n") + n.text;
        return all;
    }
    const char* paused() const { return pause_.c_str(); }
    bool any(uint64_t now_ms) const {
        return !pause_.empty() || std::ranges::any_of(notes_, [&](const Note& n) { return now_ms < n.until; });
    }
    // What was said this run, the newest last, to read again.
    const std::vector<std::string>& said() const { return said_; }

private:
    struct Note {
        std::string text;
        uint64_t until = 0;
        bool passing = false;
    };
    std::vector<Note> notes_;
    std::vector<std::string> said_;
    std::string pause_;
};

}  // namespace rr7
