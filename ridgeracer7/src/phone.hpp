// What a phone or tablet says of itself, its heat and its battery saver, and its motor; of a computer, its battery saver.
// (From Double Dash's.)
#pragma once

namespace rr7::phone {

// Hot from "severe" on (Android's thermal status 3 and up: the clocks are being taken down), until it is "light" again:
// not to and fro at the edge.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

// A computer whose battery saver is on, while it runs on the battery: the same. (Plugged in, a desktop's among them, the
// saver may be on for good, and the player asked for the pictures.)
constexpr bool computer_spares(bool saver, bool on_battery) { return saver && on_battery; }
constexpr bool spares(bool hot, bool saving, bool keep) { return hot || (saving && !keep); }

// (Not on Linux: it has no saver that the system itself turns on, only profiles, and "low-power" is a handheld's quiet one.)
#if defined(__ANDROID__) || defined(QILIN_IOS) || defined(_WIN32) || defined(__APPLE__)
// Main thread, once a second: the device is hot or saves its battery, so the pictures between the game's are left out.
// `keep`: the player wants them with the battery saver on too (Settings::interpolate_saving); a hot phone goes without.
bool sparing(bool keep);
#else
inline bool sparing(bool) { return false; }
#endif

#if defined(__ANDROID__)
// A touch of the phone's own motor, for a finger that pressed a control drawn on the screen (main thread).
void tap();
#else
inline void tap() {}
#endif

}  // namespace rr7::phone
