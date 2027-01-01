// The computer's own time zone, for the console's (sysutil.cpp), where the player hasn't set another: pure, for
// ridgeracer7_rtc_test.
#pragma once

#include <climits>
#include <cstdint>
#include <ctime>

namespace rr7 {

// Settings::time_zone and ConsoleSettings::time_zone: as the computer's.
inline constexpr int32_t kComputerTimeZone = INT32_MIN;

struct ComputerTimeZone {
    int32_t standard = 0, summer = 0;  // minutes: from UTC, and added to them while summer time is on
};

// As it is at `when`. (From the C library, which every system has: std::chrono's zones aren't there on all.)
inline ComputerTimeZone computer_time_zone(std::time_t when = std::time(nullptr)) {
    std::tm local{}, utc{};
#if defined(_WIN32)
    if (localtime_s(&local, &when) != 0 || gmtime_s(&utc, &when) != 0) return {};
#else
    if (!localtime_r(&when, &local) || !gmtime_r(&when, &utc)) return {};
#endif
    // (The two are less than two days apart: a later year or day of the year is the next day.)
    const int days = local.tm_year != utc.tm_year ? (local.tm_year > utc.tm_year ? 1 : -1) : local.tm_yday - utc.tm_yday;
    const int32_t offset = (days * 24 + local.tm_hour - utc.tm_hour) * 60 + local.tm_min - utc.tm_min;
    const int32_t summer = local.tm_isdst > 0 ? 60 : 0;
    return {offset - summer, summer};
}

}  // namespace rr7
