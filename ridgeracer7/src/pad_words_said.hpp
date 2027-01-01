// What is said over the picture of the controllers (qilin/host/pad_rules.hpp's PadNews), and whether the game is paused for
// it. main.cpp hands it to the menu, which says it in the player's language.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "qilin/host/pad_rules.hpp"

namespace rr7 {

struct PadWords {
    std::string text;     // empty: nothing to say
    bool pauses = false;  // the menu opens with it
};

// `pause`: the setting that pauses as a controller goes. `split`: two play, whose own notices say whose controller went.
// `others`: another controller or the keyboard is being played with, and nothing waits for this one.
inline PadWords pad_words(const qilin::host::PadNews& news, bool pause, bool split, bool others = false) {
    using Kind = qilin::host::PadNews::Kind;
    // A spare one that falls asleep in a drawer is nobody's business: it opened the menu in the middle of a race.
    constexpr uint64_t kInUseMs = 3 * 60 * 1000;
    const std::string name = news.name.empty() ? "Your controller" : news.name;
    switch (news.kind) {
        case Kind::lost:
            if (news.idle_ms >= kInUseMs) return {};
            if (pause) return {name + " was disconnected: the game is paused. Connect it again, then close this menu.", true};
            if (split) return {};
            return {name + (others ? " was disconnected." : " was disconnected. Connect it again to go on."), false};
        case Kind::back: return {};
        case Kind::battery: return {name + "'s battery is nearly empty.", false};
        case Kind::refused: return {name + " is connected, but this account may not read it: the steam-devices package has the rules that allow it.", false};
        case Kind::unknown:
            return {name + " is connected, but its buttons aren't known here: a gamecontrollerdb.txt with a line for it, in the game's data folder, makes it work.", false};
    }
    return {};
}

// The controllers that went, each told of only once it has been away for a second: Steam Input takes its own away and makes it
// anew (another layout chosen, a Deck's dock), and nobody pulled anything out. Back later, what was said of it is over.
// With the setting that pauses, the game pauses at once, and stays so until the menu is closed.
class PadsAway {
public:
    static constexpr uint64_t kSoonMs = 1000;
    // `who`: what comes back is known by. `text`: what to say, where pad_words doesn't know it.
    void lost(const std::string& who, uint64_t now_ms, qilin::host::PadNews news = {}, const std::string& text = "") {
        std::erase_if(away_, [&](const Away& a) { return a.said && now_ms - a.since > 60'000; });
        away_.push_back({who, now_ms, std::move(news), text, false});
    }
    // The notice that is over; "": none.
    std::string back(const std::string& who) {
        for (const bool said : {false, true})  // (of two of the same name the one nobody heard of yet)
            for (size_t i = 0; i < away_.size(); ++i)
                if (away_[i].who == who && away_[i].said == said) {
                    const std::string over = said ? away_[i].text : "";
                    away_.erase(away_.begin() + static_cast<std::ptrdiff_t>(i));
                    return over;
                }
        return {};
    }
    // What is to be said now, each once.
    std::vector<PadWords> due(uint64_t now_ms, bool pause, bool split, bool others) {
        std::vector<PadWords> out;
        for (Away& a : away_) {
            if (a.said) continue;
            PadWords words = a.text.empty() ? pad_words(a.news, pause, split, others) : PadWords{a.text, false};
            if (!words.pauses && now_ms - a.since < kSoonMs) continue;  // (a pause doesn't wait: a car without a driver for a second is a lost race)
            a.said = true;
            // (The paused one stays until the menu is closed: it says to do so.)
            a.text = words.pauses ? "" : words.text;
            if (!words.text.empty()) out.push_back(std::move(words));
        }
        return out;
    }

private:
    struct Away {
        std::string who;
        uint64_t since;
        qilin::host::PadNews news;
        std::string text;  // what was, or is to be, said
        bool said;
    };
    std::vector<Away> away_;
};

// Two of the same kind numbered, (1) and (2): they read the same, with nothing to tell them apart.
inline std::vector<std::string> numbered(const std::vector<std::string>& names) {
    std::vector<std::string> out = names;
    for (size_t i = 0; i < names.size(); ++i) {
        size_t same = 0, place = 0;
        for (size_t j = 0; j < names.size(); ++j)
            if (names[j] == names[i] && (++same, j <= i)) place = same;
        if (same > 1) out[i] += " (" + std::to_string(place) + ")";
    }
    return out;
}

// Whose controller is whose, as two begin to play: each player's own name for it, for "Player one: {0}. Player two: {1}."
// (numbered() first). `players`: 1, 2 or 0 (nobody's yet), a place for each name. Empty second: nothing to say.
struct TwoSeats {
    std::string first, second;
};
inline TwoSeats two_seats(const std::vector<std::string>& names, const std::vector<int>& players, bool wheel, bool touch) {
    TwoSeats seats{wheel ? "the steering wheel" : touch ? "the touch controls" : "the keyboard", ""};
    for (size_t i = names.size(); i-- > 0;) {
        if (players[i] == 1) seats.first = names[i];
        if (players[i] == 2) seats.second = names[i];
    }
    return seats;
}

}  // namespace rr7
