#pragma once

#include <SDL3/SDL.h>

namespace qilin::host {

// A short host-driver test, independent of the game's USB bus. It must be
// started and stopped on the window thread because SDL haptics are not thread safe.
class WheelForceTest {
public:
    enum class Result { started, busy, disconnected, unavailable, unsupported, refused };

    WheelForceTest() = default;
    WheelForceTest(const WheelForceTest&) = delete;
    WheelForceTest& operator=(const WheelForceTest&) = delete;
    ~WheelForceTest() { stop(); }

    static constexpr SDL_HapticEffect effect() {
        SDL_HapticEffect pulse{};
        pulse.constant.type = SDL_HAPTIC_CONSTANT;
        pulse.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
        pulse.constant.length = 150;
        pulse.constant.level = 4096;
        return pulse;
    }

    Result start(SDL_Joystick* wheel) {
        const Uint64 now = SDL_GetTicks();
        poll(now);
        if (haptic_) return Result::busy;
        if (!wheel || !SDL_JoystickConnected(wheel) || SDL_GetJoystickType(wheel) != SDL_JOYSTICK_TYPE_WHEEL)
            return Result::disconnected;
        if (!SDL_InitSubSystem(SDL_INIT_HAPTIC)) return Result::unavailable;
        haptic_ = SDL_OpenHapticFromJoystick(wheel);
        if (!haptic_) {
            SDL_QuitSubSystem(SDL_INIT_HAPTIC);
            return Result::unavailable;
        }
        if (!(SDL_GetHapticFeatures(haptic_) & SDL_HAPTIC_CONSTANT)) {
            stop();
            return Result::unsupported;
        }
        const auto pulse = effect();
        effect_ = SDL_CreateHapticEffect(haptic_, &pulse);
        if (effect_ < 0 || !SDL_RunHapticEffect(haptic_, effect_, 1)) {
            stop();
            return Result::refused;
        }
        wheel_ = SDL_GetJoystickID(wheel);
        until_ = SDL_GetTicks() + pulse.constant.length;
        return Result::started;
    }

    void poll(Uint64 now) {
        if (haptic_ && now >= until_) stop();
    }

    void unplug(SDL_JoystickID id) {
        if (haptic_ && wheel_ == id) stop();
    }

    void stop() {
        if (!haptic_) return;
        if (effect_ >= 0) SDL_DestroyHapticEffect(haptic_, effect_);  // stops it even if another client still has the wheel open
        SDL_CloseHaptic(haptic_);
        haptic_ = nullptr;
        effect_ = -1;
        wheel_ = 0;
        until_ = 0;
        SDL_QuitSubSystem(SDL_INIT_HAPTIC);
    }

private:
    SDL_Haptic* haptic_ = nullptr;
    SDL_HapticEffectID effect_ = -1;
    SDL_JoystickID wheel_ = 0;
    Uint64 until_ = 0;
};

}  // namespace qilin::host
