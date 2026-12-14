// FrameTimes (averages, lows, the rolling window) and the sound queue's steering.
#include "qilin/host/frame_times.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/viewport.hpp"

#include <cmath>
#include <limits>
#include <array>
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
    {
        using namespace qilin::host;
        const auto centre = picture_viewport(8, 8, 0.55f, 0);
        check(centre.x == 2 && centre.y == 0 && centre.w == 4 && centre.h == 8,
              "the rounded picture is centered on whole pixels");
        const auto scaled = picture_viewport(1920, 1080, 4.0f / 3, 240);
        check(scaled.x == 320 && scaled.y == 60 && scaled.w == 1280 && scaled.h == 960,
              "whole-number scale uses the largest console picture that fits");
        const auto tiny = picture_viewport(1, 400, std::numeric_limits<float>::max(), UINT32_MAX);
        check(tiny.w == 1 && tiny.h == 1 && tiny.y == 199, "a narrow target gets a nonempty bounded viewport");
        const auto unknown = picture_aspect(std::numeric_limits<float>::quiet_NaN(), 400, 300);
        check(near(unknown, 4.0 / 3) && picture_aspect(-1, 0, 0) == 1,
              "an invalid picture aspect falls back to the source dimensions");
        check(picture_size_fits(640, 480, 4096) && !picture_size_fits(0, 480, 4096) &&
              !picture_size_fits(4097, 480, 4096), "uploads must fit the device and have pixels in both dimensions");
    }

    FrameTimes t;
    check(t.summary().frames == 0 && t.summary().fps == 0, "empty");
    t.add(-1);
    t.add(std::numeric_limits<double>::quiet_NaN());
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

    // Histories at both ends of the refresh-rate range cover the same playing time.
    t.clear();
    for (int i = 0; i < 800; ++i) t.add(32.0);
    check(t.summary().frames == 625 && near(t.summary().fps, 31.25), "a slow run expires old samples at twenty seconds");
    t.clear();
    t.add(150.0);
    for (int i = 0; i < 4999; ++i) t.add(4.0);
    check(t.summary().frames == 5000 && near(t.summary().worst_ms, 150.0),
          "a fast run keeps every sample ending in the last twenty seconds");
    t.add(4.0);
    s = t.summary();
    check(s.frames == 5000 && near(s.fps, 250.0) && near(s.low01_fps, 250.0) && near(s.worst_ms, 4.0),
          "the stall expires at the same twenty-second boundary at high refresh");
    check(t.recent(3) == std::vector<float>(3, 4.0f), "recent reads the duration-trimmed ring");

    t.clear();
    for (size_t i = 0; i < FrameTimes::kWindow + 4; ++i) t.add(0.5);
    check(t.summary().frames == FrameTimes::kWindow && near(t.summary().fps, 2000.0),
          "unlimited rendering still has a fixed sample cap");

    // One bad frame in a few: the 0.1% low takes at least one frame.
    t.clear();
    for (int i = 0; i < 9; ++i) t.add(10.0);
    t.add(40.0);
    s = t.summary();
    check(near(s.low01_fps, 25.0) && near(s.low1_fps, 25.0), "small sample lows");

    const auto r = t.recent(3);
    check(r.size() == 3 && r[0] == 10.0f && r[2] == 40.0f, "recent, oldest first");
    check(t.recent(100).size() == 10, "recent clamps");
    std::array<float, 3> graph;
    const auto graph_samples = t.recent(graph);
    check(graph_samples.data() == graph.data() && graph_samples.size() == 3 && graph[0] == 10.0f && graph[2] == 40.0f,
          "the graph fills caller-owned storage, oldest first");
    t.clear();
    check(t.recent(graph).empty(), "an empty timing window leaves the graph empty");

    // The sound queue's steering: on target plays at 1x; over plays faster,
    // under slower; never beyond 0.5%.
    using qilin::host::audio_rate_ratio;
    check(near(audio_rate_ratio(40, 40), 1.0), "sound on target");
    check(audio_rate_ratio(80, 40) > 1.0 && near(audio_rate_ratio(80, 40), 1.004), "sound over target");
    check(audio_rate_ratio(0, 40) < 1.0 && near(audio_rate_ratio(0, 40), 0.996), "sound under target");
    check(near(audio_rate_ratio(1000, 40), 1.005) && near(audio_rate_ratio(-1000, 40), 0.995), "sound speed bounded");

    if (failures) return EXIT_FAILURE;
    std::puts("frame_times_test: ok");
    return EXIT_SUCCESS;
}
