// What a report of a stop adds to its reason: which disc, how long the game had run, its memory, what it read last, the
// graphics driver and the settings. The log has most of it at its start, but a player's report holds the log's last part
// (the launcher sends its last megabyte), and a stop hours into a race said nothing of where it was.
//
// Kept as the game goes, in memory of its own: a report may come from a thread that broke anywhere (no lock taken here
// while reporting, nothing allocated). A number half a moment old is good enough; none can hold a report up.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string_view>

namespace rr7::stop_state {

// Lines said once, as the program starts: cut to their room at a whole letter.
struct Line {
    std::array<char, 400> text{};
    void set(std::string_view s) {
        if (s.size() >= text.size()) {
            size_t end = text.size() - 1;
            while (end && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
            s = s.substr(0, end);
        }
        std::copy(s.begin(), s.end(), text.begin());
        text[s.size()] = '\0';
    }
};
inline Line game, computer, graphics, settings;

inline std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
inline std::atomic<uint64_t> flips{0};
inline std::atomic<int64_t> last_flip_ms{0};
inline int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count(); }
inline void flipped() {
    flips.fetch_add(1, std::memory_order_relaxed);
    last_flip_ms.store(now_ms(), std::memory_order_relaxed);
}

// The game's main memory (memory.cpp), bytes.
inline std::atomic<uint32_t> memory_used{0}, memory_most{0}, memory_all{0}, memory_refused{0};
inline std::atomic<bool> computer_refused{false};  // one of those by the computer, not by the console's own amount
inline void memory_now(uint32_t used, uint32_t all) {
    memory_used.store(used, std::memory_order_relaxed), memory_all.store(all, std::memory_order_relaxed);
    if (used > memory_most.load(std::memory_order_relaxed)) memory_most.store(used, std::memory_order_relaxed);
}

// What the game read last: where in which file. A file read on from where the last read of it ended is one place.
class Reads {
public:
    static constexpr size_t kPlaces = 8;
    void add(std::string_view file, uint64_t from, uint64_t bytes) {
        const std::lock_guard lock(mutex_);
        const uint64_t name = short_name(file);
        Place& last = places_[(count_ + kPlaces - 1) % kPlaces];
        if (count_ && last.name.load(std::memory_order_relaxed) == name && last.from.load(std::memory_order_relaxed) + last.bytes.load(std::memory_order_relaxed) == from) {
            last.bytes.store(last.bytes.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
            return;
        }
        Place& p = places_[count_++ % kPlaces];
        p.name.store(name, std::memory_order_relaxed), p.from.store(from, std::memory_order_relaxed), p.bytes.store(bytes, std::memory_order_relaxed);
        at_.store(count_, std::memory_order_release);
    }
    // " RR7.DAT 1a2b3c00+4000 ..." (hexadecimal), the newest first.
    void write(char* out, size_t room) const {
        size_t used = 0;
        if (room) out[0] = '\0';
        const uint64_t count = at_.load(std::memory_order_acquire);
        for (uint64_t i = 0; i < std::min<uint64_t>(count, kPlaces); ++i) {
            const Place& p = places_[(count - 1 - i) % kPlaces];
            char name[9] = "";
            const uint64_t packed = p.name.load(std::memory_order_relaxed);
            for (size_t k = 0; k < 8; ++k) name[k] = static_cast<char>(packed >> (56 - 8 * k));
            const int n = std::snprintf(out + used, room - used, "%s%s %llx+%llx", i ? ", " : "", name, static_cast<unsigned long long>(p.from.load(std::memory_order_relaxed)),
                                        static_cast<unsigned long long>(p.bytes.load(std::memory_order_relaxed)));
            if (n < 0 || static_cast<size_t>(n) >= room - used) return;
            used += static_cast<size_t>(n);
        }
    }

private:
    struct Place {
        std::atomic<uint64_t> name{0}, from{0}, bytes{0};
    };
    static uint64_t short_name(std::string_view file) {
        uint64_t packed = 0;
        for (size_t k = 0; k < 8; ++k) packed = packed << 8 | (k < file.size() && static_cast<unsigned char>(file[k]) < 0x80 ? static_cast<unsigned char>(file[k]) : 0);
        return packed;
    }
    std::mutex mutex_;
    uint64_t count_ = 0;
    std::atomic<uint64_t> at_{0};
    std::array<Place, kPlaces> places_;
};
inline Reads reads;

// The lines, each given to `say`.
template <class Say>
void report(Say say) {
    char text[640];
    const int64_t now = now_ms(), last = last_flip_ms.load(std::memory_order_relaxed);
    const unsigned long long flip = flips.load(std::memory_order_relaxed);
    if (game.text[0]) say(game.text.data());
    const long long s = static_cast<long long>(now / 1000);
    int n = std::snprintf(text, sizeof text, "after %lld:%02lld:%02lld, at flip %llu", s / 3600, s / 60 % 60, s % 60, flip);
    if (flip && n > 0) std::snprintf(text + n, sizeof text - static_cast<size_t>(n), " (%.1f s before)", static_cast<double>(now - last) / 1000);
    say(text);
    if (const uint32_t all = memory_all.load(std::memory_order_relaxed)) {
        std::snprintf(text, sizeof text, "the game's memory: %u of %u MB given (%u at most), %u requests refused", memory_used.load(std::memory_order_relaxed) >> 20, all >> 20,
                      memory_most.load(std::memory_order_relaxed) >> 20, memory_refused.load(std::memory_order_relaxed));
        say(text);
    }
    // (The game seldom looks whether it was given what it asked for: it writes at 0, or ends itself.)
    if (computer_refused.load(std::memory_order_relaxed)) say("the computer had refused the game memory before: that is most likely why it stopped");
    char places[480];
    reads.write(places, sizeof places);
    if (places[0]) std::snprintf(text, sizeof text, "read last: %s", places), say(text);
    for (const Line* line : {&computer, &graphics, &settings})
        if (line->text[0]) say(line->text.data());
}

}  // namespace rr7::stop_state
