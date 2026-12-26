// What the player's controller has printed on its buttons, for the menu's words: an Xbox pad's Back and
// Start are View and Menu since 2013, as a Steam Deck's, and a Nintendo or PlayStation pad has its own.
// The menu calls name_buttons before it draws; text::say then puts the names in.
#pragma once

#include <atomic>

#include <SDL3/SDL.h>

#include "menu_text.hpp"

namespace qilin::text {

// The names on a controller of this kind, or nullptr for an Xbox 360 pad's.
inline const ButtonWords* button_words(SDL_GamepadType type, Uint16 vendor) {
    constexpr Uint16 kValve = 0x28de;
    static constexpr ButtonWords kXbox{"View + Menu", {}},
        kPS5{"Create + Options", {"Cross", "Circle", "Square", "Triangle"}},
        kPS4{"Share + Options", {"Cross", "Circle", "Square", "Triangle"}},
        kPS3{"Select + Start", {"Cross", "Circle", "Square", "Triangle"}}, kSwitch{"(-) + (+)", {"B", "A", "Y", "X"}};
    switch (type) {
        case SDL_GAMEPAD_TYPE_XBOXONE: return &kXbox;
        case SDL_GAMEPAD_TYPE_PS5: return &kPS5;
        case SDL_GAMEPAD_TYPE_PS4: return &kPS4;
        case SDL_GAMEPAD_TYPE_PS3: return &kPS3;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return &kSwitch;
        default: return vendor == kValve ? &kXbox : nullptr;
    }
}

// For the menu's thread, before it draws: the first controller the game has open. (Asked by its number,
// so that it may be unplugged meanwhile.)
inline void name_buttons() {
    const ButtonWords* words = nullptr;
    int count = 0;
    SDL_JoystickID* const all = SDL_GetGamepads(&count);
    for (int i = 0; all && i < count; ++i)
        if (SDL_GetGamepadFromID(all[i])) {
            words = button_words(SDL_GetGamepadTypeForID(all[i]), SDL_GetGamepadVendorForID(all[i]));
            break;
        }
    SDL_free(all);
    g_buttons.store(words, std::memory_order_relaxed);
}

}  // namespace qilin::text
