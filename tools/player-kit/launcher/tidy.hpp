// Keeping the download's folder as the release made it.
//
// Unpacking a new version over an old one leaves the old one's files behind
// (the .bat and play.ps1 of the downloads before the launcher, Ninja, files a
// newer kit no longer has). At every start the launcher removes them:
//   - in kit\ and LICENSES\, every file kit\files.txt (written by package.sh:
//     each file the release holds, one per line) doesn't name, but a disc the
//     player keeps there;
//   - at the top, what older downloads kept there: Play <Title>.bat, the game
//     and its logs (now in work\);
//   - in work\, Ninja's files and the old remembered disc, which moves to the
//     data folder if none is remembered there yet.
// Nothing else is touched: no file outside these, none through a link.
#pragma once

#include <chrono>
#include <filesystem>
#include <string_view>
#include <string>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

struct Tidied {
    std::vector<std::filesystem::path> removed;  // what went
    std::vector<std::string> problems;           // what couldn't (in use, say): tried again next start
};

Tidied tidy_folder(const Kit& kit);
// A scratch folder an earlier launcher left (killed, or the power gone, before it removed it):
// removed with everything in it if nothing in it was written for `idle` (so another launcher's,
// still at work, is left alone) and nothing in it is a link or a junction (never followed out of
// it). True if it went.
bool remove_stale_folder(const std::filesystem::path& folder, std::chrono::seconds idle);
// Every entry of `parent` whose name starts with `prefix` that remove_stale_folder takes (folders) or,
// for files, that is a regular file not written for `idle`: how many went.
size_t sweep_stale(const std::filesystem::path& parent, std::string_view prefix, std::chrono::seconds idle, bool files);
// A download with several games: its folder once, then each game's leftovers.
Tidied tidy_folder(const std::vector<Kit>& kits);

// "" or why kit\ can't be replaced by a new version's: a disc the player keeps in it.
std::string disc_in_kit(const Kit& kit);

}  // namespace qilin::launcher
