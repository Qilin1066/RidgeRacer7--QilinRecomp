#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <utility>

namespace rr7 {

// How long one of the game's frames lasts, for when its pictures are due: the mean of the time between its flips, those that
// are out of step left out. A late frame, a load or a pause went into the mean, and the pictures of the twenty frames after
// it were shown late for it. The game gone to another rate for good (a film's 30 a second) is followed at its third such frame.
class FlipPeriod {
public:
    using Clock = std::chrono::steady_clock;
    void flip(Clock::time_point now) {
        const Clock::time_point before = std::exchange(last_, now);
        if (before == Clock::time_point{}) return;
        const Clock::duration took = now - before;
        if (alike(took, period_)) {
            period_ += (took - period_) / 8, others_ = 0;
            return;
        }
        // (Longer than three of the display's refreshes at 60 Hz isn't a rate but a wait.)
        if (took < std::chrono::milliseconds(8) || took > std::chrono::milliseconds(55)) return void(others_ = 0);
        others_ = others_ > 0 && alike(took, other_) ? others_ + 1 : 1;
        other_ = others_ == 1 ? took : other_ + (took - other_) / 2;
        if (others_ == 3) period_ = other_, others_ = 0;
    }
    Clock::duration period() const { return period_; }
    void forget_last() { last_ = {}; }

private:
    static bool alike(Clock::duration a, Clock::duration b) { return std::chrono::abs(a - b) * 4 <= b; }
    Clock::duration period_ = std::chrono::microseconds(16683), other_{};
    Clock::time_point last_{};
    int others_ = 0;
};

// When each of a flip's pictures (those between the game's last frame and this one, then this one) is shown. They are all
// handed over at the flip; each is due its phase after it, less the lead no phase is ever smaller than
// (InterpolationCadence::lead). Counted from the flip and not from the batch's first picture: the first one's phase changes
// from frame to frame unless the display's rate is a multiple of 60 Hz, and at 90 or 144 Hz the motion then went in steps of
// a third and more than one of the game's frames instead of even ones.
template <class Image>
class PictureSchedule {
public:
    using Clock = std::chrono::steady_clock;
    void add(const Image& image, Clock::time_point flip, Clock::duration period, double phase, double lead) {
        auto due = flip + std::chrono::duration_cast<Clock::duration>(period * std::max(0.0, phase - lead));
        // (The last batch's end can be due as this one begins: kept, and before it.)
        if (!waiting_.empty()) due = std::max(due, waiting_.back().second);
        waiting_.emplace_back(image, due);
    }
    // The pictures due by now, in their order: the last is the one to show.
    template <class Show>
    void take_due(Clock::time_point now, Show show) {
        while (!waiting_.empty() && waiting_.front().second <= now) {
            const Image image = waiting_.front().first;
            waiting_.pop_front();
            show(image);
        }
    }
    // When the next one is due; none waits: nothing.
    std::optional<Clock::time_point> next_due() const { return waiting_.empty() ? std::nullopt : std::optional(waiting_.front().second); }
    void clear() { waiting_.clear(); }

private:
    std::deque<std::pair<Image, Clock::time_point>> waiting_;
};

}  // namespace rr7
