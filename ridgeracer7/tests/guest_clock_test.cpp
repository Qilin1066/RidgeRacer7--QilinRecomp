// The guest's clock (guest_clock.hpp): pauses and host stops are left out, and
// it never runs backwards, from one thread or several.
#include "guest_clock.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}
int64_t g_gaps = 0, g_gap_ns = 0;
}  // namespace

int main() {
    using rr7::GuestClock;
    constexpr int64_t ms = 1'000'000, s = 1'000'000'000;
    {
        GuestClock c;
        c.on_gap = [](int64_t ns) { ++g_gaps, g_gap_ns += ns; };
        int64_t host = 0, last = 0;
        bool steady = true;
        for (int i = 0; i < 2000; ++i) {  // read every millisecond: the clock is the host's
            host += ms;
            const int64_t g = c.read_at(host);
            steady = steady && g == host && g >= last;
            last = g;
        }
        check(steady, "reads every millisecond follow the host exactly");
        host += 1500 * ms;  // a stall shorter than the gap: kept, as on the console
        check(c.read_at(host) == host, "a 1.5 s stall stays in the clock");
        const int64_t before = c.read_at(host);
        host += 3 * 3600 * s;  // the PC asleep for three hours
        const int64_t after = c.read_at(host);
        check(after > before && after - before <= 2 * GuestClock::kNote, "three hours asleep: the clock goes on from where it was");
        check(g_gaps == 1 && g_gap_ns > 3 * 3600 * s - s, "the gap is announced once, with its length");
        check(c.read_at(host + 10 * ms) == after + 10 * ms, "and then follows the host again");
        host += 10 * ms;
        // The menu's pause: the clock stands still, then goes on from there.
        const int64_t paused_at = c.read_at(host);
        check(c.freeze(host), "freeze");
        check(!c.freeze(host + ms), "a second freeze doesn't take over");
        check(c.read_at(host + 30 * s) == paused_at, "frozen: the clock stands still for 30 s of host time");
        host += 60 * s;
        c.thaw(host);
        check(c.read_at(host) == paused_at && c.read_at(host + 5 * ms) == paused_at + 5 * ms, "thawed: on from where it stood");
        check(g_gaps == 1, "a pause isn't a gap");
        check(c.host_at(paused_at + 5 * ms) == host + 5 * ms, "a guest reading maps back to the host's clock");
    }
    {
        // A freeze long after the last read (the menu opened just after a stop) closes the gap too.
        GuestClock c;
        g_gaps = g_gap_ns = 0;
        c.on_gap = [](int64_t ns) { ++g_gaps; g_gap_ns += ns; };
        c.read_at(10 * ms);
        check(c.freeze(10 * s), "freeze captures the gap before the pause");
        const int64_t paused_at = 10 * ms + 2 * GuestClock::kNote;
        check(c.read_at(11 * s) == paused_at, "a freeze after a stop leaves the stop out");
        check(g_gaps == 1 && g_gap_ns == 10 * s - paused_at && c.left_out_ns() == g_gap_ns,
              "a gap discovered on freeze is announced with its exact length");
        check(!c.freeze(11 * s), "a second freeze does not take over after a gap");
        c.thaw(12 * s);
        check(c.read_at(12 * s + ms) == paused_at + ms && g_gaps == 1,
              "thaw resumes without reporting the gap again");
    }
    {
        // Several threads reading one host clock that jumps: each sees a clock that never goes back,
        // and the jump is left out once.
        GuestClock c;
        g_gaps = 0;
        c.on_gap = [](int64_t) { ++g_gaps; };
        // In steps: the host's clock moves, then every reader reads (racing the others) and says so
        // before the next. Every wait blocks (atomic wait/notify) instead of spinning: spinners that
        // yield still hold their cores, and on a runner with fewer free cores than threads (CI's, or
        // a computer busy with builds) each of the 600 steps waited for time slices, over the test's
        // timeout. Woken waiters run at once, so this tests the reads, not the scheduler.
        constexpr int kReaders = 4;
        std::atomic<int64_t> host{0};
        // (A mutex and a condition variable: std::atomic's own wait needs macOS 11, and this is built for 10.15.)
        std::mutex mutex;
        std::condition_variable asked, answered;
        int stage = 0, waiting = 0;  // the step asked for, and how many readers haven't done it
        std::atomic<bool> backwards{false};
        std::vector<std::thread> readers;
        for (int t = 0; t < kReaders; ++t)
            readers.emplace_back([&] {
                int64_t last = 0;
                for (int seen = 0; seen >= 0;) {
                    int now;
                    {
                        std::unique_lock lock(mutex);
                        asked.wait(lock, [&] { return stage != seen; });
                        now = stage;
                    }
                    for (int k = 0; k < 4; ++k) {  // a few reads a step, the others reading meanwhile
                        const int64_t g = c.read([&] { return host.load(std::memory_order_relaxed); });
                        if (g < last) backwards.store(true);
                        last = g;
                    }
                    seen = now;
                    std::lock_guard lock(mutex);
                    if (--waiting == 0) answered.notify_one();
                }
            });
        int at = 0;
        const auto step = [&](int64_t by, bool last_step = false) {
            host.fetch_add(by);
            std::unique_lock lock(mutex);
            stage = last_step ? -1 : ++at;
            waiting = kReaders;
            asked.notify_all();
            if (!last_step) answered.wait(lock, [&] { return waiting == 0; });
        };
        for (int i = 0; i < 300; ++i) step(10'000);  // 10 us steps
        step(100 * s);                              // once 100 s
        for (int i = 0; i < 300; ++i) step(10'000);
        step(0, true);
        for (auto& r : readers) r.join();
        check(!backwards.load(), "four threads: no reading goes backwards");
        std::printf("(gaps %lld, %.3f s left out)\n", static_cast<long long>(g_gaps), double(c.left_out_ns()) / 1e9);
        check(g_gaps == 1 && c.left_out_ns() > 99 * s, "the jump is left out once");
    }
    {
        GuestClock c;
        c.read_at(10 * ms);
        const int64_t observed = c.read([&] {
            c.freeze(10 * ms);
            return 10 * ms + GuestClock::kNote / 2;
        });
        check(observed == 10 * ms, "a clock read interrupted by freeze observes the frozen time");
    }
    {
        GuestClock c;
        c.read_at(10 * ms);
        const int64_t observed = c.read([&] {
            c.freeze(10 * ms);
            c.thaw(510 * ms);
            return 515 * ms;
        });
        check(observed == 15 * ms && c.read_at(516 * ms) == 16 * ms,
              "a clock read spanning a pause uses the resumed clock");
    }
    {
        GuestClock c;
        c.read_at(10 * ms);
        const int64_t sample = 9 * ms;
        c.freeze(sample);
        check(c.read_at(11 * ms) == 10 * ms, "a delayed pause request cannot rewind a published sample");
        c.thaw(12 * ms);
        check(c.read_at(13 * ms) == 11 * ms, "a delayed pause still resumes from the frozen time");
    }
    {
        // The first reading, however long after the clock's start (a slow start-up), is no gap.
        GuestClock c;
        g_gaps = 0;
        c.on_gap = [](int64_t) { ++g_gaps; };
        check(c.read_at(5 * s) == 5 * s && g_gaps == 0 && c.left_out_ns() == 0, "a first reading 5 s in is no gap");
        check(c.read_at(5 * s + ms) == 5 * s + ms, "and the clock follows the host from there");
        c.read_at(9 * s);
        check(g_gaps == 1, "a stop after it still is one");
    }
    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
