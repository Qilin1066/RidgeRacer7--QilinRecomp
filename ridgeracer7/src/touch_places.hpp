// Where the player moved the controls drawn on the screen, as one line of the settings file holds it: Name=across,down;
// for each control moved, both from 0 to 1 of the part of the screen that is free. (From Double Dash's.)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>

namespace rr7 {

// What can be moved: the four faces go together. The stick can't: it is wherever the thumb lands.
inline constexpr const char* kTouchParts[] = {"Faces", "Nitrous", "Nitrous2", "Brake", "Gas", "Start", "Select", "GearDown", "GearUp", "Pad"};
inline constexpr unsigned kTouchPartCount = unsigned(std::size(kTouchParts));

namespace places_detail {
// "0.1234": digits and a point, whatever the system's locale; from 0 to 1.
inline bool part(std::string_view text, float& out) {
    unsigned whole = 0, below = 0, unit = 1;
    size_t i = 0;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9' && i < 2; ++i) whole = whole * 10 + unsigned(text[i] - '0');
    if (i == 0) return false;
    if (i < text.size()) {
        if (text[i++] != '.' || i == text.size() || text.size() - i > 6) return false;
        for (; i < text.size(); ++i, unit *= 10) {
            if (text[i] < '0' || text[i] > '9') return false;
            below = below * 10 + unsigned(text[i] - '0');
        }
    }
    out = float(whole) + float(below) / float(unit);
    return out <= 1.0f;
}
inline std::string_view next(std::string_view& places) {
    const size_t end = std::min(places.find(';'), places.size());
    const std::string_view item = places.substr(0, end);
    places.remove_prefix(std::min(end + 1, places.size()));
    return item;
}
}  // namespace places_detail

inline bool touch_place_of(std::string_view places, std::string_view name, float& x, float& y) {
    while (!places.empty()) {
        const std::string_view item = places_detail::next(places);
        const size_t equals = item.find('='), comma = item.find(',');
        if (equals == item.npos || comma == item.npos || comma < equals || item.substr(0, equals) != name) continue;
        return places_detail::part(item.substr(equals + 1, comma - equals - 1), x) && places_detail::part(item.substr(comma + 1), y);
    }
    return false;
}

// `places` with one control at a point, from 0 to 1 each way.
inline std::string touch_places_with(std::string_view places, std::string_view name, float x, float y) {
    std::string out;
    while (!places.empty()) {
        const std::string_view item = places_detail::next(places);
        if (!item.empty() && item.substr(0, item.find('=')) != name) out.append(item).append(";");
    }
    const auto whole = [](float v) { return unsigned(std::lround(std::clamp(v, 0.0f, 1.0f) * 10000.0f)); };
    const unsigned a = whole(x), b = whole(y);
    char text[48];
    std::snprintf(text, sizeof text, "=%u.%04u,%u.%04u;", a / 10000, a % 10000, b / 10000, b % 10000);
    return out.append(name).append(text);
}

// Whether the text is places of these controls and nothing else.
inline bool good_touch_places(std::string_view places) {
    while (!places.empty()) {
        const std::string_view item = places_detail::next(places);
        if (item.empty()) continue;
        bool known = false;
        float x = 0, y = 0;
        for (const char* name : kTouchParts) known = known || touch_place_of(item, name, x, y);
        if (!known) return false;
    }
    return true;
}

}  // namespace rr7
