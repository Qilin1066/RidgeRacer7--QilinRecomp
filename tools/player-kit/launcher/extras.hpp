// What a player looks after a download with, beside building and playing:
// the window's own settings, what takes room on the disk and freeing it, a
// copy of the saves, taking the game off the computer, and what is wrong
// with a download that lost files. Nothing here needs the window (main.cpp
// draws it), so launcher_build_test's kind of test can call it.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

// launcher-settings.txt in the data folder (one for a download's games).
struct LauncherSettings {
    int text_percent = 0;        // the window's text, 80 to 250; 0: as the system's own setting says
    bool high_contrast = false;  // (the system's high contrast mode switches it on too)
    bool start_game = false;     // one game: start it when the launcher opens, after a few seconds to say no
    bool look_for_updates = false;  // ask GitHub for a newer version when the launcher opens
    bool read_aloud = false;        // the window's words spoken by the system's voice (read_aloud.hpp)
    std::string skip_update;        // the version "Not now" was said to: not offered at the start again
    std::map<std::string, std::string, std::less<>> run_options;  // by game: its own options, as on a command line
    std::string language;        // the window's, "de"; empty: the system's (launcher_text.hpp)
};
LauncherSettings load_settings(const Kit& kit);
std::expected<void, std::string> save_settings(const Kit& kit, const LauncherSettings& settings);

// The files this release holds (kit/files.txt) that aren't there: an
// antivirus took them, or the download was only partly unpacked. Empty if all
// are, or without a list.
// Whether the game was built here and its program is gone: an antivirus took it.
bool game_taken(const Kit& kit);
std::vector<std::string> missing_files(const Kit& kit);
// " 2 of this download's files are missing (a, b): ..." for a failure's
// message, else "".
std::string missing_files_note(const Kit& kit);

// "" or a sentence when the download is where a build goes badly: a folder
// that can't be written to, one a cloud service keeps in step (it would
// upload the gigabyte or more a build writes), or another computer's.
std::string folder_note(const Kit& kit);
#if defined(__APPLE__)
// "" or a sentence when macOS runs the app from a copy of its own or from the
// disk image, neither of which can be written beside.
std::string app_place_note(const Kit& kit);
#endif
// "" or a sentence when there isn't room for a build (what an earlier one
// left there is counted): said before a disc is chosen, or read for minutes.
std::string room_note(const Kit& kit);
// "" or a sentence when Windows will most likely refuse the game once it is built (Smart App Control).
std::string refusal_note();

// How long the last build that compiled (nearly) everything took here, in seconds.
std::optional<std::int64_t> last_build_time(const Kit& kit);

// Whether the game's disc or folder isn't there any more (its drive taken out). Not for any other trouble in
// looking: the game says itself what it can't read.
bool disc_gone(const std::filesystem::path& disc);

// What the download and its games take on the disk.
struct Storage {
    std::uintmax_t cache = 0;         // the compiled files kept for quick rebuilds
    std::uintmax_t unused_discs = 0;  // unpacked disc images no game is set up from
    std::uintmax_t builds = 0;        // the built games, with their C++ and logs
    std::uintmax_t reports = 0;       // saved problem reports (crash_report.hpp), each with a capture
    std::uintmax_t used_discs = 0;    // unpacked disc images the games play from
    std::uintmax_t download = 0;      // the download itself (what kit/files.txt names)
    std::uintmax_t update_leftovers = 0;  // folders of updates that didn't finish (update_leftovers, update.hpp)
};
Storage measure_storage(const std::vector<Kit>& kits);
// An unpacked disc's folder and the notes beside it, out of its place in one
// rename; `problem`: the first thing that couldn't go.
void remove_unpacked_disc(const std::filesystem::path& disc, std::string& problem);
// Whether `path` is `folder` or in it, whatever names lead there.
bool same_or_inside(const std::filesystem::path& path, const std::filesystem::path& folder);
// Each says what couldn't be removed ("" if all went).
std::string clear_cache(const std::vector<Kit>& kits);
std::string remove_unused_discs(const std::vector<Kit>& kits);
std::string remove_reports(const std::vector<Kit>& kits);

// Takes one game's build off the computer: work/ (its folder there), the object
// cache, the remembered disc, unpacked discs nothing uses any more, and the
// shortcut that starts it. Its saves and settings stay. What couldn't be
// removed, or "". Nothing at all goes when the player's own disc is in one of
// those folders: the answer says to move it first.
std::string remove_build(const Kit& kit, const std::vector<Kit>& kits);
// Where a folder remove_build takes really is, when it is itself a link (moved to
// another drive that way): only the link goes, and what is there stays. Else "".
std::filesystem::path build_behind_link(const Kit& kit);

// The game's data folder (saves and settings; not the build, its cache,
// unpacked discs, captures or logs) as `<title> saves <YYYY-MM-DD>.tar.gz` in `into`.
std::expected<std::filesystem::path, std::string> back_up_saves(const Kit& kit, const std::filesystem::path& into);

// Where such a copy goes: "<title> saves <YYYY-MM-DD><extension>" in `into`,
// the first name not taken (" (2)" ...). Empty when there are a hundred.
std::filesystem::path saves_copy_path(const Kit& kit, const std::filesystem::path& into, std::string_view extension);

// saves_commands: what the built game answers to one of its own (--list-saves,
// --export-saves <file.zip>, --import-saves <file>, --restore-saves <number>),
// run without its window: its words, or why not.
std::expected<std::string, std::string> run_saves_command(const Kit& kit, std::vector<std::string> args);

// ios_extra on the game's `input`: the folder it names, or "" (no ios_extra, it found none, or it failed).
std::filesystem::path ios_extra(const Kit& kit, const std::filesystem::path& input);

// content_check on the game's `input`: its sentence, or "" (nothing to unlock, no content_check, or it failed).
std::string content_note(const Kit& kit, const std::filesystem::path& input);
// content_unlock on it, to its end (closing the window ends it too): `progress` is given its newest line as it works
// (from another thread than the caller's, if the caller's is; at most a few times a second). `done`: it ended with 0.
struct ContentUnlock {
    bool done = false;
    std::string message;  // its last line, or how it ended
};
ContentUnlock unlock_content(const Kit& kit, const std::filesystem::path& input, const std::function<void(const std::string&)>& progress);

// Remembers the disc a game is set up from (launcher-disc.txt), and where it
// is from the download's folder: with both moved together, or on a drive that
// got another letter, find_remembered_disc() still finds it.
std::expected<void, std::string> remember_disc(const Kit& kit, const std::filesystem::path& disc);
// The remembered disc: where it was, else at its place beside the download if
// there is something there, else where it was all the same (and gone).
std::optional<std::filesystem::path> find_remembered_disc(const Kit& kit);

// The player's own discs kept in `folder`, one the launcher removes files from (the download's kit
// folder looks like a place for them): images by their name, extracted discs by what game.txt's
// input_inside says is in one, and any disc a game is set up from. `own`: files and folders that are
// the launcher's, not looked at. Nothing when it can't be read which disc a game uses, or not the whole folder.
std::optional<std::vector<std::filesystem::path>> discs_kept_in(const std::vector<Kit>& kits, const std::filesystem::path& folder,
                                                                const std::function<bool(const std::filesystem::path&)>& own);
// Whether `file` is one of such a disc's: the image, a file beside it (its other parts, a sheet's tracks), or in the extracted folder.
bool part_of_disc(const std::filesystem::path& file, const std::filesystem::path& disc);

// The logs of a game that stopped with an error, kept as run-failed.log and
// run-errors-failed.log: playing again starts the others afresh.
void keep_failed_run(const Kit& kit);
// The same for a build that failed: build-failed.log.
void keep_failed_build(const Kit& kit);

}  // namespace qilin::launcher
