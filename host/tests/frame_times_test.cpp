// FrameTimes (averages, lows, the rolling window) and the sound queue's steering.
#include "qilin/host/frame_times.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/pause_rest.hpp"

#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>

using qilin::host::FrameTimes;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
static bool near(double a, double b) { return std::fabs(a - b) < 1e-3; }

int main() {
    FrameTimes t;
    check(t.summary().frames == 0 && t.summary().fps == 0, "empty");
    t.add(std::nan(""));
    t.add(0);
    t.add(-1);
    t.add(std::numeric_limits<double>::denorm_min());
    t.add(std::numeric_limits<double>::infinity());
    t.add(std::numeric_limits<double>::max());
    check(t.size() == 0, "invalid frame times cannot poison the summary");

    // 990 frames at 16 ms and 10 at 50 ms: the 1% low is exactly the 50 ms frames.
    for (int i = 0; i < 990; ++i) t.add(16.0);
    for (int i = 0; i < 10; ++i) t.add(50.0);
    auto s = t.summary();
    check(s.frames == 1000, "count");
    check(near(s.average_ms, (990 * 16.0 + 500.0) / 1000.0), "average");
    check(near(s.low1_fps, 20.0), "1% low");
    check(near(s.low01_fps, 20.0), "0.1% low");
    check(near(s.worst_ms, 50.0), "worst");
    check(t.summary().worst_ms == s.worst_ms, "a redraw sees the same summary");
    t.add(54.0);
    check(t.summary().frames == 1001 && t.summary().worst_ms == 54.0, "a new picture refreshes a cached summary");

    // The window rolls: after 20 s more of even frames the slow ones are gone.
    for (size_t i = 0; i < 2000; ++i) t.add(10.0);
    s = t.summary();
    check(s.frames == 2000, "the window is 20 s of frames");
    check(near(s.fps, 100.0) && near(s.low01_fps, 100.0) && near(s.worst_ms, 10.0), "rolled out");
    // 20 s at 240 frames a second, not 5.
    t.clear();
    for (int i = 0; i < 100; ++i) t.add(50.0);
    for (size_t i = 0; i < 3000; ++i) t.add(1000.0 / 240.0);
    s = t.summary();
    check(s.frames > 3000 && s.worst_ms == 50.0f, "at 240 Hz the window still holds 20 s");

    // One bad frame in a few: the 0.1% low takes at least one frame.
    t.clear();
    check(t.summary().frames == 0 && t.summary().worst_ms == 0, "clearing a history clears its cached statistics");
    for (int i = 0; i < 9; ++i) t.add(10.0);
    t.add(40.0);
    s = t.summary();
    check(near(s.low01_fps, 25.0) && near(s.low1_fps, 25.0), "small sample lows");

    const auto r = t.recent(3);
    check(r.size() == 3 && r[0] == 10.0f && r[2] == 40.0f, "recent, oldest first");
    check(t.recent(100).size() == 10, "recent clamps");

    t.clear();
    for (size_t i = 1; i <= FrameTimes::kWindow + 1; ++i) t.add(static_cast<double>(i));
    std::array<float, 3> sample_buffer{};
    const auto wrapped = t.recent(sample_buffer);
    check(wrapped.size() == 3 && wrapped[0] == static_cast<float>(FrameTimes::kWindow - 1) && wrapped[1] == static_cast<float>(FrameTimes::kWindow) &&
              wrapped[2] == static_cast<float>(FrameTimes::kWindow + 1),
          "recent copies both sides of the frame history wrap in order");

    {
        using namespace std::chrono_literals;
        using qilin::host::SlowestSecond;
        const SlowestSecond::Clock::time_point start{};
        SlowestSecond flips;
        flips.add(start);
        flips.add(start + 1ms);
        flips.add(start + 1200ms);
        check(flips.take() == 0, "a stall contains a full second without a flip");
        flips.add(start + 2100ms);
        flips.add(start + 2200ms);
        flips.add(start + 2200ms);
        check(flips.take() == 3, "a window includes all flips at its right edge");
        check(flips.take() == 0, "a report consumes the window it just counted");
    }

    // The sound queue's steering: on target plays at 1x; over plays faster,
    // under slower; never beyond 0.5%.
    using qilin::host::audio_rate_ratio;
    check(near(audio_rate_ratio(40, 40), 1.0), "sound on target");
    check(audio_rate_ratio(80, 40) > 1.0 && near(audio_rate_ratio(80, 40), 1.004), "sound over target");
    check(audio_rate_ratio(0, 40) < 1.0 && near(audio_rate_ratio(0, 40), 0.996), "sound under target");
    check(near(audio_rate_ratio(1000, 40), 1.005) && near(audio_rate_ratio(-1000, 40), 0.995), "sound speed bounded");

    // When the screen may go off while the game waits (pause_rest.hpp).
    {
        using qilin::host::PauseRest;
        constexpr uint64_t kSecond = 1'000'000'000;
        PauseRest rest;
        check(!rest.may(500 * kSecond, 0, false), "never while the game runs");
        check(!rest.may(600 * kSecond, 0, true) && !rest.may(659 * kSecond, 0, true) && rest.may(660 * kSecond, 0, true), "a minute after the pause began");
        check(!rest.may(661 * kSecond, 661 * kSecond, true) && !rest.may(720 * kSecond, 661 * kSecond, true) && rest.may(721 * kSecond, 661 * kSecond, true),
              "touched: a minute after that");
        check(!rest.may(722 * kSecond, 661 * kSecond, false) && !rest.may(723 * kSecond, 661 * kSecond, true), "a new pause begins a new minute");
    }
    if (failures) return EXIT_FAILURE;
    std::puts("frame_times_test: ok");
    return EXIT_SUCCESS;
}
