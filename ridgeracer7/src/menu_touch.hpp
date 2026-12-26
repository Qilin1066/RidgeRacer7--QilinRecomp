// The settings menu worked by a finger. ImGui presses what is under the mouse
// as the button goes down, so a finger that meant to scroll changed the
// slider it began on. Here the first finger's press waits until it is known
// what it is: lifted where it landed, a tap; moved up or down, the page
// scrolls (and runs on a little when let go); moved sideways or held, a press
// that drags what is under it (a slider). (From The Simpsons Road Rage's.)
#pragma once

#include <cmath>
#include <cstdint>

namespace rr7 {

class MenuTouch {
public:
    static constexpr uint64_t kHoldMs = 300;
    // What to give ImGui this frame.
    struct Step {
        bool pointer = false;  // the mouse is at x, y, its button as `button` says
        bool leave = false;    // the mouse goes away: nothing stays lit
        bool button = false;
        bool scrolls = false;  // a page is being moved, or runs on
        float x = 0, y = 0;
        float scroll = 0;      // the page's contents move by this (down is positive), under the finger's first place, from_x, from_y
        float from_x = 0, from_y = 0;
    };

    // `slop`: how far a finger wanders in a tap.
    void down(uint64_t id, float x, float y, float slop, uint64_t now) {
        if (phase_ != Phase::Idle && phase_ != Phase::Running) return;  // one finger works the menu
        // (A finger on a page that runs on stops it, and presses nothing.)
        phase_ = phase_ == Phase::Running ? Phase::Scroll : Phase::Wait;
        id_ = id, x_ = from_x_ = x, y_ = from_y_ = seen_y_ = y, slop_ = slop, since_ = now, speed_ = 0;
    }
    void move(uint64_t id, float x, float y) {
        if (id != id_ || !touching()) return;
        x_ = x, y_ = y;
        if (phase_ != Phase::Wait) return;
        const float dx = std::fabs(x - from_x_), dy = std::fabs(y - from_y_);
        if (dx * dx + dy * dy > slop_ * slop_) phase_ = dy > dx ? Phase::Scroll : Phase::Begin;
    }
    void up(uint64_t id) {
        if (id != id_ || !touching()) return;
        if (phase_ == Phase::Wait) phase_ = Phase::Tap;
        else if (phase_ == Phase::Scroll) phase_ = Phase::Running;
        else phase_ = Phase::Lift;
    }
    // Taken by the system, or the menu gone: a press under way is dropped where nothing is.
    void cancel() { phase_ = phase_ == Phase::Press ? Phase::Drop : phase_ == Phase::Idle ? Phase::Idle : Phase::Leave; }

    Step step(uint64_t now) {
        Step s;
        s.from_x = from_x_, s.from_y = from_y_;
        const float seconds = last_ && now > last_ ? std::fmin(float(now - last_) / 1000.0f, 0.1f) : 0.0f;
        last_ = now;
        if (phase_ == Phase::Wait && now - since_ >= kHoldMs) phase_ = Phase::Begin;
        const auto point = [&](float x, float y, bool button) { s.pointer = true, s.x = x, s.y = y, s.button = button; };
        switch (phase_) {
        case Phase::Idle:
        case Phase::Wait: break;
        case Phase::Begin: point(from_x_, from_y_, true), phase_ = Phase::Press; break;
        case Phase::Press: point(x_, y_, true); break;
        case Phase::Tap: point(from_x_, from_y_, true), x_ = from_x_, y_ = from_y_, phase_ = Phase::Lift; break;
        case Phase::Lift: point(x_, y_, false), phase_ = Phase::Leave; break;
        case Phase::Drop: point(-1e6f, -1e6f, false), phase_ = Phase::Leave; break;
        case Phase::Leave: s.leave = true, phase_ = Phase::Idle; break;
        case Phase::Scroll:
            s.scrolls = true, s.scroll = y_ - seen_y_, seen_y_ = y_;
            if (seconds > 0) speed_ += (s.scroll / seconds - speed_) * std::fmin(1.0f, seconds * 20);
            break;
        case Phase::Running:
            s.scrolls = true, s.scroll = y_ - seen_y_, seen_y_ = y_;  // (what it moved since the last frame)
            s.scroll += speed_ * seconds;
            speed_ *= std::exp(-seconds * 3.5f);
            if (std::fabs(speed_) < 30) phase_ = Phase::Idle;
            break;
        }
        return s;
    }

private:
    // Begin: the press's first frame, where the finger landed. Tap: the same,
    // already lifted. Lift, Leave: let go, then gone. Running: scrolling on.
    enum class Phase : uint8_t { Idle, Wait, Begin, Press, Tap, Lift, Drop, Leave, Scroll, Running };
    bool touching() const { return phase_ == Phase::Wait || phase_ == Phase::Begin || phase_ == Phase::Press || phase_ == Phase::Scroll; }
    Phase phase_ = Phase::Idle;
    uint64_t id_ = 0, since_ = 0, last_ = 0;
    float x_ = 0, y_ = 0, from_x_ = 0, from_y_ = 0, seen_y_ = 0, slop_ = 0, speed_ = 0;
};

}  // namespace rr7
