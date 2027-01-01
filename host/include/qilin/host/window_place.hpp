// Where the window opens, and where it was before it was maximised or taken to full screen. Arithmetic alone (display.cpp
// asks the window system), tested.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace qilin::host {

struct WindowArea {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const WindowArea&) const = default;
};

inline constexpr int kTitleBar = 40;  // room for a title bar above the window's own area, and a little more

// A window's size held to what a display can use, its shape kept. One the program chose: nine tenths of it (1280 by 720 on
// a 1366 by 768 laptop was larger than the screen). One the player gave it: all of it but the title bar's height.
inline void fit_window(const WindowArea& usable, bool players, int& width, int& height) {
    if (usable.w <= 0 || usable.h <= 0 || width <= 0 || height <= 0) return;
    const double most_w = players ? usable.w : usable.w * 0.9;
    const double most_h = players ? std::max(usable.h - kTitleBar, usable.h / 2) : usable.h * 0.9;
    const double scale = std::min({1.0, most_w / width, most_h / height});
    if (scale >= 1.0) return;
    width = std::max(320, static_cast<int>(width * scale));
    height = std::max(180, static_cast<int>(height * scale));
}

// The display on which a window of that width with its corner there can still be taken by its title bar: a good part of the
// bar on it, whether or not the corner is (a few pixels off the edge, or over two displays). The one with most of it.
inline std::optional<size_t> display_of_window(std::span<const WindowArea> usable, int x, int y, int width) {
    std::optional<size_t> found;
    int64_t most = std::min<int64_t>(120, width) - 1;
    for (size_t i = 0; i < usable.size(); ++i) {
        const WindowArea& d = usable[i];
        if (y < d.y || int64_t{y} > int64_t{d.y} + d.h - kTitleBar) continue;
        const int64_t across = std::min<int64_t>(int64_t{x} + width, int64_t{d.x} + d.w) - std::max<int64_t>(x, d.x);
        if (across > most) most = across, found = i;
    }
    return found;
}

// How many of a window's units make one of what the display shows at 100%, by SDL's name for the window system. Windows and
// X11 count a window in pixels, whatever the display's scale; the others in points, which have it in them already.
inline double window_units(std::string_view video_driver, double content_scale) {
    if ((video_driver != "windows" && video_driver != "x11") || !std::isfinite(content_scale)) return 1.0;
    return std::clamp(content_scale, 1.0, 8.0);
}

// How a window opens: on which display, at its remembered corner or centred, and how large.
struct WindowOpening {
    size_t display = 0;
    bool at_corner = false;
    int width = 0, height = 0;
};
// `wanted`: the display the settings name, or the main one, of `usable`'s; `named`: they name it, and the window stays on
// it. `players`: the size is the one the player left, and stays. The program's own is meant at 100%: it is taken by the
// `scales` of the displays (window_units; 1280 by 720 pixels at 200% were a ninth of a 4K screen, its menu twice as large).
inline WindowOpening open_window(std::span<const WindowArea> usable, std::span<const double> scales, size_t wanted, bool named, std::optional<std::pair<int, int>> corner, int width,
                                 int height, bool players) {
    WindowOpening o{wanted, false, width, height};
    if (corner)
        if (const auto at = display_of_window(usable, corner->first, corner->second, width); at && (!named || *at == wanted)) o.display = *at, o.at_corner = true;
    if (!players && o.display < scales.size())
        o.width = static_cast<int>(std::lround(width * scales[o.display])), o.height = static_cast<int>(std::lround(height * scales[o.display]));
    if (o.display < usable.size()) fit_window(usable[o.display], players, o.width, o.height);
    return o;
}

// A window maximised on another display than the one its place is on: to open there, in the middle. Without a size known
// (maximised since its first start) there is no middle to tell: its place stays as it is.
inline void centre_on_other(const WindowArea& now, int& x, int& y, int width, int height) {
    if (now.w <= 0 || now.h <= 0 || width <= 0 || height <= 0 || display_of_window(std::span(&now, 1), x, y, width)) return;
    x = now.x + std::max(0, (now.w - width) / 2), y = now.y + std::max(kTitleBar, (now.h - height) / 2);
}

// The window's own place and size, remembered while it is an ordinary window: maximised, minimised or in full screen the
// window system tells only what it is then. Looked at now and then; a place counts once it has been the same for a while
// (on the way to being maximised a window has the new size before it says what it is).
class WindowNormal {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr auto kSettled = std::chrono::milliseconds(400);
    void look(Time now, bool ordinary, const WindowArea& area) {
        if (!ordinary) return seen_.reset();
        if (!seen_ || *seen_ != area) seen_ = area, since_ = now;
        else if (now - since_ >= kSettled) kept_ = area;
    }
    const std::optional<WindowArea>& kept() const { return kept_; }

private:
    std::optional<WindowArea> seen_, kept_;
    Time since_{};
};

// Full screen on a display that goes away (a television switched off, a dock unplugged) goes on on another; when that
// display is back, so is the game, unless the player has meanwhile left full screen or chosen another display.
class ScreenReturn {
public:
    using Time = std::chrono::steady_clock::time_point;
    // Full screen is on this display now, by the player's choice or as the window system moved it.
    void on(uint32_t id, const std::string& name, Time now, bool chosen) {
        if (chosen) away_.clear(), before_ = {};
        else if (id != here_.id) before_ = here_, moved_ = now;
        here_ = {id, name};
    }
    void left() { away_.clear(), before_ = {}, here_ = {}; }
    // (The window may have been moved off it before its going is told.)
    void gone(uint32_t id, Time now) {
        if (here_.id == id && id) away_ = here_.name;
        else if (before_.id == id && id && now - moved_ < std::chrono::seconds(10)) away_ = before_.name;
    }
    // A display came: whether it is the one.
    bool back(const std::string& name) { return !away_.empty() && name == away_; }

private:
    struct Screen {
        uint32_t id = 0;
        std::string name;
    };
    Screen here_, before_;
    Time moved_{};
    std::string away_;
};

}  // namespace qilin::host
