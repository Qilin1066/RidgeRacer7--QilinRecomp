// What computer the game runs on, for the log and a report: nothing that names the player.
#pragma once

#include <cstdint>
#include <string>

namespace rr7 {

std::string system_name();     // "Windows 10.0.26100", "Fedora Linux 41 (Linux 6.11.4)"
std::string processor_name();  // as the processor calls itself
uint64_t program_memory();      // what this program has of the computer's memory, in bytes (0: the system doesn't say)

}  // namespace rr7
