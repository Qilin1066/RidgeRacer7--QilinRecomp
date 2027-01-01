// The controllers' buttons and sticks for the menu, given to ImGui here and not by its SDL backend: that reads them while
// another window is in front too, takes a stick past a quarter of its way for pressed whatever dead zone the player has given
// it, and a wheel's axes for a stick, where a wheel rests as it was left. One event a key and frame: ImGui takes one change of
// a key a frame, and two (pressed by the one, let go by the other) made a queue that never ended.
#pragma once

#include <SDL3/SDL_gamepad.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <span>

#include "imgui.h"

namespace rr7 {

struct MenuPad {
    uint32_t buttons = 0;  // bit SDL_GamepadButton
    std::array<float, SDL_GAMEPAD_AXIS_COUNT> axes{};  // -1 to 1
    bool wheel = false;    // its buttons and D-pad alone
};

inline MenuPad read_menu_pad(SDL_Gamepad* pad, bool wheel) {
    MenuPad now{0, {}, wheel};
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
        if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b))) now.buttons |= 1u << b;
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) now.axes[static_cast<size_t>(a)] = static_cast<float>(SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(a))) / 32767.0f;
    return now;
}

class MenuPads {
public:
    // Before ImGui::NewFrame. `front`: the game's window has the keyboard. What is held while it hasn't counts once it is let go
    // and pressed again. `dead_zone`: the player's, 0 to 1.
    void feed(ImGuiIO& io, std::span<const MenuPad> pads, bool front, float dead_zone) {
        if (pads.empty()) io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        else io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        size_t key = 0;
        const auto give = [&](ImGuiKey to, float value, bool analog) {
            const bool down = value > 0.1f;
            if (!down) waits_.reset(key);
            else if (!front) waits_.set(key);
            const bool counts = down && !waits_.test(key);
            ++key;
            if (analog) io.AddKeyAnalogEvent(to, counts, counts ? value : 0.0f);
            else io.AddKeyEvent(to, counts);
        };
        for (const auto& [to, button] : kButtons) {
            bool down = false;
            for (const MenuPad& pad : pads) down = down || ((pad.buttons >> button) & 1u);
            give(to, down ? 1.0f : 0.0f, false);
        }
        for (const auto& [to, axis, sign] : kAxes) {
            // (The backend's quarter at the least. What SDL gives a trigger begins at nothing.)
            const float from = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ? 0.0f : std::clamp(dead_zone, 0.244f, 0.9f);
            float most = 0;
            for (const MenuPad& pad : pads)
                if (!pad.wheel) most = std::max(most, std::clamp((pad.axes[static_cast<size_t>(axis)] * sign - from) / (1.0f - from), 0.0f, 1.0f));
            give(to, most, true);
        }
    }

private:
    struct Button {
        ImGuiKey to;
        SDL_GamepadButton button;
    };
    struct Axis {
        ImGuiKey to;
        SDL_GamepadAxis axis;
        float sign;
    };
    static constexpr Button kButtons[] = {
        {ImGuiKey_GamepadStart, SDL_GAMEPAD_BUTTON_START}, {ImGuiKey_GamepadBack, SDL_GAMEPAD_BUTTON_BACK},
        {ImGuiKey_GamepadFaceLeft, SDL_GAMEPAD_BUTTON_WEST}, {ImGuiKey_GamepadFaceRight, SDL_GAMEPAD_BUTTON_EAST},
        {ImGuiKey_GamepadFaceUp, SDL_GAMEPAD_BUTTON_NORTH}, {ImGuiKey_GamepadFaceDown, SDL_GAMEPAD_BUTTON_SOUTH},
        {ImGuiKey_GamepadDpadLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {ImGuiKey_GamepadDpadRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {ImGuiKey_GamepadDpadUp, SDL_GAMEPAD_BUTTON_DPAD_UP}, {ImGuiKey_GamepadDpadDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {ImGuiKey_GamepadL1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {ImGuiKey_GamepadR1, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {ImGuiKey_GamepadL3, SDL_GAMEPAD_BUTTON_LEFT_STICK}, {ImGuiKey_GamepadR3, SDL_GAMEPAD_BUTTON_RIGHT_STICK}};
    static constexpr Axis kAxes[] = {
        {ImGuiKey_GamepadL2, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1}, {ImGuiKey_GamepadR2, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1},
        {ImGuiKey_GamepadLStickLeft, SDL_GAMEPAD_AXIS_LEFTX, -1}, {ImGuiKey_GamepadLStickRight, SDL_GAMEPAD_AXIS_LEFTX, 1},
        {ImGuiKey_GamepadLStickUp, SDL_GAMEPAD_AXIS_LEFTY, -1}, {ImGuiKey_GamepadLStickDown, SDL_GAMEPAD_AXIS_LEFTY, 1},
        {ImGuiKey_GamepadRStickLeft, SDL_GAMEPAD_AXIS_RIGHTX, -1}, {ImGuiKey_GamepadRStickRight, SDL_GAMEPAD_AXIS_RIGHTX, 1},
        {ImGuiKey_GamepadRStickUp, SDL_GAMEPAD_AXIS_RIGHTY, -1}, {ImGuiKey_GamepadRStickDown, SDL_GAMEPAD_AXIS_RIGHTY, 1}};
    std::bitset<std::size(kButtons) + std::size(kAxes)> waits_;  // held since the window was behind another
};

}  // namespace rr7
