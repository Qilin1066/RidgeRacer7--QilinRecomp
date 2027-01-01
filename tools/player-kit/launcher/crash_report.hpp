// "Save crash report" (game.txt's crash_report = 1): when the game stops
// with an error, the player may save a .tar.gz in work/crash-reports to send
// with a problem report; "Save a report" makes the same at any other time (a
// build that failed, a wrong picture). It holds report.txt (the game, its
// build, the kit's version, the system, the graphics cards, the game
// program's SHA-256 and how it stopped), a MiB of run.log, run-errors.log and
// build.log (their start and their end), those kept of the last failed run
// and build, the launcher's own few, and the newest capture
// in game.txt's crash_captures folder (relative to the game's data folder),
// if it names one: a <YYYYMMDD-HHMMSS>.tar, or such a folder's trace.txt and
// images where the game stopped before packing it. A capture can show the
// game's frames and the logs can name local paths: the player chooses what
// to share.
#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "kit.hpp"

namespace qilin::launcher {

// Where the game keeps its captures (game.txt's crash_captures in its data
// folder), or nothing if game.txt names none.
std::filesystem::path crash_captures_folder(const Kit& kit);

// Saves the report and returns its path. `exit_code`: how the game just
// stopped, or nothing where it didn't. `about`: more lines for report.txt
// (the graphics cards, which the launcher's program asks Vulkan for).
std::expected<std::filesystem::path, std::string> save_crash_report(const Kit& kit, std::optional<unsigned long> exit_code,
                                                                    std::string_view about = {});

}  // namespace qilin::launcher
