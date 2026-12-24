// Frames that don't get as far as the window, for the log: each miss costs
// one frame's picture and is nothing by itself, but a window that stayed
// empty because every frame missed left no word of why.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

namespace qilin::host {

class ShowWatch {
public:
    using Time = std::chrono::steady_clock::time_point;
    // A frame was handed to the display. Returns a line for the log, or "".
    std::string shown(Time now) {
        const bool told = std::exchange(told_, false);
        const double s = std::chrono::duration<double>(now - since_).count();
        missing_ = false, wait_ = kFirstWait;
        if (!told) return {};
        char line[96];
        std::snprintf(line, sizeof line, "frames reach the window again, after %.1f s", s);
        return line;
    }
    // One wasn't, and why. Said once it has lasted three seconds, five times a run.
    std::string missed(Time now, const std::string& why) {
        if (!std::exchange(missing_, true)) since_ = now, remake_at_ = now + wait_;
        if (told_ || said_ >= 5 || now - since_ < std::chrono::seconds(3)) return {};
        told_ = true, ++said_;
        return "no frame has reached the window for 3 s: " + why;
    }
    // Nothing is to be shown (minimised): no miss.
    void idle() { missing_ = told_ = false, wait_ = kFirstWait; }
    // The display hands no image back: after two seconds the swapchain is
    // worth making again, then after twice as long each time, a minute at most.
    bool remake(Time now) {
        if (!missing_ || now < remake_at_) return false;
        wait_ = std::min<std::chrono::seconds>(2 * wait_, std::chrono::seconds(60));
        remake_at_ = now + wait_;
        return true;
    }
    // A swapchain was made again at the size it had. Twenty within five
    // seconds: the display refuses each as soon as it's made (said once).
    std::string made_again(Time now, const std::string& why) {
        if (now - made_since_ > std::chrono::seconds(5)) made_since_ = now, made_ = 0;
        if (++made_ != 20 || std::exchange(made_said_, true)) return {};
        return "the window's images were made again 20 times in 5 s at the same size (last answer: " + why + ")";
    }

private:
    static constexpr std::chrono::seconds kFirstWait{2};
    bool missing_ = false, told_ = false, made_said_ = false;
    Time since_{}, remake_at_{}, made_since_{};
    std::chrono::seconds wait_ = kFirstWait;
    uint32_t said_ = 0, made_ = 0;
};

}  // namespace qilin::host
