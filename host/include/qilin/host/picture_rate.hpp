// The rate an Android phone's or tablet's screen is asked to refresh at (GameActivity.java's askPictureRate): that of the
// pictures shown. Left to itself a 90 Hz screen shows 60 pictures a second unevenly, one for a refresh and the next for two,
// and one at 120 Hz refreshes twice for each. Nothing elsewhere.
#pragma once

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>

#include <atomic>
#endif

namespace qilin::host {

// `rate`: whole pictures a second; 0, no wish (the system's own choice). Any thread, as often as wanted: only a change is told.
inline void ask_picture_rate([[maybe_unused]] int rate) {
#if defined(__ANDROID__)
    static std::atomic<int> told{0};
    if (rate != told.load(std::memory_order_relaxed) && SDL_SendAndroidMessage(0x8001, rate)) told.store(rate, std::memory_order_relaxed);
#endif
}

}  // namespace qilin::host
