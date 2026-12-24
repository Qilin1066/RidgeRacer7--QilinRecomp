// Where the big files go: the unpacked discs (discs/) and the compiled files
// kept for quick rebuilds (build-cache/, build-cache-ios/), gigabytes that are
// the data folder's unless the player chose a folder for them (a full C:).
// What is chosen is remembered per game, in the data folder's
// launcher-files-folder.txt; the files are then in
// <chosen>/QilinRecomp files/<game> (a download of several games: its shared
// discs/ beside the games' folders), as they were in the data folder.
//
// Saves and settings never move: a game started without the launcher finds
// them where it always did, and no game needs to know of this.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

// How far a move is, for a bar.
struct FilesProgress {
    std::atomic<std::uint64_t> done{0};
    std::atomic<std::uint64_t> total{0};
};

// The folder the big files are in now, for messages: the player's, or the data folder.
std::filesystem::path files_folder(const Kit& kit);

// "" or a sentence when the player's folder can't be used now: its drive
// isn't connected, or it can't be written to. (Asked before an unpacking and
// a build, which would otherwise make the folder anew on whatever drive is
// there, or fill the one the player left.)
std::string files_folder_note(const Kit& kit);

// What a move would copy, in bytes.
std::uintmax_t files_folder_size(const std::vector<Kit>& kits);

// Moves the big files of a download's games to `chosen` (empty: back to the
// data folder) and remembers it. Everything is copied first and read back;
// only when all of it is there do the games use the copy, and only then do
// the old ones go. Stopped or failed, everything is as it was. `kits` are the
// new place's afterwards. The answer says what happened; an unexpected one,
// why nothing changed.
std::expected<std::string, std::string> choose_files_folder(std::vector<Kit>& kits, const std::filesystem::path& chosen,
                                                           FilesProgress* progress = nullptr, const std::atomic<bool>* cancel = nullptr);

// What a move that was stopped says.
inline constexpr std::string_view kFilesMoveStopped = "Stopped: everything is where it was.";

}  // namespace qilin::launcher
