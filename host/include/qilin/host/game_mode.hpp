// Steam's game mode (gamescope): the window is over the whole screen whatever the settings say, and what they say is
// left as it is, for the desktop.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#if defined(__linux__) && !defined(__ANDROID__)
#include <cstdlib>
#include <string_view>
#endif

namespace qilin::host {

inline bool steam_game_mode() {
#if defined(__linux__) && !defined(__ANDROID__)
    const char* const desktop = std::getenv("XDG_CURRENT_DESKTOP");
    const char* const gamescope = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
    return (desktop && std::string_view(desktop) == "gamescope") || (gamescope && *gamescope);
#else
    return false;
#endif
}

}  // namespace qilin::host
