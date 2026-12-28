#include "qilin/host/wheel_force.hpp"

#include <cstdio>
#include <cstdlib>

struct SDL_Joystick {
    SDL_JoystickID id;
    SDL_JoystickType type;
    bool connected;
};
struct SDL_Haptic {};

namespace {
using Test = qilin::host::WheelForceTest;
SDL_Haptic device;
Uint64 ticks = 0;
int references = 0;
int opened = 0;
int played = 0;
int effects = 0;
bool constant_force = true;
bool open_ok = true;
bool play_ok = true;

void expect(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

void expect_closed(const char* message) { expect(references == 0 && opened == 0 && effects == 0, message); }
}

// Stand in for the device driver so the lifecycle test never moves a physical wheel.
Uint64 SDLCALL SDL_GetTicks() { return ticks; }
bool SDLCALL SDL_JoystickConnected(SDL_Joystick* joystick) { return joystick->connected; }
SDL_JoystickType SDLCALL SDL_GetJoystickType(SDL_Joystick* joystick) { return joystick->type; }
SDL_JoystickID SDLCALL SDL_GetJoystickID(SDL_Joystick* joystick) { return joystick->id; }
bool SDLCALL SDL_InitSubSystem(SDL_InitFlags flags) {
    expect(flags == SDL_INIT_HAPTIC, "The test should acquire only the haptic subsystem");
    ++references;
    return true;
}
void SDLCALL SDL_QuitSubSystem(SDL_InitFlags flags) {
    expect(flags == SDL_INIT_HAPTIC && opened == 0 && references == 1, "Release haptics after closing the device");
    --references;
}
SDL_Haptic* SDLCALL SDL_OpenHapticFromJoystick(SDL_Joystick* joystick) {
    expect(joystick->id == 42 && joystick->type == SDL_JOYSTICK_TYPE_WHEEL, "Only the selected wheel may receive force");
    if (!open_ok) return nullptr;
    ++opened;
    return &device;
}
Uint32 SDLCALL SDL_GetHapticFeatures(SDL_Haptic*) { return constant_force ? SDL_HAPTIC_CONSTANT : SDL_HAPTIC_LEFTRIGHT; }
SDL_HapticEffectID SDLCALL SDL_CreateHapticEffect(SDL_Haptic*, const SDL_HapticEffect* effect) {
    expect(effect->constant.type == SDL_HAPTIC_CONSTANT, "Test must use steering force, separate from rumble");
    expect(effect->constant.direction.type == SDL_HAPTIC_STEERING_AXIS, "The force must act on the steering axis");
    expect(effect->constant.length <= 200 && effect->constant.level <= 4096, "The pulse must be short and bounded");
    ++effects;
    return 3;
}
bool SDLCALL SDL_RunHapticEffect(SDL_Haptic*, SDL_HapticEffectID id, Uint32 iterations) {
    expect(id == 3 && iterations == 1, "Play the selected effect exactly once");
    ++played;
    return play_ok;
}
void SDLCALL SDL_CloseHaptic(SDL_Haptic* haptic) {
    expect(haptic == &device && opened == 1 && effects == 0, "Destroy the test effect before closing the device");
    --opened;
}
void SDLCALL SDL_DestroyHapticEffect(SDL_Haptic* haptic, SDL_HapticEffectID id) {
    expect(haptic == &device && id == 3 && effects == 1, "Destroy only the effect the test owns");
    --effects;
}

int main() {
    SDL_Joystick wheel{42, SDL_JOYSTICK_TYPE_WHEEL, true};
    SDL_Joystick pad{43, SDL_JOYSTICK_TYPE_GAMEPAD, true};
    Test test;
    expect(test.start(&pad) == Test::Result::disconnected, "Reject controller rumble devices");
    expect_closed("Controller rejection must leave haptics closed");

    open_ok = false;
    expect(test.start(&wheel) == Test::Result::unavailable, "Report failure to open the wheel");
    expect_closed("Open failure must release SDL");
    open_ok = true;
    constant_force = false;
    expect(test.start(&wheel) == Test::Result::unsupported, "Reject wheels with no constant force");
    expect(played == 0, "No unsupported effect may be played");
    expect_closed("Unsupported effects must close the device");
    constant_force = true;
    play_ok = false;
    expect(test.start(&wheel) == Test::Result::refused, "Report the driver's refusal to play the effect");
    expect_closed("Playback failure must close the device and its effect");
    play_ok = true;

    ticks = 1000;
    expect(test.start(&wheel) == Test::Result::started, "Start a single pulse on the selected wheel");
    expect(test.start(&wheel) == Test::Result::busy && played == 2, "Refuse overlapping pulses");
    test.poll(ticks + Test::effect().constant.length - 1);
    expect(opened == 1, "Keep the pulse until its deadline");
    test.poll(ticks + Test::effect().constant.length);
    expect_closed("Close the wheel immediately after its deadline");

    expect(test.start(&wheel) == Test::Result::started, "Restart the test after the previous pulse");
    test.unplug(pad.id);
    expect(opened == 1, "Unplugging a different controller must not cancel the test");
    test.unplug(wheel.id);
    expect_closed("Unplugging the selected wheel must stop the pulse");
    wheel.connected = false;
    expect(test.start(&wheel) == Test::Result::disconnected, "Reject a disconnected wheel");
    wheel.connected = true;

    expect(test.start(&wheel) == Test::Result::started, "Start a pulse before closing the menu");
    test.stop();
    expect_closed("Closing the menu must release the effect immediately");
    {
        Test leaving;
        expect(leaving.start(&wheel) == Test::Result::started, "Start a pulse before destroying the display");
    }
    expect_closed("Destruction must release the effect and SDL");
}
