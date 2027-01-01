// The launcher's own crash: its window went without a word, and nothing told
// anybody why. A report of a few KB (what stopped it, and where as module and
// offset) is kept in the data folder, and the next start says so once.
#pragma once

#include <filesystem>
#include <string_view>

namespace qilin::launcher {

inline constexpr const char* kOwnCrashReport = "launcher-crash.txt";

// From now on a crash, an exception nobody caught and an abort leave their
// report in `folder`, `about` (the build, the system) at its start.
void keep_own_crashes(const std::filesystem::path& folder, std::string_view about);
// The window is closing: a graphics driver that falls as it is put away takes nothing with it.
void own_crashes_over();
// Whether a run before this one left a report not told of yet: it is kOwnCrashReport from now on, over an earlier one.
bool take_own_crash(const std::filesystem::path& folder);
// That report while it isn't told of yet, left where it is; or "".
std::filesystem::path own_crash_waiting(const std::filesystem::path& folder);
// The same for a launcher without a window: each such report once, noted beside it. Who only uses RecompLauncher never opens the
// window that takes it, and read of it at every setup.
std::filesystem::path own_crash_to_say(const std::filesystem::path& folder);

}  // namespace qilin::launcher
