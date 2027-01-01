// Pausing the game under the settings menu (menu.hpp).
//
// The game's threads run freely (the scheduler isn't this runtime's yet), so
// they can't all be parked at a switch point as in WindWakerHD. Instead what
// drives the game's progress is held: its frames, its vertical blanks and
// its sound. Each of those is a thread of the runtime's own, and each is held
// at a point where it holds no lock and is in none of the game's code:
//
// - the flip: the RSX's thread, once a flip's picture is handed to the window
//   (main.cpp's present sink). The game's main loop waits on the RSX (for a
//   flip to be shown, for its command buffer to be read), so it stops within
//   a frame, and the paused picture is the last one it made;
// - the vertical blank: its thread (gcm.cpp), before it calls the game's
//   handler, and on from the next blank when it goes on, not catching up;
// - the sound: the mixer's thread (audio.cpp), before it takes a block, so
//   the game's sound ports aren't read on and its sound thread, which writes
//   a block each time one has been read, waits.
//
// What is not held: the game's own clock (the time base and the system's
// time), and threads waiting on none of these (a loader thread, the SPUs),
// which stop by themselves once what they feed stops.
//
// Runtime code: no std::format.
#pragma once

#include <chrono>

namespace rr7 {

enum class HoldPoint : unsigned { flip, vertical_blank, sound, count };

// Who asks for the pause: the game goes on once nobody does (the menu closed while another window has the focus, say).
enum class PauseFor : unsigned { menu = 1, unfocused = 2, background = 4, lost_device = 8 };
// From the window's thread: ask for the pause, or end it (every held thread goes on).
void request_pause(bool on, PauseFor who = PauseFor::menu);
bool pause_requested();
// Whether the game is to be paused now for something that `happened` (the computer was locked), which is settled with it.
// Not where the setting is off, nor with a pause the player ends already there (the menu's, another window's); one that ends
// by itself (the graphics device gone for a moment) is waited for.
constexpr bool pause_for_it(bool& happened, bool wanted, bool players_pause, bool any_pause) {
    if (!happened || (wanted && !players_pause && any_pause)) return false;
    happened = false;
    return wanted && !players_pause;
}
// Whether that thread is held now.
bool held_at(HoldPoint where);
// The game's frames have stopped: the RSX's thread is held at a flip.
inline bool frames_held() { return held_at(HoldPoint::flip); }

// From the runtime's thread at that point: returns at once unless a pause is
// asked for, or else waits until it's over. True if it waited.
bool hold_while_paused(HoldPoint where);

// The same, but for `most` at the longest, or until wake_held: true if the pause still goes on then (and the thread, held
// until it is back here, has something else to see to).
bool held_for(HoldPoint where, std::chrono::milliseconds most);
void wake_held(HoldPoint where);

// From the window's thread, with nothing to do: until the game hands over another flip's picture (its thread comes to
// HoldPoint::flip), or `most` is over. At once if one came since the last call.
void wait_for_flip(std::chrono::nanoseconds most);

}  // namespace rr7
