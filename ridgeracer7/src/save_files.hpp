// A save's files changed whole or not at all (savedata.cpp): what the game writes, deletes and reads back while the save
// data utility runs is gathered here, and only when it says it is done does any of it reach the disk. Then the save as it
// stood is kept first (the save history: <history>/1 the newest of five copies), and each file is written through a
// unique temporary, flushed, synced and renamed over the old one (qilin::host::cache_file::write), PARAM.SFO last. Before,
// each file was emptied and written in place: a crash or a power cut part way left a save the game couldn't read, and
// nothing to go back to.
#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rr7 {

class SaveChanges {
public:
    static constexpr int kHistory = 5;  // copies of a save kept, the newest first

    explicit SaveChanges(std::filesystem::path folder) : folder_(std::move(folder)) {}

    // The file as it stands with the changes so far, or nothing if it isn't there (or can't be read).
    std::optional<std::string> read(const std::string& file) const;
    std::optional<std::string> read(const std::string& file, uint32_t offset, uint32_t size) const;
    // Whether `file` was written or deleted since: it is read from here, not from the disk.
    bool has(const std::string& file) const { return changed_.contains(file); }
    // `size` bytes at `offset`, the file emptied first if `empty_first` (a gap past its end filled with zeros, as a
    // seek and write leave it). False if the file is there but can't be read.
    bool write(const std::string& file, uint64_t offset, const uint8_t* data, size_t size, bool empty_first);
    void remove(const std::string& file) { changed_[file].reset(); }
    // The save's description (PARAM.SFO), written after its files.
    void describe(std::string bytes) { description_ = std::move(bytes); }
    bool empty() const { return changed_.empty() && !description_; }

    // Keeps the folder as it stands (if it holds anything) in `history`/1, the older copies moved down one and the
    // oldest dropped, then writes the changes. False, with the folder as it was, if the copy can't be kept; false
    // also if a file can't be written. Changes already published are rolled back, with the history kept for recovery.
    // `why`, if given, is set to what failed and the system's reason (for the log).
    // Another program holding one of the older copies doesn't keep a save from being written: the new copy waits beside
    // them under a name of its own, and is put in order at a later save or start. `in_order`: it must be `history`/1 (what
    // an older copy put back goes by, should it be cut short), or the save isn't touched.
    // The save as it was is kept in `history`/day too if it is an earlier day's, and in `history`/week if an earlier week's.
    bool commit(const std::filesystem::path& history, std::string* why = nullptr, bool in_order = false) const;

    // A temporary left by a write that never finished (cache_file's ".qilin.tmp.cache.<process>.<serial>", or the
    // "<name>.tmp.<process>.<serial>" of earlier versions), or the mark of a deleted save's copy: not part of the save.
    static bool temporary(const std::filesystem::path& name);

private:
    std::filesystem::path folder_;
    std::map<std::string, std::optional<std::string>> changed_;  // (nothing: deleted)
    std::optional<std::string> description_;
};

// The whole file, or nothing if it isn't there or can't be read.
std::optional<std::string> read_whole_file(const std::filesystem::path& path);
// The folder's regular files (temporaries left out) copied into `history`/1, the older copies moved down one (the
// copy is made whole beside them first). False if it can't be made or put in place, with `why` (if given) saying what
// and the system's reason; the folder itself is only read.
// `may_wait`: true also if the copy is whole and the older ones can't be moved now (commit).
bool keep_save_history(const std::filesystem::path& folder, const std::filesystem::path& history, int copies, std::string* why = nullptr, bool may_wait = false);
// Puts the copies in `history` in order: those waiting beside them, or left there as the program ended in the middle of a
// save, go before the others, the last made first (by their files' times among themselves, never against the others': the clock may
// have been put back; but what an earlier version left goes by its time), the gaps are filled, and what is over `copies` or only half made goes. Only renames until every copy has its place; false if another program holds one (tried again the next time).
bool settle_save_history(const std::filesystem::path& history, int copies);
// The copies in `history` that wait to be put among the others, the newest first: all of them are newer than `history`/1.
std::vector<std::filesystem::path> waiting_copies(const std::filesystem::path& history);

// A copy the game has just taken in the place of the damaged save in `folder`: that one's files are kept in `damaged`/1 (the
// three last such) before any is written over, then each of the copy's takes its place whole, PARAM.SFO last. Cut short, it
// leaves a save that is still damaged, to be found so at the next start. False with `why` if it can't be.
bool replace_damaged_save(const std::filesystem::path& folder, const std::filesystem::path& copy, const std::filesystem::path& damaged, std::string* why = nullptr);

// Whether two folders hold the same files, byte for byte (temporaries left out); false if one can't be read.
bool same_files(const std::filesystem::path& a, const std::filesystem::path& b);
// When a copy was made: its newest file's time.
std::filesystem::file_time_type copy_time(const std::filesystem::path& copy);

// ---- A save deleted by the player (the game's Delete Data) ----
// The save `name` of `saves`, kept as its history's newest copy first, then gone as one: its folder is renamed aside before a file
// of it is deleted, so that none is left that looks like a damaged save. A copy of it asked back for the next start is asked no
// more. Only the player brings it back (Save recovery): no copy made until now takes the place of a later save found damaged
// (copy_deleted). False with `why` if it can't be, the save then as it was.
bool delete_save(const std::filesystem::path& saves, const std::filesystem::path& histories, const std::string& name, std::string* why = nullptr);
// Whether `copy` (<name>/1 to 5, damaged/1 to 3) is of a save the player deleted; in 1 to 5, the older ones are then too.
bool copy_deleted(const std::filesystem::path& copy);
// What a save or a copy of one says of itself, and its name: "Play Data, User, 120.5km/74.9mi (BLJS10001GAME)"; the name alone
// if its description can't be read, or isn't in Latin letters (the menu's).
std::string save_words(const std::filesystem::path& folder, const std::string& name);
std::string description_words(const std::string& param_sfo, const std::string& name);  // (its bytes)
// "2026-12-22 18:04:05", or "at an unknown time".
std::string time_words(std::filesystem::file_time_type time);
std::string clock_words(int64_t seconds);  // (since 1970)

// ---- An older copy of a save put back (the settings menu's Save recovery) ----
// `histories`: the data folder's save-history, which has a folder for each save (<name>/1 to 5, day, week, damaged/1 to 3, and
// found: one of another program's, offer_found_save).
struct SaveCopy {
    std::string save;   // the save's folder's name
    int number = 0;     // 1 the newest, 0 one that waits to be it; past 5 the others, in the list's order
    std::string label;  // save_words, then "replaced 2026-12-22 18:04:05" (or "deleted", "the last of an earlier day, saved"...)
    std::filesystem::path folder;
    bool damaged = false;  // set aside as damaged (or another disc's): the game may not take it
    std::filesystem::file_time_type time = std::filesystem::file_time_type::min();  // copy_time, as it was listed
};
std::vector<SaveCopy> save_copies(const std::filesystem::path& histories);
// Asks for `copy` at the next start, before the game: it is copied aside now (<name>/restore), since the copies move
// down one at each save the game makes until then. That may also be while the list is on the screen (a save tried again): the copy
// is the one that was listed, wherever it is by now. False with `why` if it can't be.
bool ask_save_restore(const std::filesystem::path& histories, const SaveCopy& copy, std::string* why = nullptr);
// The same for a save that isn't one of the copies (save_zip.hpp): its files, which the caller has checked.
bool ask_save_files(const std::filesystem::path& histories, const std::string& save, const std::map<std::string, std::string>& files, std::string* why = nullptr);
std::vector<std::string> save_restores_asked(const std::filesystem::path& histories);  // the saves' names
bool cancel_save_restore(const std::filesystem::path& histories, const std::string& save);
// At the start, before the game runs: each copy asked for takes its save's place in `saves` (dev_hdd0's savedata
// folder), the save as it was kept as the newest copy first. What was done, or why not, a line each.
// What a save cut short left among the copies is put in order first.
std::vector<std::string> apply_save_restores(const std::filesystem::path& saves, const std::filesystem::path& histories);

// Another program's save of this game (`home`: RPCS3's dev_hdd0/home, only ever read), for a player who has none here: the newest
// one that is as this game writes it (`file` beginning with `first`, which one still encrypted doesn't) is copied to
// <name>/found in `histories`, where Save recovery offers it. Nothing where the save is there, or was (it has copies), or one was
// offered before or is asked for. True if one was copied.
bool offer_found_save(const std::filesystem::path& saves, const std::filesystem::path& histories, const std::filesystem::path& home,
                      const std::string& name, const std::string& file, uint8_t first);

}  // namespace rr7
