// What a phone or tablet says of itself, its heat and its battery saver, and its motor; of a computer, its battery saver.
// (From Double Dash's.)
#pragma once

#include <string_view>

namespace rr7::phone {

// Hot from "severe" on (Android's thermal status 3 and up: the clocks are being taken down), until it is "light" again:
// not to and fro at the edge.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

// A computer whose battery saver is on, while it runs on the battery: the same. (Plugged in, a desktop's among them, the
// saver may be on for good, and the player asked for the pictures.)
constexpr bool computer_spares(bool saver, bool on_battery) { return saver && on_battery; }
// What Linux calls the saver (/sys/firmware/acpi/platform_profile; the desktops' "Power Saver" sets it).
constexpr bool saving_profile(std::string_view profile) { return profile == "low-power" || profile == "low-power\n"; }

#if defined(__ANDROID__) || defined(QILIN_IOS) || defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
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
