// The system may turn the screen off once the game has waited untouched for a minute (pause_rest.hpp). SDL keeps it lit for
// as long as a game has a window.
#pragma once

#include "qilin/host/pause_rest.hpp"

#include <SDL3/SDL_events.h>  // (not SDL.h: with llvm-mingw it brings <intrin.h>, which clashes with <cpuid.h>)
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>

#include <atomic>
#include <cstdint>

namespace qilin::host {

// Whether the screen may go off now. At every pass of the loop that reads SDL's events, on its thread; the first call with
// `paused` begins to watch for what the player does.
inline bool screen_may_rest(bool paused) {
    static std::atomic<uint64_t> touched{0};
    static PauseRest rest;
    static bool watching = false;
    if (paused && !watching) {
        watching = SDL_AddEventWatch([](void*, SDL_Event* e) {
            switch (e->type) {
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:  // (pushed half over: a resting stick's drift isn't the player)
                if (e->gaxis.value > -16000 && e->gaxis.value < 16000) return true;
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_MOUSE_MOTION:
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_WHEEL:
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
            case SDL_EVENT_JOYSTICK_HAT_MOTION:
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_DID_ENTER_FOREGROUND: break;  // (back from the screen's rest: lit for another minute)
            default: return true;
            }
            touched.store(SDL_GetTicksNS(), std::memory_order_relaxed);
            return true;
        }, nullptr);
    }
    // (Not watching, nobody would say that the player is there.)
    return rest.may(SDL_GetTicksNS(), touched.load(std::memory_order_relaxed), paused && watching);
}

// The same, told to the system when it changes. (Only what this changed is put back.)
inline void rest_screen(bool paused) {
    static bool resting = false;
    if (const bool may = screen_may_rest(paused); may != resting) {
        resting = may;
        if (may) SDL_EnableScreenSaver();
        else SDL_DisableScreenSaver();
    }
}

}  // namespace qilin::host
