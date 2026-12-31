// A disturber of the game's timing, for tests: what may take another time on another computer does so here on purpose.
//
// The game was made on one machine. Where its own threads only come out right because a disc is slow or a processor quick,
// it goes wrong on a player's computer and not on ours (issues 49 and 54 were that). So, in a timed run (RR7_SECONDS):
//   RR7_DISTURB=<seed>[@<seconds>][:<place>,...]
//                                     delays, at the places named (all of them if none is), what follows. Which of a place's
//                                     events is delayed, and for how long, is the seed's: the same in every run with it.
//                                     With @, only from so many seconds on: a menu is reached first, and then disturbed.
//   RR7_DISK_SPEED=<MB a second>      the disc's reads take the time a drive of that speed needs, with 10 ms for each that
//                                     doesn't follow the last one (a console's drive reads some 9 MB a second).
// Only the time changes, never an order the system promises: a delay stands where the host may leave a thread waiting, or
// a device be slow, and holds none of the runtime's locks that others need to go on.
//
// Off, each place costs one look at a flag that never changes. Header only: the scheduler is built into small tests too.
// Runtime code: no std::format.
#pragma once

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "qilin/rt/report.hpp"

namespace rr7::disturb {

enum class Place : uint8_t {
    read,    // a file's read is done
    open,    // a file is opened
    start,   // an SPU task begins
    end,     // and ends, before anybody is told
    wake,    // a thread of the game's goes on after a wait for an object
    call,    // a thread of the game's returns from a call into the system, keeping its core
    blank,   // the vertical blank's handler is called
    rsx,     // the RSX reports how far it has got
    sound,   // the sound system takes its next block
};
inline constexpr size_t kPlaces = 9;
inline constexpr std::array<const char*, kPlaces> kNames{"read", "open", "start", "end", "wake", "call", "blank", "rsx", "sound"};
// One in so many of a place's events is delayed: by how often they come.
inline constexpr std::array<uint32_t, kPlaces> kOneIn{4, 2, 32, 32, 32, 4096, 2, 32, 64};

template <class T>
bool number(std::string_view text, T& value) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}

struct Plan {
    uint64_t seed = 0;
    uint32_t from = 0;    // seconds after the start
    uint32_t places = 0;  // a bit each

    // "<seed>[@<seconds>][:<place>,...]", or nothing if it isn't that.
    static std::optional<Plan> parse(std::string_view text) {
        Plan plan;
        const size_t colon = text.find(':');
        const std::string_view numbers = text.substr(0, colon);
        const size_t sign = numbers.find('@');
        if (!number(numbers.substr(0, sign), plan.seed)) return std::nullopt;
        if (sign != std::string_view::npos && !number(numbers.substr(sign + 1), plan.from)) return std::nullopt;
        if (colon == std::string_view::npos) {
            plan.places = (1u << kPlaces) - 1;
            return plan;
        }
        for (std::string_view rest = text.substr(colon + 1);;) {
            const size_t comma = rest.find(',');
            size_t place = 0;
            while (place < kPlaces && rest.substr(0, comma) != kNames[place]) ++place;
            if (place == kPlaces) return std::nullopt;
            plan.places |= 1u << place;
            if (comma == std::string_view::npos) return plan;
            rest.remove_prefix(comma + 1);
        }
    }
    // How long the place's nth event is delayed: mostly not at all, then under 0.3 ms, under 3, under 20, and rarely 20 to
    // 120, as a busy computer's scheduler and disks do it.
    constexpr std::chrono::microseconds delay(Place place, uint64_t n) const {
        const auto p = static_cast<size_t>(place);
        if (!(places >> p & 1)) return std::chrono::microseconds(0);
        uint64_t h = mix(mix(seed + 0x9E3779B97F4A7C15ull * (p + 1)) + n);
        if (h % kOneIn[p]) return std::chrono::microseconds(0);
        h = mix(h);
        const uint64_t kind = h % 100, part = (h >> 32) % 1000;
        if (kind < 50) return std::chrono::microseconds(part * 300 / 1000);
        if (kind < 80) return std::chrono::microseconds(300 + part * 2700 / 1000);
        if (kind < 95) return std::chrono::microseconds(3000 + part * 17);
        return std::chrono::microseconds(20000 + part * 100);
    }

private:
    static constexpr uint64_t mix(uint64_t x) {  // (splitmix64's)
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    }
};

// What the environment asks for, read once as the program starts.
struct Asked {
    std::optional<Plan> plan;
    uint32_t disk_speed = 0;  // MB a second; 0: as it comes
    bool wrong = false;       // a value that isn't one: said, and the run stopped, by check()
};
inline Asked ask() {
    Asked asked;
    const char* const seconds = std::getenv("RR7_SECONDS");
    if (!seconds || !*seconds) return asked;
    if (const char* const text = std::getenv("RR7_DISTURB"); text && *text) {
        asked.plan = Plan::parse(text);
        asked.wrong = !asked.plan;
    }
    if (const char* const text = std::getenv("RR7_DISK_SPEED"); text && *text) {
        if (!number(std::string_view(text), asked.disk_speed) || !asked.disk_speed) asked.wrong = true;
    }
    return asked;
}
inline const Asked g_asked = ask();
inline const bool g_on = g_asked.plan.has_value();
inline const auto g_began = std::chrono::steady_clock::now();

struct Count {
    std::atomic<uint64_t> events{0}, delayed{0}, us{0};
};
inline std::array<Count, kPlaces> g_counts;

inline void wait(std::chrono::microseconds time) {
    if (time.count() <= 0) return;
    const auto until = std::chrono::steady_clock::now() + time;
    // (A sleep is a millisecond at the least on some hosts, or fifteen: the short ones are waited out.)
    if (time > std::chrono::milliseconds(3)) std::this_thread::sleep_until(until - std::chrono::milliseconds(1));
    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
}
inline void now(Place place) {
    if (g_asked.plan->from && std::chrono::steady_clock::now() - g_began < std::chrono::seconds(g_asked.plan->from)) return;
    Count& count = g_counts[static_cast<size_t>(place)];
    const auto time = g_asked.plan->delay(place, count.events.fetch_add(1, std::memory_order_relaxed));
    if (time.count() <= 0) return;
    count.delayed.fetch_add(1, std::memory_order_relaxed);
    count.us.fetch_add(static_cast<uint64_t>(time.count()), std::memory_order_relaxed);
    wait(time);
}
// The place's next event is here.
inline void at(Place place) {
    if (g_on) [[unlikely]] now(place);
}
// The same as it goes out of scope: declared before a call's lock, it waits once that is let go.
class After {
public:
    explicit After(Place place) : place_(place) {}
    ~After() { at(place_); }
    After(const After&) = delete;
    After& operator=(const After&) = delete;

private:
    Place place_;
};
// A read of the disc's: the rest of the time a drive of the speed asked for would have taken since `began`.
inline void disk_read(std::chrono::steady_clock::time_point began, uint64_t bytes, bool follows) {
    if (!g_asked.disk_speed) return;
    const auto whole = std::chrono::microseconds(bytes / g_asked.disk_speed + (follows ? 0u : 10'000u));
    wait(whole - std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began));
}

// As the program starts: what is asked for, in the log.
inline void check() {
    if (g_asked.wrong) qilin::rt::fatal("RR7_DISTURB is <seed>[@<seconds>][:<place>,...] (read, open, start, end, wake, call, blank, rsx, sound), RR7_DISK_SPEED whole MB a second");
    if (g_on) qilin::rt::log("(disturb) RR7_DISTURB: the game's timing is disturbed, by seed %llu", static_cast<unsigned long long>(g_asked.plan->seed));
    if (g_asked.disk_speed) qilin::rt::log("(disturb) RR7_DISK_SPEED: the disc is read at %u MB a second", g_asked.disk_speed);
}
// At a timed run's end: what was delayed.
inline void report() {
    if (!g_on) return;
    std::string all;
    for (size_t i = 0; i < kPlaces; ++i) {
        const Count& c = g_counts[i];
        all += std::string(i ? ", " : "") + kNames[i] + " " + std::to_string(c.delayed.load()) + " of " + std::to_string(c.events.load()) + " (" +
               std::to_string(c.us.load() / 1000) + " ms)";
    }
    qilin::rt::log("(disturb) delayed: %s", all.c_str());
}

}  // namespace rr7::disturb
