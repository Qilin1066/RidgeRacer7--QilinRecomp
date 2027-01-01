// A development aid, never a way to play: RR7_DRIVER=<file> plays a run from a list of commands, one a line, read again
// whenever the file has grown, so that a run with nobody at the controller can go wherever its pictures say it should.
// Nothing of it runs without the variable. docs/runtime.md lists the commands.
//
// The commands' own rules are here, apart from the game, for test_driver_test.cpp; main.cpp gives it the buttons, the
// flips and the memory.
#pragma once

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rr7 {

// The commands' file, or null: only a timed run (RR7_SECONDS) has a driver, so that a variable left set never plays a player's game.
inline const char* driver_file(const char* file, const char* seconds) { return file && *file && seconds && *seconds ? file : nullptr; }

// What a run gives the driver.
struct DriverHost {
    std::function<bool(uint32_t address)> readable;  // four bytes of the game's memory are there
    std::function<uint32_t(uint32_t address)> read;
    std::function<void(uint32_t address, uint32_t value)> write;
    std::function<void(uint64_t flip)> picture;  // writes the picture now shown
    std::function<void(const std::string& file)> dump;
    std::function<void(const std::string& text)> say;
    std::function<bool(int times)> speed;  // the game's frames so many times as often, or if negative as seldom
    std::function<void(const std::string& setting)> set;  // <name>=<value>, as the settings' menu would
    std::function<void(unsigned many)> pair;  // writes the next pictures, each with the one drawn between it and the one before
    std::function<void()> end;  // ends the run as closing the window does
};

class TestDriver {
public:
    TestDriver(DriverHost host, std::vector<std::string> buttons) : host_(std::move(host)), buttons_(std::move(buttons)) {}

    // Commands, as text; only whole lines count, the rest is kept for the next call.
    void add(std::string_view text) {
        rest_ += text;
        for (size_t end; (end = rest_.find('\n')) != rest_.npos; rest_.erase(0, end + 1)) {
            std::string line = rest_.substr(0, end);
            if (const size_t mark = line.find('#'); mark != line.npos) line.erase(mark);
            std::istringstream words(line);
            std::vector<std::string> command;
            for (std::string word; words >> word;) command.push_back(word);
            if (command.empty()) continue;
            if (command[0] == "drop") {  // (at once: what was asked for before and isn't done yet is not done)
                commands_.clear(), until_ = 0, waiting_ = releasing_ = false, held_.clear();
            } else {
                commands_.push_back(std::move(command));
            }
        }
    }

    // Once a flip or oftener: what is due by `flip`. The names of the buttons now held.
    const std::vector<std::string>& step(uint64_t flip) {
        if (flip != kept_at_) {
            kept_at_ = flip;
            for (const auto& [place, keep] : kept_)
                if (keep.when.empty() || is(keep.when, keep.when_value))
                    if (const auto at = resolve(place)) host_.write(*at, keep.value);
            if (every_ && flip >= next_picture_) host_.picture(flip), next_picture_ = flip + every_;
        }
        for (;;) {
            if (flip < until_) return held_;
            if (waiting_) {
                const auto at = resolve(wait_place_);
                const bool there = at && (host_.read(*at) == wait_value_) == wait_equal_;
                if (!there && flip < wait_last_) return held_;
                host_.say(there ? "until: " + wait_place_ + " is there" : "until: " + wait_place_ + " never came");
                waiting_ = false;
            }
            if (releasing_) {  // (a press is followed by as many flips without it)
                releasing_ = false, held_ = keep_held_, until_ = flip + release_;
                continue;
            }
            if (commands_.empty()) return held_;
            const std::vector<std::string> command = std::move(commands_.front());
            commands_.pop_front();
            if (!run(command, flip)) {
                std::string line;
                for (const std::string& word : command) line += (line.empty() ? "" : " ") + word;
                host_.say("not a command: " + line);
            }
        }
    }

    // <address>[><offset>...], in hex: each > reads the pointer there and adds the offset. None where a pointer is empty or
    // leads out of the game's memory.
    std::optional<uint32_t> resolve(std::string_view place) const {
        std::optional<uint32_t> at;
        while (true) {
            const size_t end = place.find('>');
            const auto part = number(place.substr(0, end), 16);
            if (!part) return std::nullopt;
            if (!at) {
                at = part;
            } else {
                const uint32_t pointer = host_.read(*at);
                if (!pointer) return std::nullopt;
                at = pointer + *part;
            }
            if (*at % 4 || !host_.readable(*at)) return std::nullopt;
            if (end == place.npos) return at;
            place.remove_prefix(end + 1);
        }
    }

private:
    struct Keep {
        uint32_t value = 0, when_value = 0;
        std::string when;
    };
    bool is(const std::string& place, uint32_t value) const {
        const auto at = resolve(place);
        return at && host_.read(*at) == value;
    }
    static std::optional<uint32_t> number(std::string_view text, int base = 10) {
        uint32_t value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
        if (text.empty() || error != std::errc() || end != text.data() + text.size()) return std::nullopt;
        return value;
    }
    bool buttons(const std::string& names, std::vector<std::string>& out) const {
        out.clear();
        if (names == "none") return true;
        std::istringstream list(names);
        for (std::string name; std::getline(list, name, '+');) {
            bool known = false;
            for (const std::string& b : buttons_) known = known || b == name;
            if (!known) return false;
            out.push_back(name);
        }
        return !out.empty();
    }
    bool run(const std::vector<std::string>& c, uint64_t flip) {
        const std::string& what = c[0];
        const auto count = [&](size_t i, uint32_t otherwise) { return i < c.size() ? number(c[i]) : std::optional(otherwise); };
        if (what == "press") {  // <button>[+<button>...] [flips held] [flips let go after]
            const auto held = count(2, 6), after = count(3, 14);
            std::vector<std::string> names;
            if (c.size() < 2 || !buttons(c[1], names) || !held || !after) return false;
            keep_held_ = held_;
            held_.insert(held_.end(), names.begin(), names.end());
            until_ = flip + *held, release_ = *after, releasing_ = true;
        } else if (what == "hold") {  // <button>[+<button>...], or none
            std::vector<std::string> names;
            if (c.size() != 2 || !buttons(c[1], names)) return false;
            held_ = std::move(names);
        } else if (what == "wait") {
            const auto flips = count(1, 60);
            if (!flips) return false;
            until_ = flip + *flips;
        } else if (what == "until" || what == "while") {  // <place> <value in hex> [flips at most]
            const auto value = c.size() > 2 ? number(c[2], 16) : std::nullopt;
            const auto most = count(3, 36000);
            if (!value || !most) return false;
            wait_place_ = c[1], wait_value_ = *value, wait_last_ = flip + *most, wait_equal_ = what == "until", waiting_ = true;
        } else if (what == "keep") {  // <place> <value in hex> [<place> <value>]: every flip [while the second place holds that]
            const auto value = c.size() == 3 || c.size() == 5 ? number(c[2], 16) : std::nullopt;
            const auto when = c.size() == 5 ? number(c[4], 16) : std::optional<uint32_t>(0);
            if (!value || !when) return false;
            kept_[c[1]] = {*value, *when, c.size() == 5 ? c[3] : ""};
            kept_at_ = 0;  // (from this step's next look on)
        } else if (what == "write") {  // <place> <value in hex>: once
            const auto value = c.size() == 3 ? number(c[2], 16) : std::nullopt;
            if (!value) return false;
            if (const auto at = resolve(c[1])) host_.write(*at, *value);
            else host_.say("write: nothing at " + c[1]);
        } else if (what == "free") {  // keep no longer
            kept_.clear();
        } else if (what == "say") {  // [<place>...]: the flip, and what is there
            std::string text = "flip " + std::to_string(flip);
            for (size_t i = 1; i < c.size(); ++i) {
                const auto at = resolve(c[i]);
                char value[16] = "nothing";
                if (at) std::snprintf(value, sizeof value, "%08x", host_.read(*at));
                text += " " + c[i] + (at ? "=" : " is ") + value;
            }
            host_.say(text);
        } else if (what == "picture") {
            host_.picture(flip);
        } else if (what == "every") {  // <flips>: a picture that often; 0: no more
            const auto flips = count(1, 0);
            if (!flips) return false;
            every_ = *flips, next_picture_ = flip;
        } else if (what == "dump") {
            if (c.size() != 2) return false;
            host_.dump(c[1]);
        } else if (what == "speed" || what == "slow") {  // <times as often, or as seldom>
            const auto times = count(1, 0);
            return times && *times && *times < 100 && host_.speed(what == "slow" ? -static_cast<int>(*times) : static_cast<int>(*times));
        } else if (what == "set") {  // <setting>=<value>
            if (c.size() != 2 || c[1].find('=') == std::string::npos) return false;
            host_.set(c[1]);
        } else if (what == "pair") {  // [<how many>]
            const auto many = count(1, 1);
            if (!many || *many < 1 || *many > 60) return false;
            host_.pair(static_cast<unsigned>(*many));
        } else if (what == "end") {
            host_.end();
        } else {
            return false;
        }
        return true;
    }

    DriverHost host_;
    std::vector<std::string> buttons_;
    std::string rest_;
    std::deque<std::vector<std::string>> commands_;
    std::vector<std::string> held_, keep_held_;
    std::map<std::string, Keep> kept_;
    uint64_t until_ = 0, wait_last_ = 0, kept_at_ = 0, every_ = 0, next_picture_ = 0;
    uint32_t release_ = 0, wait_value_ = 0;
    std::string wait_place_;
    bool releasing_ = false, waiting_ = false, wait_equal_ = true;
};

}  // namespace rr7
