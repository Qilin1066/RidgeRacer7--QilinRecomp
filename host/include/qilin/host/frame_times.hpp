// Frame times: the intervals between frames shown, over a rolling window,
// and what players compare (average fps, 1% and 0.1% lows, the worst frame).
//
// A "low" here is the frame rate of the average of the slowest 1% (or 0.1%)
// of frame times in the window: stricter than the 99th percentile, so one
// bad frame in a thousand shows. Header-only, no locks: one thread adds,
// the same thread asks (the main loop).
#pragma once

#include <algorithm>
#include <limits>
#include <cmath>
#include <span>
#include <array>
#include <cstddef>
#include <functional>
#include <vector>

namespace qilin::host {

class FrameTimes {
public:
    static constexpr double kHistoryMs = 20'000.0;
    static constexpr size_t kWindow = 20'000;  // 20 s at 1000 fps; caps unlimited rendering

    struct Summary {
        size_t frames = 0;      // in the window
        double average_ms = 0;  // mean frame time
        double fps = 0;         // 1000 / average_ms
        double low1_fps = 0;    // 1000 / mean of the slowest 1% of frame times
        double low01_fps = 0;   // the same for the slowest 0.1% (at least one frame)
        double worst_ms = 0;    // the slowest frame
    };

    void add(double ms) {
        if (!std::isfinite(ms) || ms <= 0 || ms > std::numeric_limits<float>::max()) return;
        const auto sample = static_cast<float>(ms);
        if (sample == 0) return;  // A positive double can underflow the stored float.
        if (count_ == kWindow) discard_oldest();
        ring_[next_] = sample;
        next_ = (next_ + 1) % kWindow;
        ++count_;
        elapsed_ms_ += contribution(sample);
        // Keep an interval that ends inside the window, including a long
        // stall that starts before it. Its full length matters to the lows.
        while (count_ > 1 && elapsed_ms_ - contribution(ring_[oldest()]) >= kHistoryMs)
            discard_oldest();
        summary_current_ = false;
    }

    void clear() {
        count_ = next_ = 0;
        elapsed_ms_ = 0;
        summary_current_ = false;
    }
    size_t size() const { return count_; }

    // Fill caller-owned storage with the most recent frame times, oldest first.
    std::span<const float> recent(std::span<float> out) const {
        const size_t n = std::min(out.size(), count_);
        size_t first = (next_ + kWindow - n) % kWindow;
        for (size_t i = 0; i < n; ++i) {
            out[i] = ring_[first];
            first = (first + 1) % kWindow;
        }
        return out.first(n);
    }

    std::vector<float> recent(size_t n) const {
        std::vector<float> out(std::min(n, count_));
        recent(std::span<float>(out));
        return out;
    }

    Summary summary() const {
        if (count_ == 0) return {};
        if (summary_current_) return cached_summary_;
        Summary s;
        s.frames = count_;
        std::array<float, kWindow> t;
        recent(std::span<float>(t).first(count_));
        const auto end = t.begin() + count_;
        double sum = 0;
        for (auto it = t.begin(); it != end; ++it) sum += *it;
        s.average_ms = sum / double(count_);
        s.fps = s.average_ms > 0 ? 1000.0 / s.average_ms : 0;
        const size_t slowest = std::max<size_t>(1, count_ / 100);
        std::partial_sort(t.begin(), t.begin() + slowest, end, std::greater<float>());
        s.worst_ms = t[0];
        const auto low = [&](size_t per_thousand) {
            const size_t n = std::max<size_t>(1, count_ * per_thousand / 1000);
            double w = 0;
            for (size_t i = 0; i < n; ++i) w += t[i];
            w /= double(n);
            return w > 0 ? 1000.0 / w : 0.0;
        };
        s.low1_fps = low(10);
        s.low01_fps = low(1);
        cached_summary_ = s;
        summary_current_ = true;
        return s;
    }

private:
    // Anything longer than the entire window contributes the same cutoff.
    // Bounding the bookkeeping also avoids losing short intervals in sums
    // that contain an extremely large recorded stall.
    static double contribution(float sample) { return std::min(double(sample), kHistoryMs); }
    size_t oldest() const { return (next_ + kWindow - count_) % kWindow; }
    void discard_oldest() {
        elapsed_ms_ -= contribution(ring_[oldest()]);
        --count_;
    }

    std::array<float, kWindow> ring_{};
    size_t next_ = 0, count_ = 0;
    double elapsed_ms_ = 0;
    mutable Summary cached_summary_;
    mutable bool summary_current_ = false;
};

}  // namespace qilin::host
