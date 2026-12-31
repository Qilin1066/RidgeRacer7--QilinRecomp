// Whether the player's data (a disc image, an extracted disc's folder, a ROM
// set) is what this download builds from. The launcher checks only that it
// is the right kind of thing (a file with one of game.txt's extensions, or a
// folder, or either with input = either); what it is, the project's recompiler says: game.txt's `identify`
// command (by default `qilin identify <path> --json`), whose contract is in
// ADOPTING.md. It prints one JSON object
//
//   {"ok": true|false, "title": "...", "id": "...", "version": "...", "message": "..."}
//
// and exits 0 when it is the supported build, 3 when it can be read but
// isn't (the message names what it is and what's needed), 2 when it can't
// be read at all.
#pragma once

#include <atomic>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

struct InputCheck {
    bool ok = false;
    std::string message;  // plain words for the player, either way
    std::string title, id, version;  // what the recompiler says it is (may be empty)
    int code = -1;                   // identify's exit code (0, 3 or 2), -1 when it didn't answer
    bool setup_at_fault = false;     // the check itself couldn't be made: nothing is known against the input
};

// What a file browser leaves in a folder it opened (Finder's .DS_Store and ._ files, Explorer's
// desktop.ini and Thumbs.db): not the disc's, so not part of what an unpacked disc is.
bool browser_clutter(const std::filesystem::path& file);
// Whether `path` has one of game.txt's extensions (any, if it names none).
bool input_name_ok(const Kit& kit, const std::filesystem::path& path);

// game.txt's input_inside: the game folder that `chosen` is inside of, when it is one of the
// paths it names or a folder on the way to one (with input_inside = sys/main.dol: the disc's
// sys folder, or its sys/main.dol, for the folder holding sys), and that folder holds it.
// Nothing when `chosen` is the folder itself, isn't one of them, or the key is unset.
std::optional<std::filesystem::path> input_folder_for(const Kit& kit, const std::filesystem::path& chosen);

// Runs game.txt's `identify` on `input` (in work/, its answer kept in
// work/logs/identify.json). A disc image of a kit with dolphin_images is
// given to identify too (it may read the image's header: refused_image).
// `cancel`: the player's Stop ends identify (not ok, kPreparationStopped).
InputCheck check_input(const Kit& kit, const std::filesystem::path& input, const std::atomic<bool>* cancel = nullptr);

// Which of a download's games `input` is (several games, or one): each
// game's identify in turn, `preferred` first (the game whose "Choose" the
// player used; -1 for a disc dropped onto the window), until one says it is
// its build. `game` is that one's index in `kits` and `check` its answer; or
// -1, and `check` says why not: the preferred game's answer, a download of
// one game's own answer as it was, or for a dropped disc what it is and
// which of the download's games it would have to be (the one of the same
// name, if one is: "Wii Sports (Europe)" for "Wii Sports (USA)").
struct Routed {
    int game = -1;
    InputCheck check;
};
Routed identify_input(const std::vector<Kit>& kits, const std::filesystem::path& input, int preferred = -1,
                      const std::atomic<bool>* cancel = nullptr);
// A disc image (dolphin_images) before Dolphin unpacks it, which takes
// minutes and needs Dolphin: identify reads its header where it can (disc ID,
// region, revision, format), and an image that every game of `kits` says is
// readable but not its own (exit 3) is refused at once with what it is.
// Nothing when any game takes it, or when its header can't be read (a
// compressed image, or a recompiler that reads only folders): then it is
// unpacked and the folder identified as before. With identify_images, any file:
// what identify can't read as a disc image (exit 2) is refused with its words too.
std::optional<InputCheck> refused_image(const std::vector<Kit>& kits, const std::filesystem::path& image, int preferred = -1,
                                        const std::atomic<bool>* cancel = nullptr);

// The message for a dropped disc that none of `kits` builds from, given
// what one game's identify said it is (title, id, version); `kind` what
// sort of copy it is ("a .wbfs image"), if known.
std::string not_any_of(const std::vector<Kit>& kits, const InputCheck& what, std::string_view kind = {});

// game.txt's library_scan: the discs in a folder (and its subfolders), found
// by the recompiler in one run, `{qilin} library <folder> --json`, which
// prints {"message": "...", "discs": [{"game": "<game>", "path": "<absolute
// path>"}, ...]} and exits 0 (else its message says why). `game` is the
// game whose data the disc is (a game of the download, or another the
// recompiler knows, which the launcher ignores).
struct LibraryDisc {
    std::string game;
    std::filesystem::path path;
};
std::expected<std::vector<LibraryDisc>, std::string> scan_library(const Kit& kit, const std::filesystem::path& folder);

}  // namespace qilin::launcher
