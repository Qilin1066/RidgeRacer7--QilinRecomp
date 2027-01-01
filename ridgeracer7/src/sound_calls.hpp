// What the window's side asks of the sound (audio.cpp) beyond machine.hpp's volume and shape: another device, and a sound
// to hear the settings by. From any thread, at any time, also while the game is paused.
#pragma once

#include <string>

namespace rr7 {

// The device the game plays on, by its name ("": the system's default). It is opened aside, and the one in use plays on
// until it has. Nothing is done when it is the one asked for last.
void set_audio_device(const std::string& name);
// Three short notes, left, right and both, with the volume, mono, balance, night mode and device as they are set. Asked
// for again while they play: from the start.
void play_test_sound();
// How long a pause lasts before the device is closed (five minutes; for the test).
void set_audio_rest_after(unsigned ms);

}  // namespace rr7
