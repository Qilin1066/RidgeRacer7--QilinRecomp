// Days of play in a second: what keeps count or keeps room through a session, driven by a clock of the test's own. Nothing
// here may drift, wrap or fill up, however long the game is left on.
#include "guest_clock.hpp"
#include "interpolation_cadence.hpp"
#include "picture_schedule.hpp"
#include "qilin/host/audio_cushion.hpp"
#include "render_pool.hpp"
#include "vblank_times.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}
constexpr int64_t kMs = 1'000'000, kHour = 3600'000 * kMs;
}  // namespace

int main() {
    using namespace rr7;
    {
        // A month of vertical blanks, a stretch at every hour: each at its time, none twice, none left out.
        bool each = true, even = true;
        for (int64_t hour = 0; hour < 24 * 31; ++hour) {
            uint64_t n = blank_after_ns(hour * kHour);
            for (int i = 0; i < 300; ++i, ++n) {
                const int64_t at = vblank_offset_ns(static_cast<int64_t>(n));
                each &= blank_after_ns(at - 1) == n && blank_after_ns(at) == n + 1;
                const int64_t gap = vblank_offset_ns(static_cast<int64_t>(n) + 1) - at;
                even &= gap >= 16'683'332 && gap <= 16'683'334;
            }
        }
        check(each, "a month of vertical blanks: each comes once");
        check(even, "a month of vertical blanks: all as far apart as the first");
    }
    {
        // The window's thread waits up to 30 ms at a time for the graphics card, as on one at its limit. Its waits end for a look at the
        // controllers (look_before_blank), so the game, which reads them 0.1 ms after each blank, never has one older than a millisecond.
        const auto at = [](uint64_t n) { return vblank_offset_ns(static_cast<int64_t>(n)); };
        int64_t now = 3 * kMs, card = 0, looked = 0, oldest = 0;
        for (uint64_t read = blank_after_ns(now); read < 2000;) {
            if (card <= now) card = now + 30 * kMs;  // (another picture given to it)
            const int64_t woke = std::min(card, look_before_blank(now, blank_after_ns(now), 7 * kMs / 10, at));
            for (; at(read) + kMs / 10 < woke; ++read) oldest = std::max(oldest, at(read) + kMs / 10 - looked);
            now = looked = woke;
        }
        check(oldest == 8 * kMs / 10, "the controllers as the game reads them are from just before the blank, however long the card takes");
    }
    {
        // Three days on, with the PC asleep for eight hours of each: the game's clock runs evenly past 32 bits of anything.
        GuestClock clock;
        int64_t host = 5 * kMs, before = clock.read_at(host);
        bool even = true;
        for (int day = 0; day < 3; ++day) {
            for (int64_t t = 0; t < 16 * kHour; t += 100 * kMs) {
                host += 100 * kMs;
                const int64_t now = clock.read_at(host);
                even &= now - before == 100 * kMs;
                before = now;
            }
            host += 8 * kHour;
            const int64_t woken = clock.read_at(host);
            even &= woken > before && woken - before <= 2 * GuestClock::kNote;
            before = woken;
        }
        check(even, "three days with nights asleep: the game's clock never leaps");
    }
    {
        // The pictures between the game's own, ten hours on displays of every rate: as many as the display shows.
        for (const double hz : {75.0, 90.0, 119.88, 144.0, 165.0, 240.0}) {
            InterpolationCadence cadence;
            uint64_t shown = 0;
            bool in_range = true;
            constexpr uint64_t kFrames = 60 * 3600 * 10;
            for (uint64_t i = 0; i < kFrames; ++i) {
                const auto s = cadence.next(hz);
                shown += s.count + s.native;
                for (size_t k = 0; k < s.count; ++k) in_range &= s.phases[k] > 0.0f && s.phases[k] < 1.0f;
            }
            const double wanted = InterpolationCadence::paced_hz(hz) / 60.0 * kFrames;
            check(in_range && std::abs(static_cast<double>(shown) - wanted) <= 2.0, "ten hours of pictures between: neither more nor fewer than the display shows");
        }
    }
    {
        // Displays faster than 240 Hz: as many pictures as a whole share of their refreshes, 240 at the most.
        for (const double hz : {60.0, 90.0, 119.88, 144.0, 165.0, 239.76, 240.0, 240.08, 240.7, 244.0})
            check(std::abs(InterpolationCadence::for_display(hz, true) - std::min(hz, 240.0)) < 0.1, "up to 240 Hz, and a little over: as many as the display shows");
        for (const double hz : {280.0, 300.0, 360.0, 540.0})
            check(InterpolationCadence::for_display(hz, false) == 240, "a variable refresh, or no vsync: no fewer than can be made");
        for (const double hz : {280.0, 300.0, 359.97, 360.0, 480.0, 500.0, 540.0, 1000.0}) {
            const double made = InterpolationCadence::for_display(hz, true), each = hz / made;
            check(made <= 240 && made > 119.9 && std::abs(each - std::round(each)) < 1e-9, "above 240 Hz: each picture stands for as many refreshes as the next");
        }
        check(InterpolationCadence::for_display(360, true) == 180 && InterpolationCadence::for_display(480.5, true) == 240, "360 Hz: 180, 480 Hz: 240");
    }
    {
        // How long a flip lasts: a late one, a load and a pause say nothing of the next; a film's rate is taken up.
        using std::chrono::microseconds;
        const auto off = [](const FlipPeriod& p, int us) { return std::chrono::abs(p.period() - microseconds(us)); };
        FlipPeriod p;
        auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        const auto flips = [&](int us, int n) {
            for (int i = 0; i < n; ++i) p.flip(now += microseconds(us));
        };
        flips(16683, 60);
        for (const int late : {33366, 50049, 250000, 60'000'000}) {
            flips(late, 1);
            check(off(p, 16683) < microseconds(50), "one late flip: the pictures after it are due as before");
            flips(16683, 5);
        }
        flips(33366, 2);
        check(off(p, 16683) < microseconds(50), "two late ones too");
        flips(33366, 1);
        check(off(p, 33366) < microseconds(50), "thirty a second for good: followed at the third");
        flips(16683, 3);
        check(off(p, 16683) < microseconds(50), "and back");
        flips(17400, 60);
        check(off(p, 17400) < microseconds(50), "a slow drift is followed");
    }
    {
        // Between two flips the window's loop wakes when a picture is due, and no oftener.
        PictureSchedule<int> schedule;
        const auto flip = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        const auto period = std::chrono::microseconds(16680);
        check(!schedule.next_due(), "none waits: nothing to wake for");
        for (int k = 1; k <= 4; ++k) schedule.add(k, flip, period, k / 4.0, 0.25);
        int shown = 0, wakes = 0;
        for (; schedule.next_due() && wakes < 100; ++wakes) {
            const auto due = *schedule.next_due();
            schedule.take_due(due, [&](int k) { shown = k; });
            check(due == flip + (shown - 1) * period / 4, "shown at the moment it is due");
        }
        check(wakes == 4 && shown == 4, "240 Hz: four wakes for a flip's four pictures");
    }
    {
        // Pictures handed over for ten hours: none is left waiting.
        PictureSchedule<int> schedule;
        const auto start = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        const auto period = std::chrono::nanoseconds(16'683'333);
        uint64_t given = 0, taken = 0;
        for (int64_t i = 0; i < 60 * 3600 * 10; ++i) {
            const auto flip = start + i * period;
            schedule.take_due(flip, [&](int) { ++taken; });
            schedule.add(0, flip, period, 0.5, 0.5), schedule.add(1, flip, period, 1.0, 0.5), given += 2;
        }
        schedule.take_due(start + std::chrono::hours(11), [&](int) { ++taken; });
        check(given == taken, "ten hours of pictures: all shown, none kept waiting");
    }
    {
        // Two days of a busy computer in fits, then quiet: the sound's cushion stays within its bounds and goes again.
        qilin::host::AudioCushion cushion;
        constexpr uint64_t kDay = 24ull * 3600 * 1000;
        bool bounded = true;
        for (uint64_t now = 0; now < 2 * kDay; now += 1000) {
            if (now / 600'000 % 3 == 0) cushion.dry(now, 20);
            bounded &= cushion.ms(now) >= 0 && cushion.ms(now) <= qilin::host::AudioCushion::kMostMs;
        }
        for (uint64_t now = 2 * kDay; now < 3 * kDay; now += 1000) cushion.ms(now);
        check(bounded && cushion.ms(3 * kDay) == 0, "two uneasy days of sound: at most 40 ms more, and none after a quiet one");
    }
    {
        // The room for textures after 500 changes of scenery: what is given back can be taken again, so the blocks of memory
        // stay as many as the fullest scene needed.
        constexpr uint64_t kBlock = 64ull << 20, kScene = 400ull << 20;
        struct Piece { size_t block; uint64_t at, bytes; };
        std::vector<BlockSpace> blocks;
        std::vector<Piece> pieces;
        std::mt19937 random(7);
        uint64_t held = 0;
        size_t early = 0;
        const auto take = [&] {
            const uint64_t bytes = 256ull << (random() % 15), wanted = bytes + bytes / 3;
            for (size_t b = 0;; ++b) {
                if (b == blocks.size()) blocks.emplace_back(kBlock);
                if (const auto at = blocks[b].take(wanted, 1024)) {
                    pieces.push_back({b, *at, wanted});
                    held += wanted;
                    return;
                }
            }
        };
        const auto give = [&](size_t i) {
            blocks[pieces[i].block].give(pieces[i].at, pieces[i].bytes);
            held -= pieces[i].bytes;
            pieces[i] = pieces.back(), pieces.pop_back();
        };
        for (int scene = 0; scene < 500; ++scene) {
            while (held < kScene) take();
            // (A tenth stays from scene to scene: the menus', the car's.)
            while (held > kScene / 10) give(random() % pieces.size());
            if (scene == 20) early = blocks.size();
        }
        check(blocks.size() <= early + 1, "500 scenes' textures: no more blocks of memory than after the first few");
        while (!pieces.empty()) give(pieces.size() - 1);
        check(std::ranges::all_of(blocks, &BlockSpace::empty), "all given back: every block whole again");
    }
    return g_failures ? 1 : 0;
}
