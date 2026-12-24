// The launcher's window for a player who can't see it well: what is new in it,
// and the control the keyboard or controller is on, as words for the system's
// voice. Dear ImGui draws its own controls, which no screen reader can read.
// The widgets (launcher_widgets.hpp) say what they show, frame by frame; this
// finds what there is to say. main.cpp has it spoken (F2, or the More page).
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qilin::launcher {

class ReadAloud {
public:
    struct Words {
        std::string text;
        bool now = false;  // what is being said stops for it; else it waits its turn
    };

    bool on() const { return on_; }
    // Switched on, everything in the window is new.
    void set(bool on) {
        on_ = on;
        before_.clear();
        said_item_.clear();
        said_tenth_ = -1;
    }

    void begin() {
        lines_.clear();
        item_.clear();
        tenth_ = -1;
    }
    // A line of text the window shows.
    void line(std::string_view text) {
        if (on_ && !plain(text).empty()) lines_.push_back(plain(text));
    }
    // The control that has the focus, and what it is set to.
    void item(std::string_view label, std::string_view value = {}) {
        if (on_) item_ = plain(label) + (value.empty() ? "" : ": " + plain(value));
    }
    // A bar: said at each tenth, not at each step.
    void progress(float fraction, std::string_view label) {
        if (!on_) return;
        if (fraction < 0) return line(label);  // (moving, with no known end)
        tenth_ = static_cast<int>(fraction * 10.0f);
        progress_ = std::to_string(static_cast<int>(fraction * 100.0f)) + "%. " + plain(label);
    }

    // The frame is drawn: what to say.
    std::vector<Words> end(std::uint64_t now_ms) {
        std::vector<Words> out;
        if (!on_) return out;
        // A line that only counts on (a time, a size, seconds left) is the same line.
        std::set<std::string> shown;
        std::string fresh;
        for (const std::string& text : lines_) {
            std::string key = text;
            std::erase_if(key, [](char c) { return c >= '0' && c <= '9'; });
            if (shown.insert(key).second && !before_.contains(key)) fresh += (fresh.empty() ? "" : "\n") + text;
        }
        before_ = std::move(shown);
        if (!fresh.empty()) {
            out.push_back({std::move(fresh), true});
            text_at_ = now_ms;
        }
        if (tenth_ != said_tenth_) {
            if (tenth_ >= 0) out.push_back({progress_, false});
            said_tenth_ = tenth_;
        }
        if (item_ != said_item_) {
            // (A new page's first control gets the focus a frame or two after its text: that text is heard first.)
            if (!item_.empty()) out.push_back({item_, out.empty() && now_ms - text_at_ > 500});
            said_item_ = item_;
        }
        return out;
    }

private:
    static std::string plain(std::string_view text) {
        std::string out(text.substr(0, 2000));
        for (char& c : out)
            if (c == '\n' || c == '\r') c = ' ';
        out.erase(0, out.find_first_not_of(' '));
        out.erase(out.find_last_not_of(' ') + 1);
        return out;
    }

    bool on_ = false;
    std::vector<std::string> lines_;
    std::set<std::string> before_;
    std::string item_, said_item_, progress_;
    int tenth_ = -1, said_tenth_ = -1;
    std::uint64_t text_at_ = 0;
};

inline ReadAloud g_reading;  // (the window has one)

}  // namespace qilin::launcher
