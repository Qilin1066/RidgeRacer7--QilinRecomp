// Keep the controller press that dismisses picture preview out of the menu.
#pragma once

#include <SDL3/SDL_events.h>

namespace qilin {

class MenuPreviewInput {
public:
    struct Result {
        bool reveal = false;
        bool consume = false;
    };

    Result update(const SDL_Event& event, bool preview) {
        switch (event.type) {
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (preview && !waiting()) {
                controller_ = event.gbutton.which;
                button_ = event.gbutton.button;
            }
            return {false, preview || waiting()};
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            if (waiting() && controller_ == event.gbutton.which && button_ == event.gbutton.button) {
                clear();
                return {preview, true};
            }
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
        case SDL_EVENT_GAMEPAD_REMAPPED:
            if (waiting() && controller_ == event.gdevice.which) {
                clear();
                return {preview, false};
            }
            break;
        case SDL_EVENT_KEY_DOWN:
            return {preview && !event.key.repeat, preview};
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            return {preview, preview};
        default:
            break;
        }
        return {};
    }

    bool waiting() const { return controller_ != 0; }
    void clear() { controller_ = 0; }

private:
    SDL_JoystickID controller_ = 0;
    Uint8 button_ = 0;
};

}  // namespace qilin
