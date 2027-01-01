#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#include "computer_time_zone.hpp"
#include "kernel.hpp"
#include "renderer.hpp"

namespace {
constexpr uint32_t date = 32, utc = 64, local = 72;
constexpr uint64_t second = 1000000, minute = 60 * second, day = 24 * 60 * minute;
constexpr uint64_t epoch = 62135596800000000, end = 315537897599999999;
std::array<uint8_t, 256> memory{};
uint32_t writing = 0;
uint64_t written_bytes = 0;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args = {}) {
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    for (const auto& import : rr7::rtc_imports()) if (name == import.name) {
        import.handler(cpu);
        return cpu.r[3];
    }
    check(false, "missing RTC import");
    return 0;
}

uint64_t get(uint32_t address, uint32_t width) {
    uint64_t value = 0;
    for (uint32_t i = 0; i < width; ++i) value = (value << 8) | memory.at(address + i);
    return value;
}

void put(uint32_t address, uint32_t width, uint64_t value) {
    for (uint32_t i = 0; i < width; ++i)
        memory.at(address + i) = static_cast<uint8_t>(value >> ((width - i - 1) * 8));
}

void put_date(std::array<uint16_t, 6> fields, uint32_t usec = 0) {
    for (uint32_t i = 0; i < fields.size(); ++i) put(date + 2 * i, 2, fields[i]);
    put(date + 12, 4, usec);
}
}

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t address) { return static_cast<uint32_t>(get(address, 4)); }
uint64_t load64(uint32_t address) { return get(address, 8); }
void store32(uint32_t address, uint32_t value) {
    check(writing <= address && uint64_t{address} + 4 <= writing + written_bytes, "RTC date must use a renderer write guard");
    put(address, 4, value);
}
void store64(uint32_t address, uint64_t value) {
    check(writing == address && written_bytes == 8, "RTC tick must use a renderer write guard");
    put(address, 8, value);
}
void renderer_guest_access(uint32_t address, uint64_t bytes) {
    check(address + bytes <= memory.size() && !written_bytes, "sync source reads before acquiring the renderer write guard");
}
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) {
    check(!written_bytes, "RTC write guards must not overlap");
    writing = address;
    written_bytes = bytes;
}
RendererGuestWrite::~RendererGuestWrite() { written_bytes = 0; }
int32_t console_time_zone_minutes() { return -225; }
int32_t console_summer_time_minutes() { return 60; }
}

// The computer's time zone, in winter and summer, at the turn of a day and of a year.
void computer_zone() {
    const auto in = [](const char* zone) {
#if defined(_WIN32)
        _putenv_s("TZ", zone);
        _tzset();
#else
        setenv("TZ", zone, 1);
        tzset();
#endif
    };
    const auto is = [](std::time_t when, int32_t standard, int32_t summer) {
        const auto z = rr7::computer_time_zone(when);
        return z.standard == standard && z.summer == summer;
    };
    constexpr std::time_t january = 1768476600, july = 1784115000, new_year = 1767223800;  // (2026-01-15 11:30, 07-15 11:30, 2025-12-31 23:30)
    in("CET-1CEST");
    check(is(january, 60, 0) && is(july, 60, 60) && is(new_year, 60, 0), "central Europe, with its summer time and over the year's end");
    in("PST8PDT");
    check(is(january, -480, 0) && is(july, -480, 60), "the west of America");
    in("IST-5:30");
    check(is(january, 330, 0) && is(july, 330, 0) && is(new_year, 330, 0), "India's half hour");
    in("UTC0");
    check(is(january, 0, 0), "UTC");
}

int main() {
    computer_zone();
    constexpr auto encode = "cellRtcGetTick", decode = "cellRtcSetTick", check_date = "cellRtcCheckValid";
    const auto equal = [](uint32_t at, uint64_t expected) { return get(at, 8) == expected; };
    put_date({1970, 1, 1, 0, 0, 0});
    check(call(encode, {date, utc}) == 0 && equal(utc, epoch), "Unix epoch tick");
    put_date({9999, 12, 31, 23, 59, 59}, 999999);
    check(call(encode, {date, utc}) == 0 && equal(utc, end), "last supported calendar tick");
    check(call(decode, {date, utc}) == 0 && get(date, 2) == 9999 && get(date + 4, 2) == 31 &&
          get(date + 12, 4) == 999999, "decode end of calendar");
    put(utc, 8, end + 1);
    check(call(decode, {date, utc}) == 0x80010603 && get(date, 2) == 9999, "bad tick preserves output");
    check(call(decode, {UINT32_MAX, utc}) == 0x80010602 && call(encode, {date, UINT32_MAX}) == 0x80010602 &&
          call("cellRtcGetCurrentTick", {0}) == 0x80010602, "bad result spans report invalid pointer");
    put_date({1900, 2, 29, 0, 0, 0});
    check(call(check_date, {date}) == 0x80010623 && call(encode, {date, utc}) == 0x80010603, "non-leap century");
    put_date({2000, 2, 29, 12, 30, 45}, 123456);
    check(call(check_date, {date}) == 0 && call(encode, {date, utc}) == 0, "leap-century date");
    const uint64_t leap = get(utc, 8);
    check(call("cellRtcTickAddYears", {local, utc, 1}) == 0 && call(decode, {date, local}) == 0 &&
          get(date, 2) == 2001 && get(date + 2, 2) == 2 && get(date + 4, 2) == 28 && get(date + 12, 4) == 123456,
          "calendar year adjustment clamps Feb 29");
    put_date({2000, 1, 31, 1, 2, 3});
    check(call(encode, {date, utc}) == 0 && call("cellRtcTickAddMonths", {local, utc, 1}) == 0 &&
          call(decode, {date, local}) == 0 && get(date + 2, 2) == 2 && get(date + 4, 2) == 29, "calendar month clamps end of month");
    put(utc, 8, 0);
    check(call("cellRtcTickAddMonths", {local, utc, 0xffffffff}) == 0x80010603, "calendar month rejects year zero");
    put_date({2024, 2, 29, 24, 0, 0});
    check(call(check_date, {date}) == 0x80010624, "invalid hours");
    put_date({2024, 2, 29, 0, 0, 0}, 1000000);
    check(call(check_date, {date}) == 0x80010627, "invalid microseconds");
    check(call("cellRtcIsLeapYear", {2000}) == 1 && call("cellRtcIsLeapYear", {2100}) == 0 &&
          call("cellRtcIsLeapYear", {0}) == 0x80010604, "Gregorian leap rule");
    check(call("cellRtcGetDaysInMonth", {2024, 2}) == 29 && call("cellRtcGetDaysInMonth", {2023, 2}) == 28 &&
          call("cellRtcGetDaysInMonth", {2024, 13}) == 0x80010604, "month lengths and invalid index");
    check(call("cellRtcGetDayOfWeek", {1, 1, 1}) == 1 && call("cellRtcGetDayOfWeek", {1970, 1, 1}) == 4 &&
          call("cellRtcGetDayOfWeek", {2024, 2, 30}) == 0x80010604, "weekday index and invalid date");
    put(utc, 8, leap);
    check(call("cellRtcConvertUtcToLocalTime", {utc, local}) == 0 && equal(local, leap - 165 * minute) &&
          call("cellRtcConvertLocalTimeToUtc", {local, local}) == 0 && equal(local, leap), "offset and daylight-time round trip in place");
    check(call("cellRtcTickAddMinutes", {local, utc, INT64_MAX}) == 0 && equal(local, leap + uint64_t{INT64_MAX} * minute),
          "large tick addition wraps in unsigned arithmetic");
    check(call("cellRtcTickAddMicroseconds", {local, utc, 1}) == 0 && equal(local, leap + 1) &&
          call("cellRtcTickAddTicks", {local, local, UINT64_MAX}) == 0 && equal(local, leap), "tick and microsecond operations");
    check(call("cellRtcTickAddSeconds", {local, utc, 1}) == 0 && equal(local, leap + second) &&
          call("cellRtcTickAddHours", {local, utc, 0xffffffff}) == 0 && equal(local, leap - 60 * minute),
          "seconds and signed 32-bit hours");
    check(call("cellRtcTickAddDays", {local, utc, 1}) == 0 && equal(local, leap + day) &&
          call("cellRtcTickAddWeeks", {local, utc, 1}) == 0 && equal(local, leap + 7 * day), "day and week scaling");
    check(call("cellRtcCompareTick", {utc, local}) == UINT64_MAX && call("cellRtcCompareTick", {local, utc}) == 1 &&
          call("cellRtcCompareTick", {local, local}) == 0, "compare ticks");
    check(call("cellRtcGetCurrentClock", {date, 0}) == 0 && call(encode, {date, utc}) == 0 &&
          call("cellRtcGetCurrentClock", {date, 120}) == 0 && call(encode, {date, local}) == 0 &&
          get(local, 8) - get(utc, 8) >= 120 * minute && get(local, 8) - get(utc, 8) < 120 * minute + second,
          "explicit clock timezone");
}
