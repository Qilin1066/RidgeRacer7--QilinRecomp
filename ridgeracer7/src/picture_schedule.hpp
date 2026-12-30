#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <deque>
#include <utility>

namespace rr7 {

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
    void clear() { waiting_.clear(); }

private:
    std::deque<std::pair<Image, Clock::time_point>> waiting_;
};

}  // namespace rr7
