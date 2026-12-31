// A phone's or tablet's heat, battery saver and motor (phone.hpp).
#include "phone.hpp"

#if defined(__ANDROID__)
#include <android/thermal.h>
#include <jni.h>

#include <SDL3/SDL.h>

#include <atomic>

#include "qilin/host/display.hpp"
#elif defined(QILIN_IOS)
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace rr7::phone {
static_assert(hot_after(false, 3) && hot_after(true, 2) && !hot_after(false, 2) && !hot_after(true, 1));

#if defined(__ANDROID__) || defined(QILIN_IOS)
namespace {
#if defined(__ANDROID__)
std::atomic<bool> g_saving{false};  // the system's battery saver (GameActivity.java says when it changes)
int thermal_status() {
    static AThermalManager* const manager = AThermal_acquireManager();  // (for as long as the program runs)
    return manager ? static_cast<int>(AThermal_getCurrentThermalStatus(manager)) : 0;
}
bool saving() { return g_saving.load(std::memory_order_relaxed); }
#else
id process_info() {
    static const id info = [] {
        const auto type = objc_getClass("NSProcessInfo");
        return type ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(type), sel_registerName("processInfo")) : id{};
    }();
    return info;
}
// thermalState: 0 nominal, 1 fair, 2 serious (Android's severe), 3 critical.
int thermal_status() {
    if (!process_info()) return 0;
    const long state = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(process_info(), sel_registerName("thermalState"));
    return state <= 0 ? 0 : state == 1 ? 1 : static_cast<int>(state) + 1;
}
bool saving() {
    return process_info() && reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(process_info(), sel_registerName("isLowPowerModeEnabled"));
}
#endif
}  // namespace

bool sparing() {
    static bool hot = false;
    hot = hot_after(hot, thermal_status());
    return hot || saving();
}
#endif

#if defined(__ANDROID__)
void tap() {
    static SDL_Haptic* const motor = [] {  // (for as long as the program runs)
        SDL_Haptic* found = nullptr;
        int count = 0;
        SDL_HapticID* const ids = SDL_InitSubSystem(SDL_INIT_HAPTIC) ? SDL_GetHaptics(&count) : nullptr;
        for (int i = 0; ids && i < count && !found; ++i) {
            found = SDL_OpenHaptic(ids[i]);
            if (found && !SDL_InitHapticRumble(found)) SDL_CloseHaptic(found), found = nullptr;
        }
        SDL_free(ids);
        return found;
    }();
    if (motor) SDL_PlayHapticRumble(motor, 0.5f, 20);
}
#endif

}  // namespace rr7::phone

#if defined(__ANDROID__)
extern "C" JNIEXPORT void JNICALL Java_io_github_qilin1066_ridgeracer7_GameActivity_nativeNewSurface(JNIEnv*, jclass) {
    qilin::host::Display::window_has_new_surface();
}
extern "C" JNIEXPORT void JNICALL Java_io_github_qilin1066_ridgeracer7_GameActivity_nativeSaving(JNIEnv*, jclass, jboolean on) {
    rr7::phone::g_saving.store(on != JNI_FALSE, std::memory_order_relaxed);
}
#endif
