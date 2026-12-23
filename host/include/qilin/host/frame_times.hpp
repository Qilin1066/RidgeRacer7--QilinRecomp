// Frame times: the intervals between frames shown, over a rolling window,
// and what players compare (average fps, 1% and 0.1% lows, the worst frame).
//
// A "low" here is the frame rate of the average of the slowest 1% (or 0.1%)
// of frame times in the window: stricter than the 99th percentile, so one
// bad frame in a thousand shows. Header-only, no locks: one thread adds,
// the same thread asks (the main loop).
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <deque>
#include <limits>
#include <span>
#include <vector>

namespace qilin::host {

class FrameTimes {
public:
    // The window: the last 20 s of frames, at any rate (it was 1200 frames, 20 s only at 60: 10 s with pictures
    // between frames, 5 s at 240 Hz), up to kWindow of them (20 s at 240 frames a second).
    static constexpr double kSpanMs = 20000.0;
    static constexpr size_t kWindow = 4800;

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
        // (The min changes nothing after the check above, but MSVC folds the cast for a constant argument even where the
        // check returns first, and calls that an overflow, C4756.)
        const auto sample = static_cast<float>(std::min(ms, static_cast<double>(std::numeric_limits<float>::max())));
        if (sample == 0) return;  // a positive double can still underflow the stored float
        summary_current_ = false;
        ring_[next_] = sample;
        next_ = (next_ + 1) % kWindow;
        if (count_ < kWindow) ++count_;
    }
    void clear() {
        count_ = next_ = 0;
        summary_current_ = false;
    }
    size_t size() const { return count_; }

    // Copy the most recent frame times, oldest first, into caller-owned storage.
    std::span<const float> recent(std::span<float> out) const {
        const size_t n = std::min(out.size(), count_);
        if (n == 0) return out.first(0);
        const size_t first = next_ >= n ? next_ - n : next_ + kWindow - n;
        const size_t contiguous = std::min(n, kWindow - first);
        std::copy_n(ring_.data() + first, contiguous, out.data());
        if (contiguous != n) std::copy_n(ring_.data(), n - contiguous, out.data() + contiguous);
        return out.first(n);
    }

    std::vector<float> recent(size_t n) const {
        std::vector<float> out(std::min(n, count_));
        recent(std::span<float>(out));
        return out;
    }

    Summary summary() const {
        if (summary_current_) return summary_cache_;
        Summary s;
        if (count_ == 0) return s;
        // The newest frames, back to 20 s of them (the frame that crosses the line counted).
        size_t in_window = 0;
        for (double span = 0; in_window < count_ && span < kSpanMs; ++in_window) span += ring_[(next_ + kWindow - 1 - in_window) % kWindow];
        s.frames = in_window;
        const size_t slowest = std::max<size_t>(1, in_window / 100);
        std::array<float, kWindow / 100> slow_times{};
        // Valid samples are positive. Keep the slowest ones in descending order.
        const size_t tail = slowest - 1;
        double sum = 0;
        for (size_t k = 0; k < in_window; ++k) {
            const float sample = ring_[(next_ + kWindow - 1 - k) % kWindow];
            sum += sample;
            if (sample <= slow_times[tail]) continue;
            size_t at = tail;
            while (at > 0 && sample > slow_times[at - 1]) {
                slow_times[at] = slow_times[at - 1];
                --at;
            }
            slow_times[at] = sample;
        }
        s.average_ms = sum / double(in_window);
        s.fps = s.average_ms > 0 ? 1000.0 / s.average_ms : 0;
        s.worst_ms = slow_times[0];
        const auto low = [&](size_t per_thousand) {
            const size_t n = std::max<size_t>(1, in_window * per_thousand / 1000);
            double w = 0;
            for (size_t i = 0; i < n; ++i) w += slow_times[i];
            w /= double(n);
            return w > 0 ? 1000.0 / w : 0.0;
        };
        s.low1_fps = low(10);
        s.low01_fps = low(1);
        summary_cache_ = s;
        summary_current_ = true;
        return s;
    }

private:
    std::array<float, kWindow> ring_{};
    size_t next_ = 0, count_ = 0;
    mutable Summary summary_cache_{};
    mutable bool summary_current_ = false;
};

// The fewest flips in a full one-second window. Between arrivals, the count can
// fall as old flips expire, even when no new flip arrives to mark that window.
class SlowestSecond {
public:
    using Clock = std::chrono::steady_clock;

    void add(Clock::time_point now) {
        expire(now, false);
        flips_.push_back(now);
    }

    size_t take() {
        // Include a window ending exactly at the last observed flip.
        if (!flips_.empty()) expire(flips_.back(), true);
        const size_t result = least_ == kNoWindow ? 0 : least_;
        least_ = kNoWindow;
        return result;
    }

private:
    void expire(Clock::time_point now, bool include_now) {
        constexpr auto one_second = std::chrono::seconds(1);
        while (!flips_.empty()) {
            const auto age = now - flips_.front();
            if (age < one_second || (age == one_second && !include_now)) break;
            const auto first = flips_.front();
            do {
                flips_.pop_front();
            } while (!flips_.empty() && flips_.front() == first);
            least_ = std::min(least_, flips_.size());
        }
    }

    static constexpr size_t kNoWindow = std::numeric_limits<size_t>::max();
    size_t least_ = kNoWindow;
    std::deque<Clock::time_point> flips_;
};

}  // namespace qilin::host
