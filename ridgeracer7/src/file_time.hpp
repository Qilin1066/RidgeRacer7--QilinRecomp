// When a file was last written, by the calendar's clock.
//
// The file clock begins at another moment in each C++ library, and clock_cast isn't in every one. Going by a
// file's age instead ("now" on both clocks, each read and rounded on its own) gives the same file another second
// from one look to the next. The two beginnings are whole minutes apart in every library, so their distance is
// taken once, to the minute: a file then has the same time at every look.
// Runtime code: no std::format.
#pragma once

#include <chrono>
#include <filesystem>

namespace qilin {

inline std::chrono::microseconds unix_time(std::filesystem::file_time_type time) {
    using namespace std::chrono;
    using FileClock = std::filesystem::file_time_type::clock;
    static const minutes between =
        round<minutes>(system_clock::now().time_since_epoch() - duration_cast<system_clock::duration>(FileClock::now().time_since_epoch()));
    return floor<microseconds>(time.time_since_epoch()) + between;
}

}  // namespace qilin
