// A limit over all of the program's end. The window goes first, and then the last files are written, the pipelines among them,
// which ask the graphics driver: one that no longer answers (a usual reason to quit) kept the process for ever with nothing
// to see, holding the data folder, so that the next start said the game was still running.
#pragma once

#include <chrono>

namespace rr7 {

// From now on the program ends within `limit`, with `code`, whatever its threads wait for; a file of the player's still being
// written then is given `for_files` more. Said in the log. The first call counts: a later one changes nothing.
void end_within(std::chrono::milliseconds limit, int code, std::chrono::milliseconds for_files = std::chrono::seconds(10));

}  // namespace rr7
