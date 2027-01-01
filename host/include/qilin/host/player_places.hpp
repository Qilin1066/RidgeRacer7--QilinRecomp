// Which of the players a controller is, where a game takes two: by the order each controller first had a button pressed. Only
// the rules, without SDL (player_places_test.cpp); Display keeps one and feeds it.
//
// A place stays its controller's while it is unplugged (a battery that ends in a race): connected again, on another port too,
// it is that player's as before. A controller that waits, or is new, takes such an empty place by a press of a button.
// A steering wheel is always player one's: from its first use on it has the first place, and the controllers go one down.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace qilin::host {

// Who the second player is (the settings' second_player, in this order).
enum class SecondPlayer : uint8_t {
    none,               // every controller is player one's
    second_controller,  // the first controller to have a button pressed is player one's, the next player two's
    first_controller,   // player one has the keyboard (and the touch controls, or a steering wheel), player two the first controller
};

class PlayerPlaces {
public:
    void set(SecondPlayer who) { who_ = who; }
    // `kind`: what stays the same as it is unplugged and connected again (its type and serial number, or its name);
    // `path`: where it is connected, telling two of a kind apart.
    void connected(uint32_t id, std::string kind, std::string path, bool wheel) {
        if (std::any_of(pads_.begin(), pads_.end(), [&](const Pad& p) { return p.id == id; })) return;
        if (wheel) kind = path = "";  // (every wheel is player one's: they share a place)
        Pad pad{id, std::move(kind), std::move(path), wheel};
        const auto away = [&](bool same_path) {
            return std::find_if(joined_.begin(), joined_.end(), [&](const Pad& p) {
                return !p.id && p.wheel == wheel && p.kind == pad.kind && (!same_path || p.path == pad.path);
            });
        };
        auto place = away(true);
        if (place == joined_.end()) place = away(false);
        if (place != joined_.end()) *place = pad;
        pads_.push_back(std::move(pad));
    }
    void disconnected(uint32_t id) {
        std::erase_if(pads_, [&](const Pad& p) { return p.id == id; });
        for (Pad& p : pads_)
            if (p.twin == id) p.twin = 0;
        for (Pad& p : joined_) {
            if (p.id != id) continue;
            p.id = 0;
            for (const Pad& other : pads_)  // (another wheel keeps the wheels' place)
                if (p.wheel && other.wheel) p.id = other.id;
        }
    }
    // Controller `id` is another view of `of` (pad_rules.hpp's PadTwins), 0: of none. It is then whose that one is, has no
    // place of its own, and is no second player's.
    void twin(uint32_t id, uint32_t of) {
        const auto pad = std::find_if(pads_.begin(), pads_.end(), [&](const Pad& p) { return p.id == id; });
        if (pad == pads_.end() || pad->twin == of) return;
        pad->twin = of;
        if (!of) return;
        const auto place = [&](uint32_t which) { return std::find_if(joined_.begin(), joined_.end(), [&](const Pad& p) { return p.id == which; }); };
        const auto own = place(id), other = place(of);
        if (own == joined_.end()) return;
        if (other != joined_.end() && own < other) std::iter_swap(own, other), joined_.erase(other);  // (the better place is both's)
        else if (other != joined_.end()) joined_.erase(own);
        else *own = *std::find_if(pads_.begin(), pads_.end(), [&](const Pad& p) { return p.id == of; });
    }
    // A button of it is pressed (at each poll that finds one).
    void used(uint32_t id) {
        const auto pad = std::find_if(pads_.begin(), pads_.end(), [&](const Pad& p) { return p.id == id; });
        if (pad == pads_.end() || pad->twin) return;
        if (pad->wheel) {
            if (std::none_of(joined_.begin(), joined_.end(), [](const Pad& p) { return p.wheel; })) joined_.insert(joined_.begin(), *pad);
            return;
        }
        auto own = std::find_if(joined_.begin(), joined_.end(), [&](const Pad& p) { return p.id == id; });
        if (own != joined_.end() && plays(own)) return;
        const auto empty = std::find_if(joined_.begin(), joined_.end(), [&](const Pad& p) { return !p.id && plays_at(p); });
        if (empty == joined_.end()) {
            if (own == joined_.end()) joined_.push_back(*pad);
            return;
        }
        *empty = *pad;
        if (own != joined_.end()) joined_.erase(own);
    }
    // 1 or 2; 0: neither, while two play.
    int player(uint32_t id) const {
        if (who_ == SecondPlayer::none) return 1;
        for (const Pad& p : pads_) {
            if (p.id == id && p.wheel) return 1;
            if (p.id == id && p.twin) return player(p.twin);
        }
        for (size_t i = 0; i < joined_.size(); ++i)
            if (joined_[i].id == id) return i == second() ? 2 : i == 0 && who_ == SecondPlayer::second_controller ? 1 : 0;
        return 0;
    }
    // Whether player two has a controller, or one is there that a button's press makes theirs.
    bool second_there() const {
        if (who_ == SecondPlayer::none) return false;
        if (who_ == SecondPlayer::first_controller) return std::any_of(pads_.begin(), pads_.end(), [](const Pad& p) { return !p.wheel && !p.twin; });
        if (const size_t at = second(); at < joined_.size() && joined_[at].id) return true;
        // (Those without a place take the empty ones, the first player's first.)
        const bool first = !joined_.empty() && joined_[0].id;
        size_t waiting = 0;
        bool wheel = false;
        for (const Pad& p : pads_) {
            if (p.twin) continue;
            if (!joined_.empty() && (joined_[0].id == p.id || (p.wheel && joined_[0].wheel))) continue;
            if (!p.wheel) ++waiting;
            else wheel = true;
        }
        return waiting + (wheel ? 1 : 0) >= (first ? 1u : 2u);
    }
    // Whether player one's controller is unplugged, its place kept (they may have the keyboard).
    bool first_away() const { return who_ == SecondPlayer::second_controller && !joined_.empty() && !joined_[0].id; }
    void reset() { joined_.clear(); }

private:
    struct Pad {
        uint32_t id = 0;  // 0 (of the places'): unplugged
        std::string kind, path;
        bool wheel = false;
        uint32_t twin = 0;  // (pads_' only: the one this is another view of)
    };
    // The second player's place in joined_ (its size or beyond: nobody has it).
    size_t second() const {
        if (who_ == SecondPlayer::second_controller) return 1;
        const auto it = std::find_if(joined_.begin(), joined_.end(), [](const Pad& p) { return !p.wheel; });
        return static_cast<size_t>(it - joined_.begin());
    }
    bool plays_at(const Pad& p) const { return plays(joined_.begin() + (&p - joined_.data())); }
    bool plays(std::vector<Pad>::const_iterator it) const {
        const auto i = static_cast<size_t>(it - joined_.begin());
        return i == second() || (i == 0 && who_ != SecondPlayer::first_controller);
    }
    SecondPlayer who_ = SecondPlayer::none;
    std::vector<Pad> pads_, joined_;  // every one connected; those a button was pressed on, by their places
};

}  // namespace qilin::host
