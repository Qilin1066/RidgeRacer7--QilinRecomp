// What the save data utility (savedata.cpp) shows the player and waits for, and what it does on its own afterwards: for the
// menu, which draws it, and the window's thread. (The screen for deleting saves is in machine.hpp.)
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace rr7 {

// The screen for picking a save from a list, as a console shows one (the game's replays: which to watch, which to write
// over): whether the game waits at one, and what is on it, `shown` changed only when that did. The cursor starts where the
// game puts it. Answered with the name of one of `saves`, or "" to go back. With `saving`, a save that isn't `fresh` is
// written over (its copy goes to the save history first).
struct PickableSave {
    std::string name, label;  // "Replay, ... (BLJS10001REPLAY00), saved 2026-12-22 18:04:05", or "A new save"
    bool fresh = false;       // not there yet
};
struct PickScreen {
    uint64_t id = 0;
    bool saving = false;
    std::vector<PickableSave> saves;
    size_t cursor = 0;
};
// Whether somebody draws it. Until then (and in runs without a player) the one at the cursor is taken at once; false takes it
// for a game that waits. But a save that is there is never written over unasked: undrawn, that is as if the player went back.
void pick_screen_drawn(bool can);
inline std::atomic<bool> pick_writes_over_unasked{false};  // (for a test whose list has nobody to ask)
bool pick_screen(PickScreen& shown);
void answer_pick_screen(uint64_t id, const std::string& name);

// Something for the player to know, shown over the picture once (take_save_note gives it with the saves' own).
void add_player_note(const std::string& note);

// A save the disk didn't take (held by another program, no room, the drive away) is kept and tried again until it is written
// or the game has saved again: by a thread of its own, and once more by this as the program ends. True if none is left.
bool write_refused_saves();
inline std::atomic<unsigned> refused_save_wait_ms{3000};  // between two tries (shorter in the tests)

// Files the game wrote and closed since the start, each put on the disk itself before its close returned (fs.cpp).
inline std::atomic<uint64_t> fs_files_synced{0};
// Files opened a second time to be read ahead of the game.
inline std::atomic<uint64_t> fs_read_ahead_files{0};

// The calls that wait for the disc's drive to come back (fs.cpp): the player has been told, and it is no freeze.
inline std::atomic<unsigned> fs_waits_for_disc{0};

// The free room the game is told of, in KB. A drive that won't say (some network and FUSE mounts: an error, or a size of
// nothing) is none that is full: a gigabyte, and a write that then fails says so.
inline uintmax_t room_to_tell_kb(const std::filesystem::space_info& space, const std::error_code& error) {
    const auto unknown = static_cast<uintmax_t>(-1);
    if (error || space.available == unknown || space.capacity == 0 || space.capacity == unknown) return uintmax_t{1} << 20;
    return space.available / 1024;
}

}  // namespace rr7
