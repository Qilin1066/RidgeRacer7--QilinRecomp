// A graphics driver that stopped under the game twice in a short while (the graphics device lost), remembered with the card
// and the driver's version, so that the next start draws the careful way from the first picture on instead of losing the
// device in the same race again. Another card, or another version of the driver, starts as usual. Not for good: two stops can
// come of what is over (the driver updated under the game, the computer woken), so half an hour of play without one makes the
// next start a step less careful, and the settings have a button that forgets it at once.
#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace rr7 {

inline constexpr const char* kGraphicsCareFile = "graphics-care.txt";

struct GraphicsCare {
    uint32_t vendor = 0, device = 0, driver = 0;
    unsigned level = 0;  // host::Gpu::care
    bool operator==(const GraphicsCare&) const = default;
};

// How carefully to draw after `losses` in the last two minutes, having drawn at `now`: a step more each time.
constexpr unsigned next_care(unsigned now, size_t losses) {
    const unsigned asked = losses >= 2 ? 2u : losses ? 1u : 0u;
    return now > asked ? now : asked;
}

// Losses within two minutes that end the game: the third may be the first with all of the care above, so it gets one more go.
inline constexpr size_t kLossesTooMany = 4;

// The render resolution the game goes on with after the graphics memory ran out at `now` times its own: half, so that two such
// losses come to the smallest and the fourth ends the game.
constexpr uint32_t scale_after_shortage(uint32_t now) { return now > 1 ? now / 2 : 1; }

// The game's pictures shown in one run without a loss, 60 a second and none while it is paused, that make the next start a step
// less careful; and that step: nothing once it is as usual.
inline constexpr uint64_t kCalmFlips = 30 * 60 * 60;
constexpr std::optional<GraphicsCare> less_careful(GraphicsCare c) {
    if (c.level < 2) return std::nullopt;
    --c.level;
    return c;
}

inline std::string to_text(const GraphicsCare& c) {
    return "# The graphics driver stopped under Ridge Racer 7: it draws carefully with this card and this version of its driver.\n"
           "# Delete this file to draw as usual again.\n" +
           std::to_string(c.vendor) + " " + std::to_string(c.device) + " " + std::to_string(c.driver) + " " + std::to_string(c.level) + "\n";
}

inline std::optional<GraphicsCare> care_from_text(std::string_view text) {
    while (text.starts_with('#')) {
        const size_t end = text.find('\n');
        if (end == text.npos) return std::nullopt;
        text.remove_prefix(end + 1);
    }
    GraphicsCare c;
    uint32_t level = 0;
    for (uint32_t* const to : {&c.vendor, &c.device, &c.driver, &level}) {
        while (text.starts_with(' ')) text.remove_prefix(1);
        const auto [end, wrong] = std::from_chars(text.data(), text.data() + text.size(), *to);
        if (wrong != std::errc{}) return std::nullopt;
        text.remove_prefix(static_cast<size_t>(end - text.data()));
    }
    if (level < 1 || level > 2) return std::nullopt;
    c.level = level;
    return c;
}

}  // namespace rr7
