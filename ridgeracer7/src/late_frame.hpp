// One late frame costs one frame (recomp/src/main.cpp's cmd_lift puts the calls in the game's own frame function, 000BDB84).
//
// What the game does there, once each vertical blank after its simulation has made its step: if the RSX has written label
// 0x80 (it is done with the last frame) the commands just recorded are handed to it (000BC7C8); if not, they are thrown away
// (000BC904: the buffer's start again), and the picture shown stays another blank. The simulation goes on either way, a step
// a blank. A frame thrown away though the main thread itself was on time also sets a countdown (guest 1049CE84) to 30, and
// while that runs every second frame is thrown away whether the RSX is done or not: 15 pictures at 30 a second. That keeps a
// console that is steadily too slow from going back and forth between 30 and 60; here one thread woken late set it off.
//
// So the countdown now starts only if another frame was late, or a countdown ran, in the 30 frames before: a machine that is
// steadily late gets the game's own from its second late frame on, a single late frame is one picture shown twice. Nothing
// but 000BDB84 reads or writes the countdown, and frames handed over at every blank are what the game does at 60 a second.
#pragma once

#include <atomic>
#include <cstdint>

namespace rr7 {

class LateFrames {
public:
    static constexpr uint32_t kFrames = 30;  // the game's countdown, and how long a late frame is remembered

    // The game's frame function begins.
    void frame() { frame_.fetch_add(1, std::memory_order_relaxed); }
    // This frame was thrown away for being late, no countdown running: what the countdown starts from, `own` or 0 for none.
    uint64_t late(uint64_t own) {
        const uint32_t now = frame_.load(std::memory_order_relaxed);
        const bool again = seen_.exchange(true, std::memory_order_relaxed) && now - last_.load(std::memory_order_relaxed) <= kFrames;
        // (The countdown's last frame is own - 1 frames on: it takes one off in this frame already.)
        last_.store(again ? now + static_cast<uint32_t>(own) - 1 : now, std::memory_order_relaxed);
        return again ? own : 0;
    }

private:
    // (The game's main thread's alone, as its countdown is; atomics in case a loading screen's comes here too.)
    std::atomic<uint32_t> frame_{0}, last_{0};
    std::atomic<bool> seen_{false};
};

void late_frame_begin();
uint64_t late_frame_countdown(uint64_t own);

}  // namespace rr7
