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
#include <cmath>
#include <string>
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
    // (A controller's first press is compared with the others' for a moment: Steam's second self of one takes no place.)
    for (int i = 0; i < 20; ++i) d.poll(), SDL_Delay(5);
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

    SDL_DetachVirtualJoystick(second);
    d.poll();
    {
        // What the player is told of them: the one just unplugged had been used, and its name is known.
        const auto news = d.take_pad_news();
        check(!news.empty() && news.back().kind == h::PadNews::Kind::lost && !news.back().name.empty() && news.back().idle_ms < 60000 &&
                  d.take_pad_news().empty(), "a controller that goes is told of, once, with when it was last used");
        check(d.last_pad() == 0 && !d.pads_used_within(60000), "none is there to have been used");
        SDL_VirtualJoystickDesc odd;
        SDL_INIT_INTERFACE(&odd);
        odd.type = SDL_JOYSTICK_TYPE_UNKNOWN, odd.naxes = 1, odd.nbuttons = 4, odd.name = "Odd controller";
        const SDL_JoystickID strange = SDL_AttachVirtualJoystick(&odd);
        for (int i = 0; i < 5; ++i) d.poll();
        const auto known = d.take_pad_news();
        check(known.size() == 1 && known[0].kind == h::PadNews::Kind::unknown && known[0].name == "Odd controller", "one whose buttons aren't known: said as it is plugged in");
        check(d.unusable_pads().size() == 1 && d.has_joystick(), "and listed");
        SDL_DetachVirtualJoystick(strange);
        d.poll();
    }
    {
        // A steering wheel whose driver says nothing true of its pedals until the first report (they rest at the top).
        SDL_VirtualJoystickDesc wheel;
        SDL_INIT_INTERFACE(&wheel);
        wheel.type = SDL_JOYSTICK_TYPE_WHEEL, wheel.naxes = 4, wheel.nbuttons = 12, wheel.nhats = 1, wheel.name = "Virtual wheel";
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&wheel);
        SDL_Joystick* const w = SDL_OpenJoystick(id);
        float gas = 0, brake = 0, left = 0, right = 0, x = 0, y = 0;
        const auto settle = [&] {
            for (int i = 0; i < 5; ++i) d.poll();
            d.pedals(gas, brake), d.triggers(left, right), d.left_stick(x, y);
        };
        settle();
        for (const int axis : {1, 2, 3}) SDL_SetJoystickVirtualAxis(w, axis, 32767);
        settle();
        check(d.has_wheel() && gas == 0 && brake == 0, "a wheel's first report says where its pedals rest: nothing pressed");
        SDL_SetJoystickVirtualAxis(w, 1, -32768);
        settle();
        check(gas > 0.99f && brake == 0, "its first pedal is the gas");
        SDL_SetJoystickVirtualButton(w, 6, true);
        settle();
        check(right == 1 && left == 0 && (d.buttons() & h::kPadRT), "its seventh button is R2, held all the way");
        SDL_SetJoystickVirtualButton(w, 6, false);
        SDL_SetJoystickVirtualAxis(w, 0, 16384);
        settle();
        check(x > 0.49f && x < 0.51f && right == 0, "half turned: half the lock");
        d.set_wheel("", 50);
        settle();
        check(x > 0.99f, "with half of its turn for full lock: all of it");
        // The page that tests the controllers: what the game is given, not what SDL's layout says.
        const auto tested = [&] {
            for (const h::PadShown& one : d.pads_shown())
                if (one.id == id) return one;
            return h::PadShown{};
        };
        check(SDL_GetGamepadAxis(SDL_GetGamepadFromID(id), SDL_GAMEPAD_AXIS_LEFTX) < 17000 && tested().x[0] > 0.99f, "and the test page shows full lock, not half");
        check(tested().wheel && tested().ring == 0, "with no dead zone round it");
        check(d.menu_pads().empty() && d.pads_used_within(60000) && d.last_pad() == id, "it doesn't move about the menu");
        // Shown by the player: the third axis is the gas, the first the brake.
        d.learn_pedals(true);
        const auto push = [&](int axis) {
            for (const int to : {0, -32768, 0, 32767}) SDL_SetJoystickVirtualAxis(w, axis, static_cast<Sint16>(to)), settle();
        };
        push(1);
        for (int i = 0; i < 60 && d.pedal_step() == h::PedalStep::let_go; ++i) SDL_Delay(25), d.poll();
        push(3), push(1);
        check(d.pedal_step() == h::PedalStep::done, "the pedals shown one after the other");
        d.set_wheel(d.learnt_pedals(), 100);
        SDL_SetJoystickVirtualAxis(w, 3, -32768);
        settle();
        check(gas > 0.99f && brake == 0, "the pedal shown first is the gas now");
        check(SDL_GetGamepadAxis(SDL_GetGamepadFromID(id), SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) == 0 && tested().bars[1] > 0.99f && tested().bars[0] == 0,
              "and the test page shows it, where SDL's layout has nothing");
        SDL_CloseJoystick(w);
        SDL_DetachVirtualJoystick(id);
        d.poll();
        d.set_wheel("", 100);

        // The forms a Logitech G27 comes in, by its makers' numbers (SDL's list), its values as its driver gives them.
        using Is = h::AxesShown::Is;
        struct Form {
            const char* name;
            Uint16 product;
            int axes;
            std::vector<Sint16> rest;       // in the first report (128: the middle; a virtual axis isn't heard of at 0)
            int gas, gas_down, brake, brake_down;
            h::WheelNote note;
            const char* layout = nullptr;   // somebody else's, known before the wheel is connected
        };
#ifdef _WIN32
        constexpr int kGas = 1, kBrake = 2;
#else
        constexpr int kGas = 2, kBrake = 3;
#endif
        const Form forms[] = {
            {"G27, pedals apart", 0xc29b, 4, {0, 32767, 32767, 32767}, kGas, -32768, kBrake, -32768, h::WheelNote::none},
            {"G27, combined pedals", 0xc29b, 5, {0, 128, 32767, 32767, 32767}, 1, -32768, 1, 32767, h::WheelNote::none},
            {"G27 in its compatibility mode", 0xc294, 2, {0, 0}, 1, -32768, 1, 32767, h::WheelNote::compatibility},
            {"Driving Force GT", 0xc29a, 3, {0, 32767, 32767}, 1, -32768, 2, -32768, h::WheelNote::none},
            {"G25, a layout without pedals", 0xc299, 3, {0, 32767, 32767}, 1, -32768, 2, -32768, h::WheelNote::none, "leftx:a0,a:b0,righttrigger:b7,"},
        };
        for (const Form& form : forms) {
            SDL_VirtualJoystickDesc one;
            SDL_INIT_INTERFACE(&one);
            one.type = SDL_JOYSTICK_TYPE_WHEEL, one.naxes = static_cast<Uint16>(form.axes), one.nbuttons = 12, one.nhats = 1, one.name = form.name;
            one.vendor_id = 0x046d, one.product_id = form.product;
            SDL_JoystickID at = SDL_AttachVirtualJoystick(&one);
            if (form.layout) {
                char guid[33]{};
                SDL_GUIDToString(SDL_GetJoystickGUIDForID(at), guid, sizeof guid);
                SDL_DetachVirtualJoystick(at), d.poll();
                SDL_AddGamepadMapping((std::string(guid) + "," + form.name + "," + form.layout).c_str());
                at = SDL_AttachVirtualJoystick(&one);
            }
            SDL_Joystick* const driven = SDL_OpenJoystick(at);
            settle();
            SDL_Delay(1100);  // (opened, and not touched for a while)
            settle();
            for (int axis = 1; axis < form.axes; ++axis) SDL_SetJoystickVirtualAxis(driven, axis, form.rest[static_cast<size_t>(axis)]);
            settle();
            const auto said = [&](const char* what) { return std::string(form.name) + ": " + what; };
            check(gas == 0 && brake == 0, said("at rest").c_str());
            const auto press = [&](int axis, int down) {
                const int rest = form.rest[static_cast<size_t>(axis)];
                for (int i = 1; i <= 4; ++i) SDL_SetJoystickVirtualAxis(driven, axis, static_cast<Sint16>(rest + (down - rest) * i / 4)), settle();
            };
            press(form.gas, form.gas_down);
            check(gas > 0.99f && brake == 0, said("the gas").c_str());
            press(form.gas, form.rest[static_cast<size_t>(form.gas)]);
            SDL_SetJoystickVirtualAxis(driven, form.gas, form.rest[static_cast<size_t>(form.gas)]), settle();
            press(form.brake, form.brake_down);
            check(gas == 0 && brake > 0.99f, said("the brake").c_str());
            const auto shown = d.axes_shown();
            check(shown.size() == 1 && shown[0].axes.size() == static_cast<size_t>(form.axes) && shown[0].pedal_moved && shown[0].note == form.note &&
                      shown[0].axes[0].is == Is::wheel && shown[0].axes[static_cast<size_t>(form.brake)].is == (form.gas == form.brake ? Is::both : Is::brake) &&
                      std::fabs(shown[0].axes[static_cast<size_t>(form.brake)].at - static_cast<float>(form.brake_down + 32768) / 65535.0f) < 0.01f,
                  said("every axis on the page, and what it is").c_str());
            SDL_CloseJoystick(driven);
            SDL_DetachVirtualJoystick(at);
            d.poll();
        }
    }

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
