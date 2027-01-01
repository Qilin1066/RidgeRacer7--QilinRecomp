// A controller reaches the game: a virtual Xbox-layout gamepad (SDL's own
// virtual joystick), connected before the window opens as a player's usually
// is, a second beside it, and one connected later. Each press must show in
// Display::buttons(), and rumble must be renewed while it is on and stop by
// itself when it is no longer asked for.
// Needs a window: skips (exit 77) where there's no display or no Vulkan 1.3
// (with QILIN_REQUIRE_GRAPHICS set, as in CI under Xvfb and Mesa, that is a
// failure instead).
// Runs headless by default: SDL's offscreen video driver (a window that is
// never shown, on a Vulkan headless surface), its keyboard focus given as a
// video driver gives it, so a plain ctest shows nothing and takes no focus;
// where Vulkan has no VK_EXT_headless_surface (most Windows drivers) it skips
// (77). A real window only with QILIN_WINDOW_TESTS=1 or QILIN_REQUIRE_GRAPHICS
// (CI, which has no desktop to disturb, sets them). Billy Hatcher's convention.
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"

namespace {
// Whether the Vulkan loader SDL loaded offers an instance extension.
bool has_instance_extension(const char* name) {
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    const auto list = get ? reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(get(nullptr, "vkEnumerateInstanceExtensionProperties")) : nullptr;
    uint32_t n = 0;
    if (!list || list(nullptr, &n, nullptr) != VK_SUCCESS) return false;
    std::vector<VkExtensionProperties> extensions(n);
    if (list(nullptr, &n, extensions.data()) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::strcmp(extensions[i].extensionName, name) == 0) return true;
    return false;
}
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

// What a virtual pad was last asked to rumble at.
struct Rumble {
    std::atomic<unsigned> calls{0}, level{0};
};

int skipped() { return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77; }  // CI under Xvfb and Mesa: a skip is a failure

SDL_JoystickID attach_pad(const char* name, Rumble* rumble = nullptr) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.vendor_id = 0x045e;  // Microsoft
    desc.product_id = 0x0b12; // Xbox Series controller
    desc.name = name;
    if (rumble) {
        desc.userdata = rumble;
        desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
            auto& state = *static_cast<Rumble*>(data);
            state.level.store(unsigned(low) + high);
            state.calls.fetch_add(1);
            return true;
        };
    }
    return SDL_AttachVirtualJoystick(&desc);
}

// A virtual pad's trigger is a whole axis that SDL maps onto the trigger's half: resting is SDL_JOYSTICK_AXIS_MIN, and
// `travel` (0..32767, as SDL_GetGamepadAxis reads it) is this raw value.
Sint16 trigger(int travel) { return Sint16(travel * 2 - 32768); }

// Poll until the buttons are `want` (events take a pass or two to arrive).
bool reaches(qilin::host::Display& d, uint32_t want) {
    for (int i = 0; i < 50; ++i) {
        d.poll();
        if ((d.buttons() & ~uint32_t(qilin::host::kPadClick)) == want) return true;
        SDL_Delay(5);
    }
    return false;
}
}  // namespace

int main() {
    // A real window only where that is asked for; otherwise the offscreen driver: nothing is shown
    // on somebody's desktop and no focus is taken from it.
    const bool headless = !std::getenv("QILIN_WINDOW_TESTS") && !std::getenv("QILIN_REQUIRE_GRAPHICS");
    if (headless) SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_OVERRIDE);
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::printf("padtest: no display here (%s): skipped\n", SDL_GetError());
        return skipped();
    }
    // The window is Vulkan: skip where there's no Vulkan loader (a macOS
    // runner without MoltenVK), as vktest does, rather than fail to open it.
    if (!SDL_Vulkan_LoadLibrary(nullptr)) {
        std::printf("padtest: no Vulkan here (%s): skipped\n", SDL_GetError());
        return skipped();
    }
    // The offscreen window's surface is VK_EXT_headless_surface, which Mesa's drivers have and most
    // Windows drivers don't: without it Display couldn't make its window (a fatal stop), so a skip.
    if (headless && !has_instance_extension("VK_EXT_headless_surface")) {
        std::puts("padtest: this Vulkan has no headless surface (VK_EXT_headless_surface): skipped "
                  "(QILIN_WINDOW_TESTS=1 uses a real window)");
        SDL_Vulkan_UnloadLibrary();
        return 77;
    }
    SDL_Vulkan_UnloadLibrary();
    const SDL_JoystickID first = attach_pad("Virtual Xbox controller");
    if (!first) {
        std::printf("padtest: SDL has no virtual joysticks here: skipped\n");
        return skipped();
    }
    SDL_Joystick* j = SDL_OpenJoystick(first);
    qilin::host::Display::Options o;
    o.width = 320, o.height = 180;
    qilin::host::Display d(o);  // SDL_Init again: counted, harmless

    namespace h = qilin::host;
    // Nothing is read while another window has the keyboard: the window must have it (a desktop that keeps the focus
    // where it was, with somebody typing elsewhere, can't run this).
    for (int i = 0; i < 200 && !d.focused(); ++i) {
        d.poll();
        SDL_Delay(5);
    }
    if (!d.focused()) {
        std::printf("padtest: the window wasn't given the keyboard's focus: skipped\n");
        return skipped();
    }
    check(reaches(d, 0), "connected before the window: nothing held");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA), "A (south) reaches the game: the pad was opened at start-up");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, true);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    check(reaches(d, h::kPadB | h::kPadRB), "B and RB together");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_EAST, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, -32767);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 32767);
    check(reaches(d, h::kPadLeft | h::kPadRT), "the left stick as the D-pad, the trigger as a button");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(0));
    check(reaches(d, 0), "let go");
    // Near half travel the trigger presses and lets go a little lower (analog.hpp), not at one line: a trigger resting
    // there doesn't chatter.
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(17500));
    check(reaches(d, h::kPadRT), "a trigger past half travel presses");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(15500));
    bool kept = true;
    for (int i = 0; i < 10; ++i) {
        d.poll();
        kept = kept && (d.buttons() & h::kPadRT);
        SDL_Delay(5);
    }
    check(kept, "a held trigger dipping just below half travel stays held");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(12000));
    check(reaches(d, 0), "and lets go further down");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(15500));
    bool idle = true;
    for (int i = 0; i < 10; ++i) {
        d.poll();
        idle = idle && !(d.buttons() & h::kPadRT);
        SDL_Delay(5);
    }
    check(idle, "a released trigger just below half travel doesn't press again");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(0));

    // A second controller beside the first, which is idle (a wheel's base, a virtual pad): it is read too.
    const SDL_JoystickID other = attach_pad("Other virtual controller");
    SDL_Joystick* jo = SDL_OpenJoystick(other);
    SDL_SetJoystickVirtualButton(jo, SDL_GAMEPAD_BUTTON_NORTH, true);
    check(reaches(d, h::kPadY), "a second controller is read, the first idle");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadY | h::kPadA), "both controllers' buttons together");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 8000);    // inside the dead zone
    SDL_SetJoystickVirtualAxis(jo, SDL_GAMEPAD_AXIS_LEFTX, 32767);  // all the way
    bool pushed = false;
    for (int i = 0; i < 50 && !pushed; ++i) {
        d.poll();
        float x = 0, y = 0;
        d.left_stick(x, y);
        pushed = x > 0.99f;
        if (!pushed) SDL_Delay(5);
    }
    check(pushed, "the stick pushed furthest is the one read");
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualAxis(jo, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualButton(jo, SDL_GAMEPAD_BUTTON_NORTH, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    check(reaches(d, 0), "let go of both");
    // Two players: each controller's buttons are its own player's, all of them together what one player gets.
    check(!d.second_player_there() && d.player_of(first) == 1 && d.player_of(other) == 1, "every controller is player one's until two are asked for");
    d.set_second_player(h::SecondPlayer::second_controller);
    check(d.second_player_there() && d.player_of(first) == 1 && d.player_of(other) == 2, "two players: by the order of their first buttons");
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    SDL_SetJoystickVirtualButton(jo, SDL_GAMEPAD_BUTTON_NORTH, true);
    SDL_SetJoystickVirtualAxis(jo, SDL_GAMEPAD_AXIS_LEFTX, 32767);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(32767));
    check(reaches(d, h::kPadA | h::kPadY | h::kPadRight | h::kPadRT), "both press");
    {
        const auto one = d.player_pads(1), two = d.player_pads(2);
        check(one.buttons == (h::kPadA | h::kPadRT) && two.buttons == (h::kPadY | h::kPadRight), "each player's own buttons");
        check(one.right_trigger > 0.99f && one.left_x == 0 && two.right_trigger == 0 && two.left_x > 0.99f, "and stick and trigger");
    }
    SDL_SetJoystickVirtualAxis(jo, SDL_GAMEPAD_AXIS_LEFTX, 0);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, trigger(0));
    SDL_SetJoystickVirtualButton(jo, SDL_GAMEPAD_BUTTON_NORTH, false);
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, false);
    check(reaches(d, 0), "both let go");
    SDL_CloseJoystick(jo);
    SDL_DetachVirtualJoystick(other);
    d.poll();
    check(!d.second_player_there() && d.player_pads(2).buttons == 0, "player two's unplugged");
    const SDL_JoystickID back = attach_pad("Other virtual controller");
    check(reaches(d, 0) && d.second_player_there() && d.player_of(back) == 2 && d.player_of(first) == 1, "connected again: player two's as before");
    SDL_DetachVirtualJoystick(back);
    d.poll();
    d.set_second_player(h::SecondPlayer::none);

    // Unplugged with a button held: the button lets go (a held throttle must not stay on), then another plugged in
    // takes over.
    SDL_SetJoystickVirtualButton(j, SDL_GAMEPAD_BUTTON_SOUTH, true);
    check(reaches(d, h::kPadA), "A held before the controller is unplugged");
    SDL_CloseJoystick(j);
    SDL_DetachVirtualJoystick(first);
    check(reaches(d, 0), "a button held while its controller is unplugged lets go");
    Rumble rumble;
    const SDL_JoystickID second = attach_pad("Second virtual controller", &rumble);
    SDL_Joystick* j2 = SDL_OpenJoystick(second);
    SDL_SetJoystickVirtualButton(j2, SDL_GAMEPAD_BUTTON_START, true);
    check(reaches(d, h::kPadStart), "a controller connected later is used");
    // Rumble: asked for a quarter of a second at a time, again while it stays on, and over when nobody asks.
    d.rumble(true);
    d.poll();
    check(rumble.level.load() > 0, "rumble starts");
    for (int i = 0; i < 12; ++i) {
        d.rumble(true);
        SDL_Delay(40);
        d.poll();
    }
    // (480 ms on, past the quarter second one request lasts. SDL only extends the time when the strength is unchanged,
    // so the pad is not told again: its level is what shows the rumble going on.)
    check(rumble.level.load() > 0, "rumble that stays on is renewed past one request's time");
    for (int i = 0; i < 100 && rumble.level.load(); ++i) {
        SDL_Delay(5);
        d.poll();
    }
    check(rumble.level.load() == 0, "rumble stops by itself when it is no longer asked for");
    d.rumble(true);
    d.poll();
    d.rumble(false);
    d.poll();
    check(rumble.level.load() == 0, "rumble turned off stops at once");
    SDL_CloseJoystick(j2);

    {
        // A phone's or tablet's app sent to the background and back: SDL tells only its event watches, which may be all the
        // app still runs. (Those calls are its own, on every system.)
        int steps = 0;
        d.set_background_step([&] { ++steps; });
        SDL_OnApplicationWillEnterBackground();
        SDL_OnApplicationDidEnterBackground();
        check(d.in_background() && steps == 1, "leaving the front: what is only in memory is kept at once, and once");
        d.poll();
        check(d.in_background(), "... and it is still away after the next poll");
        SDL_OnApplicationWillEnterForeground();
        SDL_OnApplicationDidEnterForeground();
        check(!d.in_background(), "in front again");
        d.poll();
        check(!d.in_background() && steps == 1, "... and after the next poll");
        d.set_background_step({});
        // Out of memory, told to the watches only too, and from a thread that isn't the window's on Android.
        check(!d.take_low_memory(), "memory enough");
        std::thread(SDL_OnApplicationDidReceiveMemoryWarning).join();
        check(d.take_low_memory() && !d.take_low_memory(), "the system out of memory: told, once");
    }

    std::printf("padtest: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
