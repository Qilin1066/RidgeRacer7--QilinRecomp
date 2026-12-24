// A way to start the launcher without finding its folder: a desktop shortcut
// on Windows ("<Title>.lnk", shortcut_win.cpp), an entry in the applications
// menu on Linux (~/.local/share/applications, shortcut_posix.cpp). On macOS
// the app itself is that (in Applications, the Dock): none is offered.
#pragma once

#include <expected>
#include <filesystem>
#include <string>

#include "kit.hpp"

namespace qilin::launcher {

// The button's words, or nullptr where there's nothing to offer.
const char* shortcut_label();
// Where the shortcut goes (empty if the system names no place for it).
std::filesystem::path desktop_shortcut(const Kit& kit);
// Whether there is one that starts this folder's launcher.
bool has_desktop_shortcut(const Kit& kit);
// Makes (or remakes) it.
std::expected<void, std::string> make_desktop_shortcut(const Kit& kit);
// Removes the one that starts this folder's launcher (another folder's stays).
void remove_desktop_shortcut(const Kit& kit);
// One made before the download's folder was moved or renamed, whose launcher
// is no longer there, is made again for this one; so is this folder's own
// (Linux) when a newer launcher writes more into it.
void repair_desktop_shortcut(const Kit& kit);
#if defined(__linux__)
// The name a desktop knows this game's windows by (Wayland's app_id, X11's
// class): its menu entry's, so they get its icon and group with it. The game
// gives its own window the same one.
std::string window_name(const Kit& kit);
#endif

}  // namespace qilin::launcher
