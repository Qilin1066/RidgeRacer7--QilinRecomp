// cellRtc: the calendar and the clock.
//
// A tick is a count of microseconds from the start of the year 1 (in the
// calendar we use now, run backwards). The time is the host's; the time
// zone and summer time are the console's settings.
#include <algorithm>
#include <array>
#include <chrono>
#include <optional>

#include "kernel.hpp"
#include "renderer.hpp"

namespace rr7 {

namespace {

constexpr uint64_t kInvalidPointer = 0x80010602u, kInvalidValue = 0x80010603u, kInvalidArg = 0x80010604u;
constexpr uint64_t kInvalidYear = 0x80010621u, kInvalidMonth = 0x80010622u, kInvalidDay = 0x80010623u, kInvalidHour = 0x80010624u,
                   kInvalidMinute = 0x80010625u, kInvalidSecond = 0x80010626u, kInvalidMicrosecond = 0x80010627u;
constexpr int64_t kMicro = 1000000, kDay = 86400 * kMicro;
constexpr int64_t kDaysToUnix = 719162;  // from 0001-01-01 to 1970-01-01
constexpr std::array<int32_t, 12> kMonthDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
constexpr std::array<int32_t, 12> kBeforeMonth{0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};

struct Date {
    int32_t year, month, day, hour, minute, second;
    uint32_t microsecond;
};

constexpr bool leap_year(int32_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }
int32_t month_days(int32_t year, int32_t month) {
    return kMonthDays[static_cast<size_t>(month - 1)] + (month == 2 && leap_year(year));
}

int64_t calendar_days(int32_t year, int32_t month, int32_t day) {
    const int64_t prior = int64_t{year} - 1;
    return prior * 365 + prior / 4 - prior / 100 + prior / 400 +
           kBeforeMonth[static_cast<size_t>(month - 1)] + (month > 2 && leap_year(year)) + day - 1;
}
uint64_t make_tick(const Date& date) {
    return static_cast<uint64_t>(calendar_days(date.year, date.month, date.day) * kDay +
                                 (date.hour * 3600 + date.minute * 60 + date.second) * kMicro + date.microsecond);
}

bool rtc_span(uint32_t address, uint32_t size) {
    return address != 0 && uint64_t{address} + size <= (uint64_t{1} << 32);
}

Date load_date(uint32_t address) {
    renderer_guest_access(address, 16);
    const auto* const p = guest_memory() + address;
    const auto part = [&](int index) { return (int32_t{p[index]} << 8) | p[index + 1]; };
    return {part(0), part(2), part(4), part(6), part(8), part(10), load32(address + 12)};
}

uint64_t load_tick(uint32_t address) {
    renderer_guest_access(address, 8);
    return load64(address);
}

void store_tick(uint32_t address, uint64_t ticks) {
    const RendererGuestWrite write(address, 8);
    store64(address, ticks);
}

uint64_t validate(const Date& date) {
    if (date.year < 1 || date.year > 9999) return kInvalidYear;
    if (date.month < 1 || date.month > 12) return kInvalidMonth;
    if (date.day < 1 || date.day > month_days(date.year, date.month)) return kInvalidDay;
    if (date.hour >= 24) return kInvalidHour;
    if (date.minute >= 60) return kInvalidMinute;
    if (date.second >= 60) return kInvalidSecond;
    if (date.microsecond >= kMicro) return kInvalidMicrosecond;
    return kOk;
}

int64_t now_tick() {
    const auto since = std::chrono::system_clock::now().time_since_epoch();
    return kDaysToUnix * kDay + std::chrono::duration_cast<std::chrono::microseconds>(since).count();
}
// The console's offset from UTC, in ticks.
int64_t local_offset() { return (int64_t{console_time_zone_minutes()} + console_summer_time_minutes()) * 60 * kMicro; }

// A tick as a date and time: CellRtcDateTime is year, month, day, hour, minute, second (16 bits each) and microsecond (32).
std::optional<Date> from_tick(uint64_t tick) {
    if (tick >= static_cast<uint64_t>(calendar_days(10000, 1, 1) * kDay)) return std::nullopt;
    const int64_t days = static_cast<int64_t>(tick / kDay), rest = static_cast<int64_t>(tick % kDay);
    // Days from 0001-01-01 to a date, by 400-year cycles (146,097 days), with the year starting in March.
    const int64_t z = days + 306;  // days from 0000-03-01
    const int64_t era = z / 146097, day_of_era = z % 146097;
    const int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const int64_t m = (5 * day_of_year + 2) / 153;  // March is 0
    const int64_t day = day_of_year - (153 * m + 2) / 5 + 1, month = m < 10 ? m + 3 : m - 9;
    const int64_t year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);
    return Date{static_cast<int32_t>(year), static_cast<int32_t>(month), static_cast<int32_t>(day),
                static_cast<int32_t>(rest / (3600 * kMicro)), static_cast<int32_t>(rest / (60 * kMicro) % 60),
                static_cast<int32_t>(rest / kMicro % 60), static_cast<uint32_t>(rest % kMicro)};
}

uint64_t store_date(uint32_t out, uint64_t tick) {
    const auto date = from_tick(tick);
    if (!date) return kInvalidValue;
    const RendererGuestWrite write(out, 16);
    auto* const p = guest_memory() + out;
    const auto put16 = [&](int at, int32_t v) {
        p[at] = static_cast<uint8_t>(v >> 8);
        p[at + 1] = static_cast<uint8_t>(v);
    };
    put16(0, date->year);
    put16(2, date->month);
    put16(4, date->day);
    put16(6, date->hour);
    put16(8, date->minute);
    put16(10, date->second);
    store32(out + 12, date->microsecond);
    return kOk;
}

// cellRtcGetCurrentTick(CellRtcTick* tick): now, in UTC.
void cellRtcGetCurrentTick(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    if (!rtc_span(out, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    store_tick(out, static_cast<uint64_t>(now_tick()));
    c.r[3] = kOk;
}

void current_clock(Cpu& c, int64_t offset) {
    const auto out = static_cast<uint32_t>(c.r[3]);
    c.r[3] = rtc_span(out, 16) ? store_date(out, static_cast<uint64_t>(now_tick() + offset)) : kInvalidPointer;
}

void cellRtcGetCurrentClock(Cpu& c) {
    current_clock(c, int64_t{static_cast<int32_t>(c.r[4])} * 60 * kMicro);
}

// cellRtcGetCurrentClockLocalTime(CellRtcDateTime* time): now, by the console's time zone.
void cellRtcGetCurrentClockLocalTime(Cpu& c) { current_clock(c, local_offset()); }

// cellRtcSetTick(CellRtcDateTime* time, const CellRtcTick* tick): the tick as a date and time.
void cellRtcSetTick(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), tick = static_cast<uint32_t>(c.r[4]);
    if (!rtc_span(out, 16) || !rtc_span(tick, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    c.r[3] = store_date(out, load_tick(tick));
}

void cellRtcGetTick(Cpu& c) {
    const auto input = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    if (!rtc_span(input, 16) || !rtc_span(out, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    const auto date = load_date(input);
    if (validate(date) != kOk) {
        c.r[3] = kInvalidValue;
        return;
    }
    store_tick(out, make_tick(date));
    c.r[3] = kOk;
}

void move_tick(Cpu& c, uint32_t out, uint32_t tick, uint64_t delta) {
    if (!rtc_span(out, 8) || !rtc_span(tick, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    store_tick(out, load_tick(tick) + delta);
    c.r[3] = kOk;
}

template <uint64_t Units, bool Word = false>
void add_ticks(Cpu& c) {
    const uint64_t count = Word ? static_cast<uint64_t>(static_cast<int32_t>(c.r[5])) : c.r[5];
    // Tick addition uses unsigned 64-bit wraparound, including negative deltas.
    move_tick(c, static_cast<uint32_t>(c.r[3]), static_cast<uint32_t>(c.r[4]), count * Units);
}

template <int32_t Months>
void add_calendar(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), tick = static_cast<uint32_t>(c.r[4]);
    if (!rtc_span(out, 8) || !rtc_span(tick, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    auto date = from_tick(load_tick(tick));
    if (!date) {
        c.r[3] = kInvalidValue;
        return;
    }
    const int64_t relative = (date->year - 1) * 12 + date->month - 1 + int64_t{static_cast<int32_t>(c.r[5])} * Months;
    if (relative < 0 || relative >= 9999 * 12) {
        c.r[3] = kInvalidValue;
        return;
    }
    date->year = static_cast<int32_t>(relative / 12) + 1;
    date->month = static_cast<int32_t>(relative % 12) + 1;
    date->day = std::min(date->day, month_days(date->year, date->month));
    store_tick(out, make_tick(*date));
    c.r[3] = kOk;
}

// cellRtcConvertUtcToLocalTime(const CellRtcTick* utc, CellRtcTick* local)
void cellRtcConvertUtcToLocalTime(Cpu& c) {
    move_tick(c, static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[3]), static_cast<uint64_t>(local_offset()));
}
void cellRtcConvertLocalTimeToUtc(Cpu& c) {
    move_tick(c, static_cast<uint32_t>(c.r[4]), static_cast<uint32_t>(c.r[3]), static_cast<uint64_t>(-local_offset()));
}

void cellRtcIsLeapYear(Cpu& c) {
    const auto year = static_cast<int32_t>(c.r[3]);
    c.r[3] = year < 1 ? kInvalidArg : leap_year(year);
}

void cellRtcGetDaysInMonth(Cpu& c) {
    const auto year = static_cast<int32_t>(c.r[3]), month = static_cast<int32_t>(c.r[4]);
    c.r[3] = year < 1 || month < 1 || month > 12 ? kInvalidArg : static_cast<uint64_t>(month_days(year, month));
}

void cellRtcGetDayOfWeek(Cpu& c) {
    const auto year = static_cast<int32_t>(c.r[3]), month = static_cast<int32_t>(c.r[4]), day = static_cast<int32_t>(c.r[5]);
    if (year < 1 || month < 1 || month > 12 || day < 1 || day > month_days(year, month)) {
        c.r[3] = kInvalidArg;
        return;
    }
    c.r[3] = static_cast<uint64_t>((calendar_days(year, month, day) + 1) % 7);
}

void cellRtcCheckValid(Cpu& c) {
    const auto input = static_cast<uint32_t>(c.r[3]);
    c.r[3] = rtc_span(input, 16) ? validate(load_date(input)) : kInvalidPointer;
}

void cellRtcCompareTick(Cpu& c) {
    const auto left = static_cast<uint32_t>(c.r[3]), right = static_cast<uint32_t>(c.r[4]);
    if (!rtc_span(left, 8) || !rtc_span(right, 8)) {
        c.r[3] = kInvalidPointer;
        return;
    }
    const uint64_t first = load_tick(left), second = load_tick(right);
    c.r[3] = first < second ? UINT64_MAX : first > second ? 1 : 0;
}

constexpr NativeImport kImports[] = {
    {"cellRtc", "cellRtcGetCurrentTick", cellRtcGetCurrentTick},
    {"cellRtc", "cellRtcGetCurrentClock", cellRtcGetCurrentClock},
    {"cellRtc", "cellRtcGetCurrentClockLocalTime", cellRtcGetCurrentClockLocalTime},
    {"cellRtc", "cellRtcGetTick", cellRtcGetTick},
    {"cellRtc", "cellRtcSetTick", cellRtcSetTick},
    {"cellRtc", "cellRtcTickAddTicks", add_ticks<1>},
    {"cellRtc", "cellRtcTickAddMicroseconds", add_ticks<1>},
    {"cellRtc", "cellRtcTickAddSeconds", add_ticks<kMicro>},
    {"cellRtc", "cellRtcTickAddMinutes", add_ticks<60 * kMicro>},
    {"cellRtc", "cellRtcTickAddHours", add_ticks<3600 * kMicro, true>},
    {"cellRtc", "cellRtcTickAddDays", add_ticks<kDay, true>},
    {"cellRtc", "cellRtcTickAddWeeks", add_ticks<7 * kDay, true>},
    {"cellRtc", "cellRtcTickAddMonths", add_calendar<1>},
    {"cellRtc", "cellRtcTickAddYears", add_calendar<12>},
    {"cellRtc", "cellRtcConvertUtcToLocalTime", cellRtcConvertUtcToLocalTime},
    {"cellRtc", "cellRtcConvertLocalTimeToUtc", cellRtcConvertLocalTimeToUtc},
    {"cellRtc", "cellRtcIsLeapYear", cellRtcIsLeapYear},
    {"cellRtc", "cellRtcGetDaysInMonth", cellRtcGetDaysInMonth},
    {"cellRtc", "cellRtcGetDayOfWeek", cellRtcGetDayOfWeek},
    {"cellRtc", "cellRtcCheckValid", cellRtcCheckValid},
    {"cellRtc", "cellRtcCompareTick", cellRtcCompareTick},
};

}  // namespace

std::span<const NativeImport> rtc_imports() { return kImports; }

}  // namespace rr7
