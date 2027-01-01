// What computer the game runs on, for the log and a report: nothing that names the player.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rr7 {

std::string system_name();     // "Windows 10.0.26100", "Fedora Linux 41 (Linux 6.11.4)"
std::string processor_name();  // as the processor calls itself
// The kinds of cores of a processor that has more than one, which a count of its threads hides: how many threads each has, the
// fastest first (", 16 fast and 8 slower"); empty where they are all alike or the system doesn't say.
struct CoreKind {
    uint32_t speed;  // (any measure: more is faster)
    unsigned threads;
};
std::string kinds_text(std::vector<CoreKind> kinds);  // (threads of the same speed, in any order, are counted together)
std::string processor_kinds();
std::string power_mode();       // Windows' power mode where it isn't the balanced one (", Windows set to best power efficiency"); else empty
uint64_t program_memory();      // what this program has of the computer's memory, in bytes (0: the system doesn't say)

}  // namespace rr7
