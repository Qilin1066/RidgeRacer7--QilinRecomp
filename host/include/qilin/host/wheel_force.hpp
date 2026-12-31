#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "qilin/host/wheel_effects.hpp"

namespace qilin::host {

// SDL's steering axis: a positive level comes from the right (as its polar direction of 90 degrees), so it turns the
// wheel to the left.
//
// A short host-driver test, independent of the game's USB bus: it turns the wheel a little to the left. It must be
// started and stopped on the window thread because SDL haptics are not thread safe.
class WheelForceTest {
public:
    enum class Result { started, busy, disconnected, unavailable, unsupported, refused };

    WheelForceTest() = default;
    WheelForceTest(const WheelForceTest&) = delete;
    WheelForceTest& operator=(const WheelForceTest&) = delete;
    ~WheelForceTest() { stop(); }

    static constexpr SDL_HapticEffect effect(bool reverse = false) {
        SDL_HapticEffect pulse{.constant = {}};  // (the whole effect zeroed: {} alone sets only the union's first member)
        pulse.constant.type = SDL_HAPTIC_CONSTANT;
        pulse.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
        pulse.constant.length = 150;
        pulse.constant.level = reverse ? -4096 : 4096;
        return pulse;
    }

    // reverse: for a wheel whose driver has left and right the other way round.
    Result start(SDL_Joystick* wheel, bool reverse = false) {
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
        const auto pulse = effect(reverse);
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

// Plays a game's forces (wheel_effects.hpp) on a wheel, on the window's thread. Every effect sent ends by itself within a
// second unless it is sent again, by the system's or the wheel's own driver, so a program that hangs or dies never leaves
// the wheel pushing. (SDL's own driver for Logitech's wheels ends them on a thread of the program's, which dies with it:
// display.cpp has it off, and where it is all there is, on a Mac, those wheels are given no forces.)
class WheelForcePlayer {
public:
    WheelForcePlayer() = default;
    WheelForcePlayer(const WheelForcePlayer&) = delete;
    WheelForcePlayer& operator=(const WheelForcePlayer&) = delete;
    ~WheelForcePlayer() { close(); }

    static constexpr Uint32 kPushLength = 500, kConditionLength = 1000;  // ms; each is played again at half of it
    static constexpr Uint64 kBetween = 8;                                // ms between two changes of one effect
    static constexpr Uint64 kAskAgain = 5000;                            // ms until an effect refused three times is tried again
    static constexpr bool ends_with_program(Uint16 vendor, bool mac) { return !mac || vendor != 0x046d; }

    // False (closed again) if the wheel can't be given a constant force: SDL_GetError says why, or is empty.
    bool open(SDL_Joystick* wheel) {
        close();
        SDL_ClearError();
#if defined(__APPLE__)
        constexpr bool mac = true;
#else
        constexpr bool mac = false;
#endif
        if (wheel && !ends_with_program(SDL_GetJoystickVendor(wheel), mac)) {
            SDL_SetError("on a Mac a Logitech wheel would go on pushing if the game stopped");
            return false;
        }
        if (!wheel || !SDL_InitSubSystem(SDL_INIT_HAPTIC)) return false;
        haptic_ = SDL_OpenHapticFromJoystick(wheel);
        if (!haptic_) {
            SDL_QuitSubSystem(SDL_INIT_HAPTIC);
            return false;
        }
        features_ = SDL_GetHapticFeatures(haptic_);
        if (!(features_ & SDL_HAPTIC_CONSTANT)) {
            close();
            return false;
        }
        wheel_ = SDL_GetJoystickID(wheel);
        return true;
    }
    bool is_open() const { return haptic_ != nullptr; }
    bool has_spring() const { return (features_ & SDL_HAPTIC_SPRING) != 0; }
    SDL_JoystickID wheel() const { return wheel_; }
    // Effects the driver has refused since the wheel was opened.
    unsigned refused() const { return refused_; }

    // strength: 0 to 1 of the wheel's own most.
    void play(const WheelForces& f, float strength, bool reverse, Uint64 now) {
        if (!haptic_) return;
        strength = std::clamp(strength, 0.0f, 1.0f);
        SDL_HapticEffect e;
        std::memset(&e, 0, sizeof e);  // (all of the union: send compares it whole)
        e.constant.type = SDL_HAPTIC_CONSTANT;
        e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
        e.constant.length = kPushLength;
        e.constant.level = level((reverse ? f.push : -f.push) * strength);
        send(push_, e, e.constant.level != 0, kPushLength, now);
        condition(spring_, SDL_HAPTIC_SPRING, f.spring, strength, now);
        condition(damper_, SDL_HAPTIC_DAMPER, f.damper, strength, now);
        condition(friction_, SDL_HAPTIC_FRICTION, f.friction, strength, now);
    }

    // No force, the wheel kept open.
    void stop() {
        for (Effect* e : {&push_, &spring_, &damper_, &friction_}) {
            if (e->playing) SDL_StopHapticEffect(haptic_, e->id);
            e->playing = false;
        }
    }

    void unplug(SDL_JoystickID id) {
        if (haptic_ && wheel_ == id) close();
    }

    void close() {
        if (!haptic_) return;
        for (Effect* e : {&push_, &spring_, &damper_, &friction_}) {
            if (e->id >= 0) SDL_DestroyHapticEffect(haptic_, e->id);
            *e = {};
        }
        SDL_CloseHaptic(haptic_);
        haptic_ = nullptr;
        features_ = 0;
        wheel_ = 0;
        refused_ = 0;
        SDL_QuitSubSystem(SDL_INIT_HAPTIC);
    }

private:
    struct Effect {
        SDL_HapticEffectID id = -1;
        SDL_HapticEffect sent{};
        bool playing = false;
        Uint64 started = 0, changed = 0;
        unsigned refused = 0;  // in a row
        Uint64 refused_at = 0;
    };

    static Sint16 level(float v) { return std::isfinite(v) ? static_cast<Sint16>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)) : Sint16{0}; }

    void condition(Effect& effect, SDL_HapticEffectType type, const WheelForces::Condition& c, float strength, Uint64 now) {
        if (!(features_ & type)) return;
        SDL_HapticEffect e;
        std::memset(&e, 0, sizeof e);  // (all of the union: send compares it whole)
        e.condition.type = type;
        e.condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
        e.condition.length = kConditionLength;
        const auto saturation = [&](float most) { return static_cast<Uint16>(std::lround(std::clamp(most * strength, 0.0f, 1.0f) * 65535.0f)); };
        e.condition.right_sat[0] = saturation(c.most_right);
        e.condition.left_sat[0] = saturation(c.most_left);
        // (A damper or friction below 0 would drive the wheel on, faster and faster: none instead.)
        const float least = type == SDL_HAPTIC_SPRING ? -1.0f : 0.0f;
        e.condition.right_coeff[0] = level(std::max(c.right, least) * strength);
        e.condition.left_coeff[0] = level(std::max(c.left, least) * strength);
        // (The dead band's whole width, 65535 the whole turn, and its middle.)
        e.condition.deadband[0] = static_cast<Uint16>(std::lround(std::clamp((c.to - c.from) / 2, 0.0f, 1.0f) * 65535.0f));
        e.condition.center[0] = level((c.from + c.to) / 2);
        send(effect, e, c.on && strength > 0, kConditionLength, now);
    }

    void send(Effect& effect, const SDL_HapticEffect& e, bool on, Uint32 length, Uint64 now) {
        if (!on) {
            if (effect.playing) SDL_StopHapticEffect(haptic_, effect.id);
            effect.playing = false;
            return;
        }
        if (effect.refused >= 3) {  // the driver won't have it: asked only now and then
            if (now - effect.refused_at < kAskAgain) return;
            effect.refused = 2;
        }
        if (effect.id < 0) {
            effect.id = SDL_CreateHapticEffect(haptic_, &e);
            // (A wheel that holds one effect or two: the push is what a race is felt by, so the others make room for it.)
            if (effect.id < 0 && &effect == &push_ && make_room(now)) {
                effect.id = SDL_CreateHapticEffect(haptic_, &e);
                if (effect.id < 0) friction_.refused = damper_.refused = spring_.refused = 0;  // (room wasn't it: they come back at once)
            }
            if (effect.id < 0) return refuse(effect, now);
            effect.sent = e;
            effect.changed = now;
        } else if (std::memcmp(&e, &effect.sent, sizeof e) != 0) {
            if (effect.playing && now - effect.changed < kBetween) return;  // (the next call sends what is wanted then)
            if (!SDL_UpdateHapticEffect(haptic_, effect.id, &e)) {
                SDL_DestroyHapticEffect(haptic_, effect.id);  // (made anew at the next call, stopped meanwhile)
                effect.id = -1;
                effect.playing = false;
                return refuse(effect, now);
            }
            effect.sent = e;
            effect.changed = now;
        }
        if (effect.playing && now - effect.started < length / 2) return;
        if (!SDL_RunHapticEffect(haptic_, effect.id, 1)) {
            effect.playing = false;
            std::memset(&effect.sent, 0, sizeof effect.sent);  // (sent whole at the next call: SDL takes a lost wheel back only then)
            return refuse(effect, now);
        }
        effect.playing = true;
        effect.started = now;
        effect.refused = 0;
    }
    // The effects that aren't the push given back, and not asked for again for a while. False if there were none.
    bool make_room(Uint64 now) {
        bool any = false;
        for (Effect* e : {&friction_, &damper_, &spring_}) {
            if (e->id < 0) continue;
            SDL_DestroyHapticEffect(haptic_, e->id);
            *e = {};
            e->refused = 3, e->refused_at = now;
            any = true;
        }
        return any;
    }
    void refuse(Effect& effect, Uint64 now) {
        ++effect.refused;
        effect.refused_at = now;
        ++refused_;
    }

    SDL_Haptic* haptic_ = nullptr;
    Uint32 features_ = 0;
    SDL_JoystickID wheel_ = 0;
    unsigned refused_ = 0;
    Effect push_, spring_, damper_, friction_;
};

}  // namespace qilin::host
