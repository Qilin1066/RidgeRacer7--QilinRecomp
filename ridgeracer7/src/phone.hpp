// What a phone or tablet says of itself, its heat and its battery saver, and its motor. Elsewhere nothing.
// (From Double Dash's.)
#pragma once

namespace rr7::phone {

// Hot from "severe" on (Android's thermal status 3 and up: the clocks are being taken down), until it is "light" again:
// not to and fro at the edge.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

#if defined(__ANDROID__) || defined(QILIN_IOS)
// Main thread, once a second: the device is hot or saves its battery, so the pictures between the game's are left out.
bool sparing();
#else
inline bool sparing() { return false; }
#endif

#if defined(__ANDROID__)
// A touch of the phone's own motor, for a finger that pressed a control drawn on the screen (main thread).
void tap();
#else
inline void tap() {}
#endif

}  // namespace rr7::phone
