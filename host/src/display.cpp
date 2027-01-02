// The window and presentation (display.hpp).
//
// Each present draws into the window's image (or, headless, the target)
// with dynamic rendering: black, then the picture through its look in the
// rectangle the scaling gives, then the overlay. One present is in flight at
// a time (the fence is waited for before the next is recorded). Descriptor
// updates take place between submissions.
#include "qilin/host/game_mode.hpp"
#include "qilin/host/display.hpp"
#include "swapchain.hpp"
#include "vulkan_list.hpp"
#include "post.hpp"
#include "qilin/host/analog.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/show_watch.hpp"
#include "qilin/host/wheel.hpp"
#include "qilin/host/wheel_force.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#if defined(__linux__) && !defined(__ANDROID__)
#include <unistd.h>
#endif

#include "qilin/host/layout.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/host/driver_ahead.hpp"
#include "qilin/host/window_place.hpp"
#include "shaders.inc"

namespace qilin::host {

namespace {
bool accepts_event(const SDL_Event& event, SDL_WindowID window) {
    if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)
        return event.window.windowID == window;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return event.key.windowID == window;
    case SDL_EVENT_TEXT_INPUT: return event.text.windowID == window;
    case SDL_EVENT_TEXT_EDITING: return event.edit.windowID == window;
    case SDL_EVENT_TEXT_EDITING_CANDIDATES: return event.edit_candidates.windowID == window;
    case SDL_EVENT_MOUSE_MOTION: return event.motion.windowID == window;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return event.button.windowID == window;
    case SDL_EVENT_MOUSE_WHEEL: return event.wheel.windowID == window;
    default: return true;
    }
}

constexpr VkFormat kFrameFormat = VK_FORMAT_R8G8B8A8_UNORM;

#if !defined(QILIN_IOS)
VkSurfaceKHR make_sdl_surface(VkInstance instance, void* window) {
    VkSurfaceKHR s = VK_NULL_HANDLE;
    if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, &s))
        die("cannot create a Vulkan surface for the window: %s", SDL_GetError());
    return s;
}
#else
// iPadOS and iOS: the window is a Metal one, and its surface is made from its layer here, so SDL never looks for a
// Vulkan library of its own (MoltenVK is linked in, and SDL's search would find volk's names first).
SDL_MetalView g_metal_view = nullptr;
VkSurfaceKHR make_metal_surface(VkInstance instance, void* window) {
    if (!g_metal_view) g_metal_view = SDL_Metal_CreateView(static_cast<SDL_Window*>(window));  // (kept: a lost surface is made again from it)
    if (!g_metal_view) die("cannot make a Metal view for the window: %s", SDL_GetError());
    VkMetalSurfaceCreateInfoEXT ci{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
    ci.pLayer = static_cast<const CAMetalLayer*>(SDL_Metal_GetLayer(g_metal_view));
    if (!ci.pLayer) die("the window's Metal view has no layer: %s", SDL_GetError());
    VkSurfaceKHR s = VK_NULL_HANDLE;
    check(vkCreateMetalSurfaceEXT(instance, &ci, nullptr, &s), "vkCreateMetalSurfaceEXT");
    return s;
}
#endif

// Tests: QILIN_TEST_SURFACE_LOST=<n>[,<n>...] finds the window's surface lost as its n-th image is asked for (from 1).
bool lose_surface_now() {
    static const char* const asked = std::getenv("QILIN_TEST_SURFACE_LOST");
    if (!asked) return false;
    static long images = 0;
    ++images;
    for (const char* v = asked; *v;) {
        char* end = nullptr;
        if (std::strtol(v, &end, 10) == images) return true;
        if (end == v) return false;
        v = *end == ',' ? end + 1 : end;
    }
    return false;
}

void need_format(const Gpu& gpu, VkFormat f, VkFormatFeatureFlags want, const char* what) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
    if ((p.optimalTilingFeatures & want) != want) die("%s: the GPU can't use format %d for that", what, static_cast<int>(f));
}

struct Push {
    float lines[2];
    float scanlines, mask;
    float rows[3][4];  // the player's own colours (picture.hpp: Colours)
    float power;
};

VkShaderModule module(const Gpu& gpu, const uint32_t* words, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = words;
    VkShaderModule m;
    check(vkCreateShaderModule(gpu.device, &ci, nullptr, &m), "vkCreateShaderModule");
    return m;
}

std::atomic<bool> g_new_surface{false};  // (window_has_new_surface)

// What the console says about controllers, so a player can see what SDL found.
// (Into the log too, through note: on standard error only, it never reached ridgeracer7.log, which F9's capture and bug
// reports carry, and a game started from the launcher has no console to see it in.)
void say(const char* format, ...) {
    char text[1024];
    va_list a;
    va_start(a, format);
    std::vsnprintf(text, sizeof text, format, a);
    va_end(a);
    note("ridgeracer7: %s", text);
}

// Every joystick SDL sees, and whether it knows its layout (a gamepad).
void list_controllers() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&n);
    if (n == 0) say("controllers: none found (keyboard and mouse only). One plugged in later is picked up.");
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetJoystickNameForID(ids[i]);
        say("controllers: \"%s\" (vendor %04x, product %04x)%s", name ? name : "?", SDL_GetJoystickVendorForID(ids[i]),
            SDL_GetJoystickProductForID(ids[i]),
            SDL_IsGamepad(ids[i]) ? "" : ": SDL doesn't know its button layout, so it can't be used as a pad (a gamecontrollerdb.txt with a "
                                         "line for it, put in the game's data folder, gives it one)");
    }
    SDL_free(ids);
}

// The displays by name, two of one name (a pair of the same monitor) told apart by a number: the second couldn't be
// chosen, and the first was used for either.
std::vector<std::string> display_names(std::vector<SDL_DisplayID>& ids) {
    std::vector<std::string> names;
    ids.clear();
    int n = 0;
    if (SDL_DisplayID* list = SDL_GetDisplays(&n)) {
        for (int i = 0; i < n; ++i) {
            const char* name = SDL_GetDisplayName(list[i]);
            ids.push_back(list[i]);
            names.emplace_back(name ? name : "");
        }
        SDL_free(list);
    }
    number_display_names(names, "Display");
    return names;
}

SDL_DisplayID display_named(const std::string& name) {
    if (name.empty()) return SDL_GetPrimaryDisplay();
    SDL_DisplayID found = 0;
    std::vector<SDL_DisplayID> ids;
    const std::vector<std::string> names = display_names(ids);
    for (size_t i = 0; i < names.size() && !found; ++i)
        if (names[i] == name) found = ids[i];
    if (!found) {
        note("the settings' display \"%s\" isn't connected: using the main one", name.c_str());
        return SDL_GetPrimaryDisplay();
    }
    return found;
}

// A display's usable area, in the window system's units (points on a scaled desktop); empty where it can't say.
WindowArea usable_area(SDL_DisplayID id) {
    SDL_Rect usable{};
    if (!id || !SDL_GetDisplayUsableBounds(id, &usable)) return {};
    return {usable.x, usable.y, usable.w, usable.h};
}

}  // namespace

namespace {
struct Map {
    SDL_GamepadButton sdl;
    uint32_t bit;
};
static constexpr Map kGamepadButtons[] = {
    {SDL_GAMEPAD_BUTTON_DPAD_UP, kPadUp},         {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kPadDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kPadLeft},     {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kPadRight},
    {SDL_GAMEPAD_BUTTON_SOUTH, kPadA},            {SDL_GAMEPAD_BUTTON_EAST, kPadB},
    {SDL_GAMEPAD_BUTTON_WEST, kPadX},             {SDL_GAMEPAD_BUTTON_NORTH, kPadY},
    {SDL_GAMEPAD_BUTTON_START, kPadStart},        {SDL_GAMEPAD_BUTTON_BACK, kPadBack},
    {SDL_GAMEPAD_BUTTON_GUIDE, kPadGuide},        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kPadLB},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kPadRB},  {SDL_GAMEPAD_BUTTON_LEFT_STICK, kPadL3},
    {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kPadR3},     {SDL_GAMEPAD_BUTTON_MISC1, kPadMisc},
    {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, kPadP1},   {SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, kPadP2},
    {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, kPadP3},   {SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, kPadP4},
    {SDL_GAMEPAD_BUTTON_TOUCHPAD, kPadTouchpad},
};
}  // namespace

// The bit of a pad's button, 0 for none. (A wheel's buttons 6 and 7 are L2 and R2, held all the way: wheel.hpp gives them
// these two names, which are other things on a pad.)
static uint32_t button_bit(int button, bool wheel) {
    if (wheel && button == SDL_GAMEPAD_BUTTON_MISC2) return kPadLT;
    if (wheel && button == SDL_GAMEPAD_BUTTON_MISC3) return kPadRT;
    for (const Map& m : kGamepadButtons)
        if (m.sdl == button) return m.bit;
    return 0;
}

struct Display::Impl {
    std::array<bool, SDL_SCANCODE_COUNT> tapped_keys{};
    std::array<uint32_t, SDL_SCANCODE_COUNT> key_order{};  // each key's last press, counted
    uint32_t key_presses = 0;
    std::array<bool, SDL_SCANCODE_COUNT> consumed_keys{};
    SDL_MouseButtonFlags consumed_mouse = 0;
    SDL_MouseButtonFlags menu_mouse_buttons = 0;
    uint32_t menu_pad_buttons = 0;

    // A picture to show: drawn by the caller (image), or uploaded (null: frame, or frame2 for the second).
    struct Src {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0;
        float aspect = 16.0f / 9.0f;
        uint32_t lines = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bool operator==(const Src&) const = default;
    };
    Options options;
    Picture picture;
    SDL_Window* window = nullptr;
    // The system's cursor hides after three seconds without the mouse over the focused window.
    uint64_t cursor_activity_at = 0;
    bool cursor_idle_hidden = false;
    void show_idle_cursor(bool hidden) {
        if (hidden == cursor_idle_hidden) return;
        if (hidden ? SDL_HideCursor() : SDL_ShowCursor()) cursor_idle_hidden = hidden;
    }
    void cursor_activity() {
        cursor_activity_at = SDL_GetTicks();
        show_idle_cursor(false);
    }
    void update_idle_cursor(bool has_focus) {
        const uint64_t now = SDL_GetTicks();
        const bool over = has_focus && SDL_GetMouseFocus() == window;
        const bool held = SDL_GetMouseState(nullptr, nullptr) != 0;
        if (!over || held || mouse_captured) cursor_activity_at = now;
        show_idle_cursor(over && !held && !mouse_captured && now - cursor_activity_at >= 3000);
    }
    Gpu gpu;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkSemaphore> rendered;  // one per swapchain image
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    Buffer staging;
    Image frame;      // the uploaded frame
    Buffer staging2;  // the second picture's, when it's uploaded
    Image frame2;
    Image target;     // headless: what's presented
    Buffer readback;  // allocated on the first capture of the fixed-size headless target
    bool readback_current = false, readback_coherent = true;
    bool need_rebuild = false;
    bool vsync_built = true;  // the present mode the swapchain has
    bool variable_refresh_built = false;
    bool fullscreen_changed = false;  // (take_fullscreen_changed)
    // Rebuilds for a suboptimal swapchain since the window last changed size:
    // a few, then it is used as it is (a surface that stays suboptimal would
    // otherwise cost a rebuild, with a wait for the GPU, every frame).
    unsigned suboptimal_rebuilds = 0;
    unsigned surfaces_lost = 0;  // in a row, without a present between
    std::chrono::steady_clock::time_point surface_lost_at{}, losing_since{};  // the last loss, and the first of the row
    bool acquire_stuck = false;  // the last acquire got no image in time (show)
    ShowWatch show_watch;        // pictures that don't reach the window, said in the log
    void not_shown(const char* why) {
        if (SDL_GetWindowFlags(window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) {
            counting = false;  // (the time until the window is back isn't a frame's: it was F3's worst for 20 s)
            return show_watch.idle();
        }
        if (const std::string said = show_watch.missed(std::chrono::steady_clock::now(), why); !said.empty()) note("window: %s", said.c_str());
    }
    std::chrono::steady_clock::time_point hidden_next{};  // minimised: the next present's time
    // iPadOS and Android: the app isn't in front (in the background, or the system's view over it). Nothing is drawn or submitted.
    bool background = false;
    // The system's word on the app itself (app_event_watch), and what is done as it goes (set_background_step).
    std::thread::id loop_thread;  // the one that made the window: SDL's events come on it, inside poll
    bool app_watched = false;
    std::atomic<bool> low_memory{false};  // (take_low_memory)
    bool surface_stale = false;  // (Android: the app was away, and the system took its native window: made again before the next picture)
    std::function<void()> on_background;
    static bool SDLCALL app_event_watch(void* user, SDL_Event* event);
    void finish_submitted();
    void make_gpu();
    void make_graphics();
    void release_graphics();
    // With vsync and VK_KHR_present_wait: each present has an id, and the next
    // frame waits until the one before is on screen, so at most one waits in
    // the queue (a frame less latency than a full FIFO queue). 0: none yet on
    // this swapchain.
    uint64_t present_id = 0, waitable_id = 0;
    detail::PresentWait present_waited;  // (ready_for_picture's waits for that and show's)
    std::chrono::steady_clock::time_point gpu_waited_since{};
    bool waits_for_present() const { return gpu.present_wait && vsync_built && picture.low_latency && waitable_id && !acquire_stuck; }
    PresentStats present_stats;
    uint32_t buttons = 0;
    struct Pad {
        SDL_Gamepad* pad = nullptr;
        SDL_JoystickID id = 0;
        bool gyro = false;     // it has a gyroscope, and it is on
        bool wheel = false;    // a steering wheel: no dead zone, its pedals apart from the triggers
        bool pressed = false;  // a button seen since it was opened (said once)
        uint32_t consumed_buttons = 0, menu_tapped = 0;
        uint32_t tapped = 0;  // pressed in this poll's events, for the game (a press and release within one poll was lost)
        uint32_t axis_held = 0;  // the triggers' and (as a D-pad) the left stick's bits last poll: their hysteresis
        PadsHeld now;            // what it does as of the last poll (player_pads)
        uint64_t used_at = 0;    // SDL's ticks: when it last did anything
        std::optional<std::array<float, 3>> driven;  // a wheel's turn and pedals, as of when they last counted as used
        BatteryWatch battery;
        bool on_battery = false;
        int charge = -1;  // the battery's, in percent
        int shown_player = 0;    // the player whose light it was given (show_players)
    };
    std::vector<Pad> pads;  // every controller, as opened
    PlayerPlaces places;    // and whose it is, where two play
    // The light a controller has for its player, where two can play; left as it is for one that is nobody's yet.
    void show_players() {
        if (!places.second_there()) return;
        // (Once: SDL takes a number from the one that had it, so two that are player one's would be told at every poll.)
        for (Pad& pad : pads)
            if (const int player = places.player(pad.id); player && player != pad.shown_player) {
                pad.shown_player = player;
                if (SDL_GetGamepadPlayerIndex(pad.pad) != player - 1) SDL_SetGamepadPlayerIndex(pad.pad, player - 1);
            }
    }
    WheelForceTest wheel_force_test;
    WheelForcePlayer wheel_player;
    std::vector<SDL_JoystickID> forceless_wheels;  // wheels that couldn't be given a game's forces: each asked once
    unsigned wheel_refusals = 0;                   // the player's, already said
    void stop_wheel() {
        wheel_force_test.stop();
        wheel_player.stop();
    }
    void unplug_wheel(SDL_JoystickID id) {
        wheel_force_test.unplug(id);
        wheel_player.unplug(id);
        std::erase(forceless_wheels, id);
    }
    bool rumbling = false;
    uint64_t rumble_until = 0;  // SDL's ticks: when the rumble asked for is asked for again
    bool log_input = false;    // RIDGERACER7_INPUT_LOG: every change of the buttons
    uint32_t logged = 0;

    OpenRetries retries;            // the controllers that couldn't be opened, to be tried again
    uint32_t last_used = 0;         // the controller used last (last_pad)
    uint64_t key_at = 0;            // when a key was pressed last (0: none yet)
    std::vector<PadNews> pad_news;  // (take_pad_news)
    void tell(PadNews news) {
        if (pad_news.size() < 32) pad_news.push_back(std::move(news));  // (a program that never asks)
    }

    // The joysticks whose axes are read as they come: the wheels, for their pedals, and what else the player's own pedals are
    // on, or may be while they set them.
    struct Stick {
        SDL_Joystick* joystick = nullptr;
        SDL_JoystickID id = 0;
        std::string device;  // its GUID
        bool wheel = false;
        bool laid_out = false;  // its layout is wheel.hpp's, or has no pedals: they are where they rest, not where the layout says
        PedalAxes axes;
        std::vector<bool> said;  // the axes whose first movement is in the log
    };
    std::vector<Stick> sticks;
    std::vector<std::string> laid_out_wheels;    // the kinds map_wheel made a layout for, this run (SDL keeps it for the kind)
    std::vector<SDL_JoystickID> there_at_start;  // (every one of them is announced at the first poll too)
    PedalPlaces pedals;
    PedalLearner learner;
    float lone_gas = 0, lone_brake = 0;  // the player's own, as of the last poll
    unsigned wheel_turn = 100;  // percent of its turn that is full lock
    static std::string device_of(SDL_JoystickID id) {
        char guid[33]{};
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof guid);
        return guid;
    }
    // The axes of a joystick just opened, each where its driver says it was then.
    static std::vector<int16_t> axes_at_start(SDL_Joystick* j) {
        std::vector<int16_t> at(static_cast<size_t>(std::max(SDL_GetNumJoystickAxes(j), 0)), 0);
        for (size_t a = 0; a < at.size(); ++a) {
            Sint16 v = 0;
            at[a] = SDL_GetJoystickAxisInitialState(j, static_cast<int>(a), &v) ? v : SDL_GetJoystickAxis(j, static_cast<int>(a));
        }
        return at;
    }
    void read_stick(SDL_JoystickID id) {
        if (std::any_of(sticks.begin(), sticks.end(), [&](const Stick& one) { return one.id == id; })) return;
        const bool wheel = SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_WHEEL;
        const std::string device = device_of(id);
        const bool set_here = pedals.set() && (pedals.gas.device == device || pedals.brake.device == device);
        if (!wheel && (SDL_IsGamepad(id) || !(set_here || learner.running()))) return;
        SDL_Joystick* const j = SDL_OpenJoystick(id);
        if (!j) return;  // (a wheel's own failure is map_wheel's or open_pad's to say)
        std::vector<bool> known;
        for (int a = 0; a < SDL_GetNumJoystickAxes(j); ++a) known.push_back(SDL_GetJoystickAxisInitialState(j, a, nullptr));
        const std::vector<int16_t> start = axes_at_start(j);
        sticks.push_back({j, id, device, wheel, std::find(laid_out_wheels.begin(), laid_out_wheels.end(), device) != laid_out_wheels.end(),
                          PedalAxes(start, known), std::vector<bool>(start.size(), false)});
#ifdef _WIN32
        constexpr bool as_described = false;
#else
        constexpr bool as_described = true;
#endif
        if (wheel) {
            const PedalOrder order = pedal_order(SDL_GetJoystickVendor(j), SDL_GetJoystickProduct(j), static_cast<int>(start.size()), as_described);
            sticks.back().axes.order(order.gas, order.brake);
        }
        std::string at;
        for (size_t a = 0; a < start.size(); ++a) at += (a ? ", " : "") + (known[a] ? std::to_string(start[a]) : std::string("nothing yet"));
        say("controllers: the axes of \"%s\" as it is opened: %s", SDL_GetJoystickName(j) ? SDL_GetJoystickName(j) : "?", at.empty() ? "none" : at.c_str());
    }
    // Whether a wheel's layout has both pedals on axes. One that isn't ours (the player's file, another program's) may leave them
    // out, or have them as buttons; SDL's axes then say nothing of them.
    static bool has_pedals(SDL_Gamepad* pad) {
        int n = 0;
        bool left = false, right = false;
        SDL_GamepadBinding** const all = SDL_GetGamepadBindings(pad, &n);
        for (int i = 0; all && i < n; ++i) {
            if (all[i]->input_type != SDL_GAMEPAD_BINDTYPE_AXIS || all[i]->output_type != SDL_GAMEPAD_BINDTYPE_AXIS) continue;
            left = left || all[i]->output.axis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
            right = right || all[i]->output.axis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        }
        SDL_free(all);
        return left && right;
    }
    void read_sticks() {
        int n = 0;
        if (SDL_JoystickID* const ids = SDL_GetJoysticks(&n)) {
            for (int i = 0; i < n; ++i) read_stick(ids[i]);
            SDL_free(ids);
        }
    }
    void leave_stick(SDL_JoystickID id) {
        std::erase_if(sticks, [&](const Stick& one) {
            if (one.id == id) SDL_CloseJoystick(one.joystick);
            return one.id == id;
        });
    }
    // Those opened for the player to show their pedals on, and not needed for them.
    void leave_spare_sticks() {
        std::erase_if(sticks, [&](const Stick& one) {
            const bool spare = !one.wheel && one.device != pedals.gas.device && one.device != pedals.brake.device;
            if (spare) SDL_CloseJoystick(one.joystick);
            return spare;
        });
    }
    // How far down the pedals are: the player's own, if what they are on is there; else what was found on this wheel.
    bool set_pedals(float& to_gas, float& to_brake) const {
        const auto on = [&](const PedalPlace& p) -> const Stick* {
            const auto it = std::find_if(sticks.begin(), sticks.end(), [&](const Stick& one) { return one.device == p.device; });
            return it == sticks.end() || static_cast<size_t>(p.axis) >= it->axes.size() ? nullptr : &*it;
        };
        if (!pedals.set()) return false;
        const Stick *const gas_on = on(pedals.gas), *const brake_on = on(pedals.brake);
        if (!gas_on || !brake_on) return false;
        to_gas = PedalPlaces::pressed(pedals.gas, gas_on->axes);
        to_brake = PedalPlaces::pressed(pedals.brake, brake_on->axes);
        return true;
    }

    // A steering wheel SDL lists only as a joystick (it knows most by their makers' numbers, and gives none a layout: a
    // wheel couldn't steer at all): its layout made from what it has, so that it is a pad like any other. True if it now
    // is one.
    bool map_wheel(SDL_JoystickID id) {
        if (SDL_IsGamepad(id)) return true;
        if (SDL_GetJoystickTypeForID(id) != SDL_JOYSTICK_TYPE_WHEEL) return false;
        const std::string device = device_of(id);
        if (std::find(laid_out_wheels.begin(), laid_out_wheels.end(), device) != laid_out_wheels.end()) return false;
        SDL_Joystick* j = SDL_OpenJoystick(id);
        if (!j) {
            const std::string why = SDL_GetError();
            if (retries.failed(id, SDL_GetTicks()))
                say("controllers: can't open the steering wheel \"%s\": %s (tried again a few times)",
                    SDL_GetJoystickNameForID(id) ? SDL_GetJoystickNameForID(id) : "?", why.c_str());
            return false;
        }
        laid_out_wheels.push_back(device);  // (each is made once)
        const int button_count = std::max(SDL_GetNumJoystickButtons(j), 0), hats = std::max(SDL_GetNumJoystickHats(j), 0);
        const std::vector<int16_t> rest = axes_at_start(j);
        const int axes = static_cast<int>(rest.size());
        const char* name = SDL_GetJoystickName(j);
        const std::string wheel_name = name ? name : "";
        SDL_CloseJoystick(j);
        const std::string line = wheel_mapping(device, wheel_name, axes, button_count, hats, rest);
        if (SDL_AddGamepadMapping(line.c_str()) < 0) {
            say("controllers: the steering wheel \"%s\" can't be given a layout: %s", wheel_name.c_str(), SDL_GetError());
            return false;
        }
        say("controllers: \"%s\" is a steering wheel (%d axes, %d buttons): the wheel steers, its pedals accelerate and brake",
            wheel_name.c_str(), axes, button_count);
        return SDL_IsGamepad(id);
    }

    // Every controller is played with (the game has one player: they are read as one): the first SDL lists can be a
    // virtual pad or a wheel's base, which would leave the real controller doing nothing.
    void open_pad(SDL_JoystickID id) {
        for (const Pad& p : pads)
            if (p.id == id) return;
        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) {
            const std::string why = SDL_GetError();
            if (retries.failed(id, SDL_GetTicks()))
                say("controllers: can't open \"%s\": %s (tried again a few times)",
                    SDL_GetGamepadNameForID(id) ? SDL_GetGamepadNameForID(id) : "?", why.c_str());
            return;
        }
        retries.gone(id);
        Pad entry;
        entry.pad = pad, entry.id = id;
        entry.wheel = SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_WHEEL;
        const char* name = SDL_GetGamepadName(pad);
        say("controllers: \"%s\" connected (press a button to check it)", name ? name : "a controller");
        // (Only for a program that asks: it is a stream of hundreds of events a second, each of them read, and the pad's battery.)
        entry.gyro = options.gyro && SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true);
        if (entry.gyro) say("controllers: it has a gyroscope (for aiming by motion)");
        pads.push_back(entry);
        if (entry.wheel) {
            read_stick(id);
            // (Read since before it had its layout, where it couldn't be opened as a pad at first.)
            for (Stick& one : sticks)
                if (one.id == id)
                    one.laid_out = std::find(laid_out_wheels.begin(), laid_out_wheels.end(), one.device) != laid_out_wheels.end() || !has_pedals(pad);
        }
        {
            char guid[33]{};
            SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid, sizeof guid);
            const char *const serial = SDL_GetGamepadSerial(pad), *const path = SDL_GetGamepadPath(pad);
            places.connected(id, std::string(guid) + ' ' + (serial && *serial ? serial : name ? name : ""), path ? path : "", entry.wheel);
        }
        tell({PadNews::Kind::back, name ? name : "", PadNews::kNeverUsed, 0});
        rumble_until = 0;  // (rumble that is on reaches it at the next call)
    }
    void close_pad(SDL_JoystickID id) {
        unplug_wheel(id);
        for (size_t i = 0; i < pads.size(); ++i)
            if (pads[i].id == id) {
                const char* name = SDL_GetGamepadName(pads[i].pad);
                say("controllers: \"%s\" disconnected", name ? name : "the controller");
                const uint64_t at = pads[i].used_at;
                tell({PadNews::Kind::lost, name ? name : "", at ? SDL_GetTicks() - at : PadNews::kNeverUsed, 0});
                SDL_RumbleGamepad(pads[i].pad, 0, 0, 0);
                SDL_CloseGamepad(pads[i].pad);
                pads.erase(pads.begin() + static_cast<std::ptrdiff_t>(i));
                places.disconnected(id);
                return;
            }
    }
    void open_all_pads() {
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; ++i) open_pad(ids[i]);
            SDL_free(ids);
        }
        if (SDL_JoystickID* ids = SDL_GetJoysticks(&n)) {  // (and the wheels, which aren't among SDL's gamepads until now)
            for (int i = 0; i < n; ++i)
                if (!SDL_IsGamepad(ids[i]) && map_wheel(ids[i])) open_pad(ids[i]);
            SDL_free(ids);
        }
        read_sticks();
    }
    void try_again(SDL_JoystickID id) {
        if (map_wheel(id)) open_pad(id);
        if (retries.due(SDL_GetTicks()) == id) retries.gone(id);  // (opened, or no longer there: a new failure has given it a new time)
    }
    std::vector<std::string> refused;  // (refused_pads)
    uint64_t refused_at = 0;
    bool any_gyro() const {
        return std::any_of(pads.begin(), pads.end(), [](const Pad& p) { return p.gyro; });
    }
    void rumble_off() {
        if (!rumbling) return;
        for (const Pad& p : pads) SDL_RumbleGamepad(p.pad, 0, 0, 0);
        rumbling = false;
    }
    float stick_x = 0, stick_y = 0, left_x = 0, left_y = 0;
    float left_trigger = 0, right_trigger = 0;
    float gas = 0, brake = 0;  // a wheel's pedals
    bool stick_as_dpad = true;
    bool moved = false;
    float mouse_x = 0, mouse_y = 0;  // window pixels
    float mouse_dx = 0, mouse_dy = 0;  // moved since the last poll, window pixels
    bool mouse_right = false;
    bool mouse_captured = false;
    float gyro[3] = {};  // rad/s
    bool gyro_ready = false;
    float pic_x = 0, pic_y = 0, pic_w = 1, pic_h = 1;  // the picture's place, last present
    std::function<bool(const void*)> hook;
    std::function<uint32_t(uint32_t, uint32_t)> pad_filter;
    std::function<void()> live_step;
    bool in_live_step = false;
    SDL_EventFilter live_watch = nullptr;  // set_live_resize's event watch, once added
    std::function<void(VkCommandBuffer)> overlay;
    Overlay overlay_use = Overlay::always;  // (set_overlay_use)
    bool overlay_queue = true;
    detail::OverlayUse overlay_now() const {
        if (!overlay || overlay_use == Overlay::none) return detail::OverlayUse::none;
        return overlay_use == Overlay::always ? detail::OverlayUse::always : detail::OverlayUse::with_pictures;
    }
    // Presenting again only what isn't in the window yet (detail::Repeats).
    detail::Repeats repeats;
    Picture shown_picture;    // the settings of the last present
    float shown_inset = 0;
    std::chrono::steady_clock::duration refresh = std::chrono::microseconds(16667);  // the display's, at the last swapchain
    std::chrono::steady_clock::duration idle{};  // what the next poll waits
    std::function<void(std::chrono::nanoseconds)> idle_wait;
    // `main` (and the second picture as it was) is in the window as it would be presented: the next poll waits instead. Not
    // while the system holds the message pump (a window being resized), where nothing would wait, and where a present is
    // what finds the window's new size.
    bool in_window_already(const Src& main) {
        if (!window || background || in_live_step || need_rebuild || !swapchain) return false;
        const bool same = main == last && picture == shown_picture && inset_fraction == shown_inset;
        idle = repeats.wait(std::chrono::steady_clock::now(), same, overlay_now(), vsync_built, refresh);
        return idle > idle.zero();
    }

    // The picture's drawing.
    VkShaderModule vert = VK_NULL_HANDLE, plain = VK_NULL_HANDLE, crt = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE, set2 = VK_NULL_HANDLE;  // the picture's, the second's
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    Post post;  // SMAA and FSR 1 before the look, when the settings ask (post.hpp)
    unsigned deadzone = 25;  // the sticks' (set_stick_deadzone)
    VkFormat pipeline_format = VK_FORMAT_UNDEFINED;
    VkPipeline pipelines[4] = {};  // by Look, then with the player's own colours
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;  // (Display::set_pipeline_cache)

    // What was shown last, for present_again.
    Src last, last_second;
    bool last_had_second = false;
    bool shown_any = false;
    struct PresentBindings {
        VkImageView main, second;
        VkSampler sampler;
        bool operator==(const PresentBindings&) const = default;
    };
    std::optional<PresentBindings> repeat_bindings;
    // The second picture: its width as a fraction of the window's (0: not
    // shown), and where it was drawn last.
    float inset_fraction = 0;
    Rect inset{};
    FrameTimes times;
    std::string mode_note;  // what fullscreen chose, and why (even_mode)
    std::chrono::steady_clock::time_point last_new{};  // when the last new picture was presented
    bool counting = false;                            // last_new is set
    WindowNormal normal;                              // the window's place and size, seen while it is an ordinary one
    std::chrono::steady_clock::time_point normal_next{};
    std::optional<bool> was_maximized;  // as last seen neither minimised nor in full screen
    ScreenReturn screen_return;         // the display full screen was on, if it went away
    void look_at_window() {
        const auto now = std::chrono::steady_clock::now();
        if (now < normal_next) return;
        normal_next = now + std::chrono::milliseconds(200);
        const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
        if (!(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) was_maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
        WindowArea at;
        const bool ordinary = !(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)) &&
                              SDL_GetWindowPosition(window, &at.x, &at.y) && SDL_GetWindowSize(window, &at.w, &at.h) && at.w > 0 && at.h > 0;
        normal.look(now, ordinary, at);
    }
    void count_new() {  // a new picture was presented
        const auto now = std::chrono::steady_clock::now();
        if (counting) times.add(std::chrono::duration<double, std::milli>(now - last_new).count());
        last_new = now, counting = true;
    }

    bool show(Src main, const Src* second, bool preserve_views = false);
    void fullscreen_on(bool on, SDL_DisplayID display, bool chosen = true);  // chosen: by the player, not as the window system moved it
    SDL_DisplayID fullscreen_display = 0;  // the one its mode was last chosen for
    bool valid_frame_size(uint32_t width, uint32_t height) const {
        const uint32_t limit = gpu.properties.limits.maxImageDimension2D;
        return width && height && width <= limit && height <= limit &&
               uint64_t{width} * height <= std::numeric_limits<size_t>::max() / 4;
    }
    void upload(Buffer& stage, Image& im, uint32_t width, uint32_t height, const uint8_t* rgba) {
        const VkDeviceSize bytes = VkDeviceSize{width} * height * 4;
        if (stage.size < bytes) {
            stage.destroy(gpu);
            stage = Buffer::host_visible(gpu, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        }
        if (im.width != width || im.height != height) {
            im.destroy(gpu);
            im = Image::create(gpu, width, height, kFrameFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        }
        std::memcpy(stage.mapped, rgba, bytes);
    }

    void make_drawing() {
        vert = module(gpu, kPresentVert, sizeof kPresentVert);
        plain = module(gpu, kPlainFrag, sizeof kPlainFrag);
        crt = module(gpu, kCrtFrag, sizeof kCrtFrag);
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 1;
        sli.pBindings = &b;
        check(vkCreateDescriptorSetLayout(gpu.device, &sli, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        check(vkCreatePipelineLayout(gpu.device, &pli, nullptr, &layout), "vkCreatePipelineLayout");
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 2;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &size;
        check(vkCreateDescriptorPool(gpu.device, &dpi, nullptr, &dpool), "vkCreateDescriptorPool");
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        check(vkAllocateDescriptorSets(gpu.device, &ai, &set), "vkAllocateDescriptorSets");
        check(vkAllocateDescriptorSets(gpu.device, &ai, &set2), "vkAllocateDescriptorSets");
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &linear), "vkCreateSampler");
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &nearest), "vkCreateSampler");
    }

    void destroy_pipelines() {
        for (VkPipeline& p : pipelines) {
            if (p) vkDestroyPipeline(gpu.device, p, nullptr);
            p = VK_NULL_HANDLE;
        }
    }

    // The looks' pipelines, for the format drawn into: the plain one at once, the CRT's when it is first drawn with (it was
    // made at every start, for a look that is off unless chosen).
    void make_pipelines(VkFormat format) {
        if (format == pipeline_format) return;
        destroy_pipelines();
        pipeline_format = format;
        pipeline_of(Look::plain, false);
    }
    VkPipeline pipeline_of(Look look, bool own_colours) {
        VkPipeline& pipeline = pipelines[(look == Look::crt ? 1 : 0) + (own_colours ? 2 : 0)];
        if (!pipeline) pipeline = make_pipeline(look, own_colours);
        return pipeline;
    }
    VkPipeline make_pipeline(Look look, bool own_colours) {
        const VkFormat format = pipeline_format;
        VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vert;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].pName = "main";
        const VkBool32 colours = own_colours ? VK_TRUE : VK_FALSE;
        const VkSpecializationMapEntry entry{0, 0, sizeof colours};
        const VkSpecializationInfo constants{1, &entry, sizeof colours, &colours};
        stages[1].pSpecializationInfo = &constants;
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &format;
        VkGraphicsPipelineCreateInfo pci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &ds;
        pci.layout = layout;
        stages[1].module = look == Look::crt ? crt : plain;
        VkPipeline made = VK_NULL_HANDLE;
        check(vkCreateGraphicsPipelines(gpu.device, pipeline_cache, 1, &pci, nullptr, &made), "vkCreateGraphicsPipelines");
        return made;
    }

    void destroy_views() {
        for (VkImageView v : swap_views) vkDestroyImageView(gpu.device, v, nullptr);
        swap_views.clear();
    }

    void retire_swapchain() {
        destroy_views();
        if (swapchain) vkDestroySwapchainKHR(gpu.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        swap_images.clear();
        for (VkSemaphore semaphore : rendered) vkDestroySemaphore(gpu.device, semaphore, nullptr);
        rendered.clear();
        waitable_id = 0;
    }

    // The queue's lock (set_queue_lock), held for what follows; none if there is no lock.
    std::mutex* queue_lock = nullptr;
    bool queue_held = false;  // the window's thread has it (hold_queue)
    std::unique_lock<std::mutex> lock_queue() { return queue_lock ? std::unique_lock<std::mutex>(*queue_lock) : std::unique_lock<std::mutex>(); }

    bool restore_surface() {
#if defined(QILIN_IOS)
        surface = make_metal_surface(gpu.instance, window);
#elif defined(__ANDROID__)
        // SDL clears this property while Android replaces the native window.
        const auto has_window = [&] {
            return SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr) != nullptr;
        };
        if (!has_window()) return false;
        VkSurfaceKHR next = VK_NULL_HANDLE;
        g_new_surface.store(false);  // (this is made on it; one that comes from here on is told anew)
        if (!SDL_Vulkan_CreateSurface(window, gpu.instance, nullptr, &next)) {
            if (!has_window()) return false;
            // (Refused while there is a window: its last user, the surface before it or the system's own transition, may still
            // have it. Asked again as long as a surface lost again and again is.)
            const auto time = surface_refused.failed(std::chrono::steady_clock::now());
            if (time > std::chrono::seconds(30)) die("cannot recreate the window's Vulkan surface: %s", SDL_GetError());
            if (time == time.zero()) say("the window's surface can't be made yet (%s): trying for half a minute", SDL_GetError());
            return false;
        }
        surface_refused.worked();
        surface = next;
#else
        VkSurfaceKHR next = VK_NULL_HANDLE;
        if (!SDL_Vulkan_CreateSurface(window, gpu.instance, nullptr, &next)) {
            // (A driver being updated, or a desktop changing hands: asked again for half a minute, as Android's is.)
            const auto time = surface_refused.failed(std::chrono::steady_clock::now());
            if (time > std::chrono::seconds(30)) die("cannot recreate the window's Vulkan surface: %s", SDL_GetError());
            if (time == time.zero()) say("the window's surface can't be made yet (%s): trying for half a minute", SDL_GetError());
            return false;
        }
        surface_refused.worked();
        surface = next;
#endif
        VkBool32 can = VK_FALSE;
        const VkResult support = vkGetPhysicalDeviceSurfaceSupportKHR(gpu.physical, gpu.family, surface, &can);
        if (support == VK_ERROR_SURFACE_LOST_KHR) {
            recreate_surface();
            return false;
        }
        check(support, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (!can) {
            // Another device may: as after a lost one, all is made again on one that can (without that, the end).
            say("%s can't show the window any more (it is on a display another graphics adapter drives?)", gpu.name.c_str());
            check(VK_ERROR_DEVICE_LOST, "the window's surface");
        }
        say("the window's surface was lost: made again");
        return true;
    }

    // Retire the old surface and let the next present try to create another.
    // The window can be temporarily unavailable between these two steps.
    void recreate_surface() {
        // Counted by time: a screen going to sleep, a driver restarting or a remote session taking over loses the surface
        // several times within a second and then gives it back, and the fifth loss in a row stopped the game.
        const auto now = std::chrono::steady_clock::now();
        if (now - surface_lost_at > std::chrono::seconds(5)) surfaces_lost = 0;  // (minimised, or asleep, since the last try)
        surface_lost_at = now;
        if (surfaces_lost++ == 0) losing_since = now;
        if (surfaces_lost > 5) {
            if (now - losing_since > std::chrono::seconds(30))
                die("the window's Vulkan surface was lost again and again for half a minute: the display driver may have stopped");
            if (surfaces_lost == 6) say("the window's surface keeps being lost: trying for half a minute");
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        {
            const auto q = lock_queue();
            check(vkDeviceWaitIdle(gpu.device), "vkDeviceWaitIdle before recreating the surface");
        }
        retire_swapchain();
        vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
        need_rebuild = true, surface_stale = false;
        suboptimal_rebuilds = 0;  // the replacement surface gets its own retry budget
    }

    // The window's images refused for the moment: tried again a frame later, and the game stops only once they have been
    // refused for ten seconds (one refusal ended it).
    detail::FailingFor images_refused, surface_refused;
    static constexpr auto kRefusedFor = std::chrono::seconds(10);
    bool swapchain_refused(VkResult result, const char* what) {
        if (!detail::swapchain_refused_for_now(result)) return false;
        const auto time = images_refused.failed(std::chrono::steady_clock::now());
        if (time >= kRefusedFor) return false;  // (the caller's check stops the game)
        if (time == time.zero()) note("window: %s failed with %s: tried again for ten seconds", what, result_name(result));
        need_rebuild = true;
        return true;
    }

    // The same for a picture, as its image is asked for or it is handed over: memory gone for a moment ended the game there
    // and then. (Counted apart: the images are made anew for the next try, which goes well each time.)
    detail::FailingFor pictures_refused;
    bool picture_refused(VkResult result, const char* what) {
        if (!detail::swapchain_refused_for_now(result)) return false;
        const auto time = pictures_refused.failed(std::chrono::steady_clock::now());
        if (time >= kRefusedFor) return false;
        if (time == time.zero()) note("window: %s failed with %s: tried again for ten seconds", what, result_name(result));
        need_rebuild = true;
        return true;
    }
    // Out of date time after time: each answer has the images made anew, which waits for the GPU, and the loop went round as
    // fast as it could. From the third in a row on, one a refresh.
    unsigned outdated = 0;
    void out_of_date() {
        need_rebuild = true;
        if (++outdated > 2) wait_hidden();
    }

    bool swapchain_retry(VkResult result) {
        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            recreate_surface();
            return true;
        }
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_INCOMPLETE) {
            need_rebuild = true;
            return true;
        }
        return false;
    }

    // Minimised, nothing is shown and a present returns at once: wait as a
    // 59.94 Hz display would, so the main loop doesn't spin (the menu, and
    // pictures between frames, are otherwise paced by the display).
    void wait_hidden() {
        constexpr auto kPeriod = std::chrono::nanoseconds(16'683'350);
        const auto now = std::chrono::steady_clock::now();
        if (hidden_next < now - kPeriod * 4) hidden_next = now;  // the start, or after a stall
        hidden_next += kPeriod;
        std::this_thread::sleep_until(hidden_next);
    }

    // Which way round the window is, in pixels (0, 0 where SDL can't say).
    VkExtent2D window_shape() const {
        int w = 0, h = 0;
        if (!SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return {};
        return {static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
    }

    bool build_swapchain() {
        if (!surface && !restore_surface()) return false;
        VkSurfaceCapabilitiesKHR caps;
        const VkResult caps_result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu.physical, surface, &caps);
        if (swapchain_retry(caps_result) || swapchain_refused(caps_result, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) return false;
        check(caps_result, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) die("the window's surface can't be drawn into");
        int w = 0, h = 0;
        if (caps.currentExtent.width == UINT32_MAX && !SDL_GetWindowSizeInPixels(window, &w, &h)) return false;
        const VkExtent2D next_extent = detail::unturned_extent(caps, detail::swapchain_extent(caps, w, h), window_shape());
        if (next_extent.width == 0 || next_extent.height == 0) return false;
        std::vector<VkSurfaceFormatKHR> formats;
        const VkResult formats_result = detail::vulkan_list(formats, [&](uint32_t* count, VkSurfaceFormatKHR* entries) {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(gpu.physical, surface, count, entries);
        });
        if (swapchain_retry(formats_result) || swapchain_refused(formats_result, "vkGetPhysicalDeviceSurfaceFormatsKHR")) return false;
        check(formats_result, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        if (formats.empty()) die("the window's surface offers no pixel format (the graphics driver's fault: update it)");
        const VkSurfaceFormatKHR chosen = detail::swapchain_format(formats, swap_format);
        need_format(gpu, chosen.format, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, "the window's pixel format");
        // vsync: FIFO (every driver has it). Off: mailbox, else immediate, else FIFO after all; with variable refresh
        // immediate first (mailbox's own pacing keeps some drivers from varying the display's refresh).
        std::vector<VkPresentModeKHR> modes;
        const VkResult modes_result = detail::vulkan_list(modes, [&](uint32_t* count, VkPresentModeKHR* entries) {
            return vkGetPhysicalDeviceSurfacePresentModesKHR(gpu.physical, surface, count, entries);
        });
        if (swapchain_retry(modes_result) || swapchain_refused(modes_result, "vkGetPhysicalDeviceSurfacePresentModesKHR")) return false;
        check(modes_result, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        const auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        if (!picture.vsync && picture.variable_refresh && has(VK_PRESENT_MODE_IMMEDIATE_KHR)) mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (!picture.vsync) mode = has(VK_PRESENT_MODE_MAILBOX_KHR)     ? VK_PRESENT_MODE_MAILBOX_KHR
                                        : has(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                             : VK_PRESENT_MODE_FIFO_KHR;
        VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sci.surface = surface;
        sci.minImageCount = detail::swapchain_image_count(caps, mode);
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = next_extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        // Android's compositor turns the picture to the screen (an identity
        // pre-transform): the game doesn't draw it rotated, and with the
        // surface's own currentTransform (a phone's 90 degrees in landscape)
        // it was shown sideways and stretched. The desktops' is identity.
        sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                               : caps.currentTransform;
        // A pre-transform other than the surface's own makes Android answer every acquire and
        // present with VK_SUBOPTIMAL_KHR: it is what is wanted, so that answer asks for no
        // rebuild (each one waits for the GPU: three hitches after every rotation or resume).
        if (sci.preTransform != caps.currentTransform) suboptimal_rebuilds = 3;
        sci.compositeAlpha = detail::swapchain_alpha(caps.supportedCompositeAlpha);
        if (!sci.compositeAlpha) die("the window's surface offers no alpha composition mode");
        sci.presentMode = mode;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = swapchain;
        {
            const auto q = lock_queue();
            check(vkDeviceWaitIdle(gpu.device), "vkDeviceWaitIdle before replacing the swapchain");
        }
        const bool remade = swapchain != VK_NULL_HANDLE;
        VkSwapchainKHR next = VK_NULL_HANDLE;
        const VkResult create_result = vkCreateSwapchainKHR(gpu.device, &sci, nullptr, &next);
        // Passing oldSwapchain retires it even when creation of its replacement fails.
        retire_swapchain();
        if (swapchain_retry(create_result) || swapchain_refused(create_result, "vkCreateSwapchainKHR")) return false;
        check(create_result, "vkCreateSwapchainKHR");
        swapchain = next;
        const VkResult images_result = detail::vulkan_list(swap_images, [&](uint32_t* count, VkImage* entries) {
            return vkGetSwapchainImagesKHR(gpu.device, swapchain, count, entries);
        });
        if (swapchain_retry(images_result) || swapchain_refused(images_result, "vkGetSwapchainImagesKHR")) return false;
        check(images_result, "vkGetSwapchainImagesKHR");
        if (swap_images.empty()) die("the swapchain contains no images");
        if (remade && next_extent.width == extent.width && next_extent.height == extent.height)
            if (const std::string again = show_watch.made_again(std::chrono::steady_clock::now(), acquire_stuck ? "no image given back" : "out of date");
                !again.empty())
                note("window: %s", again.c_str());
        extent = next_extent;
        swap_format = chosen.format;
        vsync_built = picture.vsync;
        variable_refresh_built = picture.variable_refresh;
        for (VkImage im : swap_images) {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = im;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = swap_format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v;
            check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
            swap_views.push_back(v);
        }
        rendered.resize(swap_images.size());
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto& s : rendered) check(vkCreateSemaphore(gpu.device, &si, nullptr, &s), "vkCreateSemaphore");
        make_pipelines(swap_format);
        if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)); m && m->refresh_rate >= 1.0f)
            refresh = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / double(m->refresh_rate)));
        need_rebuild = false;
        acquire_stuck = false;
        images_refused.worked();
        return true;
    }

    // The picture's place in a target this size: see Scaling.
    VkRect2D place(VkExtent2D size, float aspect, uint32_t lines) const {
        if (picture.scaling == Scaling::stretch) return {{0, 0}, size};
        if (picture.scaling == Scaling::integer && lines && lines <= size.height) {
            const double rounded_width = std::round(static_cast<double>(lines) * aspect);
            if (rounded_width >= 1.0 && rounded_width <= size.width) {
                const auto base_width = static_cast<uint32_t>(rounded_width);
                const uint32_t scale = std::min(size.width / base_width, size.height / lines);
                const VkExtent2D scaled_extent{base_width * scale, lines * scale};
                return {{int32_t((size.width - scaled_extent.width) / 2), int32_t((size.height - scaled_extent.height) / 2)}, scaled_extent};
            }
        }
        double w = size.width, h = w / aspect;
        if (h > size.height) h = size.height, w = h * aspect;
        const VkExtent2D scaled_extent{static_cast<uint32_t>(std::max(1.0, std::round(w))),
                                static_cast<uint32_t>(std::max(1.0, std::round(h)))};
        return {{int32_t((size.width - scaled_extent.width) / 2), int32_t((size.height - scaled_extent.height) / 2)}, scaled_extent};
    }

    // An image's change of layout between the stages that use it before and after. (host::transition waits for everything
    // the queue was given before and holds back everything after: a present took its turn alone between the game's own
    // passes, those of the next frame too.)
    void change(VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 before, VkAccessFlags2 written, VkPipelineStageFlags2 after,
                VkAccessFlags2 used) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = before, b.srcAccessMask = written;
        b.dstStageMask = after, b.dstAccessMask = used;
        b.oldLayout = from, b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1, dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &dep);
    }

    // A source ready to sample: the uploaded frame copied in, or the caller's image waited for.
    void prepare(const Src& src, const Buffer& stage, const Image& im) {
        if (src.image == VK_NULL_HANDLE) {
            constexpr VkPipelineStageFlags2 readers = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;  // (FSR's)
            change(im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, readers, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {im.width, im.height, 1};
            vkCmdCopyBufferToImage(cmd, stage.buffer, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            change(im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        } else if (src.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            transition(cmd, src.image, src.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }

    // Record: the sources ready to sample, then the drawing into dst (the
    // picture, and the second in its corner), left in final_layout.
    void record(VkImage dst, VkImageView dst_view, VkExtent2D dst_size, VkImageLayout final_layout, const VkRect2D& placed,
                const Src& main, const Src* second) {
        prepare(main, staging, frame);
        if (second) prepare(*second, staging2, frame2);
        post.record(cmd);  // (the main picture's SMAA and FSR, as prepared in show())
        // (After the acquired image's semaphore, waited for at this stage; headless, after the last picture's copy out.)
        change(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | (window ? VkPipelineStageFlags2{0} : VK_PIPELINE_STAGE_2_COPY_BIT),
               window ? VkAccessFlags2{0} : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = dst_view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        // A full-size picture covers the attachment. Smaller viewports require opaque black bars.
        const bool covers_target = placed.offset.x == 0 && placed.offset.y == 0 &&
                                   placed.extent.width == dst_size.width && placed.extent.height == dst_size.height;
        color.loadOp = covers_target ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, dst_size};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &color;
        vkCmdBeginRendering(cmd, &ri);
        pic_x = float(placed.offset.x), pic_y = float(placed.offset.y), pic_w = float(placed.extent.width), pic_h = float(placed.extent.height);
        const VkViewport vp{pic_x, pic_y, pic_w, pic_h, 0, 1};
        const VkRect2D whole{{0, 0}, dst_size};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &whole);
        const Colours colours = colours_of(picture);  // (the picture's alone: the menu is drawn after it)
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_of(picture.look, colours.own));
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        const uint32_t lines = main.lines;
        const double raster_width = std::round(static_cast<double>(lines) * main.aspect);
        Push p{{lines ? static_cast<float>(std::clamp(raster_width, 1.0, double{UINT32_MAX})) : pic_w, lines ? float(lines) : pic_h}, picture.scanlines,
               picture.mask, {}, colours.power};
        std::memcpy(p.rows, colours.rows, sizeof p.rows);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        inset = {};
        if (second) {  // plain, always: the CRT look is the television's
            const Rect corner = corner_inset(float(dst_size.width), float(dst_size.height), inset_fraction, second->aspect);
            const VkViewport ivp{std::round(corner.x), std::round(corner.y), std::round(corner.w), std::round(corner.h), 0, 1};
            if (ivp.width > 0 && ivp.height > 0) {
                inset = {ivp.x, ivp.y, ivp.width, ivp.height};
                vkCmdSetViewport(cmd, 0, 1, &ivp);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_of(Look::plain, false));
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set2, 0, nullptr);
                const Push q{{ivp.width, ivp.height}, 0, 0, {}, 1};
                vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof q, &q);
                vkCmdDraw(cmd, 3, 1, 0, 0);
            }
        }
        if (overlay) {
            const VkViewport full{0, 0, float(dst_size.width), float(dst_size.height), 0, 1};
            vkCmdSetViewport(cmd, 0, 1, &full);
            overlay(cmd);
        }
        vkCmdEndRendering(cmd);
        // (To the present, which waits for the semaphore; headless, to the copy out.)
        change(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, final_layout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, window ? VkPipelineStageFlags2{VK_PIPELINE_STAGE_2_NONE} : VK_PIPELINE_STAGE_2_COPY_BIT,
               window ? VkAccessFlags2{0} : VK_ACCESS_2_TRANSFER_READ_BIT);
        // The caller's images back as it gave them.
        if (main.image != VK_NULL_HANDLE && main.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            transition(cmd, main.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, main.layout);
        if (second && second->image != VK_NULL_HANDLE && second->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            transition(cmd, second->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, second->layout);
    }
};

bool use_controller_db(const char* folder) {
    if (!folder) return false;
    const std::string path = std::string(folder) + "gamecontrollerdb.txt";
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path.c_str(), &info)) return false;
    // (SDL reads it whole; the community's list of every controller is under 1 MB.)
    if (info.type != SDL_PATHTYPE_FILE || info.size > (16u << 20)) {
        say("controllers: %s isn't a list of controllers (a folder, or far too large): left alone", path.c_str());
        return false;
    }
    if (SDL_getenv("SDL_GAMECONTROLLERCONFIG_FILE")) return true;  // (the environment's, which SDL reads itself)
    SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE, path.c_str());
    say("controllers: layouts from %s too", path.c_str());
    return true;
}

Display::Display(const Options& options) : impl_(std::make_unique<Impl>()) {
    [[maybe_unused]] const bool full_screen = options.fullscreen || steam_game_mode();
    Impl& d = *impl_;
    d.options = options;
    set_picture(options.picture);
    d.stick_as_dpad = options.stick_as_dpad;
    if (options.headless) {
        d.make_gpu();
    } else {
        driver_ahead::begin();  // (loaded while the window is made)
        // Controllers work whichever window has the focus (the game is often
        // started from a console, which may keep it).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#if !defined(__APPLE__)
        // Logitech's wheels by the system's driver, not by SDL's own: that one ends a force on a thread of this program's,
        // so a wheel would go on pushing after a crash (wheel_force.hpp). (Windows' build of SDL has it off by itself.)
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_LG4FF, "0");
#endif
        // (What the system's sound mixer and the like call the program, where SDL would say "SDL Application".)
        SDL_SetHint(SDL_HINT_APP_NAME, options.title);
        if (!SDL_GetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE)) use_controller_db(SDL_GetBasePath());  // (the caller's folder first)
#if defined(__ANDROID__)
        // By default SDL stops this thread inside SDL_PollEvent for as long as the app is in the background, while the
        // game's own threads run on. The main loop pauses the game there instead (main.cpp, park_in_background).
        SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
#endif
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) die("SDL can't start: %s", SDL_GetError());
        d.log_input = std::getenv("RIDGERACER7_INPUT_LOG") != nullptr;
        {
            int n = 0;
            if (SDL_JoystickID* const ids = SDL_GetJoysticks(&n)) d.there_at_start.assign(ids, ids + n), SDL_free(ids);
        }
        d.open_all_pads();  // those already connected (not only the ones SDL announces later)
        list_controllers();
        for (const std::string& name : refused_pads()) {
            say("controllers: \"%s\" is connected, but this account may not read it: install the steam-devices package (or its udev rules), "
                "then connect it again", name.c_str());
            d.tell({PadNews::Kind::refused, name, PadNews::kNeverUsed, 0});
        }
        const SDL_DisplayID on = display_named(options.monitor);
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, options.title);
        // Where it was last left, if its title bar can still be reached there, and the monitor setting doesn't name another
        // display; else centred. Its size is held to the display it opens on.
        std::vector<SDL_DisplayID> ids;
        (void)display_names(ids);
        std::vector<WindowArea> areas;
        std::vector<double> scales;
        const char* const system = SDL_GetCurrentVideoDriver();
        [[maybe_unused]] size_t wanted = ids.size();  // (not on an iPhone or iPad, whose window is the screen)
        for (size_t i = 0; i < ids.size(); ++i) {
            areas.push_back(usable_area(ids[i]));
            scales.push_back(window_units(system ? system : "", double{SDL_GetDisplayContentScale(ids[i])}));
            if (ids[i] == on) wanted = i;
        }
        std::optional<std::pair<int, int>> corner;
        if (options.x != Options::kCentered && options.y != Options::kCentered) corner.emplace(options.x, options.y);
#if defined(QILIN_IOS)
        const int width = static_cast<int>(options.width), height = static_cast<int>(options.height);
        const bool placed = false;
#else
        const WindowOpening opening = open_window(areas, scales, wanted, !options.monitor.empty(), corner, static_cast<int>(options.width),
                                                  static_cast<int>(options.height), options.remembered);
        const int width = opening.width, height = opening.height;
        const bool placed = opening.at_corner;
#endif
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, placed ? options.x : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, placed ? options.y : int(SDL_WINDOWPOS_CENTERED_DISPLAY(on)));
#if defined(QILIN_IOS)
        // The whole screen, always (the status bar hidden with it), its surface from a Metal layer (make_metal_surface).
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
#else
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, full_screen);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, options.maximized && !full_screen);
        // (Tests: a window nobody sees, drawn to as any other.)
        if (const char* v = std::getenv("QILIN_TEST_HIDDEN_WINDOW"); v && *v == '1') SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
#endif
#if !defined(QILIN_IOS)
        // (Without one SDL makes no window for Vulkan, and says so in a library's file name.)
        if (!SDL_Vulkan_LoadLibrary(nullptr)) die("%s", no_driver(SDL_GetError()).c_str());
#endif
        d.window = SDL_CreateWindowWithProperties(props);
        SDL_DestroyProperties(props);
        if (!d.window) die("can't open a window: %s", SDL_GetError());
        d.loop_thread = std::this_thread::get_id();
        d.app_watched = SDL_AddEventWatch(Impl::app_event_watch, &d);
        d.cursor_activity_at = SDL_GetTicks();
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
        // (Dragged down to a few pixels, the menu couldn't be used in it.)
        SDL_SetWindowMinimumSize(d.window, 320, 180);
#endif
#if !defined(QILIN_IOS)
        // Apply the same refresh policy as a runtime fullscreen toggle before creating the swapchain.
        if (full_screen) set_fullscreen(true);
        driver_ahead::wait();
#endif
        d.make_gpu();
    }
    d.make_graphics();
}

// The graphics device, with the window's surface (or the image a headless run draws into).
void Display::Impl::make_gpu() {
    Impl& d = *this;
    if (!d.window) {
        d.gpu = Gpu::create({}, false);
        d.target = Image::create(d.gpu, d.options.width, d.options.height, kFrameFormat,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        return;
    }
#if defined(QILIN_IOS)
    static const char* const ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
    d.gpu = Gpu::create(ext, true, make_metal_surface, d.window, &d.surface);
#else
    Uint32 n = 0;
    const char* const* ext = SDL_Vulkan_GetInstanceExtensions(&n);
    if (!ext) die("SDL has no Vulkan surface support here: %s", SDL_GetError());
    g_new_surface.store(false);  // (Android told of the one it is made on)
    d.gpu = Gpu::create(std::span(ext, n), true, make_sdl_surface, d.window, &d.surface);
#endif
}

// What the window draws with, on it.
void Display::Impl::make_graphics() {
    Impl& d = *this;
    need_format(d.gpu, kFrameFormat, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
                "frames");
    d.make_drawing();
    d.post.create(d.gpu);
    if (d.window) d.build_swapchain();
    else d.make_pipelines(kFrameFormat);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = d.gpu.family;
    check(vkCreateCommandPool(d.gpu.device, &pci, nullptr, &d.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = d.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(d.gpu.device, &cai, &d.cmd), "vkAllocateCommandBuffers");
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    check(vkCreateSemaphore(d.gpu.device, &si, nullptr, &d.acquired), "vkCreateSemaphore");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(d.gpu.device, &fi, nullptr, &d.done), "vkCreateFence");
}

// All of that let go of: the display's end, or a device lost (then what comes next is a new one: graphics_back).
void Display::Impl::release_graphics() {
    Impl& d = *this;
    if (d.gpu.device) {
        {
            const auto q = d.lock_queue();
            vkDeviceWaitIdle(d.gpu.device);
        }
        d.staging.destroy(d.gpu);
        d.frame.destroy(d.gpu);
        d.staging2.destroy(d.gpu);
        d.frame2.destroy(d.gpu);
        d.readback.destroy(d.gpu);
        d.target.destroy(d.gpu);
        d.destroy_pipelines();
        d.post.destroy();
        d.pipeline_cache = VK_NULL_HANDLE;
        vkDestroySampler(d.gpu.device, d.linear, nullptr);
        vkDestroySampler(d.gpu.device, d.nearest, nullptr);
        vkDestroyDescriptorPool(d.gpu.device, d.dpool, nullptr);
        vkDestroyPipelineLayout(d.gpu.device, d.layout, nullptr);
        vkDestroyDescriptorSetLayout(d.gpu.device, d.set_layout, nullptr);
        for (VkShaderModule m : {d.vert, d.plain, d.crt}) vkDestroyShaderModule(d.gpu.device, m, nullptr);
        for (VkSemaphore s : d.rendered) vkDestroySemaphore(d.gpu.device, s, nullptr);
        vkDestroySemaphore(d.gpu.device, d.acquired, nullptr);
        vkDestroyFence(d.gpu.device, d.done, nullptr);
        vkDestroyCommandPool(d.gpu.device, d.pool, nullptr);
        d.destroy_views();
        if (d.swapchain) vkDestroySwapchainKHR(d.gpu.device, d.swapchain, nullptr);
    }
    if (d.surface) vkDestroySurfaceKHR(d.gpu.instance, d.surface, nullptr);
    d.gpu.destroy();
    d.gpu = Gpu{};
    d.surface = VK_NULL_HANDLE, d.swapchain = VK_NULL_HANDLE;
    d.swap_images.clear(), d.rendered.clear();
    d.acquired = VK_NULL_HANDLE, d.done = VK_NULL_HANDLE, d.pool = VK_NULL_HANDLE, d.cmd = VK_NULL_HANDLE;
    d.linear = d.nearest = VK_NULL_HANDLE;
    d.vert = d.plain = d.crt = VK_NULL_HANDLE;
    d.set_layout = VK_NULL_HANDLE, d.layout = VK_NULL_HANDLE, d.dpool = VK_NULL_HANDLE, d.set = d.set2 = VK_NULL_HANDLE;
    d.pipeline_format = VK_FORMAT_UNDEFINED;
    d.readback_current = false, d.need_rebuild = false, d.acquire_stuck = false, d.surface_stale = false;
    d.present_id = d.waitable_id = 0, d.present_waited = {};
    d.surfaces_lost = d.suboptimal_rebuilds = 0;
    // (No picture of before is left to show again.)
    d.repeat_bindings.reset();
    d.last = d.last_second = {};
    d.last_had_second = d.shown_any = false;
    d.repeats.lost();
    d.idle = {};
}

void Display::graphics_gone() {
    Impl& d = *impl_;
    d.release_graphics();
    if (d.window) SDL_SetWindowTitle(d.window, (std::string(d.options.title) + " (waiting for the graphics driver)").c_str());
}

bool Display::graphics_back(std::string& why) {
    Impl& d = *impl_;
    // QILIN_TEST_NO_CARD=<n>: the first n looks find no device.
    static long refuse = [] {
        const char* const v = std::getenv("QILIN_TEST_NO_CARD");
        return v ? std::strtol(v, nullptr, 10) : 0;
    }();
    if (refuse > 0) {
        --refuse, why = "QILIN_TEST_NO_CARD";
        return false;
    }
    {
        const Attempt attempt;
        Gpu::forget_refusals();
        try {
            d.make_gpu();
            d.make_graphics();
            if (d.window) SDL_SetWindowTitle(d.window, d.options.title);
            return true;
        } catch (const NoDevice& none) {
            why = none.why;
        } catch (const DeviceLost&) {
            why = "it was lost again";
        }
    }
    d.release_graphics();
    return false;
}

Display::~Display() {
    Impl& d = *impl_;
    d.wheel_force_test.stop();
    d.wheel_player.close();
    if (d.app_watched) SDL_RemoveEventWatch(Impl::app_event_watch, &d);
    d.release_graphics();
#if defined(QILIN_IOS)
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
#endif
    if (d.window) {
        if (d.live_watch) SDL_RemoveEventWatch(d.live_watch, &d);
        d.show_idle_cursor(false);
        SDL_DestroyWindow(d.window);
        // Only what this display started: SDL_Quit would also end the sound
        // output's audio subsystem, which it owns and quits itself.
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    }
}

// Two controllers as one.
static void add_pad(Display::PadsHeld& to, const Display::PadsHeld& more) {
    const auto stick = [](float& x, float& y, float other_x, float other_y) {
        if (other_x * other_x + other_y * other_y > x * x + y * y) x = other_x, y = other_y;
    };
    to.buttons |= more.buttons;
    stick(to.left_x, to.left_y, more.left_x, more.left_y);
    stick(to.right_x, to.right_y, more.right_x, more.right_y);
    to.left_trigger = std::max(to.left_trigger, more.left_trigger), to.right_trigger = std::max(to.right_trigger, more.right_trigger);
    to.gas = std::max(to.gas, more.gas), to.brake = std::max(to.brake, more.brake);
}

Display::PadsHeld Display::player_pads(int player) const {
    PadsHeld out;
    for (const Impl::Pad& pad : impl_->pads)
        if (impl_->places.player(pad.id) == player) add_pad(out, pad.now);
    if (player == 1) out.gas = std::max(out.gas, impl_->lone_gas), out.brake = std::max(out.brake, impl_->lone_brake);
    return out;
}
void Display::set_second_player(SecondPlayer who) { impl_->places.set(who); }
bool Display::second_player_there() const { return impl_->places.second_there(); }
bool Display::first_player_away() const { return impl_->places.first_away(); }
int Display::player_of(uint32_t id) const { return impl_->places.player(id); }
void Display::reset_player_order() { impl_->places.reset(); }

bool Display::poll() {
    Impl& d = *impl_;
    if (!d.window) return true;
    d.wheel_force_test.poll(SDL_GetTicks());
    // Nothing was there to present (in_window_already): no display to wait for either.
    if (const auto idle = std::exchange(d.idle, {}); idle > idle.zero()) {
        const auto most = std::chrono::duration_cast<std::chrono::nanoseconds>(idle);
        if (d.idle_wait) d.idle_wait(most);
        else SDL_DelayNS(static_cast<Uint64>(most.count()));
    }
    d.menu_pad_buttons = 0;
    for (Impl::Pad& pad : d.pads) pad.menu_tapped = pad.tapped = 0;
    d.menu_mouse_buttons = 0;
    d.tapped_keys.fill(false);
    SDL_MouseButtonFlags mouse_pressed = 0;
    const SDL_WindowID keyboard_window = SDL_GetWindowID(d.window);
    bool accepts_keys = focused();
    SDL_Event e;
    d.moved = false;
    d.mouse_dx = d.mouse_dy = 0;
    const SDL_WindowID window_id = SDL_GetWindowID(d.window);
    while (SDL_PollEvent(&e)) {
        if (!accepts_event(e, window_id)) continue;
        if ((e.type == SDL_EVENT_MOUSE_MOTION && (e.motion.xrel != 0 || e.motion.yrel != 0)) ||
            e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
            e.type == SDL_EVENT_MOUSE_WHEEL || e.type == SDL_EVENT_WINDOW_MOUSE_ENTER ||
            e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
            d.cursor_activity();
        if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND ||
            (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && e.window.windowID == keyboard_window)) {
            d.stop_wheel();
            d.tapped_keys.fill(false);
            d.menu_mouse_buttons = 0;
            mouse_pressed = 0;
            for (Impl::Pad& pad : d.pads) pad.menu_tapped = pad.tapped = 0;
            accepts_keys = false;
        } else if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND ||
                   (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && e.window.windowID == keyboard_window)) {
            accepts_keys = focused();
        }
        // (The system ending the app, Android's and iPadOS's: as a quit, where it was ignored.)
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED || e.type == SDL_EVENT_TERMINATING) return false;
        // A new size, or a display with another mode or scale (moved, or changed under it): a new swapchain. (Another
        // display's mode change is no reason: it rebuilt the swapchain, idling the GPU, for a monitor the game isn't on.)
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
            e.type == SDL_EVENT_WINDOW_RESTORED ||
            (e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED && (!d.window || e.display.displayID == SDL_GetDisplayForWindow(d.window))))
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
        // (The window uncovered, shown or given back: whatever it shows, it is drawn again.)
        if (e.type == SDL_EVENT_WINDOW_EXPOSED || e.type == SDL_EVENT_WINDOW_SHOWN || e.type == SDL_EVENT_WINDOW_RESTORED ||
            e.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
            d.repeats.lost();
        if ((e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) && !steam_game_mode())
            d.fullscreen_changed = true;  // (there it isn't the player's choice, to be kept)
        // (Left by the window system's own button or key too. Told late: full screen may be on again by now.)
        if (e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN && !fullscreen()) d.screen_return.left();
        // Full screen taken to another monitor (Windows+Shift+arrow, the first one unplugged): the mode that shows frames
        // evenly is each monitor's own.
        if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED && d.window && fullscreen())
            if (const SDL_DisplayID now = SDL_GetDisplayForWindow(d.window); now && now != d.fullscreen_display) d.fullscreen_on(true, now, false);
        // And back to the one that went away (a television switched off, a dock unplugged), once it is there again.
        if (e.type == SDL_EVENT_DISPLAY_REMOVED) d.screen_return.gone(e.display.displayID, std::chrono::steady_clock::now());
        if (e.type == SDL_EVENT_DISPLAY_ADDED && fullscreen() && !steam_game_mode()) {
            std::vector<SDL_DisplayID> ids;
            const std::vector<std::string> names = display_names(ids);
            for (size_t i = 0; i < ids.size(); ++i)
                if (ids[i] == e.display.displayID && d.screen_return.back(names[i])) {
                    say("the display \"%s\" is back: the game goes back to it", names[i].c_str());
                    move_to(names[i]);
                    break;
                }
        }
        if (e.type == SDL_EVENT_JOYSTICK_ADDED && !SDL_IsGamepad(e.jdevice.which)) {
            const SDL_JoystickID id = e.jdevice.which;
            if (d.map_wheel(id)) d.open_pad(id);
            else list_controllers();  // say why it isn't used
            // (Somebody has just plugged in what they mean to play with. Not at the start, where such a device may always be
            // there and mean nothing.)
            if (const SDL_JoystickType type = SDL_GetJoystickTypeForID(id);
                d.pads.empty() && std::find(d.there_at_start.begin(), d.there_at_start.end(), id) == d.there_at_start.end() &&
                (type == SDL_JOYSTICK_TYPE_UNKNOWN || type == SDL_JOYSTICK_TYPE_GAMEPAD) && !d.retries.waits(id)) {
                const char* const name = SDL_GetJoystickNameForID(id);
                d.tell({PadNews::Kind::unknown, name ? name : "", PadNews::kNeverUsed, 0});
            }
            d.read_stick(id);
        }
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) d.open_pad(e.gdevice.which);
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED) d.close_pad(e.gdevice.which);
        if (e.type == SDL_EVENT_JOYSTICK_REMOVED) d.unplug_wheel(e.jdevice.which), d.retries.gone(e.jdevice.which), d.leave_stick(e.jdevice.which);
        if (e.type == SDL_EVENT_JOYSTICK_AXIS_MOTION)
            for (Impl::Stick& stick : d.sticks)
                if (stick.id == e.jaxis.which) stick.axes.moved(e.jaxis.axis, e.jaxis.value);
        if (e.type == SDL_EVENT_JOYSTICK_BATTERY_UPDATED)
            for (Impl::Pad& pad : d.pads)
                if (pad.id == e.jbattery.which) pad.on_battery = e.jbattery.state == SDL_POWERSTATE_ON_BATTERY, pad.charge = e.jbattery.percent;
        const bool local_key = (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) &&
            e.key.windowID == keyboard_window && e.key.scancode > SDL_SCANCODE_UNKNOWN && e.key.scancode < SDL_SCANCODE_COUNT;
        // A non-repeating down starts a new press even if focus changes hid
        // the preceding release. Repeats keep the original press's owner.
        if (local_key && e.type == SDL_EVENT_KEY_DOWN) d.key_at = SDL_GetTicks();
        if (local_key && (e.type == SDL_EVENT_KEY_UP || !e.key.repeat))
            d.consumed_keys[e.key.scancode] = false;
        // Full screen, whatever else is going on.
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
            (e.key.key == SDLK_F11 || ((e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT)))) {
            if (local_key) d.consumed_keys[e.key.scancode] = true;
            set_fullscreen(!fullscreen());
            continue;
        }
        const SDL_MouseButtonFlags mouse_button = [&] {
            if ((e.type != SDL_EVENT_MOUSE_BUTTON_DOWN && e.type != SDL_EVENT_MOUSE_BUTTON_UP) ||
                e.button.windowID != keyboard_window) return SDL_MouseButtonFlags{0};
            switch (e.button.button) {
            case SDL_BUTTON_LEFT: return SDL_BUTTON_LMASK;
            case SDL_BUTTON_RIGHT: return SDL_BUTTON_RMASK;
            case SDL_BUTTON_MIDDLE: return SDL_BUTTON_MMASK;
            default: return SDL_MouseButtonFlags{0};
            }
        }();
        // A press starts fresh, and a release clears any menu ownership.
        d.consumed_mouse &= ~mouse_button;
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && e.window.windowID == keyboard_window)
            d.menu_mouse_buttons = 0;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_keys) d.menu_mouse_buttons |= mouse_button;
        const bool handled = d.hook && d.hook(&e);
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
            for (Impl::Pad& pad : d.pads) {
                if (pad.id != e.gbutton.which) continue;
                const uint32_t bit = button_bit(e.gbutton.button, pad.wheel);
                pad.consumed_buttons &= ~bit;
                if (handled && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                    pad.consumed_buttons |= bit;
                    if (accepts_keys) pad.menu_tapped |= bit;
                } else if (!handled && e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && accepts_keys) {
                    pad.tapped |= bit;
                }
                break;
            }
        }
        if (handled) {
            if (local_key && e.type == SDL_EVENT_KEY_DOWN) d.consumed_keys[e.key.scancode] = true;
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) d.consumed_mouse |= mouse_button;
            continue;
        }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && accepts_keys) mouse_pressed |= mouse_button;
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE && e.window.windowID == keyboard_window) mouse_pressed = 0;
        // SDL's held state is already up for a press and release in this poll.
        if (local_key && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && accepts_keys)
            d.tapped_keys[e.key.scancode] = true, d.key_order[e.key.scancode] = ++d.key_presses;
        if (e.type == SDL_EVENT_MOUSE_MOTION) {
            const float density = SDL_GetWindowPixelDensity(d.window);
            d.mouse_x = e.motion.x * density;
            d.mouse_y = e.motion.y * density;
            d.mouse_dx += e.motion.xrel * density;
            d.mouse_dy += e.motion.yrel * density;
            d.moved = true;
        }
    }
    d.update_idle_cursor(focused());
    d.look_at_window();
    const uint64_t now_ms = SDL_GetTicks();
    if (const uint32_t again = d.retries.due(now_ms)) d.try_again(again);
    for (Impl::Stick& stick : d.sticks) {
        for (size_t a = 0; a < stick.axes.size(); ++a)
            if (Sint16 v = 0; !stick.axes.knows(a) && SDL_GetJoystickAxisInitialState(stick.joystick, static_cast<int>(a), &v)) stick.axes.rests(a, v);
        stick.axes.polled(now_ms);
        for (size_t a = 0; a < stick.said.size(); ++a)
            if (!stick.said[a] && stick.axes.travelled(a)) {
                stick.said[a] = true;
                const char* const name = SDL_GetJoystickName(stick.joystick);
                say("controllers: axis %zu of \"%s\" moves (now %d)", a, name ? name : "?", stick.axes.value(a));
            }
    }
    if (d.learner.running()) {
        std::vector<PedalLearner::Axis> axes;
        for (const Impl::Stick& stick : d.sticks)
            for (size_t a = stick.wheel ? 1 : 0; a < stick.axes.size(); ++a)
                axes.push_back({stick.id, stick.device, static_cast<int>(a), stick.axes.value(a)});
        d.learner.look(axes, now_ms);
        if (!d.learner.running()) d.leave_spare_sticks();
    }
    d.stick_x = d.stick_y = d.left_x = d.left_y = 0;
    d.left_trigger = d.right_trigger = d.gas = d.brake = 0;
    d.gyro[0] = d.gyro[1] = d.gyro[2] = 0;
    d.gyro_ready = false;
    if (!focused()) {  // nothing is held while another window has the focus
        d.buttons = 0;
        for (Impl::Pad& pad : d.pads) pad.axis_held = 0, pad.now = {};
        d.lone_gas = d.lone_brake = 0;
        d.mouse_right = false;
        d.moved = false;
        d.mouse_dx = d.mouse_dy = 0;
        d.rumble_off();
        d.stop_wheel();
        return true;
    }
    uint32_t b = 0;
    float set_gas = 0, set_brake = 0;
    const bool pedals_set = d.set_pedals(set_gas, set_brake);
    for (Impl::Pad& pad : d.pads) {
        SDL_Gamepad* const p = pad.pad;
        uint32_t held = 0;
        uint32_t physical_buttons = 0;
        for (const auto& m : kGamepadButtons)
            if (SDL_GetGamepadButton(p, m.sdl)) physical_buttons |= m.bit;
        if (pad.wheel)
            for (const SDL_GamepadButton button : {SDL_GAMEPAD_BUTTON_MISC2, SDL_GAMEPAD_BUTTON_MISC3})
                if (SDL_GetGamepadButton(p, button)) physical_buttons |= button_bit(button, true);
        pad.consumed_buttons &= physical_buttons;
        d.menu_pad_buttons |= pad.menu_tapped | pad.consumed_buttons;
        held |= (physical_buttons | pad.tapped) & ~pad.consumed_buttons;
        if (d.pad_filter) held = d.pad_filter(pad.id, held);
        // The triggers and the stick as a D-pad press at half travel and let go a little below it (analog.hpp), so an
        // axis resting near half travel doesn't chatter and skip a menu cursor along.
        const int x = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
        const int left_trigger = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        const int right_trigger = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        uint32_t axis = 0;
        const auto axis_bit = [&](int value, uint32_t bit) {
            if (axis_pressed(value, 50, (pad.axis_held & bit) != 0)) axis |= bit;
        };
        if (!pad.wheel) {
            axis_bit(left_trigger, kPadLT);
            axis_bit(right_trigger, kPadRT);
        }
        // (A wheel half way round isn't a D-pad press: that would be all the way.)
        if (d.stick_as_dpad && !pad.wheel) {
            axis_bit(-x, kPadLeft);
            axis_bit(x, kPadRight);
            axis_bit(-y, kPadUp);
            axis_bit(y, kPadDown);
        }
        pad.axis_held = axis;
        held |= axis;
        // Each stick through its dead zone (the settings', round: analog.hpp), y up; of the controllers', the one
        // pushed furthest.
        const auto stick = [&](int sx, int sy, float& out_x, float& out_y, unsigned zone) {
            float fx = std::clamp(sx / 32767.0f, -1.0f, 1.0f), fy = std::clamp(sy / 32767.0f, -1.0f, 1.0f);
            stick_deadzone(fx, fy, zone);
            out_x = fx, out_y = -fy;
        };
        PadsHeld now;
        stick(SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTX), SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTY), now.right_x, now.right_y, d.deadzone);
        // (A wheel has no dead zone: the first quarter of its turn did nothing.)
        stick(x, y, now.left_x, now.left_y, pad.wheel ? 0 : d.deadzone);
        (pad.wheel ? now.brake : now.left_trigger) = std::clamp(left_trigger / 32767.0f, 0.0f, 1.0f);
        (pad.wheel ? now.gas : now.right_trigger) = std::clamp(right_trigger / 32767.0f, 0.0f, 1.0f);
        if (pad.wheel) {
            now.left_x = wheel_turned(now.left_x, d.wheel_turn);
            // (Its two buttons that are L2 and R2: all the way.)
            now.left_trigger = held & kPadLT ? 1.0f : 0.0f, now.right_trigger = held & kPadRT ? 1.0f : 0.0f;
            const auto own = std::find_if(d.sticks.begin(), d.sticks.end(), [&](const Impl::Stick& one) { return one.id == pad.id; });
            if (pedals_set) now.gas = set_gas, now.brake = set_brake;
            else if (own != d.sticks.end() && own->laid_out) now.gas = own->axes.gas(), now.brake = own->axes.brake();
        }
        now.buttons = held;
        pad.now = now;
        // (A press in the menu counts as well, and a wheel's pedal, well down: it is driven without a button.)
        const bool used = physical_buttons || pad.tapped || axis || std::max(now.gas, now.brake) > 0.75f;
        d.places.held(pad.id, physical_buttons | pad.tapped | axis, now_ms);
        if (pad.wheel && used) d.places.used(pad.id);
        // (A stick out of its dead zone is a player at it too; a wheel that rests a little to one side isn't.)
        if (used || (!pad.wheel && (now.left_x != 0 || now.left_y != 0 || now.right_x != 0 || now.right_y != 0)))
            pad.used_at = std::max<uint64_t>(now_ms, 1), d.last_used = pad.id;
        // (One that is turned, or its pedals moved, is being driven, if by less than that: pulled out, it is missed.)
        if (pad.wheel) {
            const std::array<float, 3> driven{now.left_x, now.gas, now.brake};
            const auto moved = [&](size_t i) { return std::fabs(driven[i] - (*pad.driven)[i]) > 0.05f; };
            if (!pad.driven) pad.driven = driven;
            else if (moved(0) || moved(1) || moved(2)) pad.driven = driven, pad.used_at = std::max<uint64_t>(now_ms, 1);
        }
        // (Of one in use: a spare's battery is nobody's business now.)
        if (pad.used_at == std::max<uint64_t>(now_ms, 1) && pad.battery.low(pad.on_battery, pad.charge)) {
            const char* const name = SDL_GetGamepadName(p);
            say("controllers: the battery of \"%s\" is at %d%%", name ? name : "a controller", pad.charge);
            d.tell({PadNews::Kind::battery, name ? name : "", 0, pad.charge});
        }
        // Use the first controller with a readable, finite sample.
        if (pad.gyro && !d.gyro_ready) {
            float sample[3]{};
            if (SDL_GetGamepadSensorData(p, SDL_SENSOR_GYRO, sample, 3) &&
                std::all_of(std::begin(sample), std::end(sample), [](float component) { return std::isfinite(component); })) {
                std::copy_n(sample, 3, d.gyro);
                d.gyro_ready = true;
            }
        }
        if (!pad.pressed && held) {
            pad.pressed = true;
            say("controllers: \"%s\" works (buttons 0x%x)", SDL_GetGamepadName(p) ? SDL_GetGamepadName(p) : "the controller", held);
        }
    }
    d.show_players();
    // All of them together: whichever stick and trigger is pushed furthest.
    PadsHeld all;
    for (const Impl::Pad& pad : d.pads) add_pad(all, pad.now);
    // (The player's own pedals beside a wheel that isn't one to SDL, or a controller.)
    d.lone_gas = pedals_set ? set_gas : 0, d.lone_brake = pedals_set ? set_brake : 0;
    all.gas = std::max(all.gas, d.lone_gas), all.brake = std::max(all.brake, d.lone_brake);
    b |= all.buttons;
    d.left_x = all.left_x, d.left_y = all.left_y, d.stick_x = all.right_x, d.stick_y = all.right_y;
    d.left_trigger = all.left_trigger, d.right_trigger = all.right_trigger, d.gas = all.gas, d.brake = all.brake;
    // (The mouse's buttons only while it is over this window: a click on another window isn't the game's.)
    const bool mouse_here = SDL_GetMouseFocus() == d.window;
    const SDL_MouseButtonFlags physical_mouse = mouse_here ? SDL_GetMouseState(nullptr, nullptr) : 0;
    const SDL_MouseButtonFlags mouse = mouse_here ? (physical_mouse & ~d.consumed_mouse) | mouse_pressed : 0;
    if (mouse & SDL_BUTTON_LMASK) b |= kPadClick;
    d.mouse_right = (mouse & SDL_BUTTON_RMASK) != 0;
    if (d.log_input && b != d.logged) say("input: buttons 0x%05x", b);
    d.logged = b;
    if (mouse_here)
        d.menu_mouse_buttons |= physical_mouse;
    else
        d.menu_mouse_buttons = 0;
    d.buttons = b;
    return true;
}

uint32_t Display::buttons() const { return impl_->buttons; }
uint32_t Display::buttons_for_menu() const {
    uint32_t buttons = impl_->buttons | impl_->menu_pad_buttons;
    if (impl_->menu_mouse_buttons & SDL_BUTTON_LMASK) buttons |= kPadClick;
    return buttons;
}
int Display::key_code(const char* name) const {
    const SDL_Scancode sc = SDL_GetScancodeFromName(name);
    return sc == SDL_SCANCODE_UNKNOWN ? -1 : static_cast<int>(sc);
}
bool Display::key_down(int code) const {
    if (code <= SDL_SCANCODE_UNKNOWN || code >= SDL_SCANCODE_COUNT) return false;
    return keyboard_state().down(code);
}
Display::KeyboardState Display::keyboard_state() const {
    static_assert(SDL_SCANCODE_UNKNOWN == 0);
    KeyboardState state;
    if (impl_->window == nullptr || !focused()) return state;
    int n = 0;
    const bool* k = SDL_GetKeyboardState(&n);
    state.tapped_ = impl_->tapped_keys;
    state.consumed_ = impl_->consumed_keys;
    state.order_ = impl_->key_order;
    if (k && n > 0) state.held_ = {k, static_cast<size_t>(n)};
    return state;
}
void Display::right_stick(float& x, float& y) const {
    x = impl_->stick_x;
    y = impl_->stick_y;
}
void Display::left_stick(float& x, float& y) const {
    x = impl_->left_x;
    y = impl_->left_y;
}
void Display::triggers(float& left, float& right) const {
    left = impl_->left_trigger;
    right = impl_->right_trigger;
}
void Display::pedals(float& gas, float& brake) const {
    gas = impl_->gas;
    brake = impl_->brake;
}
bool Display::has_wheel() const {
    return std::any_of(impl_->pads.begin(), impl_->pads.end(), [](const Impl::Pad& p) { return p.wheel; });
}
std::string Display::test_wheel_force(uint32_t id, bool reverse) {
    if (!impl_->window || !focused()) return "The window must have focus to test the wheel.";
    const auto& pads = impl_->pads;
    const auto pad = std::find_if(pads.begin(), pads.end(), [&](const Impl::Pad& p) { return p.id == id && p.wheel; });
    if (pad == pads.end()) return "The selected wheel is no longer connected.";
    using Result = WheelForceTest::Result;
    switch (impl_->wheel_force_test.start(SDL_GetGamepadJoystick(pad->pad), reverse)) {
        case Result::started: return {};
        case Result::busy: return "A wheel force test is already playing.";
        case Result::disconnected: return "The selected wheel is no longer connected.";
        case Result::unavailable: return "The wheel's force feedback device could not be opened.";
        case Result::unsupported: return "The wheel's driver does not expose constant steering force.";
        case Result::refused: return "The wheel's driver refused the steering force test.";
    }
    return "The wheel force test could not start.";
}
void Display::stop_wheel_force_test() { impl_->wheel_force_test.stop(); }
bool Display::use_wheel_forces(bool wanted) {
    Impl& d = *impl_;
    if (!wanted) {
        d.wheel_player.close();
        d.forceless_wheels.clear();  // (asked again when they are wanted again)
        return false;
    }
    if (d.wheel_player.is_open()) return true;
    for (const Impl::Pad& pad : d.pads) {
        if (!pad.wheel || std::find(d.forceless_wheels.begin(), d.forceless_wheels.end(), pad.id) != d.forceless_wheels.end()) continue;
        const char* const known = SDL_GetGamepadName(pad.pad);
        const std::string name = known ? known : "the steering wheel";
        if (d.wheel_player.open(SDL_GetGamepadJoystick(pad.pad))) {
            d.wheel_refusals = 0;
            say("controllers: \"%s\" is given the game's forces%s", name.c_str(),
                d.wheel_player.has_spring() ? "" : " (its driver has no spring: the wheel doesn't centre itself)");
            return true;
        }
        const std::string why = SDL_GetError();
        say("controllers: \"%s\" can't be given the game's forces: %s", name.c_str(),
            why.empty() ? "its driver has no constant force" : why.c_str());
        d.forceless_wheels.push_back(pad.id);
    }
    return false;
}
void Display::play_wheel_forces(const WheelForces& forces, float strength, bool reverse) {
    Impl& d = *impl_;
    if (!d.wheel_player.is_open()) return;
    if (!focused()) {
        d.wheel_player.stop();
        return;
    }
    d.wheel_player.play(forces, strength, reverse, SDL_GetTicks());
    if (const unsigned refused = d.wheel_player.refused(); refused != d.wheel_refusals) {
        if (!d.wheel_refusals) say("controllers: the wheel's driver refused a force: %s", SDL_GetError());
        d.wheel_refusals = refused;
    }
}
unsigned Display::pad_count() const { return static_cast<unsigned>(impl_->pads.size()); }
std::vector<PadNews> Display::take_pad_news() { return std::exchange(impl_->pad_news, {}); }
uint32_t Display::last_pad() const {
    const bool there = std::any_of(impl_->pads.begin(), impl_->pads.end(), [&](const Impl::Pad& p) { return p.id == impl_->last_used; });
    return there ? impl_->last_used : 0;
}
bool Display::pads_used_within(uint64_t ms) const {
    const uint64_t now = SDL_GetTicks();
    return std::any_of(impl_->pads.begin(), impl_->pads.end(), [&](const Impl::Pad& p) { return p.used_at && now - p.used_at < ms; });
}
bool Display::keyboard_used_within(uint64_t ms) const { return impl_->key_at && SDL_GetTicks() - impl_->key_at < ms; }
std::vector<SDL_Gamepad*> Display::menu_pads() const {
    std::vector<SDL_Gamepad*> out;
    for (const Impl::Pad& p : impl_->pads)
        if (!p.wheel) out.push_back(p.pad);
    return out;
}
std::vector<PadShown> Display::pads_shown() const {
    std::vector<PadShown> out;
    for (const Impl::Pad& p : impl_->pads) {
        if (p.wheel) {
            out.push_back(shown_wheel(p.id, p.now.left_x, p.now.gas, p.now.brake));
            continue;
        }
        const auto axis = [&](SDL_GamepadAxis a) { return std::clamp(static_cast<float>(SDL_GetGamepadAxis(p.pad, a)) / 32767.0f, -1.0f, 1.0f); };
        out.push_back(shown_controller(p.id, {axis(SDL_GAMEPAD_AXIS_LEFTX), axis(SDL_GAMEPAD_AXIS_RIGHTX)}, {axis(SDL_GAMEPAD_AXIS_LEFTY), axis(SDL_GAMEPAD_AXIS_RIGHTY)},
                                       {axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)}, impl_->deadzone));
    }
    if (float gas = 0, brake = 0; !has_wheel() && impl_->set_pedals(gas, brake)) out.push_back(shown_pedals(impl_->lone_gas, impl_->lone_brake));
    return out;
}
std::vector<AxesShown> Display::axes_shown() const {
    using Is = AxesShown::Is;
    std::vector<AxesShown> out;
    const PedalPlaces& own = impl_->pedals;
    float ignored = 0;
    const bool own_there = impl_->set_pedals(ignored, ignored);
    for (const Impl::Stick& stick : impl_->sticks) {
        AxesShown shown;
        const char* const name = SDL_GetJoystickName(stick.joystick);
        shown.name = name ? name : "";
        shown.wheel = stick.wheel;
        if (stick.wheel)
            shown.note = wheel_note(SDL_GetJoystickVendor(stick.joystick), SDL_GetJoystickProduct(stick.joystick), static_cast<int>(stick.axes.size()));
        for (size_t a = 0; a < stick.axes.size(); ++a) {
            const auto pedal = [&](const PedalPlace& place, size_t found) {
                return own_there ? place.device == stick.device && place.axis == static_cast<int>(a) : stick.wheel && stick.laid_out && a && found == a;
            };
            const bool gas = pedal(own.gas, stick.axes.gas_axis()), brake = pedal(own.brake, stick.axes.brake_axis());
            const Is is = gas && brake ? Is::both : gas ? Is::gas : brake ? Is::brake : stick.wheel && a == 0 ? Is::wheel : Is::unused;
            shown.axes.push_back({static_cast<float>(stick.axes.value(a) + 32768) / 65535.0f, is});
            shown.pedal_moved = shown.pedal_moved || ((a || !stick.wheel) && stick.axes.travelled(a));
        }
        out.push_back(std::move(shown));
    }
    return out;
}
std::vector<std::string> Display::unusable_pads() const {
    std::vector<std::string> out;
    impl_->retries.looked_at(SDL_GetTicks());  // (the list is on the screen: tried again while it is)
    int n = 0;
    SDL_JoystickID* const ids = SDL_GetJoysticks(&n);
    for (int i = 0; ids && i < n; ++i) {
        const char* const given = SDL_GetJoystickNameForID(ids[i]);
        const std::string name = given ? given : "A controller";
        if (impl_->retries.waits(ids[i]))
            out.push_back(name + " can't be opened yet: another program may be using it. It is tried again from time to time.");
        else if (!SDL_IsGamepad(ids[i]) && SDL_GetJoystickTypeForID(ids[i]) != SDL_JOYSTICK_TYPE_WHEEL)
            out.push_back(name + " is connected, but its buttons aren't known here: a gamecontrollerdb.txt with a line for it, in the game's data folder, makes it work.");
    }
    SDL_free(ids);
    return out;
}
bool Display::has_joystick() const {
    if (has_wheel()) return true;
    int n = 0;
    SDL_JoystickID* const ids = SDL_GetJoysticks(&n);
    const bool there = ids && std::any_of(ids, ids + n, [](SDL_JoystickID id) { return !SDL_IsGamepad(id); });
    SDL_free(ids);
    return there;
}
void Display::set_wheel(const std::string& pedals, unsigned turn) {
    Impl& d = *impl_;
    d.wheel_turn = turn;
    PedalPlaces places;
    if (!read_pedals(pedals, places) || places == d.pedals) return;
    d.pedals = places;
    if (d.window) d.read_sticks();
}
void Display::learn_pedals(bool on) {
    Impl& d = *impl_;
    if (!on) return d.learner.stop(), d.leave_spare_sticks();
    d.learner.start();
    if (d.window) d.read_sticks();
}
PedalStep Display::pedal_step() const { return impl_->learner.step(); }
std::string Display::learnt_pedals() const {
    return impl_->learner.step() == PedalStep::done ? pedals_text(impl_->learner.places()) : std::string();
}
const std::vector<std::string>& Display::refused_pads() {
#if defined(__linux__) && !defined(__ANDROID__)
    // A controller only root may read isn't in SDL's list at all: "none connected" was said with it plugged in.
    Impl& d = *impl_;
    if (const uint64_t now = SDL_GetTicks(); d.refused_at && now - d.refused_at < 3000) return d.refused;
    d.refused_at = std::max<uint64_t>(SDL_GetTicks(), 1);
    d.refused.clear();
    std::string list;
    if (std::FILE* const f = std::fopen("/proc/bus/input/devices", "r")) {  // (no size to read it by)
        char part[4096];
        for (size_t got; (got = std::fread(part, 1, sizeof part, f)) > 0;) list.append(part, got);
        std::fclose(f);
    }
    std::vector<std::pair<unsigned, unsigned>> listed;  // (one SDL reads another way, through its hidraw device, is there all the same)
    int count = 0;
    if (SDL_JoystickID* const sticks = SDL_GetJoysticks(&count)) {
        for (int i = 0; i < count; ++i) listed.emplace_back(SDL_GetJoystickVendorForID(sticks[i]), SDL_GetJoystickProductForID(sticks[i]));
        SDL_free(sticks);
    }
    for (const ListedPad& pad : listed_pads(list))
        if (access(("/dev/input/" + pad.event).c_str(), R_OK) != 0 && errno == EACCES && !read_another_way(pad, listed) &&
            std::find(d.refused.begin(), d.refused.end(), pad.name) == d.refused.end())
            d.refused.push_back(pad.name);
#endif
    return impl_->refused;
}
bool Display::mouse_moved(float& x, float& y) const {
    const Impl& d = *impl_;
    if (!d.moved) return false;
    x = (d.mouse_x - d.pic_x) / d.pic_w * 2.0f - 1.0f;
    y = 1.0f - (d.mouse_y - d.pic_y) / d.pic_h * 2.0f;
    return true;
}

bool Display::gyro(float& x, float& y, float& z) const {
    const Impl& d = *impl_;
    x = d.gyro[0], y = d.gyro[1], z = d.gyro[2];
    return d.gyro_ready;
}
void Display::capture_mouse(bool on) {
    Impl& d = *impl_;
    if (!d.window || on == d.mouse_captured) return;
    if (SDL_SetWindowRelativeMouseMode(d.window, on)) d.mouse_captured = on;
}
bool Display::has_gyro() const { return impl_->any_gyro(); }
void Display::mouse_delta(float& dx, float& dy) const {
    dx = impl_->mouse_dx;
    dy = impl_->mouse_dy;
}
bool Display::mouse_right() const { return impl_->mouse_right; }

void Display::rumble(bool on) {
    Impl& d = *impl_;
    // SDL's rumble runs for a set time: each call asks for a quarter of a second, renewed every 100 ms while it's
    // on, so a program that stops stops the rumble (and rumble held for longer than one request goes on).
    const bool active = on && focused();
    const uint64_t now = SDL_GetTicks();
    if (active == d.rumbling && (!active || now < d.rumble_until)) return;
    for (const Impl::Pad& p : d.pads) SDL_RumbleGamepad(p.pad, active ? 0xFFFF : 0, active ? 0xFFFF : 0, active ? 250 : 0);
    d.rumbling = active;
    d.rumble_until = now + 100;
}

bool Display::Impl::show(Src main, const Src* second, bool preserve_views) {
    Impl& d = *this;
    if (!preserve_views) {
        d.repeat_bindings.reset();
        d.post.invalidate_source();
    }
    const auto valid_aspect = [](const Src& src) {
        return std::isfinite(src.aspect) && src.aspect > 0 ? src.aspect : float(src.w) / float(src.h);
    };
    main.aspect = valid_aspect(main);
    last = main;
    last_had_second = second != nullptr;
    if (second) {
        last_second = *second;
        last_second.aspect = valid_aspect(last_second);
        second = inset_fraction > 0 ? &last_second : nullptr;
    }
    shown_any = true;
    d.repeats.lost();  // until this one is presented
    d.idle = {};
    VkImage dst;
    VkImageView dst_view;
    VkExtent2D dst_size;
    uint32_t index = 0;
    VkResult acquired_result = VK_SUCCESS;
    if (d.window) {
        if (d.background) return false;  // iPadOS and Android: nothing drawn in the background
        // Minimised, nobody sees it. (Windows gives such a window no size to draw into; elsewhere it was drawn to all the same.)
        if (SDL_GetWindowFlags(d.window) & SDL_WINDOW_MINIMIZED) {
            d.not_shown("minimised");
            d.wait_hidden();
            return false;
        }
        // (Not every driver answers a surface whose native window is gone with VK_ERROR_SURFACE_LOST_KHR.)
        if (g_new_surface.exchange(false)) d.surface_stale = true, d.surfaces_lost = 0;
        if (d.surface_stale && d.surface) d.recreate_surface();
        const bool rebuild = d.need_rebuild || d.vsync_built != d.picture.vsync ||
                             (!d.picture.vsync && d.variable_refresh_built != d.picture.variable_refresh) || !d.swapchain;
        if ((rebuild && !d.build_swapchain()) || !d.swapchain) {
            d.not_shown("the window has no surface or size to draw into");
            d.wait_hidden();
            return false;
        }
        const auto waited_from = std::chrono::steady_clock::now();
        bool present_timed_out = false;
        if (d.waits_for_present()) {
            // Bounded: a display that stops refreshing (asleep, covered) only costs 50 ms.
            const VkResult w = vkWaitForPresentKHR(d.gpu.device, d.swapchain, d.waitable_id, static_cast<uint64_t>(d.present_waited.left(d.waitable_id, waited_from).count()));
            if (w == VK_ERROR_OUT_OF_DATE_KHR) {
                d.out_of_date();
                return false;
            }
            if (d.picture_refused(w, "vkWaitForPresentKHR")) return d.wait_hidden(), false;
            if (w == VK_ERROR_SURFACE_LOST_KHR) {
                d.recreate_surface();
                return false;
            }
            present_timed_out = w == VK_TIMEOUT;
            if (!present_timed_out && w != VK_SUBOPTIMAL_KHR) check(w, "vkWaitForPresentKHR");
        }
        // Bounded too: a compositor that stops releasing images (a covered window on some
        // Wayland ones, a display asleep) drops this picture instead of stopping the game. Once one has timed out, the
        // next only ask (no wait, and none for the last present, which isn't shown either) until an image comes again,
        // paced as a minimised window is: the quarter second is paid once, not by every pass of the main loop (four a
        // second, and the controller read as seldom).
        const VkResult r = lose_surface_now() ? VK_ERROR_SURFACE_LOST_KHR :
            vkAcquireNextImageKHR(d.gpu.device, d.swapchain, d.acquire_stuck || present_timed_out ? 0 : 250'000'000, d.acquired, VK_NULL_HANDLE, &index);
        acquired_result = r;
        const bool was_stuck = std::exchange(d.acquire_stuck, r == VK_TIMEOUT || r == VK_NOT_READY);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            d.not_shown("the window's images are out of date each time one is asked for");
            d.out_of_date();
            return false;
        }
        if (d.picture_refused(r, "vkAcquireNextImageKHR")) {  // (the semaphore wasn't signalled)
            d.not_shown("there is no memory to show it");
            d.wait_hidden();
            return false;
        }
        if (r == VK_ERROR_SURFACE_LOST_KHR) {
            d.not_shown("the window's surface is lost");
            d.recreate_surface();
            return false;
        }
        if (d.acquire_stuck) {  // (the semaphore wasn't signalled: nothing to undo)
            d.not_shown("the display gives no image back (the window covered, or the screen asleep?)");
            if (d.show_watch.remake(std::chrono::steady_clock::now())) d.need_rebuild = true;
            if (was_stuck) d.wait_hidden();
            return false;
        }
        if (r != VK_SUBOPTIMAL_KHR) check(r, "vkAcquireNextImageKHR");
        ++d.present_stats.presents;
        d.present_stats.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waited_from).count();
        dst = d.swap_images[index];
        dst_view = d.swap_views[index];
        dst_size = d.extent;
    } else {
        dst = d.target.image;
        dst_view = d.target.view;
        dst_size = {d.target.width, d.target.height};
    }
    // The sources, through the sampler the settings ask for (the fence was
    // waited for: the sets aren't in use). The second is always smooth: it
    // is drawn smaller than it is.
    // The main picture's SMAA and FSR (FSR where it is shown larger than it is, and not at whole multiples, where its
    // pixels are the point): what the look samples is their result.
    const VkRect2D placed = d.place(dst_size, main.aspect, main.lines);
    const bool enlarged = placed.extent.width >= main.w && placed.extent.height >= main.h &&
                          (placed.extent.width > main.w || placed.extent.height > main.h);
    const bool fsr = d.picture.fsr && d.picture.scaling != Scaling::integer && enlarged;
    const Post::Result shown = d.post.prepare(main.image ? main.view : d.frame.view, main.w, main.h, d.picture.smaa, fsr, placed.extent.width,
                                              placed.extent.height, d.picture.sharpness);
    if (shown.view_recreated) d.repeat_bindings.reset();
    const PresentBindings bindings{
        shown.view,
        second ? (second->image ? second->view : d.frame2.view) : VK_NULL_HANDLE,
        d.picture.smooth || d.picture.look == Look::crt ? d.linear : d.nearest};
    // A repeated or uploaded frame can share bindings while its sampled views remain alive.
    if (d.repeat_bindings != bindings) {
        const VkDescriptorImageInfo ii[2]{
            {bindings.sampler, bindings.main, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {d.linear, bindings.second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (int i = 0; i < 2; ++i) {
            wr[i].dstSet = i ? d.set2 : d.set;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &ii[i];
        }
        vkUpdateDescriptorSets(d.gpu.device, second ? 2 : 1, wr, 0, nullptr);
        d.repeat_bindings = bindings;
    }

    // The queue's lock is for the submission and the present: the renderer's own waited while this picture was recorded. (Held
    // from here on where the overlay submits work of its own as it draws, a font's upload.)
    std::unique_lock<std::mutex> q;
    if (d.overlay && d.overlay_queue && d.overlay_now() != detail::OverlayUse::none) q = d.lock_queue();
    bool surface_lost = false, no_memory = false, stale = false;
    check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
    check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
    d.record(dst, dst_view, dst_size, d.window ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, placed, main, second);
    check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");

    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = d.cmd;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = d.acquired;
    // Waited where the swapchain image is first written (its layout change, then the drawing into it): the picture's
    // uploads, SMAA and FSR before it don't wait for the presentation engine to give the image back.
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (d.window) {
        signal.semaphore = d.rendered[index];
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = &wait;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &signal;
    }
    if (!q.owns_lock()) q = d.lock_queue();
    queue_submit(d.gpu, si, d.done);
    bool presented = true;
    if (d.window) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &d.rendered[index];
        pi.swapchainCount = 1;
        pi.pSwapchains = &d.swapchain;
        pi.pImageIndices = &index;
        const uint64_t id = ++d.present_id;
        VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        if (d.gpu.present_wait) pi.pNext = &pid;
        const VkResult r = vkQueuePresentKHR(d.gpu.queue, &pi);
        if (detail::swapchain_needs_refresh(acquired_result, r, d.suboptimal_rebuilds)) d.need_rebuild = true;
        // (Refused for want of memory, the image is still this program's and its semaphore signalled: both go as the images are
        // made anew.)
        no_memory = d.picture_refused(r, "vkQueuePresentKHR");
        if (!no_memory && r != VK_ERROR_OUT_OF_DATE_KHR && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_SURFACE_LOST_KHR) check(r, "vkQueuePresentKHR");
        presented = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
        if (presented) {
            d.waitable_id = id, d.surfaces_lost = 0, d.outdated = 0;
            d.pictures_refused.worked();
            d.repeats.presented(std::chrono::steady_clock::now(), d.overlay_now());
            d.shown_picture = d.picture, d.shown_inset = d.inset_fraction;
            if (const std::string said = d.show_watch.shown(std::chrono::steady_clock::now()); !said.empty()) note("window: %s", said.c_str());
        } else {
            d.not_shown(no_memory                        ? "there is no memory to show it"
                        : r == VK_ERROR_SURFACE_LOST_KHR ? "the window's surface is lost"
                                                         : "the window's images are out of date as they are shown");
            stale = r == VK_ERROR_OUT_OF_DATE_KHR;
        }
        surface_lost = r == VK_ERROR_SURFACE_LOST_KHR;
    } else {
        d.readback_current = false;
    }
    if (surface_lost) {  // (it waits for the queue itself)
        if (q.owns_lock()) q.unlock();
        d.recreate_surface();
    } else if (no_memory || stale) {  // (neither wait with the queue held)
        if (q.owns_lock()) q.unlock();
        if (no_memory) d.wait_hidden();
        else d.out_of_date();
    }
    return presented;
}

void Display::present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines) {
    Impl& d = *impl_;
    if (!rgba || !d.valid_frame_size(width, height)) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    const bool preserve_views = !d.last.image && d.frame.view && d.frame.width == width && d.frame.height == height;
    d.upload(d.staging, d.frame, width, height, rgba);
    if (d.show({VK_NULL_HANDLE, VK_NULL_HANDLE, width, height, aspect, lines}, nullptr, preserve_views)) d.count_new();
}

void Display::present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines,
                            VkImageLayout source_layout, bool new_picture) {
    Impl& d = *impl_;
    if (!image || !view || !d.valid_frame_size(width, height)) return;
    if (!new_picture && !d.last_had_second && d.in_window_already({image, view, width, height, aspect, lines, source_layout})) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    if (d.show({image, view, width, height, aspect, lines, source_layout}, nullptr) && new_picture) d.count_new();
}

void Display::present_pair(const Frame& main, const Frame& second) {
    Impl& d = *impl_;
    if (!main.rgba || !d.valid_frame_size(main.width, main.height)) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    d.upload(d.staging, d.frame, main.width, main.height, main.rgba);
    const bool second_ok = second.rgba && d.valid_frame_size(second.width, second.height);
    if (second_ok) d.upload(d.staging2, d.frame2, second.width, second.height, second.rgba);
    const Impl::Src b{VK_NULL_HANDLE, VK_NULL_HANDLE, second.width, second.height, second.aspect, second.lines};
    if (d.show({VK_NULL_HANDLE, VK_NULL_HANDLE, main.width, main.height, main.aspect, main.lines}, second_ok ? &b : nullptr)) d.count_new();
}

void Display::present_images(const Drawn& main, const Drawn& second) {
    Impl& d = *impl_;
    if (!main.image || !main.view || !d.valid_frame_size(main.width, main.height)) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    const Impl::Src b{second.image, second.view, second.width, second.height, second.aspect, second.lines};
    const bool second_ok = second.image && second.view && d.valid_frame_size(second.width, second.height);
    if (d.show({main.image, main.view, main.width, main.height, main.aspect, main.lines}, second_ok ? &b : nullptr)) d.count_new();
}

void Display::set_inset(float fraction) { impl_->inset_fraction = std::isfinite(fraction) ? fraction : 0.0f; }

bool Display::mouse_on_inset(float& u, float& v) const {
    const Impl& d = *impl_;
    return point_in(d.inset, d.mouse_x, d.mouse_y, u, v);
}

bool Display::mouse_on_picture(float& u, float& v) const {
    const Impl& d = *impl_;
    float a = 0, b = 0;
    if (!point_in({d.pic_x, d.pic_y, d.pic_w, d.pic_h}, d.mouse_x, d.mouse_y, a, b)) return false;
    float iu = 0, iv = 0;
    if (point_in(d.inset, d.mouse_x, d.mouse_y, iu, iv)) return false;  // the second picture is over it there
    u = a, v = b;
    return true;
}

Display::PresentStats Display::take_present_stats() {
    const PresentStats s = impl_->present_stats;
    impl_->present_stats = {};
    return s;
}
const FrameTimes& Display::frame_times() const { return impl_->times; }
void Display::set_queue_lock(std::mutex* lock) { impl_->queue_lock = lock; }

void Display::present_again() {
    Impl& d = *impl_;
    if (d.shown_any && d.in_window_already(d.last)) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    if (!d.shown_any) {  // nothing yet: black
        static const uint8_t black[4] = {0, 0, 0, 255};
        d.upload(d.staging, d.frame, 1, 1, black);
        d.show({VK_NULL_HANDLE, VK_NULL_HANDLE, 1, 1, 16.0f / 9.0f, 0}, nullptr);
        return;
    }
    d.show(d.last, d.last_had_second ? &d.last_second : nullptr, true);
}

void Display::pause_frame_times() { impl_->counting = false; }
void Display::forget_frame_times() { impl_->times.clear(), impl_->counting = false; }
bool Display::out_of_sight() const {
    return impl_->window && (SDL_GetWindowFlags(impl_->window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) != 0;
}
bool Display::minimized() const { return impl_->window && (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_MINIMIZED) != 0; }

Gpu& Display::gpu() { return impl_->gpu; }

std::vector<uint8_t> Display::read_back() {
    Impl& d = *impl_;
    if (d.window) die("read_back is for headless displays");
    const size_t bytes = size_t{d.target.width} * d.target.height * 4;
    if (!d.shown_any) {
        std::vector<uint8_t> black(bytes, 0);
        for (size_t i = 3; i < bytes; i += 4) black[i] = 255;
        return black;
    }
    if (!d.readback_current) {
        wait_fence(d.gpu.device, d.done, "the window's last picture");
        if (!d.readback.buffer)
            d.readback = Buffer::readback(d.gpu, bytes, d.readback_coherent);
        const Buffer& out = d.readback;
        check(vkResetFences(d.gpu.device, 1, &d.done), "vkResetFences");
        check(vkResetCommandBuffer(d.cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(d.cmd, &bi), "vkBeginCommandBuffer");
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {d.target.width, d.target.height, 1};
        vkCmdCopyImageToBuffer(d.cmd, d.target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &region);
        transfer_to_host(d.cmd);
        check(vkEndCommandBuffer(d.cmd), "vkEndCommandBuffer");
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = d.cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        {
            const auto q = d.lock_queue();
            queue_submit(d.gpu, si, d.done);
        }
        wait_fence(d.gpu.device, d.done, "the window's last picture");
        if (!d.readback_coherent) {
            const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, out.memory, 0, VK_WHOLE_SIZE};
            check(vkInvalidateMappedMemoryRanges(d.gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
        }
        d.readback_current = true;
    }
    const auto* p = static_cast<const uint8_t*>(d.readback.mapped);
    return std::vector<uint8_t>(p, p + bytes);
}

void Display::resize_headless(uint32_t width, uint32_t height) {
    Impl& d = *impl_;
    if (d.window || !d.valid_frame_size(width, height) || (width == d.target.width && height == d.target.height)) return;
    wait_fence(d.gpu.device, d.done, "the window's last picture");
    d.readback.destroy(d.gpu), d.target.destroy(d.gpu);
    d.readback_current = false;
    d.options.width = width, d.options.height = height;
    d.target = Image::create(d.gpu, width, height, kFrameFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}

const std::string& Display::device_name() const { return impl_->gpu.name; }

void Display::set_picture(const Picture& p) {
    const Picture defaults;
    const auto strength = [](float value, float fallback) {
        return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : fallback;
    };
    impl_->picture = p;
    impl_->picture.scanlines = strength(p.scanlines, defaults.scanlines);
    impl_->picture.mask = strength(p.mask, defaults.mask);
    impl_->picture.sharpness = strength(p.sharpness, defaults.sharpness);
    const auto within = [](float value, float least, float most, float fallback) {
        return std::isfinite(value) ? std::clamp(value, least, most) : fallback;
    };
    impl_->picture.brightness = within(p.brightness, -0.5f, 0.5f, 0);
    impl_->picture.contrast = within(p.contrast, 0.5f, 1.5f, 1);
    impl_->picture.saturation = within(p.saturation, 0, 2, 1);
    impl_->picture.gamma = within(p.gamma, 0.5f, 2, 1);
}
void Display::set_pipeline_cache(VkPipelineCache cache) {
    impl_->pipeline_cache = cache;
    impl_->post.set_pipeline_cache(cache);
}
VkPipelineCache Display::pipeline_cache() const { return impl_->pipeline_cache; }
bool Display::fsr_available() const { return impl_->post.fsr_available(); }
void Display::set_stick_deadzone(unsigned percent) { impl_->deadzone = std::min(percent, 50u); }
bool Display::cursor_hidden() const { return impl_->cursor_idle_hidden || impl_->mouse_captured; }
bool Display::focused() const { return !impl_->window || (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS) != 0; }
const Picture& Display::picture() const { return impl_->picture; }

#if defined(QILIN_IOS)
bool Display::fullscreen() const { return impl_->window != nullptr; }  // the whole screen, always
#else
bool Display::fullscreen() const { return impl_->window && (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_FULLSCREEN) != 0; }
#endif
void Display::window_has_new_surface() { g_new_surface.store(true); }
bool Display::take_low_memory() { return impl_->low_memory.exchange(false); }
bool Display::in_background() const { return impl_->background; }
// The fullscreen mode for even frames: the desktop's (borderless) when its
// refresh is a whole multiple of 60 Hz (or of 59.94) within 0.5%, or with
// variable refresh; else the highest mode at the same size that is, if any.
static const SDL_DisplayMode* even_mode(SDL_DisplayID id, const Picture& p, std::string& why) {
    const SDL_DisplayMode* desk = SDL_GetDesktopDisplayMode(id);
    if (!desk || p.variable_refresh || !p.match_refresh || !p.vsync) return nullptr;
    const auto even = [](const SDL_DisplayMode& m) {
        const double hz = m.refresh_rate_numerator && m.refresh_rate_denominator
                              ? double(m.refresh_rate_numerator) / double(m.refresh_rate_denominator) : double(m.refresh_rate);
        for (int k = 1; k <= 8; ++k)
            if (std::fabs(hz / k - 60.0) <= 0.3 || std::fabs(hz / k - 59.94) <= 0.3) return true;
        return false;
    };
    // (A display that reports no refresh rate isn't uneven: it says nothing, and no mode is switched for it.)
    if ((desk->refresh_rate <= 0 && !desk->refresh_rate_numerator) || even(*desk)) return nullptr;
    int n = 0;
    SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(id, &n);
    const SDL_DisplayMode* best = nullptr;
    for (int i = 0; modes && i < n; ++i)
        // (At the desktop's pixel density too: a Retina desktop's 1x mode of the same size is a quarter of its pixels.)
        if (modes[i]->w == desk->w && modes[i]->h == desk->h && modes[i]->pixel_density == desk->pixel_density && even(*modes[i]) &&
            (!best || modes[i]->refresh_rate > best->refresh_rate))
            best = modes[i];
    char line[320];
    if (best)
        std::snprintf(line, sizeof line, "fullscreen at %dx%d %.2f Hz: the desktop's %.2f Hz isn't a multiple of 60 Hz (frames would be uneven)",
                      best->w, best->h, double(best->refresh_rate), double(desk->refresh_rate));
    else
        std::snprintf(line, sizeof line, "the desktop's %.2f Hz isn't a multiple of 60 Hz and the display has no mode at %dx%d that is: "
                      "frames are uneven (variable refresh, if the display has it, shows them evenly)",
                      double(desk->refresh_rate), desk->w, desk->h);
    why = line;
    static SDL_DisplayMode chosen;  // SDL keeps a pointer to the mode it's given only for the call
    if (best) chosen = *best;
    SDL_free(modes);
    return best ? &chosen : nullptr;
}

void Display::set_fullscreen(bool on) {
    if (!impl_->window) return;
    // (In Steam's game mode over the whole screen whatever is asked: a smaller window would be blurred up to it.)
    on = on || steam_game_mode();
    impl_->fullscreen_on(on, SDL_GetDisplayForWindow(impl_->window));
}
// A mode is its display's: SDL takes the window to the display of the mode it's given.
void Display::Impl::fullscreen_on(bool on, SDL_DisplayID display, [[maybe_unused]] bool chosen) {
#if defined(QILIN_IOS)
    return;  // the whole screen, always: no modes to choose
#elif defined(__ANDROID__)
    // SDL switches the Activity's system bars without changing the display's mode.
    SDL_SetWindowFullscreen(window, on);
    return;
#endif
    std::string why;
    // (Steam's game mode has the screen itself and only pretends to change its mode.)
    const SDL_DisplayMode* mode = on && !steam_game_mode() ? even_mode(display, picture, why) : nullptr;
    mode_note = why;
    if (on) {
        fullscreen_display = display;
        std::vector<SDL_DisplayID> ids;
        const std::vector<std::string> names = display_names(ids);
        for (size_t i = 0; i < ids.size(); ++i)
            if (ids[i] == display) screen_return.on(display, names[i], std::chrono::steady_clock::now(), chosen);
    } else {
        screen_return.left();
    }
    SDL_SetWindowFullscreenMode(window, mode);  // nullptr: borderless, at the desktop's mode
    SDL_SetWindowFullscreen(window, on);
}
const std::string& Display::mode_note() const { return impl_->mode_note; }
bool Display::take_fullscreen_changed() { return std::exchange(impl_->fullscreen_changed, false); }

double Display::refresh_hz() const {
    if (!impl_->window) return 0;
    const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(impl_->window));
    if (!m) return 0;
    return m->refresh_rate_numerator && m->refresh_rate_denominator ? double(m->refresh_rate_numerator) / double(m->refresh_rate_denominator)
                                                                    : double(m->refresh_rate);
}

std::vector<std::string> Display::monitors() const {
    if (!impl_->window) return {};
    std::vector<SDL_DisplayID> ids;
    return display_names(ids);
}
void Display::move_to(const std::string& monitor) {
    SDL_Window* w = impl_->window;
    if (!w) return;
    const SDL_DisplayID id = display_named(monitor);
    const bool full = fullscreen();
    if (full) SDL_SetWindowFullscreen(w, false);
    const int at = int(SDL_WINDOWPOS_CENTERED_DISPLAY(id));
    // (A maximised window stays where it is whatever place it is given: an ordinary one for the way. Its size there is the one
    // it had before, which a window system may tell late.)
    const bool maximized = !full && (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) != 0;
    if (maximized) {
        SDL_RestoreWindow(w);
        SDL_SyncWindow(w);
    }
    // (Fitted to the display it goes to: a window the size of a large monitor's, moved to a smaller one, had its
    // title bar off the screen.)
    int width = 0, height = 0;
    if (!full && SDL_GetWindowSize(w, &width, &height)) {
        const int was_w = width, was_h = height;
        fit_window(usable_area(id), true, width, height);
        if (width != was_w || height != was_h) SDL_SetWindowSize(w, width, height);
    }
    SDL_SetWindowPosition(w, at, at);
    // (Not the mode chosen before: that is the old display's, and would take the window back there.)
    if (full) impl_->fullscreen_on(true, id);
    if (maximized) {
        SDL_SyncWindow(w);
        SDL_MaximizeWindow(w);
    }
}

bool Display::window_geometry(int& x, int& y, int& width, int& height, bool& maximized) const {
    SDL_Window* w = impl_->window;
    if (!w) return false;
    const SDL_WindowFlags flags = SDL_GetWindowFlags(w);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)) {
        // As it was before: the next start, out of full screen or no longer maximised, has the window the player knows.
        if (!(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) maximized = true;
        else if (impl_->was_maximized) maximized = *impl_->was_maximized;
        if (const auto& before = impl_->normal.kept()) x = before->x, y = before->y, width = before->w, height = before->h;
        // (Maximised on another display than the one it was on before: to open there.)
        if ((flags & SDL_WINDOW_MAXIMIZED) && !(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED))) {
            centre_on_other(usable_area(SDL_GetDisplayForWindow(w)), x, y, width, height);
        }
        return true;
    }
    maximized = false;
    int px = 0, py = 0, pw = 0, ph = 0;
    if (!SDL_GetWindowPosition(w, &px, &py) || !SDL_GetWindowSize(w, &pw, &ph) || pw <= 0 || ph <= 0) return false;
    x = px, y = py, width = pw, height = ph;
    return true;
}

void* Display::sdl_window() const { return impl_->window; }
VkFormat Display::swap_format() const { return impl_->window ? impl_->swap_format : VK_FORMAT_UNDEFINED; }
uint32_t Display::swap_image_count() const { return static_cast<uint32_t>(impl_->swap_images.size()); }
void Display::set_event_hook(std::function<bool(const void*)> hook) { impl_->hook = std::move(hook); }
void Display::set_pad_filter(std::function<uint32_t(uint32_t, uint32_t)> filter) { impl_->pad_filter = std::move(filter); }
// The system's word on the app itself (iPadOS, Android): SDL queues none of these events, it only tells its event watches,
// as the system may stop the app the moment they return. poll looked for them in the queue, where they never came, so the
// game and its sound went on behind the home screen.
bool Display::Impl::app_event_watch(void* user, SDL_Event* event) {
    Impl& d = *static_cast<Impl*>(user);
    switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
    case SDL_EVENT_TERMINATING:
        if (std::this_thread::get_id() != d.loop_thread) break;
        // iPadOS allows no GPU work in the background, and Android takes the window's surface away: from "will enter the
        // background" (the app no longer in front: Control Centre, a call, the home screen) nothing is presented, and what
        // was submitted is let finish. The caller stops its own drawing too (in_background).
        if (!std::exchange(d.background, true)) {
            d.finish_submitted();
            say("the app is in the background: the game is paused");
            if (d.on_background) d.on_background();
        }
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        if (std::this_thread::get_id() != d.loop_thread) break;
        // The window's images are made again (they may have changed size, or be out of date).
        if (std::exchange(d.background, false)) {
            d.need_rebuild = true, d.suboptimal_rebuilds = 0;
#if defined(__ANDROID__)
            d.surface_stale = true, d.surfaces_lost = 0;
#endif
            say("the app is in front again: the game goes on");
        }
        break;
    case SDL_EVENT_LOW_MEMORY: d.low_memory.store(true); break;
    case SDL_EVENT_WILL_ENTER_FOREGROUND: break;
    default: return true;
    }
    // Into the queue, for poll and the menu, in its place among the others. (Not SDL_PushEvent, which would come back here.)
    if (!event->common.timestamp) event->common.timestamp = SDL_GetTicksNS();
    (void)SDL_PeepEvents(event, 1, SDL_ADDEVENT, 0, 0);
    return true;
}
// Everything submitted so far finished, two seconds at the most: vkDeviceWaitIdle has no limit, and the system ends an app
// that keeps it waiting as it leaves the front. (A device that is lost is found out by the next picture.) The queue is the
// renderer's thread's too: its turn is waited for no longer, and is this thread's already while the game is parked
// (hold_queue), where the app may come to the front and leave it again within one poll.
void Display::Impl::finish_submitted() {
    if (!gpu.device) return;
    std::unique_lock<std::mutex> turn;
    if (queue_lock && !queue_held) {
        turn = std::unique_lock<std::mutex>(*queue_lock, std::try_to_lock);
        for (int waited = 0; !turn && waited < 200; ++waited) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            (void)turn.try_lock();
        }
        if (!turn) return;
    }
    const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence all = VK_NULL_HANDLE;
    if (vkCreateFence(gpu.device, &fi, nullptr, &all) != VK_SUCCESS) return;
    VkResult r = vkQueueSubmit2(gpu.queue, 0, nullptr, all);
    if (r == VK_SUCCESS && (r = vkWaitForFences(gpu.device, 1, &all, VK_TRUE, 2'000'000'000)) == VK_TIMEOUT) {
        say("the graphics card hasn't finished the last pictures in two seconds: left to it");
        return;  // (the fence too: it is still the card's)
    }
    vkDestroyFence(gpu.device, all, nullptr);
}
void Display::hold_queue(bool on) {
    Impl& d = *impl_;
    if (!d.queue_lock || on == d.queue_held) return;
    if (on) d.queue_lock->lock();
    else d.queue_lock->unlock();
    d.queue_held = on;
}
void Display::set_background_step(std::function<void()> step) { impl_->on_background = std::move(step); }

// Windows runs a window's move and resize in a loop of its own, inside the message pump: poll's SDL_PollEvent doesn't
// return until the mouse is let go, so the picture stood still for as long as the window was held, while the game and its
// sound went on. SDL ticks that loop (every 10 ms or so) with an expose event marked as a live resize, which an event
// watch sees as it is sent: set_live_resize's step runs then.
void Display::set_live_resize(std::function<void()> step) {
    Impl& d = *impl_;
    d.live_step = std::move(step);
    if (d.live_watch || !d.window) return;
    const SDL_EventFilter watch = [](void* user, SDL_Event* e) -> bool {
        Impl& w = *static_cast<Impl*>(user);
        if (e->type != SDL_EVENT_WINDOW_EXPOSED || e->window.data1 != 1 || !w.window || e->window.windowID != SDL_GetWindowID(w.window))
            return true;
        if (!w.live_step || w.in_live_step) return true;
        w.in_live_step = true;
        w.live_step();
        w.in_live_step = false;
        return true;
    };
    if (SDL_AddEventWatch(watch, &d)) d.live_watch = watch;
}
void Display::set_overlay(std::function<void(VkCommandBuffer)> overlay) { impl_->overlay = std::move(overlay); }
void Display::set_overlay_use(Overlay use, bool uses_queue) { impl_->overlay_use = use, impl_->overlay_queue = uses_queue; }
bool Display::ready_for_picture(std::chrono::steady_clock::time_point until) {
    Impl& d = *impl_;
    if (!d.window || d.background || d.in_live_step || d.need_rebuild || !d.swapchain) return true;
    const auto left = [&](std::chrono::nanoseconds most) {
        return static_cast<uint64_t>(std::clamp<std::chrono::nanoseconds>(until - std::chrono::steady_clock::now(), std::chrono::nanoseconds(0), most).count());
    };
    // (Longer than this at it, the wait that says so and gives up in the end: wait_fence.)
    constexpr auto kLong = std::chrono::milliseconds(500);
    const auto now = std::chrono::steady_clock::now();
    if (vkWaitForFences(d.gpu.device, 1, &d.done, VK_TRUE, left(kLong)) == VK_TIMEOUT) {
        if (d.gpu_waited_since == std::chrono::steady_clock::time_point{}) d.gpu_waited_since = now;
        return std::chrono::steady_clock::now() - d.gpu_waited_since > kLong;
    }
    d.gpu_waited_since = {};
    if (!d.waits_for_present()) return true;
    const std::chrono::nanoseconds most = d.present_waited.left(d.waitable_id, now);
    return most <= std::chrono::nanoseconds(0) || vkWaitForPresentKHR(d.gpu.device, d.swapchain, d.waitable_id, left(most)) != VK_TIMEOUT;
}
void Display::set_idle_wait(std::function<void(std::chrono::nanoseconds)> wait) { impl_->idle_wait = std::move(wait); }

}  // namespace qilin::host
