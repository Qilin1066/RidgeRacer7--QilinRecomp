// The settings menu (menu.hpp), WindWakerHD--QilinRecomp's with this game's
// pages. Runtime code: no std::format.
// <cfloat> first: imgui.h uses FLT_MAX, and Darwin's <math.h>, reached first through the headers below, includes
// <float.h> for its infinity and NaN alone, after which a later include of it gives nothing more.
#include <cfloat>

#include "menu.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <array>
#include <iterator>
#include <bit>
#include <cstdio>
#include <system_error>
#include <ctime>
#include <cstring>
#include <string>
#include <vector>

#include "menu_language.hpp"
#include "menu_pads.hpp"
#include "menu_widgets.hpp"
#include "interpolation_cadence.hpp"
#include "computer.hpp"
#include "font_file.hpp"
#include "report_words.hpp"
#include "pad_words.hpp"
#include "pad_words_said.hpp"
#include "sound_calls.hpp"
#include "pause.hpp"
#include "phone.hpp"
#include "qilin/host/capture.hpp"
#include "qilin/host/game_mode.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/path.hpp"
#include "renderer.hpp"
#include "two_players.hpp"
#include "qilin/rt/report.hpp"

#ifndef RIDGERACER7_VERSION
#define RIDGERACER7_VERSION "?"
#endif

namespace rr7 {
namespace host = qilin::host;
namespace ImGui = qilin::widgets;  // (each text shown is said in the menu's language)

namespace {

constexpr uint64_t kHintMs = 8000;     // how long the hint shows at the start
constexpr uint64_t kCaptureMs = 6000;  // how long a control waits to be pressed
constexpr uint64_t kBannerMs = 6000;   // how long the capture's banner shows
constexpr unsigned kCaptureFrames = 4; // F9: this many pictures in a row
// The menu waits this long for the game's frames to stop (pause.hpp) before it opens over a game that hasn't (one
// loading, say, with no flips to hold it at).
constexpr uint64_t kPauseWaitMs = 1000;
[[maybe_unused]] constexpr uint64_t kDisplayTrialMs = 15000;  // how long the window stays on a display nobody has said they see
constexpr uint64_t kRestAfterMs = 700, kRestingMs = 250;  // an open menu left alone this long is drawn this rarely

#if defined(QILIN_MENU_HANDHELD)
constexpr const char* kCloseLabel = "Close", *kWaitingForPress = "Press a key or a button of the controller... (a touch: cancel, %u s)";
constexpr const char* kPictureDefaults = "Put this page's picture settings back to the defaults? The graphics device stays as it is.";
#else
constexpr const char* kCloseLabel = "Close (Esc)", *kWaitingForPress = "Press a key, a pad button or click... (Esc: cancel, %u s)";
constexpr const char* kPictureDefaults = "Put this page's picture settings back to the defaults? The window, the display and the graphics device stay as they are.";
#endif

// ImGui's Vulkan backend loads its functions through volk's loader.
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkVoidFunction load(const char* name, void*) { return vkGetInstanceProcAddr(g_instance, name); }

// A key as the keyboard's layout names it: the settings keep SDL's scancode names (where the key sits, named as on a US
// keyboard), so an AZERTY player's Z key showed as "W" and their W key as "Z". Empty if SDL has no name for it, or one the
// menu's font can't show. (As SDL's events name keys, `true`: an AZERTY keyboard's row of numbers by its numbers, and a
// Russian or Greek keyboard by the Latin letters on it. They showed as "&" and as "?".)
std::string shown_key_name(const char* name) {
    if (!name) return {};
    for (const char* at = name; *at; ++at)
        if (static_cast<unsigned char>(*at) > 0xC3) return {};  // (past Latin-1, where the font ends)
    return name;
}
std::string layout_key_name(const std::string& scancode_name) {
    const SDL_Scancode sc = SDL_GetScancodeFromName(scancode_name.c_str());
    if (sc == SDL_SCANCODE_UNKNOWN) return {};
    return shown_key_name(SDL_GetKeyName(SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, true)));
}
const KeyLabel kLayoutKeys = layout_key_name;
void check(VkResult r) {
    if (r < 0) qilin::rt::log("settings menu: Vulkan error %d", int(r));
}

uint32_t lowest_bit(uint32_t v) { return v & (~v + 1); }

// Where the menu draws: the window less what the system covers (an iPad's rounded corners, the home indicator's strip:
// SDL's safe area; the whole window on a desktop), in ImGui's coordinates (the window's).
void usable_area(SDL_Window* window, ImVec2& pos, ImVec2& size) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    pos = vp->WorkPos, size = vp->WorkSize;
    SDL_Rect safe{};
    if (!window || !SDL_GetWindowSafeArea(window, &safe) || safe.w <= 0 || safe.h <= 0) return;
    const float x0 = std::max(pos.x, vp->Pos.x + float(safe.x)), y0 = std::max(pos.y, vp->Pos.y + float(safe.y));
    const float x1 = std::min(pos.x + size.x, vp->Pos.x + float(safe.x + safe.w));
    const float y1 = std::min(pos.y + size.y, vp->Pos.y + float(safe.y + safe.h));
    if (x1 > x0 && y1 > y0) pos = ImVec2(x0, y0), size = ImVec2(x1 - x0, y1 - y0);
}

// A question over the menu, its words no wider than what is free (after it, end_question).
bool begin_question(SDL_Window* window, const char* name) {
    ImVec2 at, size;
    usable_area(window, at, size);
    return ImGui::begin_question(name, at, size, ImGuiWindowFlags_NoMove);
}

const char* row_label(unsigned row) { return row < kControlCount ? control_label(Control(row)) : "Mute the sound"; }

// A choice of a few named values, shown by their labels.
void combo(const char* label, std::string& value, const char* const* names, const char* const* labels, int n) {
    int at = 0;
    for (int i = 0; i < n; ++i)
        if (value == names[i]) at = i;
    if (ImGui::BeginCombo(label, labels[at])) {
        for (int i = 0; i < n; ++i)
            if (ImGui::Selectable(labels[i], i == at)) value = names[i];
        ImGui::EndCombo();
    }
}

// A name the console gives the game (settings.cpp's rule: printable ASCII, no #), kept as it was before while it's empty.
void name_field(const char* label, std::string& value, size_t most) {
    static std::string before;    // (of the one field being typed in: emptied letter by letter, it kept the last letter)
    static bool refused = false;  // the last letter typed is one the console's names can't have
    char buffer[128];
    std::snprintf(buffer, sizeof buffer, "%s", value.c_str());
    const auto filter = [](ImGuiInputTextCallbackData* d) {
        bool& no = *static_cast<bool*>(d->UserData);
        no = d->EventChar < 0x20 || d->EventChar >= 0x7f || d->EventChar == '#';
        return no ? 1 : 0;
    };
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);
    const bool changed = ImGui::InputText(label, buffer, std::min(sizeof buffer, most + 1), ImGuiInputTextFlags_CallbackCharFilter, filter, &refused);
    if (ImGui::IsItemActivated()) before = value, refused = false;
    if (changed) {
        std::string typed = buffer;
        while (!typed.empty() && typed.front() == ' ') typed.erase(typed.begin());
        while (!typed.empty() && typed.back() == ' ') typed.pop_back();
        value = typed.empty() ? before : typed;
    }
    if (refused && ImGui::IsItemActive()) ImGui::TextWrapped("Only A to Z, numbers and signs but #: the console's names have no other letters.");
}

// The explanations' grey, lighter than ImGui's: that was 3.5 to 1 against the menu over a bright picture, where small words
// need 4.5 to 1.
void menu_colours(ImGuiStyle& style) {
    ImGui::StyleColorsDark(&style);
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
}

constexpr ImVec4 kAmber(1.0f, 0.85f, 0.3f, 1.0f);

// A device by its name in the settings, and that it isn't there, where it isn't in `there` (the game is on another then).
std::string named_device(const std::string& name, const std::vector<std::string>& there) {
    return std::ranges::find(there, name) != there.end() ? name : name + " " + qilin::text::say("(not connected)");
}

// "UTC-5:00" for -300 minutes.
std::string time_zone_words(int minutes) {
    const int size = std::abs(minutes);
    char words[24];
    std::snprintf(words, sizeof words, "UTC%c%d:%02d", minutes < 0 ? '-' : '+', size / 60, size % 60);
    return words;
}

// The names of a list, one after the other.
void add_name(std::string& to, const char* name) { to += (to.empty() ? "" : ", ") + qilin::text::say(name); }

// Rows a finger can hit.
void room_for_fingers(ImGuiStyle& style) {
    style.FramePadding = ImVec2(9, 10);
    style.ItemSpacing = ImVec2(9, 8);
    style.TouchExtraPadding = ImVec2(4, 4);
    style.GrabMinSize = 26;
    style.ScrollbarSize = 18;
}

// The scale of the display the window is on.
float window_scale(SDL_Window* window) {
    float dpi = SDL_GetWindowDisplayScale(window);
#if defined(QILIN_IOS)
    // UIKit's window is in points already: the display's scale is mostly its pixel density, which ImGui's framebuffer
    // scale covers.
    if (const float density = SDL_GetWindowPixelDensity(window); density > 0.0f) dpi /= density;
    if (dpi < 1.0f) dpi = 1.0f;
#endif
    return std::isfinite(dpi) && dpi > 0.0f ? dpi : 1.0f;
}

// The menu's size, percent of its usual. Where the system reports no scale for a display (1: Steam's game mode, X11), a 4K
// television had letters of 16 lines in 2160: there the menu goes by the picture's height, from 1080 lines on in the game
// mode (seen from a sofa), from 1440 on at a desk. Windows, macOS and Wayland do tell it (`scale_told`): 100% on a large 4K
// monitor is the player's own choice, and the menu grew by half all the same. Only while the player has set no size. By its width too: a screen on
// its side is no nearer television. Not on a phone or tablet: an iPad's scale is 1 here with 2064 lines, in the hand.
unsigned menu_zoom(unsigned set, float display_scale, int width, int height, bool sofa, bool scale_told) {
    set = std::clamp(set, kMenuScaleMin, kMenuScaleMax);
#if defined(QILIN_MENU_HANDHELD)
    (void)display_scale, (void)width, (void)height, (void)sofa, (void)scale_told;
    return set;
#else
    if (set != default_settings().menu_scale || display_scale > 1.01f || (scale_told && !sofa)) return set;
    const int lines = std::max(std::min(height, width / 16 * 9), 0);
    return std::clamp(unsigned(lines) * 100 / (sofa ? 1080 : 1440), set, kMenuScaleMax);
#endif
}

// What the settings keep of a size the player chose. The usual one means "by itself" there: where that is another size
// (`by_itself`), the player's own 100% is kept beside it.
unsigned kept_menu_size(unsigned chosen, unsigned by_itself) {
    const unsigned usual = default_settings().menu_scale;
    return chosen == usual && by_itself != usual ? usual + 1 : chosen;
}

// The names of the controllers there are, as shown, and whose each is.
struct ShownPads {
    std::vector<std::string> names;
    std::vector<int> players;
};
ShownPads shown_pads(const host::Display& display) {
    ShownPads pads;
    int n = 0;
    SDL_JoystickID* const ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; ++i) {
        const char* const name = SDL_GetGamepadNameForID(ids[i]);
        pads.names.emplace_back(name ? name : "A controller");
        pads.players.push_back(display.player_of(ids[i]));
    }
    SDL_free(ids);
    pads.names = numbered(pads.names);
    return pads;
}

}  // namespace

Menu::Menu(host::Display& display, Settings& settings, std::filesystem::path folder, std::mutex& queue)
    : menu_pads_(std::make_unique<MenuPads>()), display_(display), s_(settings), folder_(std::move(folder)), queue_(queue) {
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    qilin::text::choose_language(s_.menu_language);
    follow_scale();
    started_ = s_;

    sdl_backend_ = ImGui_ImplSDL3_InitForVulkan(window);
    // Every controller works the menu, not only the first one SDL lists (which can be a virtual pad, or a wheel's base).
    // (Given to ImGui by menu_controllers, none by the backend.)
    if (sdl_backend_) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
    if (!start_drawing()) return;
    display.set_event_hook([this](const void* e) { return handle(e); });
    display.set_pad_filter([this](uint32_t id, uint32_t buttons) { return game_pad_buttons(id, buttons); });
    ok_ = true;
#if defined(__ANDROID__)
    // The phone's Back opens and closes the menu, as Esc does, and doesn't also leave the game (its race with it).
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
    say_at_start();
    qilin::rt::log("%s", start_hint(s_, game_controller_config(), kLayoutKeys).c_str());
}

void Menu::say_at_start() {
    hint_ = std::exchange(s_.first_start, false);  // (every start had it over the picture, for those who know it too)
    hint_until_ = SDL_GetTicks() + kHintMs;
    // (Kept from the last time, perhaps by a slip on its key: the game was silent for good with nothing to say why. Shortly:
    // another player wants it so.)
    if (s_.muted) notify("The sound is off: the settings menu's Game page turns it on.", 4000);
}

// What draws the menu, on the graphics device there is: at the start, and again after a lost one.
bool Menu::start_drawing() {
    host::Gpu& gpu = display_.gpu();
    g_instance = gpu.instance;
    if (!sdl_backend_ || !ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, load)) {
        qilin::rt::log("the settings menu can't start (its SDL or Vulkan side)");
        return false;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = gpu.instance;
    ii.PhysicalDevice = gpu.physical;
    ii.Device = gpu.device;
    ii.QueueFamily = gpu.family;
    ii.Queue = gpu.queue;
    ii.PipelineCache = display_.pipeline_cache();
    ii.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    ii.MinImageCount = std::max(2u, display_.swap_image_count());
    ii.ImageCount = ii.MinImageCount;
    ii.UseDynamicRendering = true;
    // The backend can start without a main pipeline. The first actual
    // presentation provides the attachment format.
    ii.CheckVkResultFn = check;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&ii);
    if (!vulkan_backend_) {
        qilin::rt::log("the settings menu can't start (its Vulkan side)");
        return false;
    }
    // Drawn inside the window's presentation, while the display holds the queue's lock (Display::set_queue_lock) where the
    // backend has submissions of its own to make (its font texture's uploads: overlay_use).
    display_.set_overlay([this](VkCommandBuffer cb) {
        if (!drawn_) return;
        const VkFormat format = display_.swap_format();
        if (format == VK_FORMAT_UNDEFINED) return;
        if (format != overlay_format_) {
            ImGui_ImplVulkan_PipelineInfo pipeline{};
            auto& rendering = pipeline.PipelineRenderingCreateInfo;
            rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &format;
            ImGui_ImplVulkan_CreateMainPipeline(&pipeline);
            overlay_format_ = format;
        }
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    });
    return true;
}

// The graphics device is lost (Display::graphics_gone, just after): what the menu has on it goes. An open menu stays open.
void Menu::graphics_gone() {
    display_.stop_wheel_force_test();
    if (!ok_) return;
    display_.set_overlay(nullptr);
    drawn_ = false, overlay_format_ = VK_FORMAT_UNDEFINED;
    if (std::exchange(vulkan_backend_, false)) ImGui_ImplVulkan_Shutdown();
}
// ... and there is one again. (Without the menu, if it can't be drawn there: the game goes on.)
void Menu::graphics_back() {
    if (!ok_) return;
    ok_ = start_drawing();
    if (ok_) notify("The graphics driver stopped and was started again. The game goes on where it was.");
    else not_drawn();
}

void Menu::leave_pick() {
    // (By the list itself: it may have come while the pages were open, and not be drawn yet.)
    if (screens_drawn_ && pick_screen(pick_) && pick_answered_ != pick_.id) answer_pick_screen(pick_answered_ = pick_.id, "");
    picking_ = false;
}

void Menu::not_drawn() {
    ok_ = false;
    leave_pick();  // (before pick_screen_drawn(false), which loads the save at the cursor of a list that loads: the player goes back)
    asking_ = offering_ = false;
    if (std::exchange(deleting_, false)) answer_delete_screen(deletion_answered_ = deletion_.id, "");
    if (open_ || opening_) open_ = opening_ = false, request_pause(false);
}

Menu::~Menu() {
    if (screens_drawn_) {
        leave_pick();
        pick_screen_drawn(false), system_dialog_drawn(false);
    }
    display_.stop_wheel_force_test();
    display_.set_overlay(nullptr);
    display_.set_idle_wait(nullptr);
    display_.set_event_hook(nullptr);
    display_.set_pad_filter(nullptr);
    if (vulkan_backend_) {
        const std::lock_guard q(queue_);
        vkDeviceWaitIdle(display_.gpu().device);
        ImGui_ImplVulkan_Shutdown();
    }
    if (sdl_backend_) ImGui_ImplSDL3_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
    if (open_ || opening_) request_pause(false);
}

// 1.25x, as the other recomps have it, times the display's own scale and the player's menu size. Made again when either
// changes: the window moved to a display of another scale kept the first one's, too small to read or too large to fit.
unsigned Menu::zoom(unsigned set) const {
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    const char* const system = SDL_GetCurrentVideoDriver();
    return menu_zoom(set, window_scale(window), w, h, qilin::host::steam_game_mode(), !system || std::string_view(system) != "x11");
}

void Menu::follow_scale() {
    const float dpi = window_scale(static_cast<SDL_Window*>(display_.sdl_window()));
    const unsigned zoom = this->zoom(s_.menu_scale);
    const bool fingers = open_ && finger_menu_;
    if (dpi == scaled_dpi_ && zoom == scaled_for_ && fingers == finger_sized_) return;
    scaled_dpi_ = dpi, scaled_for_ = zoom, finger_sized_ = fingers;
    ImGuiStyle style;  // (a new one: ScaleAllSizes multiplies what is there)
    menu_colours(style);
    if (fingers) room_for_fingers(style);
    style.FontScaleMain = 1.25f * static_cast<float>(zoom) / 100.0f;
    style.FontScaleDpi = dpi;
    style.ScaleAllSizes(style.FontScaleMain * dpi);
    ImGui::GetStyle() = style;
}

void Menu::notify(const std::string& text, uint64_t ms) {
    if (!ok_) return;
    banner_.say(text, SDL_GetTicks(), ms);
    banner_changed_ = true;
}

void Menu::unsay(const std::string& text) {
    banner_.unsay(text);
    banner_changed_ = true;
}

void Menu::two_play_begin() {
    const ShownPads pads = shown_pads(display_);
    const TwoSeats seats = two_seats(pads.names, pads.players, display_.has_wheel(), touch_device_ && !SDL_HasKeyboard());
    if (seats.second.empty()) return;
    notify(qilin::text::filled(qilin::text::say("Player one: {0}. Player two: {1}."), {qilin::text::say(seats.first.c_str()), qilin::text::say(seats.second.c_str())}), 8000);
}

void Menu::pause_note(const std::string& why) {
    if (!ok_) return;
    banner_.pause(why);
    banner_changed_ = true;
}

bool Menu::take_controls_changed() {
    const bool was = controls_changed_;
    controls_changed_ = false;
    return was;
}

namespace {
constexpr uint32_t kSettingsJob = 1;  // (the file worker's key for ridgeracer7.ini: the newest asked wins)
constexpr uint32_t kZipsJob = 2;  // (Menu::list_zips)
}

void save_settings_later(const std::filesystem::path& folder, const Settings& s, std::function<void(const std::string& where)> failed) {
    qilin::host::file_worker().post_latest(kSettingsJob, [folder, settings = s, on_failure = std::move(failed)] {
        if (save_settings(folder, settings)) return;
        const std::string where = qilin::shown_path(settings_file(folder));
        qilin::rt::log("the settings can't be saved to %s", where.c_str());
        if (on_failure) on_failure(where);
    });
}

void Menu::save() {
    if (!qilin::host::steam_game_mode()) s_.fullscreen = display_.fullscreen();
    if (!s_.save_allowed) return notify("Settings changes won't be saved this run: a copy of the damaged settings file couldn't be kept.");
    Settings kept = s_;
    if (display_until_) kept.monitor = display_before_;  // (nobody has said yet that they see the new one)
    // On screen too, when it fails: a full disk, or the file held by a sync client or a virus scanner, and the player
    // thought the changes kept (as Toy Commander's).
    save_settings_later(folder_, kept, [mail = mail_](const std::string& where) {
        const std::lock_guard hold(mail->mutex);
        mail->text = "The settings couldn't be saved to " + where + ": they last until the game closes. Change one again to retry.";
        mail->ms = 20000;
    });
}

// What the game may see of a controller's Back and Start: not the press that opens or closes the menu (menu_shortcut.hpp),
// which the game took as START and SELECT, pausing itself under the menu.
uint32_t Menu::game_pad_buttons(uint32_t controller, uint32_t buttons) {
    using qilin::MenuShortcut;
    constexpr uint32_t back = host::kPadBack, start = host::kPadStart;
    const unsigned physical = ((buttons & back) ? MenuShortcut::kBack : 0u) | ((buttons & start) ? MenuShortcut::kStart : 0u);
    const unsigned shown = menu_shortcut_.game_buttons(controller, physical, SDL_GetTicks());
    return (buttons & ~(back | start)) | ((shown & MenuShortcut::kBack) ? back : 0u) | ((shown & MenuShortcut::kStart) ? start : 0u);
}

bool Menu::key_bound(const char* name) const {
    for (unsigned row = 0; row <= Settings::kMuteRow; ++row)
        for (const Binding& b : s_.inputs(row))
            if (b.kind == Binding::kKey && SDL_strcasecmp(b.key.c_str(), name) == 0) return true;
    return false;
}

void Menu::toggle_mute() {
    s_.muted = !s_.muted;
    save();
    notify(s_.muted ? "Sound off" : "Sound on", 2000);
}

void Menu::pause_for(const std::string& why) {
    if (!ok_) return;
    qilin::rt::log("%s", why.c_str());
    // (Open already, or a list or question of the game's: the game waits as it is, and the player hears of it there.)
    if (!open_ && !opening_) toggle();
    notify(why);
}

bool Menu::close_what_is_on_top() {
    if (!open_) return false;
    if (std::exchange(arranging_, false)) {
        moving_ = kTouchPartCount, moving_by_ = 0;
        return true;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && !ImGui::IsAnyItemActive()) return false;
    io.AddKeyEvent(ImGuiKey_Escape, true), io.AddKeyEvent(ImGuiKey_Escape, false);
    return true;
}

ImGuiKey Menu::back_button() const { return s_.enter_button == "circle" ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight; }

bool Menu::answered_no(const char* label) {
    const bool no = ImGui::Button(label) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(back_button(), false);
    if (no) ImGui::CloseCurrentPopup();
    ImGui::SetItemDefaultFocus();  // (a controller's first press is this one)
    ImGui::SameLine();
    return no;
}

std::string Menu::close_label() const { return pad_menu_ ? "Close (Pad Start)" : kCloseLabel; }

// The settings the game reads at its start alone, changed since it did.
std::string Menu::waiting() const {
    std::string names;
    if (s_.gpu != started_.gpu) add_name(names, "Graphics device");
    if (s_.language != started_.language) add_name(names, "The game's language");
    if (s_.enter_button != started_.enter_button) add_name(names, "Confirm with");
    if (s_.nickname != started_.nickname) add_name(names, "Console's nickname");
    if (s_.user_name != started_.user_name) add_name(names, "User's name");
    if (s_.time_zone != started_.time_zone) add_name(names, "Time zone");
    return names;
}

void Menu::display_back() {
    if (!std::exchange(display_until_, 0)) return;
    s_.monitor = display_before_;
    display_.move_to(window_was_on_);
}

// The display chosen in the list. False: the window is on it already, and only the setting changes.
bool Menu::choose_display(const std::string& to) {
    const std::string on = window_display();
    if (!display_until_) display_before_ = s_.monitor, window_was_on_ = on;
    s_.monitor = to;
    if ((to.empty() ? display_name(SDL_GetPrimaryDisplay(), "") : to) == on) return false;
    display_.move_to(to);
    return true;
}

// The display the window is on, as Display::monitors names it; the settings' where the window system doesn't say.
std::string Menu::window_display() const {
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    return display_name(window ? SDL_GetDisplayForWindow(window) : 0, s_.monitor);
}
std::string Menu::display_name(uint32_t on, std::string name) const {
    const std::vector<std::string> names = display_.monitors();
    int count = 0;
    SDL_DisplayID* const ids = on ? SDL_GetDisplays(&count) : nullptr;
    for (int i = 0; ids && i < count && i < int(names.size()); ++i)
        if (ids[i] == on) name = names[size_t(i)];
    SDL_free(ids);
    return name;
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    // (A stick that trembles where it rests isn't somebody at the menu.)
    if (open_ && (e.type != SDL_EVENT_GAMEPAD_AXIS_MOTION || std::abs(int(e.gaxis.value)) > 8000)) active_ms_ = SDL_GetTicks();
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED: return finger(e);
        // (SDL gives a finger as the mouse too: it would press everything twice.)
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which == SDL_TOUCH_MOUSEID) return true;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which == SDL_TOUCH_MOUSEID) return true;
            pad_last_ = false;
            break;
        case SDL_EVENT_KEY_DOWN: touch_last_ = pad_last_ = false; break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            touch_last_ = false;
            if (display_.focused()) pad_last_ = true;
            break;
        default: break;
    }
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND) {
        touch_.release();
        menu_touch_.cancel();
    }
    if (e.type == SDL_EVENT_LOCALE_CHANGED && s_.menu_language == 0) qilin::text::choose_language(0);
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) menu_shortcut_.clear();
    // A control waiting for its press takes none made in another program (a controller's come here whichever window has the
    // keyboard); on a phone or tablet the app put away.
    if (capture_ >= 0 && (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND)) {
        capture_ = -1, wait_release_ = true, capture_held_ = 0;
        note_ = "Nothing was set: the window lost the keyboard.";
    }
    if (e.type == SDL_EVENT_GAMEPAD_REMOVED) menu_shortcut_.remove(e.gdevice.which);
    bool pad_shortcut = false;
    if ((e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
        (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e.gbutton.button == SDL_GAMEPAD_BUTTON_START))
        pad_shortcut = menu_shortcut_.button(e.gbutton.which, e.gbutton.button == SDL_GAMEPAD_BUTTON_START,
                                             e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN, open_,
                                             display_.focused() && !peek_ && capture_ < 0 && !wait_release_ && !(open_ && testing_), SDL_GetTicks());
    // Not while another window has the keyboard: controllers send their events whichever window has it, so Back and
    // Start pressed in another program would open this menu and pause the game.
    if (!display_.focused() && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
        e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
        e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_WHEEL ||
        e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
        e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION || e.type == SDL_EVENT_TEXT_INPUT)) return false;
    // Looking at the picture: any key or button brings the menu back.
    if (peek_ && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)) {
        peek_ = false;
        return true;
    }
    // Setting a control: the key pressed (pad buttons and clicks are read in tick).
    if (capture_ >= 0 && e.type == SDL_EVENT_KEY_DOWN) {
        if (!e.key.repeat) {
            const char* name = SDL_GetScancodeName(e.key.scancode);
            if (e.key.scancode == SDL_SCANCODE_ESCAPE || e.key.scancode == SDL_SCANCODE_AC_BACK) {  // (Android's Back)
                capture_ = -1, wait_release_ = true, capture_held_ = 0, note_.clear();
            } else if (name && *name && !key_writable(name)) {
                note_ = "The " + binding_label({Binding::kKey, 0, name}, kLayoutKeys) + " key can't be kept in the settings file: choose another.";
            } else if (name && *name && key_reserved(name)) {
                note_ = binding_label({Binding::kKey, 0, name}, kLayoutKeys) + " is the program's own: choose another.";
            } else if (name && *name) {
                bind({Binding::kKey, 0, name});
            }
        }
        return true;
    }
    const bool shown = open_ || opening_;
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            // Escape and Android's Back with a drop-down list, a question, a text field or a slider in use are theirs, to
            // close that: they closed the whole menu (and let the game run on).
            if (!e.key.repeat && (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK) && close_what_is_on_top()) return true;
            // Android's Back (the edge swipe, the back button) comes as AC Back: SDL's surface takes it as a key, so
            // the activity's own Back never comes. It did nothing: the game ran on with no way to its menu, and Quit,
            // but a controller's Back and Start. It opens and closes the menu as Escape does.
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK)) {
                toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F9) {  // a capture of the next frames, for a report
                request_capture();
                return true;
            }
            // F12: a screenshot of the game's picture, unless the player has F12 as a control.
            if (!e.key.repeat && e.key.key == SDLK_F12 && !key_bound("F12")) {
                screenshot();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame-time readout, kept in the settings
                s_.performance_overlay = !s_.performance_overlay;
                save();
                return true;
            }
            // The player's own key for the sound.
            if (!e.key.repeat && !shown)
                if (const char* const name = SDL_GetScancodeName(e.key.scancode); name && *name)
                    for (const Binding& b : s_.mute)
                        if (b.kind == Binding::kKey && SDL_strcasecmp(b.key.c_str(), name) == 0) {
                            toggle_mute();
                            return true;
                        }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            if (capture_ >= 0) break;
            // Back and Start together (alone they're SELECT and START); with the menu open, Start alone closes it too.
            if (pad_shortcut) {
                if (!close_what_is_on_top()) toggle();
                return true;
            }
            break;
        }
        default: break;
    }
    // (A pad plugged in or out while the menu is closed too: ImGui's backend makes its list of pads again only on those
    // events, so a pad turned on after the start couldn't move around the menu.)
    // (A key held since before the menu or a question came up only repeats: ImGui would take that for a new press, and
    // answer. It makes its own repeats of the keys it has seen pressed.)
    const bool repeated = e.type == SDL_EVENT_KEY_DOWN && e.key.repeat;
    if (!repeated && (open_ || e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED)) ImGui_ImplSDL3_ProcessEvent(&e);
    if (!shown) return false;
    switch (e.type) {  // the game doesn't see input while the menu is up
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: return true;
        default: return false;
    }
}

// The controllers that move about the menu: of a wheel its buttons and D-pad (menu_pads.hpp).
void Menu::menu_controllers() {
    const std::vector<SDL_Gamepad*> no_wheels = display_.menu_pads();
    std::vector<MenuPad> now;
    int count = 0;
    SDL_JoystickID* const ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; ++i)
        if (SDL_Gamepad* const pad = SDL_GetGamepadFromID(ids[i]))  // (those the game has open)
            now.push_back(read_menu_pad(pad, std::ranges::find(no_wheels, pad) == no_wheels.end()));
    SDL_free(ids);
    menu_pads_->feed(ImGui::GetIO(), now, display_.focused(), float(s_.stick_deadzone) / 100.0f);
}

void Menu::toggle() {
    if (open_ || opening_) {
        close();
        return;
    }
    touch_.release();
    opening_ = true;
    opening_since_ = SDL_GetTicks();
    request_pause(true);  // the game's frames, vertical blanks and sound stop at their next; tick() opens then
}

bool Menu::controller_connected() const { return SDL_HasGamepad() || display_.has_wheel(); }
// (A phone may list a controller that isn't one: the touch controls give way to one that is played with.)
bool Menu::controller_in_use() const { return display_.pads_used_within(10'000) || display_.has_wheel(); }

void Menu::place_touch() {
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    int width = 0, height = 0;
    if (!SDL_GetWindowSize(window, &width, &height) || width <= 0 || height <= 0) return;
    const TouchArea safe = touch_area();
    TouchLayout layout = touch_layout(safe, window_scale(window), s_.touch_size, s_.touch_left_handed);
    move_touch_parts(layout, safe, s_.touch_places);
    touch_.place(layout);
}

// The window less what the system covers.
TouchArea Menu::touch_area() const {
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    SDL_Rect safe{};
    if (!SDL_GetWindowSafeArea(window, &safe) || safe.w <= 0 || safe.h <= 0) {
        safe = {};
        SDL_GetWindowSize(window, &safe.w, &safe.h);
    }
    return {float(safe.x), float(safe.y), float(safe.w), float(safe.h)};
}

void Menu::move_part(float x, float y) {
    const TouchArea safe = touch_area();
    if (moving_ >= kTouchPartCount || safe.w <= 0 || safe.h <= 0) return;
    s_.touch_places = touch_places_with(s_.touch_places, kTouchParts[moving_], (x + grab_x_ - safe.x) / safe.w, (y + grab_y_ - safe.y) / safe.h);
}

void Menu::draw_arranging() {
    place_touch();
    draw_touch(ImGui::GetBackgroundDrawList(), touch_.layout(), true);
    const ImGuiIO& io = ImGui::GetIO();
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(ImVec2(at.x + size.x / 2, at.y + size.y * 0.42f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("##arranging", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 16.0f);
    ImGui::TextUnformatted("Drag each control to where your thumb is. The stick is wherever your thumb lands.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Done") || ImGui::IsKeyPressed(back_button(), false)) arranging_ = false;
    ImGui::SetItemDefaultFocus();
    if (ImGui::Button("All back to their places")) s_.touch_places.clear();
    const ImVec2 from = ImGui::GetWindowPos(), wide = ImGui::GetWindowSize();
    arranging_window_ = {from.x, from.y, wide.x, wide.y};
    ImGui::End();
    // The mouse; a finger is taken where it lands (finger()).
    if (moving_by_ != 0) return;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) moving_ = kTouchPartCount;
    else if (moving_ < kTouchPartCount) move_part(io.MousePos.x, io.MousePos.y);
    if (!io.WantCaptureMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        moving_ = touch_part_at(touch_.layout(), io.MousePos.x, io.MousePos.y);
        if (moving_ < kTouchPartCount) {
            const TouchSpot part = touch_part(touch_.layout(), moving_);
            grab_x_ = part.x - io.MousePos.x, grab_y_ = part.y - io.MousePos.y;
        }
    }
}

bool Menu::update_touch() {
    if (touch_device_ || s_.touch == TouchMode::always || touch_.show() != TouchControls::Show::None) {
        place_touch();
        // (With player one on the screen, a controller is player two's and leaves them their controls.)
        const bool theirs = s_.second_player != qilin::host::SecondPlayer::first_controller || display_.has_wheel();
        touch_.update(s_.touch, touch_device_, theirs && controller_in_use(), SDL_GetTicks());
    }
    return touch_.show() != TouchControls::Show::None;
}

bool Menu::finger(const SDL_Event& e) {
    // (A mouse as a finger, which SDL makes on phones; a laptop's touchpad; a pen, which is the mouse too.)
    if (e.tfinger.touchID == SDL_MOUSE_TOUCHID || e.tfinger.touchID == SDL_PEN_TOUCHID) return open_;
    if (const SDL_TouchDeviceType kind = SDL_GetTouchDeviceType(e.tfinger.touchID);
        kind == SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE || kind == SDL_TOUCH_DEVICE_INDIRECT_RELATIVE) return open_;
    auto* const window = static_cast<SDL_Window*>(display_.sdl_window());
    int width = 0, height = 0;
    if (!SDL_GetWindowSize(window, &width, &height)) return open_;
    const uint64_t id = e.tfinger.fingerID, now = SDL_GetTicks();
    const float x = e.tfinger.x * float(width), y = e.tfinger.y * float(height);
    const bool down = e.type == SDL_EVENT_FINGER_DOWN;
    if (down) touch_last_ = true;
    if (open_) {
        if (peek_) {  // a touch comes back from looking at the picture, and presses nothing in the menu
            if (down) peek_ = false;
            return true;
        }
        if (arranging_) {  // the controls being moved: the finger holds the one it lands on
            if (id == moving_by_ && !down) {
                if (e.type == SDL_EVENT_FINGER_MOTION) move_part(x, y);
                else moving_ = kTouchPartCount, moving_by_ = 0;
                return true;
            }
            const TouchArea& w = arranging_window_;
            const bool on_window = x >= w.x && x < w.x + w.w && y >= w.y && y < w.y + w.h;
            if (down && moving_by_ == 0 && !on_window) {
                moving_ = touch_part_at(touch_.layout(), x, y);
                if (moving_ == kTouchPartCount) return true;
                const TouchSpot part = touch_part(touch_.layout(), moving_);
                moving_by_ = id, grab_x_ = part.x - x, grab_y_ = part.y - y;
                return true;
            }
        }
        if (down && capture_ >= 0) {  // a control waits for a key or a button: a finger gives it up
            capture_ = -1, wait_release_ = true, capture_held_ = 0;
            note_.clear();
            return true;
        }
        if (down) menu_touch_.down(id, x, y, 10 * window_scale(window), now);
        else if (e.type == SDL_EVENT_FINGER_MOTION) menu_touch_.move(id, x, y);
        else if (e.type == SDL_EVENT_FINGER_UP) menu_touch_.up(id);
        else menu_touch_.cancel();
        return true;
    }
    if (opening_) return true;
    const uint32_t was = touch_.pressed();
    if (down) {
        place_touch();
        touch_.down(id, x, y, now);
    } else if (e.type == SDL_EVENT_FINGER_MOTION) {
        touch_.move(id, x, y);
    } else {
        touch_.up(id, e.type == SDL_EVENT_FINGER_UP, now);
    }
    if (s_.touch_feel && (touch_.pressed() & ~was)) phone::tap();
    if (touch_.take_settings()) toggle();
    return true;
}

void Menu::menu_finger_input() {
    menu_step_ = menu_touch_.step(SDL_GetTicks());
    if (!menu_step_.pointer && !menu_step_.leave) return;
    // (After the backend's own frame, which gives the mouse's place: the finger's is the one that counts.)
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (menu_step_.leave) {
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        return;
    }
    io.AddMousePosEvent(menu_step_.x, menu_step_.y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, menu_step_.button);
}

void Menu::menu_finger_scroll() {
    if (!menu_step_.scrolls) {
        scroll_window_ = 0;
        return;
    }
    if (!scroll_window_) {
        // The window the finger began on, or the one around it that scrolls (a list is one of its own).
        ImGuiWindow* on = nullptr;
        ImGui::FindHoveredWindowEx(ImVec2(menu_step_.from_x, menu_step_.from_y), false, &on, nullptr);
        while (on && on->ScrollMax.y <= 0 && (on->Flags & ImGuiWindowFlags_ChildWindow)) on = on->ParentWindow;
        if (!on) return;
        scroll_window_ = on->ID;
    }
    if (ImGuiWindow* on = ImGui::FindWindowByID(scroll_window_); on && menu_step_.scroll != 0)
        ImGui::SetScrollY(on, std::clamp(on->Scroll.y - menu_step_.scroll, 0.0f, on->ScrollMax.y));
}

bool Menu::small_button(const char* label) const { return finger_menu_ ? ImGui::Button(label) : ImGui::SmallButton(label); }

// White, on a darker edge so they show over a bright picture; what is held is lit.
void Menu::draw_touch(ImDrawList* to, const TouchLayout& l, bool whole) const {
    const float u = l.unit, solid = float(s_.touch_opacity) / 100.0f;
    const uint32_t pressed = touch_.pressed();
    const auto ink = [&](float grey, float alpha) { return ImGui::GetColorU32(ImVec4(grey, grey, grey, alpha * solid)); };
    // (Words a good deal more solid than their buttons: a blue B over a blue sky.)
    const float words = std::min(1.0f, solid * 1.6f);
    const auto held = [&](TouchKey k) { return ((pressed >> unsigned(k)) & 1u) != 0; };
    const auto label = [&](ImVec2 at, const char* text, float size, ImVec4 colour) {
        ImFont* const font = touch_font_ ? touch_font_ : ImGui::GetFont();
        const ImVec2 box = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 from(std::round(at.x - box.x / 2), std::round(at.y - box.y / 2));
        to->AddText(font, size, ImVec2(from.x + u, from.y + u), ImGui::GetColorU32(ImVec4(0, 0, 0, 0.7f * words)), text);
        colour.w = words;
        to->AddText(font, size, from, ImGui::GetColorU32(colour), text);
    };
    // Round, or a bar with round ends.
    const auto plate = [&](const TouchSpot& s, ImVec4 fill, bool lit, float corner) {
        const ImVec2 a(s.x - s.w, s.y - s.h), b(s.x + s.w, s.y + s.h);
        fill.w *= solid;
        to->AddRectFilled(a, b, ImGui::GetColorU32(fill), corner);
        to->AddRect(a, b, ink(0, 0.55f), corner, 4.0f * u);
        to->AddRect(a, b, ink(1, lit ? 1.0f : 0.85f), corner, 2.0f * u);
    };
    const auto small = [](const TouchSpot& s) { return std::min(s.w, s.h); };
    {  // the settings' cog
        const auto& s = l.at(TouchKey::Settings);
        const float v = s.w / 18;  // (it doesn't shrink with the rest)
        const bool lit = held(TouchKey::Settings);
        plate(s, lit ? ImVec4(1, 1, 1, 0.5f) : ImVec4(0, 0, 0, 0.35f), lit, small(s));
        for (int k = 0; k < 8; ++k) {
            const float angle = float(k) * 0.7853982f, c = std::cos(angle), n = std::sin(angle);
            to->AddLine(ImVec2(s.x + c * 6 * v, s.y + n * 6 * v), ImVec2(s.x + c * 11 * v, s.y + n * 11 * v), ink(1, 1), 3.6f * v);
        }
        to->AddCircle(ImVec2(s.x, s.y), 6 * v, ink(1, 1), 0, 3.4f * v);
    }
    if (!whole) return;
    // The pedals fill from the foot as far as they are pressed.
    for (const auto& [key, name] : {std::pair{TouchKey::Brake, "Brake"}, std::pair{TouchKey::Gas, "Gas"}}) {
        const auto& s = l.at(key);
        const float corner = 14 * u, far = touch_.trigger(key);
        plate(s, ImVec4(0, 0, 0, 0.35f), far > 0, corner);
        if (far > 0) to->AddRectFilled(ImVec2(s.x - s.w, s.y + s.h - 2 * s.h * far), ImVec2(s.x + s.w, s.y + s.h), ink(1, 0.5f), corner);
        const std::string word = qilin::text::say(name);
        label(ImVec2(s.x, s.y), word.c_str(), (word.size() > 5 ? 18.0f : 22.0f) * u, ImVec4(1, 1, 1, 1));
    }
    // The four faces, by the shapes and colours on the pad.
    for (const TouchKey k : {TouchKey::Cross, TouchKey::Circle, TouchKey::Square, TouchKey::Triangle}) {
        static const ImVec4 kColours[] = {ImVec4(0.55f, 0.7f, 1.0f, 1), ImVec4(1.0f, 0.42f, 0.4f, 1), ImVec4(1.0f, 0.6f, 0.85f, 1), ImVec4(0.35f, 0.9f, 0.7f, 1)};
        const auto& s = l.at(k);
        const bool lit = held(k);
        ImVec4 colour = kColours[size_t(k)];
        plate(s, lit ? ImVec4(colour.x, colour.y, colour.z, 0.75f) : ImVec4(0, 0, 0, 0.35f), lit, small(s));
        if (lit) colour = ImVec4(1, 1, 1, 1);
        colour.w = words;
        const ImU32 line = ImGui::GetColorU32(colour), under = ImGui::GetColorU32(ImVec4(0, 0, 0, 0.6f * words));
        const float r = 9 * u;
        for (const auto& [ink_, wide] : {std::pair{under, 6.0f * u}, std::pair{line, 3.6f * u}}) {
            if (k == TouchKey::Cross) {
                to->AddLine(ImVec2(s.x - r, s.y - r), ImVec2(s.x + r, s.y + r), ink_, wide);
                to->AddLine(ImVec2(s.x - r, s.y + r), ImVec2(s.x + r, s.y - r), ink_, wide);
            } else if (k == TouchKey::Circle) {
                to->AddCircle(ImVec2(s.x, s.y), 1.1f * r, ink_, 0, wide);
            } else if (k == TouchKey::Square) {
                to->AddRect(ImVec2(s.x - r, s.y - r), ImVec2(s.x + r, s.y + r), ink_, 0, wide);
            } else {
                to->AddTriangle(ImVec2(s.x, s.y - 1.2f * r), ImVec2(s.x + 1.15f * r, s.y + 0.8f * r), ImVec2(s.x - 1.15f * r, s.y + 0.8f * r), ink_, wide);
            }
        }
    }
    struct Key {
        TouchKey key;
        const char* name;
        ImVec4 colour;
        float text;  // its height, where the button is `half` high
        float half;
    };
    static const Key kKeys[] = {{TouchKey::Nitrous, "Nitro", ImVec4(0.45f, 0.85f, 1.0f, 1), 18, 30},   {TouchKey::Nitrous2, "Nitro x2", ImVec4(0.45f, 0.85f, 1.0f, 1), 12.5f, 30},
                                {TouchKey::Select, "SELECT", ImVec4(1, 1, 1, 1), 14, 16},              {TouchKey::Start, "START", ImVec4(1, 1, 1, 1), 14, 16},
                                {TouchKey::GearDown, "Gear -", ImVec4(1, 1, 1, 1), 12, 18},            {TouchKey::GearUp, "Gear +", ImVec4(1, 1, 1, 1), 12, 18}};
    for (const Key& k : kKeys) {
        const auto& s = l.at(k.key);
        const bool lit = held(k.key);
        plate(s, lit ? ImVec4(k.colour.x, k.colour.y, k.colour.z, 0.6f) : ImVec4(0, 0, 0, 0.35f), lit, small(s));
        label(ImVec2(s.x, s.y), qilin::text::say(k.name).c_str(), k.text * s.h / k.half, lit ? ImVec4(1, 1, 1, 1) : k.colour);
    }
    {  // the D-pad: a disc with four arrows
        const auto& s = l.at(TouchKey::Pad);
        plate(s, ImVec4(0, 0, 0, 0.35f), false, small(s));
        const uint32_t ways = touch_.pad();
        const auto arrow = [&](float dx, float dy, Control c) {
            const float r = s.w, x = s.x + dx * r * 0.6f, y = s.y + dy * r * 0.6f, h = r * 0.2f;
            const ImVec2 tip(x + dx * h, y + dy * h), one(x - dx * h - dy * h * 1.3f, y - dy * h + dx * h * 1.3f),
                two(x - dx * h + dy * h * 1.3f, y - dy * h - dx * h * 1.3f);
            if ((ways >> unsigned(c)) & 1u) to->AddCircleFilled(ImVec2(x, y), r * 0.36f, ink(1, 0.45f));
            to->AddTriangleFilled(tip, two, one, ink(1, 1));
        };
        arrow(0, -1, kCtlUp), arrow(0, 1, kCtlDown), arrow(-1, 0, kCtlLeft), arrow(1, 0, kCtlRight);
    }
    // The stick: where the thumb has it, or faintly where it might land.
    const TouchControls::Stick now = touch_.stick();
    const ImVec2 middle(now.held ? now.x : l.stick.x, now.held ? now.y : l.stick.y), top(now.held ? now.at_x : l.stick.x, now.held ? now.at_y : l.stick.y);
    const float faint = now.held ? 1.0f : 0.55f;
    to->AddCircleFilled(middle, l.stick.w, ink(0, 0.3f * faint));
    to->AddCircle(middle, l.stick.w, ink(0, 0.55f * faint), 0, 4.0f * u);
    to->AddCircle(middle, l.stick.w, ink(1, 0.85f * faint), 0, 2.0f * u);
    to->AddCircleFilled(top, 24 * u, ink(1, (now.held ? 0.7f : 0.45f) * faint));
    to->AddCircle(top, 24 * u, ink(0, 0.5f * faint), 0, 1.5f * u);
}

void Menu::touch_settings() {
    ImGui::SeparatorText("Controls on the screen");
    static const char* const kShow[] = {"On phones and tablets, when touched", "Always", "Off"};
    int show = int(s_.touch);
    if (ImGui::Combo("Show them", &show, kShow, 3)) s_.touch = TouchMode(show);
    if (touch_device_ && s_.touch != TouchMode::always)
        ImGui::TextDisabled(s_.touch == TouchMode::off ? "(touch the screen for the settings button alone)"
                                                       : "(gone while a controller is connected)");
    if (s_.touch == TouchMode::off || (!touch_device_ && s_.touch != TouchMode::always)) return;
    ImGui::TextWrapped("The higher your thumb is on Gas or Brake, the further it is pressed. Slide from the gas onto Nitro to hold both. "
                       "They follow the game's own controller configuration, whichever you choose there.");
    bool trying = false;
    const auto slider = [&](const char* label, unsigned* value, unsigned least, unsigned most) {
        int v = int(*value);
        if (ImGui::SliderInt(label, &v, int(least), int(most), "%d%%", ImGuiSliderFlags_AlwaysClamp)) *value = unsigned(v);
        trying |= ImGui::IsItemActive();
    };
    slider("Their size", &s_.touch_size, Settings::kTouchSizeLeast, Settings::kTouchSizeMost);
    slider("How solid they are", &s_.touch_opacity, Settings::kTouchOpacityLeast, 100);
    trying |= ImGui::Checkbox("Left-handed (steer on the right)", &s_.touch_left_handed);
#if defined(__ANDROID__)
    if (ImGui::Checkbox("Feel each press (the phone's motor)", &s_.touch_feel) && s_.touch_feel) phone::tap();
#endif
    if (ImGui::Button("Move the controls...")) arranging_ = true, moving_ = kTouchPartCount, moving_by_ = 0, touch_try_until_ = SDL_GetTicks();
    // Shown over the menu while they change.
    const uint64_t now = SDL_GetTicks();
    if (trying) touch_try_until_ = now + 1200;
    if (now < touch_try_until_) {
        place_touch();
        draw_touch(ImGui::GetForegroundDrawList(), touch_.layout(), true);
    }
}

// What the game waits for the player to say: each has its screen in place of the pages.
void Menu::look_for_screens() {
    if (screens_drawn_ != ok_) {
        if (!ok_) leave_pick();
        screens_drawn_ = ok_;
        pick_screen_drawn(ok_), system_dialog_drawn(ok_);  // (without a menu the game goes on as if none were asked)
    }
    look_for_deletion(), look_for_pick(), look_for_dialog(), look_for_offer();
}

// The wide picture, offered once on an ultrawide screen: two seconds into the game, when nothing else is asked.
void Menu::look_for_offer() {
    if (!ok_ || !width_on_offer_ || s_.wide_offered || s_.aspect_ratio != "16:9" || s_.enhanced_display) return;
    if (offering_ || open_ || opening_ || frames_shown_ < 120 || !display_.focused()) return;
    offering_ = true, deletion_back_ = false;
    toggle();
}

void Menu::look_for_pick() {
    if (!ok_) return;
    if (!pick_screen(pick_)) {
        if (std::exchange(picking_, false) && (open_ || opening_)) close();
        return;
    }
    if (picking_ || open_ || opening_ || pick_answered_ == pick_.id) return;
    for (const PickableSave& save : pick_.saves) (void)can_show(save.label);
    picking_ = true, deletion_back_ = false;
    toggle();
}

void Menu::look_for_dialog() {
    if (!ok_) return;
    if (std::exchange(box_asked_, false)) system_dialog_drawn(true);  // (the box has been shown meanwhile: take_dialog comes first)
    if (!system_dialog(dialog_)) {
        if (std::exchange(asking_, false) && (open_ || opening_)) close();
        return;
    }
    if (asking_ || open_ || opening_ || dialog_answered_ == dialog_.id) return;
    // (Japanese, Korean, Chinese and Russian were question marks over Yes and No. What no font here has, the computer's box shows.)
    if (!can_show(dialog_.text)) {
        dialog_ = {}, box_asked_ = true;
        return system_dialog_drawn(false);
    }
    asking_ = true, deletion_back_ = false;
    toggle();
}

bool Menu::can_show(const std::string& text) {
    ImFontAtlas* const atlas = ImGui::GetIO().Fonts;
    const auto shown = [&] {
        for (const char* at = text.c_str(); *at;) {
            unsigned code = 0;
            at += std::max(ImTextCharFromUtf8(&code, at, nullptr), 1);
            if (code > ' ' && (code > IM_UNICODE_CODEPOINT_MAX || code == IM_UNICODE_CODEPOINT_INVALID || !atlas->Fonts[0]->IsGlyphInFont(ImWchar(code)))) return false;
        }
        return true;
    };
    if (atlas->Fonts.empty()) atlas->AddFontDefault();  // (as tick does)
    // The console's own, each read when it is first needed.
    while (!shown()) {
        if (game().flash.empty() || fonts_tried_ == std::size(kConsoleFonts)) return false;
        const std::string path = qilin::utf8_path(console_font(game().flash, kConsoleFonts[fonts_tried_++]));
        size_t size = 0;
        void* const file = SDL_LoadFile(path.c_str(), &size);
        // (ImGui's reader trusts what the file says of itself: one cut short isn't given to it.)
        if (file && whole_font_file({static_cast<const uint8_t*>(file), size})) {
            if (void* const own = ImGui::MemAlloc(size)) {
                std::memcpy(own, file, size);
                ImFontConfig config;
                config.MergeMode = true;
                config.DstFont = atlas->Fonts[0];
                atlas->AddFontFromMemoryTTF(own, int(size), 0.0f, &config);
            }
        }
        SDL_free(file);
    }
    return true;
}

void Menu::room_for_notice() {
    if (banner_height_ > 0) ImGui::Dummy(ImVec2(1.0f, banner_height_));
}

void Menu::begin_screen(const char* name) {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(at);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.88f);
    if (ImGui::GetCurrentContext()->OpenPopupStack.Size > 0 && focus_next_) ImGui::ClosePopupToLevel(0, false);
    if (focus_next_) ImGui::SetNextWindowFocus(), ImGui::SetNavCursorVisible(true);
    ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
}

// (A button held since before the screen came up isn't a press of it.)
bool Menu::backed_out() {
    const bool alone = !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    const bool front = display_.focused();  // (nobody sees it behind another window)
    const bool pressed = front && alone && deletion_back_ && ImGui::IsKeyPressed(back_button(), false);
    deletion_back_ = front && alone && !ImGui::IsKeyDown(back_button());
    return pressed;
}

// The game's saves to load or to write over (its replays), the highlight where the game has it. Writing over one asks first.
void Menu::draw_pick() {
    begin_screen("##pick a save");
    ImGui::TextUnformatted(pick_.saving ? "Ridge Racer 7 - save a replay" : "Ridge Racer 7 - load a replay");
    ImGui::Separator();
    const bool first = std::exchange(focus_next_, false);
    const auto chosen = [&](const std::string& name) { answer_pick_screen(pick_answered_ = pick_.id, name), close_asked_ = true; };
    ImGui::BeginDisabled(pick_answered_ == pick_.id);
    ImGui::TextWrapped("%s", pick_.saves.empty() ? "There are no saves." : pick_.saving ? "Choose where to save." : "Choose the save to load.");
    for (size_t i = 0; i < pick_.saves.size(); ++i) {
        const PickableSave& save = pick_.saves[i];
        ImGui::PushID(int(i));
        const bool pressed = ImGui::Button(save.label.c_str());
        if (first && i == pick_.cursor) ImGui::SetKeyboardFocusHere(-1), ImGui::SetScrollHereY();
        ImGui::PopID();
        if (!pressed) continue;
        if (pick_.saving && !save.fresh) pick_name_ = save.name, pick_label_ = save.label, delete_asked_at_ = ImGui::GetTime(), ImGui::OpenPopup("Write over this save?");
        else chosen(save.name);
    }
    ImGui::Separator();
    if (ImGui::Button("Back to the game") || backed_out()) close_asked_ = true;
    if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Write over this save?")) {
        ImGui::TextUnformatted(pick_label_.c_str());
        ImGui::TextUnformatted("A copy is kept: Save recovery in the settings can bring it back.");
        (void)answered_no("No");
        if (ImGui::Button("Write over it") && !(ImGui::IsMouseReleased(ImGuiMouseButton_Left) && ImGui::GetTime() - delete_asked_at_ < 0.6)) {
            ImGui::CloseCurrentPopup();
            chosen(pick_name_);
        }
        ImGui::end_question();
    }
    ImGui::EndDisabled();
    room_for_notice();
    ImGui::End();
}

// The console's own message over the game: a box of the computer's took no controller.
void Menu::draw_dialog() {
    begin_screen("##the console asks");
    ImGui::TextUnformatted("Ridge Racer 7");
    ImGui::Separator();
    const bool first = std::exchange(focus_next_, false);
    const auto answer = [&](int32_t button) { answer_dialog(dialog_answered_ = dialog_.id, button), close_asked_ = true; };
    ImGui::BeginDisabled(dialog_answered_ == dialog_.id);
    ImGui::PushTextWrapPos(0.0f);
    ::ImGui::TextUnformatted(dialog_.text.c_str());  // (the game's words, in its language)
    // (Taken for something to set up or to repair. The console's own name for its network, the same in each language.)
    if (dialog_.text.contains("PLAYSTATION") && dialog_.text.contains("Network"))
        ImGui::TextDisabled("This port has no online play. Nothing is wrong with your connection.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button(dialog_.yes_no ? "Yes" : "OK")) answer(1);
    if (first) ImGui::SetKeyboardFocusHere(-1);
    if (dialog_.yes_no) {
        ImGui::SameLine();
        if (ImGui::Button("No##dialog")) answer(2);
    }
    if (backed_out()) close_asked_ = true;
    ImGui::EndDisabled();
    room_for_notice();
    ImGui::End();
}

void Menu::draw_offer() {
    begin_screen("##a wider picture");
    ImGui::TextUnformatted("Ridge Racer 7");
    ImGui::Separator();
    const bool first = std::exchange(focus_next_, false);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Your screen is wider than the game's 16:9. Show more of the race at both sides instead of black bars?");
    ImGui::TextDisabled("The graphics card has more to draw. Aspect ratio on the Display page changes it at any time.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Yes")) s_.aspect_ratio = "auto", close_asked_ = true;
    if (first) ImGui::SetKeyboardFocusHere(-1);
    ImGui::SameLine();
    if (ImGui::Button("No##dialog") || backed_out()) close_asked_ = true;
    room_for_notice();
    ImGui::End();
}

void Menu::look_for_deletion() {
    if (!delete_screen(deletion_)) {
        if (deleting_ && (open_ || opening_)) close();
        deleting_ = false;
        return;
    }
    if (!ok_) {  // (no menu to show it in: as if the player backed out)
        if (deletion_answered_ != deletion_.id) qilin::rt::log("save data: no menu to show the saves to delete in: nothing is deleted");
        answer_delete_screen(deletion_answered_ = deletion_.id, "");
        return;
    }
    if (deleting_ || open_ || opening_ || deletion_answered_ == deletion_.id) return;
    deleting_ = true, deletion_back_ = false;
    toggle();
}

// The saves to delete, one chosen and then asked about, No first. Back, Esc, the menu's own button and B (Circle) leave it.
void Menu::draw_deletion() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(at);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.88f);
    if (std::exchange(focus_next_, false)) {
        ImGui::SetNextWindowFocus();
        ImGui::SetNavCursorVisible(true);
        // (A question left open as the menu closed would be asked again, perhaps about a save of another list.)
        if (ImGui::GetCurrentContext()->OpenPopupStack.Size > 0) ImGui::ClosePopupToLevel(0, false);
    }
    ImGui::Begin("##delete saves", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("Ridge Racer 7 - delete saves");
    ImGui::Separator();
    const bool answered = deletion_answered_ == deletion_.id;  // (the game's thread is at it: the next list follows)
    if (!deletion_.note.empty()) ImGui::TextWrapped("%s", deletion_.note.c_str());
    ImGui::TextWrapped("%s", answered ? "Deleting..." : deletion_.saves.empty() ? "There are no saves to delete." : "Choose the save to delete.");
    ImGui::BeginDisabled(answered);
    for (size_t i = 0; i < deletion_.saves.size(); ++i) {
        const DeletableSave& save = deletion_.saves[i];
        ImGui::PushID(int(i));
        const bool chosen = ImGui::Button(save.label.c_str());
        ImGui::PopID();
        if (chosen) delete_save_ = save.name, delete_label_ = save.label, delete_games_own_ = save.games_own, delete_asked_at_ = ImGui::GetTime(), ImGui::OpenPopup("Delete this save?");
    }
    ImGui::Separator();
    // (A button held since before the screen came up isn't a press of it.)
    if (ImGui::Button("Back to the game") || backed_out()) close_asked_ = true;
    if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Delete this save?")) {
        ImGui::TextUnformatted(delete_label_.c_str());
        ImGui::TextUnformatted("A copy is kept: Save recovery in the settings can bring it back, until the game has saved it anew more than five times.");
        if (delete_games_own_)
            ImGui::TextUnformatted("The game goes on with what it has loaded, and makes this save anew when it next saves. To begin from nothing, quit the game after deleting.");
        (void)answered_no("No");
        // (The second tap of a double tap on the list, where Delete has just come up, isn't a yes.)
        if (ImGui::Button("Delete") && !(ImGui::IsMouseReleased(ImGuiMouseButton_Left) && ImGui::GetTime() - delete_asked_at_ < 0.6)) {
            ImGui::CloseCurrentPopup();
            answer_delete_screen(deletion_answered_ = deletion_.id, delete_save_);
            focus_next_ = true;
        }
        ImGui::end_question();
    }
    ImGui::EndDisabled();
    room_for_notice();
    ImGui::End();
}

void Menu::close() {
    if (std::exchange(deleting_, false)) answer_delete_screen(deletion_answered_ = deletion_.id, "");
    if (std::exchange(picking_, false) && pick_answered_ != pick_.id) answer_pick_screen(pick_answered_ = pick_.id, "");
    if (std::exchange(asking_, false) && dialog_answered_ != dialog_.id)
        answer_dialog(dialog_answered_ = dialog_.id, dialog_.yes_no ? 2 : 1);  // (left: No, or the one answer there is. The game isn't known to take "backed out")
    display_.stop_wheel_force_test();
    display_.learn_pedals(false), pedal_note_ = nullptr;
    if (std::exchange(offering_, false) && open_) s_.wide_offered = true;  // (whatever the answer: it isn't asked again)
    if (open_) {
        display_back();
        save();
        // (Changed, the menu closed, and the game was as before: nothing outside the page said that it is for the next start.)
        if (const std::string names = waiting(); !names.empty() && names != waiting_at_open_)
            notify(qilin::text::filled(qilin::text::say("From the next start: {0}."), {names}), 8000);
    }
    open_ = opening_ = peek_ = arranging_ = testing_ = resting_ = false;
    page_free_ = page_back_ = deletion_back_ = false;
    menu_touch_.cancel();
    touch_try_until_ = 0;
    capture_ = -1;
    drawn_ = false;
    // Typing in a field (the nickname, the time zone) when the menu closed: no frame is built to end it, so the
    // on-screen keyboard (iPad, Android) and the desktop's text input stayed on over the game.
    if (auto* window = static_cast<SDL_Window*>(display_.sdl_window()); window && SDL_TextInputActive(window)) SDL_StopTextInput(window);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
    wait_release_ = false;
    request_pause(false);
}

void Menu::bind(const Binding& b) {
    note_.clear();
    for (unsigned c = 0; c <= Settings::kMuteRow; ++c)
        if (std::erase(s_.inputs(c), b) && int(c) != capture_) {
            note_ = binding_label(b, kLayoutKeys) + " moved here from " + row_label(c) + ".";
            if (c < kControlCount && s_.inputs(c).empty()) note_ += std::string(" ") + row_label(c) + " has nothing to press it now.";
        }
    s_.inputs(static_cast<unsigned>(capture_)).push_back(b);
    // (The one just pressed is waited for, not every button: a trigger or button that hangs kept the menu from the pad.)
    capture_held_ = b.kind == Binding::kPad ? b.pad : b.kind == Binding::kMouse ? uint32_t{host::kPadClick} : 0u;
    capture_until_ = SDL_GetTicks() + kCaptureMs;
    controls_changed_ = true;
    capture_ = -1;
    wait_release_ = true;
}

// What the display is told of the overlay (Display::set_overlay_use), once this pass has drawn it or left it out.
void Menu::overlay_use() {
    using Use = host::Display::Overlay;
    if (!drawn_) return display_.set_overlay_use(Use::none, false);
    bool uploads = false;
    if (const ImDrawData* data = ImGui::GetDrawData(); data && data->Textures)
        for (const ImTextureData* texture : *data->Textures) uploads = uploads || texture->Status != ImTextureStatus_OK;
    display_.set_overlay_use(only_times_ || resting_ ? Use::with_pictures : Use::always, uploads);
}

void Menu::opened() {
    opening_ = false, open_ = true, hint_ = false;
    active_ms_ = SDL_GetTicks();
    finger_menu_ = touch_last_ || (touch_device_ && !controller_connected());
    pad_menu_ = pad_last_ && SDL_HasGamepad();
    waiting_at_open_ = waiting(), sound_devices_read_ = false;
    touch_.release();
    save_copies_read_ = false;  // (the game may have saved since)
    restore_note_.clear(), data_note_.clear();
    // (Nothing is chosen until the first picture is made, so a button held since the game presses nothing.)
    page_free_ = page_back_ = deletion_back_ = false;
    ImGui::SetWindowFocus(nullptr);
    focus_next_ = true;
    ImGui::GetIO().ClearInputKeys();
}

Menu::Over Menu::over_picture(bool banner) {
    // (The hint after a notice, at the same place: they lay over each other. F3's box not over the open menu's pages.)
    // (Its time runs from the game's first picture: a slow first start was black for longer than that.)
    if (hint_ && (banner || !frames_shown_)) hint_until_ = SDL_GetTicks() + kHintMs;
    return {!open_ && hint_ && !banner, s_.performance_overlay && (!open_ || peek_)};
}

void Menu::tick() {
    if (!ok_) return;
    {
        std::string said;
        uint64_t said_ms = 0;
        {
            const std::lock_guard hold(mail_->mutex);
            said.swap(mail_->text);
            said_ms = mail_->ms;
        }
        if (!said.empty()) notify(said, said_ms);
    }
    if (display_until_ && SDL_GetTicks() >= display_until_) display_back();
    if (opening_) {
        const bool stopped = frames_held();
        if (stopped || SDL_GetTicks() - opening_since_ >= kPauseWaitMs) {
            if (!stopped)
                qilin::rt::log("the settings menu opened while the game's frames haven't stopped (no flip within %llu ms): "
                               "it is held at its next",
                               static_cast<unsigned long long>(kPauseWaitMs));
            opened();
        }
    }
    ImGuiIO& io = ImGui::GetIO();
    if (open_ && capture_ >= 0) {
        // A pad button or a click pressed since it began sets the control.
        const uint32_t held = display_.buttons_for_menu();
        const uint32_t fresh = held & ~capture_held_;
        capture_held_ &= held;  // let go, a button counts again
        if (fresh) {
            const uint32_t bit = lowest_bit(fresh);
            bind(bit == host::kPadClick ? Binding{Binding::kMouse, 0, {}} : Binding{Binding::kPad, bit, {}});
        } else if (SDL_GetTicks() >= capture_until_) {
            capture_ = -1, wait_release_ = true, capture_held_ = 0;
            note_ = "Nothing was pressed: unchanged.";
        }
    }
    // The mouse and the pad's navigation come back once the press that set a control is let go.
    if (wait_release_ && ((display_.buttons_for_menu() & capture_held_) == 0 || SDL_GetTicks() >= capture_until_)) {
        io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
        wait_release_ = false;
    }
    // The controllers' test: what is pressed is shown, and moves nothing here.
    if (open_ && testing_) io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    else if (capture_ < 0 && !wait_release_) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    if (!s_.mute.empty()) {
        uint32_t mine = 0;
        for (const Binding& b : s_.mute) mine |= b.kind == Binding::kPad ? b.pad : b.kind == Binding::kMouse ? uint32_t{host::kPadClick} : 0u;
        const uint32_t held = display_.buttons_for_menu();
        if ((held & ~mute_held_ & mine) && !open_ && !opening_ && display_.focused()) toggle_mute();
        mute_held_ = held;
    }
    const bool touch = update_touch() && (!open_ || peek_);
    // (Once the controls are up the hint has done its work, and would lie over them.)
    if (hint_ && (SDL_GetTicks() >= hint_until_ || touch_.show() == TouchControls::Show::All)) hint_ = false;
    // A paused or stalled game may stop before all requested frames arrive.
    if (frames_wanted_ && (open_ || SDL_GetTicks() - capture_last_frame_ms_ >= 1000)) {
        capture_stuck_ = !open_;
        if (capture_stuck_) qilin::rt::log("F9: no capturable frame for a second: finishing the capture");
        if (frames_.empty()) take_capture_frame();
        finish_capture();
        capture_stuck_ = false;
    }
    const bool banner = banner_.any(SDL_GetTicks());
    if (!banner) banner_height_ = 0;
    const Over over = over_picture(banner);
    if (!open_ && !hint_ && !banner && !s_.performance_overlay && !touch) {
        drawn_ = false;
        touch_drawn_ = {};
        overlay_use();
        return;
    }
    // An open menu left alone: its pages stay as they are, and the graphics card has nothing to do.
    if (const uint64_t now = SDL_GetTicks(); open_) {
        if (!drawn_ || capture_ >= 0 || wait_release_ || quit_ || close_asked_ || frames_wanted_ || testing_ || now < touch_try_until_ ||
            menu_step_.pointer || menu_step_.scrolls || io.WantTextInput || ::ImGui::IsAnyMouseDown() || display_.buttons_for_menu() != 0 ||
            banner != std::exchange(banner_shown_, banner) || banner_changed_)
            active_ms_ = now;
        banner_changed_ = false;
        resting_ = now - active_ms_ >= kRestAfterMs;
        if (resting_ && now - built_ms_ < kRestingMs) return overlay_use();
        built_ms_ = now;
    }
    // F3's frame times by themselves change only as pictures are shown: drawn once for each, not at every pass.
    const bool only_times = !open_ && !hint_ && !banner;
    // The controls on the screen only as something about them does.
    TouchPicture picture;
    if (touch) picture = {touch_.layout(), touch_.show(), touch_.stick(), touch_.pressed(), touch_.pad(), touch_.trigger(TouchKey::Brake), touch_.trigger(TouchKey::Gas), s_.touch_opacity};
    if (only_times && only_times_ && drawn_ && picture == touch_drawn_ && (!s_.performance_overlay || times_drawn_at_ == frames_shown_)) return overlay_use();
    touch_drawn_ = picture;
    if ((touch || touch_try_until_) && !touch_font_) {
        ImFontAtlas* const fonts = ImGui::GetIO().Fonts;
        if (fonts->Fonts.empty()) fonts->AddFontDefault();  // (the menu's stays the first)
        touch_font_ = fonts->AddFontDefaultVector();
    }
    only_times_ = only_times, times_drawn_at_ = frames_shown_;
    follow_scale();
    qilin::text::name_buttons(display_.last_pad());
    ImGui_ImplVulkan_NewFrame();
    // SDL's ImGui backend shows the cursor again at every NewFrame: not while it is hidden for resting.
    if (display_.cursor_hidden()) ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    else ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    ImGui_ImplSDL3_NewFrame();
    menu_controllers();
    menu_finger_input();
    // The menu confirms with the button the game does: circle (the pad's right face) on a console set so, where the
    // menu took cross and went back with circle, the game's opposite (a "back" could press Quit).
    ImGui::GetIO().ConfigNavSwapGamepadButtons = s_.enter_button == "circle";
    ImGui::NewFrame();
    menu_finger_scroll();
    if (touch) draw_touch(ImGui::GetBackgroundDrawList(), touch_.layout(), touch_.show() == TouchControls::Show::All);
    was_testing_ = std::exchange(testing_, false);  // (live_input says so again: not once another page is shown)
    if (open_ && !peek_ && arranging_) draw_arranging();
    else if (open_ && !peek_ && deleting_) draw_deletion();
    else if (open_ && !peek_ && picking_) draw_pick();
    else if (open_ && !peek_ && asking_) draw_dialog();
    else if (open_ && !peek_ && offering_) draw_offer();
    else if (open_ && !peek_) draw_menu();
    if (!open_ || peek_ || arranging_ || deleting_ || picking_ || asking_ || offering_) page_free_ = page_back_ = false;  // (B, LB and RB weren't the page's)
    if (over.hint) draw_hint();
    if (banner) draw_banner();
    if (over.times) draw_frame_times();
    ImGui::Render();
    drawn_ = true;
    overlay_use();
    if (!open_) return;
    display_.set_picture(picture_of(s_));  // shown at once, under the menu
    if (quit_) {
        save();
    } else if (close_asked_) {
        close_asked_ = false;
        close();
    }
}

// What the frame rate is held by: the game's own (and nothing is missing), the screen, or the graphics card or the processor,
// told apart by how much of the last second the game's drawing waited for the card. Null until there is a second to tell.
const char* Menu::held_back() {
    const uint64_t now = SDL_GetTicks();
    if (looked_ms_ && now - looked_ms_ < 1000) return held_back_;
    const uint64_t waited = renderer_gpu_wait_ns();
    const double share = looked_ms_ && now - looked_ms_ < 3000 ? double(waited - waited_ns_) / 1e6 / double(now - looked_ms_) : -1.0;
    looked_ms_ = now, waited_ns_ = waited;
    if (share < 0 || open_) return held_back_ = nullptr;
    std::array<float, 60> samples;
    const auto recent = display_.frame_times().recent(samples);
    float sum = 0;
    for (const float ms : recent) sum += ms;
    if (recent.size() < samples.size() || sum <= 0) return held_back_ = nullptr;
    const double fps = 1000.0 * double(recent.size()) / double(sum), hz = display_.refresh_hz();
    // (As main.cpp asks for them: none between on a hot phone, else as many as the display shows.)
    const bool sparing = phone::sparing(s_.interpolate_saving);
    const double full = sparing ? 60.0 : s_.interpolate ? hz > 0 ? std::max(60.0, InterpolationCadence::for_display(hz, s_.vsync && !s_.variable_refresh)) : 120.0 : 60.0;
    if (fps >= full * 0.97) held_back_ = "full speed";
    else if (s_.vsync && hz > 0 && hz < full * 0.97 && fps >= hz * 0.97) held_back_ = "held by the display";
    else held_back_ = share > 0.25 ? "held by the graphics card" : "held by the processor";
    return held_back_;
}

// F3: how evenly frames reach the screen, top left. The lows are the frame rates of the slowest 1% and 0.1% of frames
// over the last 20 s.
void Menu::draw_frame_times() {
    const host::FrameTimes& t = display_.frame_times();
    const host::FrameTimes::Summary s = t.summary();
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(ImVec2(at.x + 8.0f, at.y + 8.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##frame times", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    if (s.frames == 0) {
        ImGui::TextUnformatted("frame times: waiting for frames");
    } else {
        // (With pictures between the game's, a game that ran at 40 read as 120: its own rate first.)
        if (game_fps_ > 0 && s.fps > game_fps_ * 1.15) ImGui::Text("%.1f fps, %.1f pictures shown", game_fps_, s.fps);
        else ::ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("worst %.1f ms", s.worst_ms);
        std::array<float, 240> samples;
        const auto recent = t.recent(samples);
        // Scaled to the frames shown (a fixed 0-50 ms drew 120 and 240 frames a second as a flat line along the bottom).
        float top = static_cast<float>(2.0 * s.average_ms);
        for (const float ms : recent) top = std::max(top, 1.25f * ms);
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, std::max(top, 4.0f), ImVec2(240.0f, 48.0f));
    }
    if (const double hz = display_.refresh_hz(); hz > 0) ImGui::Text("display %.2f Hz", hz);
    if (const char* const by = held_back()) ImGui::TextUnformatted(by);
    ImGui::End();
}

void Menu::request_capture() {
    if (frames_wanted_) return;
    frames_wanted_ = kCaptureFrames;
    frames_.clear();
    capture_last_frame_ms_ = SDL_GetTicks();
}

// F12: the game's last picture, at the size it was drawn (the render resolution's), as a PNG in the data folder's
// screenshots, named for the moment ("Ridge Racer 7 2026-12-22 18-04-05.png", with " (2)" and on for more in a second).
void Menu::screenshot() {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    if (!frame_source_ || !frame_source_(rgba, w, h)) {
        notify("No picture to take a screenshot of yet.", 4000);
        return;
    }
    char stamp[32] = "unknown time";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* local = std::localtime(&now)) std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H-%M-%S", local);
    // (Written on the file worker's thread, as F9's capture is: the picture stopped for as long as the disk took.)
    qilin::host::file_worker().post([folder = folder_ / "screenshots", name = std::string("Ridge Racer 7 ") + stamp, pixels = std::move(rgba), w, h, mail = mail_] {
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        std::filesystem::path file = folder / (name + ".png");
        for (int n = 2; n < 100 && std::filesystem::exists(file, ec); ++n) file = folder / (name + " (" + std::to_string(n) + ").png");
        const std::vector<uint8_t> png = qilin::host::png_rgb(pixels, w, h);
        const bool ok = !png.empty() && qilin::host::write_new_capture(file, [&](std::FILE* f) { return std::fwrite(png.data(), 1, png.size(), f) == png.size(); });
        std::string said = (ok ? "Screenshot: " : "The screenshot couldn't be written to ") + qilin::shown_path(file);
        qilin::rt::log("%s", said.c_str());
        const std::lock_guard hold(mail->mutex);
        mail->text = std::move(said);
        mail->ms = kBannerMs;
    });
}

// The program, the computer and the settings that aren't at their defaults, for a report. No folders, and no names of the
// player's own or of their devices.
// What a report needs of the game and the computer, without the player's folders.
std::string Menu::details() {
    ReportFacts f;
    f.version = RIDGERACER7_VERSION, f.disc = game().title_id;
    f.system = system_name(), f.processor = processor_name() + processor_kinds();
    f.memory_mib = unsigned(std::max(SDL_GetSystemRAM(), 0));
    f.graphics = display_.device_name(), f.driver = display_.gpu().driver;
    SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(display_.sdl_window()), &f.window_w, &f.window_h);
    f.full_screen = display_.fullscreen(), f.hertz = display_.refresh_hz();
    f.scale = renderer_render_scale(), f.scale_set = s_.render_resolution;
    f.aspect = 16.0 / 9.0 * double(renderer_widescreen()), f.aspect_set = s_.aspect_ratio;
    const qilin::host::FrameTimes::Summary ft = display_.frame_times().summary();
    char line[192];
    std::snprintf(line, sizeof line, "%.1f fps (%.2f ms), 1%% low %.1f, 0.1%% low %.1f, worst %.1f ms over %zu frames", ft.fps, ft.average_ms, ft.low1_fps,
                  ft.low01_fps, ft.worst_ms, ft.frames);
    f.frame_times = line;
    f.two_play = two_players_now(), f.wheel = display_.has_wheel();
    f.controllers = shown_pads(display_).names;
    f.settings = settings_changed(s_), f.notices = banner_.said();
    return qilin::host::without_folders(report_text(f), folder_);
}

void Menu::copy_details() {
    data_note_ = SDL_SetClipboardText(details().c_str()) ? "Copied: paste it into your report." : "The system refused the copy.";
}

// On the file worker: large ones, or one another program holds, kept the window still for seconds.
void Menu::list_zips() {
    zips_wanted_ = true;
    qilin::host::file_worker().post_latest(kZipsJob, [folder = folder_, mail = mail_] {
        SaveZips found = save_zips(folder);
        const std::lock_guard hold(mail->mutex);
        mail->zips = std::move(found);
    });
}
void Menu::take_zips() {
    const std::lock_guard hold(mail_->mutex);
    if (!mail_->zips) return;
    save_zips_ = std::move(*mail_->zips), zip_asked_.reset(), zips_wanted_ = false;
    mail_->zips.reset();
}

void Menu::save_recovery() {
    const std::filesystem::path histories = folder_ / "save-history";
    ImGui::SeparatorText("Save recovery");
    ImGui::TextWrapped("The five latest previous copies of each save are kept, and one from an earlier day and an earlier week. One you restore takes the save's place the next time the game "
                       "starts; the save as it is then is kept as a copy first.");
    if (ImGui::TreeNode("Previous saves")) {
        if (!save_copies_read_ || ImGui::Button("Refresh previous saves")) {
            save_copies_ = save_copies(histories), restores_asked_ = save_restores_asked(histories), save_copies_read_ = true;
            list_zips();
        }
        take_zips();
        if (save_copies_.empty()) ImGui::TextDisabled("No previous saves yet.");
        for (size_t i = 0; i < save_copies_.size(); ++i) {
            ImGui::PushID(int(i));
            ImGui::TextWrapped("%s", save_copies_[i].label.c_str());  // (the save's own words in it: longer than a phone is wide)
            if (ImGui::Button("Restore at the next start")) {
                std::string why;
                restore_note_ = ask_save_restore(histories, save_copies_[i], &why)
                                    ? "Asked: quit the game and start it again. What you save until then is kept as a copy too."
                                    : "It couldn't be asked: " + why + ".";
                restores_asked_ = save_restores_asked(histories);
                save_copies_ = save_copies(histories);  // (they may have moved since they were listed)
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
#if !defined(__ANDROID__)  // (there the app's start page takes the zip itself: the data folder is out of reach)
        ImGui::TextWrapped("Saves from a phone or another computer: put the .zip of the phone's \"Back up saves\", of a savedata folder or of one save's folder in the data folder. "
                           "What it holds is listed here.");
#endif
        if (zips_wanted_) ImGui::TextDisabled("Looking at the .zip files...");
        for (size_t i = 0; i < save_zips_.saves.size(); ++i) {
            const ZipSave& save = save_zips_.saves[i];
            ImGui::PushID(int(2000 + i));
            ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s", save.label.c_str());
            if (save.packed) ImGui::TextWrapped("The .zip says when it was packed, not when the save was made.");
            if (save.older) ImGui::TextWrapped("It is older than your save here.");
            if (zip_asked_ != i) {
                if (ImGui::Button("Use this save...")) zip_asked_ = i, restore_note_.clear();
            } else {
                if (save.now.empty()) ImGui::TextWrapped("There is no such save here yet: nothing is replaced.");
                else ImGui::TextWrapped("It takes the place of %s. That one is kept as a copy first.", save.now.c_str());
                const bool restore = ImGui::Button("Restore at the next start");
                ImGui::SameLine();
                if (ImGui::Button("Cancel it")) zip_asked_.reset();
                if (restore) {
                    std::string why;
                    restore_note_ = ask_zip_save(histories, save, &why) ? "Asked: quit the game and start it again. What you save until then is kept as a copy too."
                                                                        : "It couldn't be asked: " + why + ".";
                    restores_asked_ = save_restores_asked(histories);
                    zip_asked_.reset();
                }
            }
            ImGui::PopID();
        }
        for (const std::string& refused : save_zips_.refused) ImGui::TextWrapped("%s", refused.c_str());
        for (size_t i = 0; i < restores_asked_.size(); ++i) {
            ImGui::PushID(int(1000 + i));
            ImGui::TextWrapped("A restore of %s waits for the next start.", save_words(histories / restores_asked_[i] / "restore", restores_asked_[i]).c_str());
            const bool cancelled = ImGui::Button("Cancel it");
            ImGui::PopID();
            if (!cancelled) continue;
            restore_note_ = cancel_save_restore(histories, restores_asked_[i]) ? "Cancelled." : "It couldn't be cancelled (another program has its files open?).";
            restores_asked_ = save_restores_asked(histories);
            break;
        }
        ImGui::TreePop();
    }
    if (!restore_note_.empty()) ImGui::TextWrapped("%s", restore_note_.c_str());
}

void Menu::frame_shown(uint64_t flips) {
    ++frames_shown_;
    if (const uint64_t now = SDL_GetTicks(); now - rate_from_ms_ >= 1000) {
        // (A pause or the first look: no rate over the time nothing was drawn.)
        game_fps_ = rate_from_ms_ && now - rate_from_ms_ < 3000 && flips >= rate_from_flips_ ? 1000.0 * double(flips - rate_from_flips_) / double(now - rate_from_ms_) : 0;
        rate_from_ms_ = now, rate_from_flips_ = flips;
    }
    if (!frames_wanted_ || !take_capture_frame()) return;
    capture_last_frame_ms_ = SDL_GetTicks();
    if (--frames_wanted_ == 0) finish_capture();
}

bool Menu::take_capture_frame() {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    if (!frame_source_ || !frame_source_(rgba, w, h)) return false;
    // Kept as read back: the PNG is made on the file worker's thread with the archive (capture.hpp's CaptureFrames).
    const qilin::host::CaptureFrames::Kept kept = frames_.add(std::move(rgba), w, h);
    if (kept == qilin::host::CaptureFrames::Kept::first_shrunk)
        qilin::rt::log("capture: the pictures are large: the first is kept whole, the rest smaller (%zu MB kept raw)",
                       frames_.raw_bytes() >> 20);
    return kept != qilin::host::CaptureFrames::Kept::none;
}

// captures/capture-<date>-<time>.tar in the data folder: the pictures, the log so far, the settings, and what the
// program knows of the machine.
void Menu::finish_capture() {
    frames_wanted_ = 0;
    // What the capture holds is gathered here; the archive is written on the file worker's thread: the frames' PNGs
    // (megabytes), the log read back and the sync stopped the main loop's polling and presenting while they were written.
    std::string info = details();
    info += "frames captured: " + std::to_string(frames_.size()) +
            (open_ ? " (the settings menu was open: the paused picture)\n"
             : capture_stuck_ ? " (the game stopped drawing before capture completed)\n"
                              : "\n");
    info += "frames shown so far: " + std::to_string(frames_shown_) + "\n";
    char stamp[32] = "unknown";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* local = std::localtime(&now)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", local);
    qilin::host::file_worker().post([folder = folder_, when = std::string(stamp), frames = std::exchange(frames_, {}), ini = settings_text(s_),
                                     text = std::move(info), mail = mail_]() mutable {
        qilin::rt::flush_log();  // (the log, as far as it has got: its own thread writes the lines)
        std::fflush(nullptr);
        const std::filesystem::path dir = folder / "captures";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // (A second F9 in the same second found the name taken, and said the capture couldn't be written: -2, -3... then.)
        std::string name = "capture-" + when;
        for (int n = 2; n < 100 && std::filesystem::exists(dir / (name + ".tar"), ec); ++n) name = "capture-" + when + "-" + std::to_string(n);
        const std::filesystem::path file = dir / (name + ".tar");
        const std::vector<std::vector<uint8_t>> pngs = frames.take_pngs();
        qilin::host::TarWriter tar(file);
        tar.hide(folder);
        for (size_t i = 0; i < pngs.size(); ++i) tar.add(name + "/frame_" + std::to_string(i + 1) + ".png", pngs[i].data(), pngs[i].size());
        tar.add_text(name + "/ridgeracer7.ini", ini);
        tar.add_text_file(name + "/ridgeracer7.log", folder / "ridgeracer7.log");
        // (After a crash and a start the log is the new run's: the one that stopped is this. Left out where there is none.)
        (void)tar.add_text_file(name + "/ridgeracer7.crash.log", folder / "ridgeracer7.crash.log");
        tar.add_text(name + "/info.txt", text);
        const bool ok = tar.close();
        std::string said = ok ? "Captured for a report: " + qilin::shown_path(file) : "The capture couldn't be written to " + qilin::shown_path(file);
        qilin::rt::log("%s", said.c_str());
        const std::lock_guard hold(mail->mutex);
        mail->text = std::move(said);
        mail->ms = kBannerMs;
    });
}

// Where F9's capture went, bottom left, for a few seconds.
void Menu::draw_banner() {
    // (Inside the safe area, as the hint is: on an iPad it sat under the home indicator.)
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(at.x + pad, at.y + size.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##banner", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // (In front of the open menu, whose every opening and click put it behind, unread. Not of a question's answers.)
    if (open_ && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::PushTextWrapPos(std::max(ImGui::GetFontSize() * 10.0f, size.x - 4 * pad));
    if (const std::string note = banner_.note(SDL_GetTicks()); !note.empty()) ImGui::TextUnformatted(note.c_str());
    if (*banner_.paused()) ImGui::TextUnformatted(banner_.paused());
    ImGui::PopTextWrapPos();
    banner_height_ = ImGui::GetWindowSize().y + pad;
    ImGui::End();
}

void Menu::draw_hint() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(at.x + pad, at.y + size.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushTextWrapPos(std::max(ImGui::GetFontSize() * 10.0f, size.x - 4 * pad));
    ImGui::TextUnformatted(start_hint(s_, game_controller_config(), kLayoutKeys).c_str());
    ImGui::PopTextWrapPos();
    ImGui::End();
}

void Menu::draw_menu() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(at);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.88f);
    if (std::exchange(focus_next_, false)) {
        ImGui::SetNextWindowFocus();
        ImGui::SetNavCursorVisible(true);  // (the first press of a controller's A or Enter counts: a hidden highlight takes none)
    }
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("Ridge Racer 7 - settings (the game is paused)");
    // Close and Quit, top right on every page.
    const ImGuiStyle& st = ImGui::GetStyle();
    const std::string closes = close_label();
    const float buttons = ImGui::CalcTextSize(closes.c_str()).x + ImGui::CalcTextSize("Quit the game").x + 4 * st.FramePadding.x + st.ItemSpacing.x;
    // (Under the title where the window is too narrow for both.)
    const float beside = ImGui::GetContentRegionAvail().x - buttons;
    if (beside >= ImGui::GetItemRectSize().x + st.ItemSpacing.x) ImGui::SameLine(beside + ImGui::GetCursorPosX());
    if (ImGui::Button(closes.c_str())) close_asked_ = true;  // tick() closes it, once the frame is built
    ImGui::SameLine();
    // Asked first: the button sits beside Close, where a controller's press or a slip of the mouse lands, and
    // quitting at once lost what the game hadn't saved (as Captain Toad's).
    if (ImGui::Button("Quit the game")) ImGui::OpenPopup("Quit the game?");
    if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Quit the game?")) {
        ImGui::TextUnformatted("Quit Ridge Racer 7? Progress since the game last saved is lost.");
        (void)answered_no("Keep playing");
        if (ImGui::Button("Quit")) {
            ImGui::CloseCurrentPopup();
            close();  // what was changed in the menu is saved, as Close saves it (it was lost)
            quit_ = true;
        }
        ImGui::end_question();
    }
    if (pad_menu_) {
        ImGui::TextDisabled("%s", s_.enter_button == "circle" ? "Pad A: back to the game." : "Pad B: back to the game.");
        ImGui::SameLine();
        ImGui::TextDisabled("Pad LB and Pad RB: the other pages.");
    }
    ImGui::Separator();
    static constexpr const char* kPages[] = {"Controls", "Display", "Game"};
    static constexpr void (Menu::*kDraw[])() = {&Menu::controls_page, &Menu::display_page, &Menu::game_page};
    constexpr int kPageCount = int(std::size(kPages));
    // The shoulders turn the pages, and so do Ctrl+Page Up and Page Down: from a page's foot the tabs were 40 rows away.
    if (page_free_) {
        const bool ctrl = ImGui::GetIO().KeyCtrl;
        const int turn = int(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) - int(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) +
                         (ctrl ? int(ImGui::IsKeyPressed(ImGuiKey_PageDown, false)) - int(ImGui::IsKeyPressed(ImGuiKey_PageUp, false)) : 0);
        if (turn) page_asked_ = (page_ + turn + kPageCount) % kPageCount;
    }
    if (ImGui::BeginTabBar("pages")) {
        for (int i = 0; i < kPageCount; ++i) {
            if (!ImGui::BeginTabItem(kPages[i], nullptr, page_asked_ == i ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) continue;
            page_ = i;
            if (page_asked_ == i) {  // (there now: from its top, the highlight on its tab)
                page_asked_ = -1;
                ImGui::SetScrollY(0.0f);
                ImGui::FocusItem();
                ImGui::SetNavCursorVisible(true);
            }
            (this->*kDraw[i])();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    room_for_notice();
    // B goes back to the game, as it does from the saves to delete: it only lost the highlight's place. (Not the press that
    // closed a list or let go of a slider, and not one held since before.)
    const bool free = display_.focused() && capture_ < 0 && !wait_release_ && !testing_ && !display_until_ && !ImGui::IsAnyItemActive() && !ImGui::GetIO().WantTextInput &&
                      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    if (free && page_back_ && ImGui::IsKeyPressed(back_button(), false)) close_asked_ = true;
    page_free_ = free, page_back_ = free && !ImGui::IsKeyDown(back_button());
    ImGui::End();
}

// The button with B or Circle printed on it, wherever this controller has it (a Nintendo one: at the bottom).
static bool end_button_held(SDL_Gamepad* pad) {
    for (const SDL_GamepadButton button : {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH}) {
        const SDL_GamepadButtonLabel label = SDL_GetGamepadButtonLabel(pad, button);
        if (label == SDL_GAMEPAD_BUTTON_LABEL_B || label == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE) return SDL_GetGamepadButton(pad, button);
    }
    return SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST);
}

// What the controllers do now: which of the DualShock 3's controls they press, each one's sticks, triggers and battery.
void Menu::live_input() {
    // (Shut when it wasn't on show a moment ago, or B was held: found open by the menu's next opening or a return to this
    // page, it would have the controller at once.)
    if (!was_testing_ || test_over_) ::ImGui::SetNextItemOpen(false);
    testing_ = ImGui::TreeNode("Test the controllers");
    if (!testing_ || !was_testing_) ending_ms_ = 0, test_over_ = false;
    if (!testing_) return;
    ImGui::TextDisabled("Hold B (Circle) for a second to end the test. Until then the controller doesn't move the menu.");
    bool ending = false;
    const uint32_t down = display_.buttons_for_menu();
    std::string pressed;
    for (unsigned c = 0; c <= Settings::kMuteRow; ++c)
        if (std::ranges::any_of(s_.inputs(c), [&](const Binding& b) { return b.kind == Binding::kPad && (down & b.pad); }))
            pressed += (pressed.empty() ? "" : ", ") + qilin::text::say(row_label(c));
    ::ImGui::TextUnformatted(pressed.empty() ? "-" : pressed.c_str());
    bool sticks = false;
    const float r = ImGui::GetFontSize() * 2.0f;
    for (const qilin::host::PadShown& one : display_.pads_shown()) {
        if (SDL_Gamepad* const pad = one.id ? SDL_GetGamepadFromID(one.id) : nullptr) {
            const char* const name = SDL_GetGamepadName(pad);
            ::ImGui::TextUnformatted(name ? name : "?");
            int charge = -1;
            if (const SDL_PowerState power = SDL_GetGamepadPowerInfo(pad, &charge); charge >= 0 && power != SDL_POWERSTATE_NO_BATTERY) {
                ImGui::SameLine();
                ImGui::TextDisabled(power == SDL_POWERSTATE_CHARGING ? "battery %d%%, charging" : "battery %d%%", charge);
            }
            ending = ending || end_button_held(pad);
        }
        sticks = sticks || !one.wheel;
        if (one.wheel) ImGui::TextDisabled("As the game gets it: the circle's edge is full lock, the two bars are the brake and the gas.");
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList* const list = ImGui::GetWindowDrawList();
        const ImU32 rim = ImGui::GetColorU32(ImGuiCol_TextDisabled), mark = ImGui::GetColorU32(ImGuiCol_CheckMark);
        for (int k = 0; k < 2; ++k) {
            const ImVec2 centre(at.x + r + float(k) * r * 2.5f, at.y + r);
            if (unsigned(k) < one.sticks) {
                list->AddCircle(centre, r, rim);
                if (one.ring > 0) list->AddCircle(centre, r * one.ring, rim);
                list->AddCircleFilled(ImVec2(centre.x + one.x[k] * r, centre.y + one.y[k] * r), r * 0.12f, mark);
            }
            const ImVec2 low(at.x + r * 5.2f + float(k) * r * 0.7f, at.y + 2 * r);
            list->AddRectFilled(ImVec2(low.x, low.y - 2 * r * one.bars[k]), ImVec2(low.x + r * 0.45f, low.y), mark);
            list->AddRect(ImVec2(low.x, at.y), ImVec2(low.x + r * 0.45f, low.y), rim);
        }
        ImGui::Dummy(ImVec2(r * 7.0f, 2 * r));
    }
    if (!ending) ending_ms_ = 0;
    else if (ending_ms_ == 0) ending_ms_ = SDL_GetTicks();
    else if (SDL_GetTicks() - ending_ms_ >= 1000) test_over_ = true;
    if (sticks) ImGui::TextDisabled("A stick resting outside the inner ring drifts: raise the dead zone.");
    ImGui::TreePop();
}

// Who the second player is: the sister projects' entry, in its words.
void Menu::second_player_settings() {
    using qilin::host::SecondPlayer;
    static constexpr const char* kSecond[] = {"None: every controller is player one's", "The second controller to press a button",
                                              "The first controller (player one on the keyboard)"};
    const auto now = static_cast<size_t>(s_.second_player);
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x * 0.6f, ImGui::GetFontSize() * 40.0f));
    if (ImGui::BeginCombo("Second player", kSecond[now])) {
        for (size_t i = 0; i < std::size(kSecond); ++i)
            if (ImGui::Selectable(kSecond[i], i == now)) s_.second_player = static_cast<SecondPlayer>(i);
        ImGui::EndCombo();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("For Multi Battle and Pair Time Attack. Everywhere else every controller is player one's.");
    if (s_.second_player == SecondPlayer::second_controller) {
        ImGui::TextDisabled("Player one: the first controller to have a button pressed, and the keyboard and mouse.");
        ImGui::TextDisabled("Player two: the next controller.");
    } else if (s_.second_player == SecondPlayer::first_controller) {
        ImGui::TextDisabled("Player one: the keyboard and mouse.");
        ImGui::TextDisabled("Player two: the first controller to have a button pressed.");
    }
    if (s_.second_player != SecondPlayer::none) {
        // (On a disc whose program doesn't say when two play, the player does.)
        if (!game_mode_known()) {
            bool two = said_two_play();
            if (ImGui::Checkbox("Two play now", &two)) say_two_play(two);
            ImGui::TextDisabled("This version of the game isn't known well enough to tell by itself: switch it on for two players, and off afterwards.");
        }
        ImGui::TextDisabled("A steering wheel and the controls on the screen are always player one's.");
        if (ImGui::Button("Reset automatic player order")) display_.reset_player_order();
        ImGui::SameLine();
        ImGui::TextDisabled("Automatic slots stay reserved while unplugged.");
    }
    ImGui::PopTextWrapPos();
}

// Every axis of a wheel as the computer gives it, so that a player sees at once whether anything comes from the pedals.
void Menu::wheel_axes() {
    using qilin::host::WheelNote;
    using Is = qilin::host::AxesShown::Is;
    for (const qilin::host::AxesShown& one : display_.axes_shown()) {
        ::ImGui::TextUnformatted(one.name.empty() ? "?" : one.name.c_str());
        const float em = ImGui::GetFontSize();
        for (const qilin::host::AxesShown::One& axis : one.axes) {
            ::ImGui::ProgressBar(axis.at, ImVec2(em * 10.0f, em * 0.7f), "");
            ImGui::SameLine();
            switch (axis.is) {
                case Is::wheel: ImGui::TextUnformatted("Steering wheel"); break;
                case Is::gas: ImGui::TextUnformatted("Gas"); break;
                case Is::brake: ImGui::TextUnformatted("Brake"); break;
                case Is::both: ImGui::TextUnformatted("Gas and brake, one each way"); break;
                case Is::unused: ImGui::TextDisabled("Not used"); break;
            }
        }
        switch (one.note) {
            case WheelNote::none: break;
            case WheelNote::compatibility:
                ImGui::TextColored(kAmber, "This wheel is in its compatibility mode, unless it is an old Driving Force. For all of its turn and pedals, start Logitech's software (Logitech Gaming Software) and plug the wheel in again.");
                break;
            case WheelNote::starting:
                ImGui::TextColored(kAmber, "This wheel is still in the mode it starts in: install or start its maker's software, then plug the wheel in again.");
                break;
            case WheelNote::no_pedals:
                ImGui::TextColored(kAmber, "The computer gets no pedals from this wheel: check their plug, and start the software of the wheel's maker.");
                break;
        }
        if (one.note == WheelNote::no_pedals) continue;
        if (!one.pedal_moved)
            ImGui::TextDisabled("Press each pedal: a bar has to move. If none does, the computer gets nothing from them: check their plug, and start the software of the wheel's maker.");
        else
            ImGui::TextDisabled("If a pedal moves the wrong bar, or one that isn't used, choose \"Set the pedals\".");
    }
}

// Which pedal is which, shown by pressing them: some wheels' drivers give them in an order of their own.
void Menu::pedals() {
    using Step = qilin::host::PedalStep;
    const Step step = display_.pedal_step();
    const char* words = nullptr;
    switch (step) {
        case Step::off: break;
        case Step::let_go: words = "Press every pedal once, then let go of them all."; break;
        case Step::gas: words = "Press the accelerator all the way."; break;
        case Step::gas_off: words = "Let go of it."; break;
        case Step::brake: words = "Press the brake all the way, then let go of it."; break;
        case Step::done:
            s_.wheel_pedals = display_.learnt_pedals();
            display_.learn_pedals(false);
            pedal_note_ = "The pedals are set.";
            break;
        case Step::failed:
            display_.learn_pedals(false);
            pedal_note_ = "No pedal moved. Nothing was changed.";
            break;
    }
    if (words) {
        pedal_note_ = nullptr;
        ImGui::TextColored(kAmber, "%s", words);
        ImGui::SameLine();
        if (ImGui::Button("Cancel##pedals")) display_.learn_pedals(false);
        return;
    }
    if (ImGui::Button("Set the pedals")) display_.learn_pedals(true);
    if (!s_.wheel_pedals.empty()) {
        ImGui::SameLine();
        if (ImGui::Button("Find them by themselves")) s_.wheel_pedals.clear(), pedal_note_ = nullptr;
    }
    if (pedal_note_) ImGui::TextUnformatted(pedal_note_);
}

void Menu::controls_page() {
    ImGui::SeparatorText("Controllers");
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (n == 0 && !display_.has_wheel())
        ImGui::TextWrapped("%s", touch_device_ ? "None connected: touch the screen in the game to play with the controls drawn on it."
                                               : "None connected: the keyboard plays the DualShock 3.");
    const ShownPads pads = shown_pads(display_);
    for (size_t i = 0; i < pads.names.size(); ++i) {
        ImGui::BulletText("%s", pads.names[i].c_str());
        if (const int player = pads.players[i]; display_.second_player_there() && player) {
            ImGui::SameLine();
            ImGui::TextDisabled(player == 1 ? "(player one)" : "(player two)");
        }
    }
    // (Every one plays, together: it said only the first did.)
    const bool two = two_players_now() && s_.second_player != qilin::host::SecondPlayer::none && display_.second_player_there();
    if (n > 0 && !two) ImGui::TextDisabled(n == 1 ? "It plays the DualShock 3." : "They all play the DualShock 3, together.");
    SDL_free(ids);
    second_player_settings();
    ImGui::PushTextWrapPos(0.0f);
    if (display_.has_wheel()) {
        ImGui::BulletText("A steering wheel: it steers as the left stick, and its pedals accelerate and brake in every configuration of the game's.");
        ImGui::Checkbox("Force feedback", &s_.wheel_force);
        ImGui::SameLine();
        ImGui::TextDisabled("(the game's own forces: it sees your wheel as a Logitech G25)");
        ImGui::BeginDisabled(!s_.wheel_force);
        int strength = int(s_.wheel_force_strength);
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x * 0.35f, ImGui::GetFontSize() * 18.0f));
        if (ImGui::SliderInt("Force strength", &strength, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.wheel_force_strength = unsigned(strength);
        ImGui::EndDisabled();
        ImGui::Checkbox("Reverse the forces", &s_.wheel_force_reverse);
        ImGui::TextDisabled("The test turns the wheel a little to the left. If yours turns right, tick \"Reverse the forces\".");
        int turn = int(s_.wheel_turn);
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x * 0.35f, ImGui::GetFontSize() * 18.0f));
        if (ImGui::SliderInt("Turn for full lock", &turn, 10, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.wheel_turn = unsigned(turn);
        ImGui::TextDisabled("How much of the wheel's turn is full lock in the game. For a wheel set to 900 degrees, 30%% is 270.");
        int count = 0;
        SDL_JoystickID* const sticks = SDL_GetJoysticks(&count);
        for (int i = 0; sticks && i < count; ++i) {
            const SDL_JoystickID id = sticks[i];
            if (SDL_GetJoystickTypeForID(id) != SDL_JOYSTICK_TYPE_WHEEL) continue;
            const char* name = SDL_GetJoystickNameForID(id);
            ImGui::PushID(static_cast<int>(id));
            if (ImGui::Button("Test steering force")) {
                const std::string error = display_.test_wheel_force(id, s_.wheel_force_reverse);
                notify(error.empty() ? "The wheel driver accepted the steering force test." : error);
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(name ? name : "Steering wheel");
            ImGui::PopID();
        }
        SDL_free(sticks);
    }
    wheel_axes();
    if (display_.has_joystick() || !s_.wheel_pedals.empty() || display_.pedal_step() != qilin::host::PedalStep::off) pedals();
    for (const std::string& each : display_.unusable_pads()) ImGui::BulletText("%s", each.c_str());
    for (const std::string& name : display_.refused_pads())
        ImGui::BulletText("%s is connected, but this account may not read it: the steam-devices package has the rules that allow it.",
                          name.c_str());
    ImGui::PopTextWrapPos();
    if (n > 0) live_input();
    else testing_ = false;
    ImGui::Checkbox("Pause when a controller is disconnected", &s_.pause_on_disconnect);
    ImGui::BeginDisabled();
    bool rumble = false;
    ImGui::Checkbox("Rumble", &rumble);
    ImGui::EndDisabled();
    ImGui::SameLine();
    // Wrapped at the window's edge: at 1280 by 720 these lines ran past it (a player's report).
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("(the game never asks for it: it came out before the DualShock 3, and sets no controller's motors)");
    ImGui::PopTextWrapPos();

    {
        int zone = int(s_.stick_deadzone);
        // (ImGui's default item width is 65% of the window: with the tip beside it, past the edge at 1280 wide.)
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x * 0.35f, ImGui::GetFontSize() * 18.0f));
        if (ImGui::SliderInt("Stick dead zone", &zone, 0, 50, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.stick_deadzone = unsigned(zone);
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("(how far a stick moves before it steers)");
        ImGui::PopTextWrapPos();
    }
    touch_settings();
    ImGui::SeparatorText("The DualShock 3's controls (a controller's sticks are its sticks)");
    // How to drive, before the list: nothing in the game or the menu said which key accelerates (a player's report).
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(driving_help(s_, game_controller_config(), kLayoutKeys).c_str());
    ImGui::PopTextWrapPos();
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 0.28f);
        ImGui::TableSetupColumn("Pressed by (click one to remove it)", ImGuiTableColumnFlags_WidthStretch, 0.57f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Add").x + 2 * (ImGui::GetStyle().FramePadding.x + ImGui::GetStyle().CellPadding.x));
        ImGui::TableHeadersRow();
        for (unsigned c = 0; c <= Settings::kMuteRow; ++c) {
            ImGui::PushID(int(c));
            if (c == kButtonCount) {  // the stick directions, for keys
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Keys for the sticks");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
            if (c == Settings::kMuteRow) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Not the game's");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(row_label(c));
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t now = SDL_GetTicks();
                const uint64_t left = capture_until_ > now ? (capture_until_ - now + 999) / 1000 : 0;
                ImGui::TextColored(kAmber, kWaitingForPress, unsigned(left));
            } else {
                auto& list = s_.inputs(c);
                if (list.empty() && c < kControlCount) ImGui::TextColored(kAmber, "unused");
                else if (list.empty()) ImGui::TextDisabled("unused");
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    if (i) ImGui::SameLine();
                    if (small_button(binding_label(list[i], kLayoutKeys).c_str())) {
                        list.erase(list.begin() + std::ptrdiff_t(i));
                        controls_changed_ = true;
                        note_.clear();
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
            }
            // (Under the table it was off the screen, and the seconds ran out without a word.)
            if (note_row_ == int(c) && !note_.empty()) ImGui::TextWrapped("%s", note_.c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(capture_ >= 0);
            if (small_button("Add")) {
                capture_ = note_row_ = int(c);
                capture_until_ = SDL_GetTicks() + kCaptureMs;
                capture_held_ = display_.buttons_for_menu();
                note_.clear();
                // The mouse and the pad's navigation are the control's to take until it's set.
                io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    // Asked first: one press put every binding back, with no way to undo it.
    if (ImGui::Button("Back to the defaults")) ImGui::OpenPopup("Back to the defaults?");
    if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Back to the defaults?")) {
        ImGui::TextUnformatted("Put every control back to its default inputs? The ones you set are lost.");
        (void)answered_no("Keep mine");
        if (ImGui::Button("Back to the defaults##yes")) {
            s_.controls = default_settings().controls;
            s_.mute.clear();
            controls_changed_ = true;
            note_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::end_question();
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("The face buttons are where they sit on the DualShock (cross is an Xbox pad's A). LT and RT give L2 and R2 "
                        "their pressure (throttle and brake held part way in the game's configurations D and E). An input added to one control moves there from another.");
#if defined(QILIN_IOS)
    ImGui::TextDisabled("Controller: Back + Start (keyboard: F1 or Esc): this menu.");
#elif defined(QILIN_MENU_HANDHELD)
    ImGui::TextDisabled("Back (controller: Back + Start): this menu.");
#else
    ImGui::TextDisabled("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F11 or Alt+Enter: full screen. F12: a screenshot.");
#endif
    ImGui::PopTextWrapPos();
}

void Menu::display_page() {
#if defined(QILIN_MENU_HANDHELD) && !defined(QILIN_IOS)
    bool full = display_.fullscreen();
    if (ImGui::Checkbox("Full screen", &full)) {
        display_.set_fullscreen(full);
        s_.fullscreen = full;
    }
#endif
    bool original = bool(s_.enhanced_display);
    if (ImGui::Checkbox("Original", &original)) {
        set_original_display(s_, original);
        set_draw_distance_patch(s_.draw_distance);  // (live, as the menu's own choice of it is)
    }
    if (original) {
        ImGui::TextWrapped("Resume the game to compare. Untick Original to use your display settings. "
                           "(Original isn't kept: the next start is with your settings.)");
        return;
    }
#if !defined(QILIN_MENU_HANDHELD)
    ImGui::SeparatorText("Window");
    bool full = qilin::host::steam_game_mode() ? s_.fullscreen : display_.fullscreen();
    if (ImGui::Checkbox("Full screen (F11 or Alt+Enter)", &full)) {
        if (!qilin::host::steam_game_mode()) display_.set_fullscreen(full);  // (there for the desktop only: a window would be blurred)
        s_.fullscreen = full;
    }
    {
        const std::vector<std::string> names = display_.monitors();
        const std::string current = s_.monitor.empty() ? "The main display" : named_device(s_.monitor, names);
        bool moved = false;
        const auto move = [&](const std::string& to) {
            if (to != s_.monitor) moved = choose_display(to);
        };
        if (ImGui::BeginCombo("Display", current.c_str())) {
            if (ImGui::Selectable("The main display", s_.monitor.empty())) move("");
            for (size_t i = 0; i < names.size(); ++i) {
                ImGui::PushID(int(i));
                if (::ImGui::Selectable(names[i].c_str(), names[i] == s_.monitor)) move(names[i]);
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        // One that is off, or shows another source, took the menu with it, and the way back.
        if (moved && names.size() > 1) display_until_ = SDL_GetTicks() + kDisplayTrialMs, ImGui::OpenPopup("Keep this display?");
        if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Keep this display?")) {
            const uint64_t now = SDL_GetTicks();
            ImGui::Text("If nothing is pressed, the game goes back to the display before in %u s.", display_until_ > now ? unsigned((display_until_ - now + 999) / 1000) : 0u);
            if (answered_no("Go back")) display_back();
            if (ImGui::Button("Keep it")) display_until_ = 0, save();
            if (!display_until_) ImGui::CloseCurrentPopup();
            ImGui::end_question();
        }
    }
    ImGui::Checkbox("Pause while another window is in front", &s_.pause_unfocused);
#if defined(_WIN32)
    ImGui::Checkbox("Pause when the computer sleeps or is locked", &s_.pause_asleep);
#else
    ImGui::Checkbox("Pause when the computer sleeps", &s_.pause_asleep);
#endif
#elif !defined(QILIN_IOS)  // (iPadOS holds an app out of the front by itself)
    ImGui::Checkbox("Pause when another app is in front", &s_.pause_unfocused);  // (split screen, the notifications, a call's screen)
#endif

    ImGui::SeparatorText("Quick choices");
    {
        static constexpr const char* kLevels[] = {"Light", "Balanced", "Best"};
        for (int i = 0; i < 3; ++i) {
            if (i) ImGui::SameLine();
            if (!ImGui::Button(kLevels[i])) continue;
            picture_level(s_, Level(i));
            renderer_set_anisotropy(s_.anisotropy);
            renderer_try_scale_again();  // (as the list of resolutions: what didn't fit for a while may now)
        }
        ImGui::SameLine();
        if (ImGui::Button("Least delay")) least_delay(s_);
        // Which of them the settings are now: a press showed nothing.
        std::string now;
        for (int i = 0; i < 3; ++i)
            if (is_picture_level(s_, Level(i))) add_name(now, kLevels[i]);
        if (is_least_delay(s_)) add_name(now, "Least delay");
        if (now.empty()) now = qilin::text::say("your own choice");
        ::ImGui::TextUnformatted(qilin::text::filled(qilin::text::say("Chosen now: {0}"), {now}).c_str());
        if (const uint32_t most = draw_as_usual_ ? 2 : renderer_scale_for(2); most < 2)
            ImGui::TextWrapped("This graphics card's memory doesn't hold twice the resolution: with Best the game draws at %ux.", most);
        ImGui::TextDisabled("Light: as the game draws it. Balanced: smoother edges and a sharper road. Best: twice the resolution too. "
                            "All three: the game's own 60 pictures a second. "
                            "Least delay: no pictures between the game's, no vsync (the picture may tear) and no extra sound latency.");
    }

    ImGui::SeparatorText("Picture");
    int mode = int(s_.scaling);
    ImGui::RadioButton("Whole multiples (sharpest)", &mode, int(host::Scaling::integer));
    ImGui::SameLine();
    ImGui::RadioButton("Fit", &mode, int(host::Scaling::fit));
    ImGui::SameLine();
    ImGui::RadioButton("Fill the window", &mode, int(host::Scaling::stretch));
    s_.scaling = host::Scaling(mode);
    {
        static const char* const kAniso[] = {"Off (the game's own)", "2x", "4x", "8x", "16x"};
        int at = std::countr_zero(s_.anisotropy);
        if (ImGui::Combo("Anisotropic filtering", &at, kAniso, 5)) s_.anisotropy = 1u << at, renderer_set_anisotropy(s_.anisotropy);
        ImGui::SameLine();
        ImGui::TextDisabled("(sharper road at a slant)");
    }
    ImGui::Checkbox("Texture packs", &s_.texture_packs);
    ImGui::SameLine();
    if (ImGui::Button("Reload")) renderer_reload_texture_packs();
    ImGui::SameLine();
    ImGui::Checkbox("Save the textures drawn", &s_.dump_textures);
    ImGui::TextDisabled("(textures/load and textures/dump in the data folder: <width>x<height>_<hash>.png)");
    {
        // The game computes 60 frames a second; 120 is a picture drawn between each two of them (renderer.hpp).
        static const char* const kRates[] = {"60 (original)", "The display's, up to 240 (frames drawn between the game's)"};
        int rate = s_.interpolate ? 1 : 0;
        if (ImGui::Combo("Frame rate", &rate, kRates, 2)) s_.interpolate = rate == 1;
        ImGui::TextDisabled(rate == 1 ? "(for a display faster than 60 Hz, with vsync; the graphics work grows with its rate: four times at 240 Hz; up to a frame later)"
                                      : "(each of the game's frames as it comes)");
#if !defined(__linux__) || defined(__ANDROID__)
        ImGui::BeginDisabled(!s_.interpolate);
        ImGui::Checkbox("Frames between also with the battery saver on", &s_.interpolate_saving);
        ImGui::EndDisabled();
#endif
    }
    {
        // AMD FSR 3 on the race's 3D scene, before its HUD (renderer_set_fsr3, set from the settings by the window's loop).
        static const char* const kModes[] = {"Off", "Native (anti-aliasing only)", "Quality (1.5x upscaled)", "Balanced (1.7x upscaled)",
                                             "Performance (2x upscaled)"};
        static const char* const kNames[] = {"off", "native", "quality", "balanced", "performance"};
        int fsr3_mode = 0;
        for (int i = 0; i < 5; ++i)
            if (s_.fsr3 == kNames[i]) fsr3_mode = i;
        ImGui::BeginDisabled(!renderer_fsr3_available());
        if (ImGui::Combo("AMD FSR 3", &fsr3_mode, kModes, 5)) s_.fsr3 = kNames[fsr3_mode];
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled(!renderer_fsr3_available() ? "(this graphics card can't do it)"
                                                       : "(temporal anti-aliasing of the 3D, the HUD drawn after it)");
    }
    ImGui::Checkbox("The game's motion blur", &s_.motion_blur);
    ImGui::SameLine();
    ImGui::TextDisabled("(the streaks while the nitrous burns, and the trails of the cars' lights at night)");
    ImGui::BeginDisabled(fsr3_ratio(s_) > 0.0f);
    ImGui::Checkbox("SMAA anti-aliasing", &s_.smaa);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled(fsr3_ratio(s_) > 0.0f ? "(not with FSR 3)" : "(smooths jagged edges)");
    ImGui::BeginDisabled(!display_.fsr_available());
    ImGui::Checkbox("AMD FSR 1 upscaling", &s_.fsr);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled(!display_.fsr_available()                    ? "(this graphics device has no compute shaders)"
                        : s_.scaling == host::Scaling::integer ? "(not at whole multiples)"
                                                               : "(where the picture is shown larger than it's drawn)");
    if (s_.fsr || fsr3_ratio(s_) > 0.0f) {
        int sharp = int(s_.sharpness);
        if (ImGui::SliderInt("FSR sharpness", &sharp, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.sharpness = unsigned(sharp);
    }
    int look = int(s_.look);
    ImGui::RadioButton("Plain", &look, int(host::Look::plain));
    ImGui::SameLine();
    ImGui::RadioButton("CRT television", &look, int(host::Look::crt));
    s_.look = host::Look(look);
    if (s_.look == host::Look::crt) {
        int scan = int(s_.scanlines), mask = int(s_.mask);
        if (ImGui::SliderInt("Scanlines", &scan, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.scanlines = unsigned(scan);
        if (ImGui::SliderInt("Phosphor stripes", &mask, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.mask = unsigned(mask);
        ImGui::TextDisabled("The dark lines and the coloured stripes of an old television, drawn over the picture.");
    } else {
        ImGui::Checkbox("Smooth", &s_.smooth);
    }
    {
        // (In sight, not inside Colours below: who needs it didn't find it.)
        static const char* const kAids[] = {"Off", "Red looks weak", "Green looks weak", "Blue looks weak"};
        int aid = int(s_.colour_aid);
        if (ImGui::Combo("Aid for colour blindness", &aid, kAids, 4)) s_.colour_aid = host::ColourAid(aid);
    }
    if (ImGui::TreeNode("Colours")) {
        const auto percent = [](const char* label, unsigned& value, unsigned least, unsigned most) {
            int v = int(value);
            if (ImGui::SliderInt(label, &v, int(least), int(most), "%d%%", ImGuiSliderFlags_AlwaysClamp)) value = unsigned(v);
        };
        percent("Brightness", s_.brightness, Settings::kBrightnessLeast, Settings::kBrightnessMost);
        percent("Contrast", s_.contrast, Settings::kBrightnessLeast, Settings::kBrightnessMost);
        percent("Gamma (higher: lighter shadows)", s_.gamma, Settings::kGammaLeast, Settings::kGammaMost);
        percent("Saturation", s_.saturation, 0, Settings::kSaturationMost);
        if (ImGui::Button("The game's own colours")) s_.brightness = s_.contrast = s_.gamma = s_.saturation = 100;
        ImGui::TreePop();
    }
    [[maybe_unused]] const bool was_vsync = s_.vsync;  // (a phone or tablet has no full-screen modes)
    ImGui::Checkbox("Vsync (off: the lowest latency, may tear)", &s_.vsync);
    ImGui::BeginDisabled(!s_.vsync);
    ImGui::Checkbox("Low latency (with vsync: at most one frame waiting)", &s_.low_latency);
    ImGui::EndDisabled();
#if defined(QILIN_MENU_HANDHELD)
    ImGui::Checkbox("Frame times", &s_.performance_overlay);
#else
    ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay);
#endif
    {
        // (Taken when the slider is let go: the menu growing under the mouse moved the slider away from it.)
        static int size = 0;
        static bool sliding = false, chosen = false;
        if (!sliding) size = int(zoom(s_.menu_scale));  // (larger by itself on a 4K television)
        if (ImGui::SliderInt("Menu size", &size, int(kMenuScaleMin), int(kMenuScaleMax), "%d%%", ImGuiSliderFlags_AlwaysClamp)) chosen = true;
        sliding = ImGui::IsItemActive();
        if (!sliding && std::exchange(chosen, false)) s_.menu_scale = kept_menu_size(unsigned(size), zoom(default_settings().menu_scale));
    }
    if (ImGui::Button("Look at the picture")) peek_ = true;
    ImGui::SameLine();
    ImGui::TextDisabled(finger_menu_ ? "(touch the screen to come back)" : "(any key or button comes back)");
    ImGui::TextDisabled("Anisotropic filtering, texture packs, FSR 3, the motion blur and the enhancements below are seen once the game goes on.");

#if !defined(QILIN_MENU_HANDHELD)  // a phone or tablet: the display's own refresh, no modes to choose
    ImGui::SeparatorText("Refresh rate");
    const bool was_match = s_.match_refresh, was_vrr = s_.variable_refresh;
    // (It does something only with vsync on and variable refresh off: display.cpp's even_mode. Greyed out otherwise.)
    ImGui::BeginDisabled(!s_.vsync || s_.variable_refresh);
    ImGui::Checkbox("Fullscreen at a multiple of 60 Hz (120 Hz on a 144 Hz monitor)", &s_.match_refresh);
    ImGui::EndDisabled();
    if (!s_.vsync || s_.variable_refresh) {
        ImGui::SameLine();
        ImGui::TextDisabled("(only with vsync, and without variable refresh)");
    }
    if (const double hz = display_.refresh_hz(); hz > 0 && hz < 59)
        ImGui::TextWrapped("This display shows %.0f pictures a second, fewer than the game's 60: the motion can't be quite even on it.", hz);
    ImGui::Checkbox("Variable refresh (G-Sync, FreeSync: on in the driver too)", &s_.variable_refresh);
    // (Vsync too: the full screen's mode is chosen by it, and turning it on or off kept the mode of the other.)
    if ((was_match != s_.match_refresh || was_vrr != s_.variable_refresh || was_vsync != s_.vsync) && display_.fullscreen()) {
        display_.set_picture(picture_of(s_));
        display_.set_fullscreen(true);  // the mode for the new choice
    }
    if (!display_.mode_note().empty()) ImGui::TextWrapped("%s", display_.mode_note().c_str());
#endif

    ImGui::SeparatorText("Enhancements");
    {
        static const char* const kScales[] = {"1x (the game's own, 1920 by 1080)", "2x (3840 by 2160)", "3x (5760 by 3240)", "4x (7680 by 4320)"};
        int at = int(std::clamp(s_.render_resolution, 1u, 4u)) - 1;
        // (Each step the graphics card doesn't hold says so before it is chosen: renderer_scale_for.)
        std::array<std::string, 4> steps;
        std::array<const char*, 4> shown_steps{};
        for (unsigned i = 0; i < 4; ++i) {
            steps[i] = qilin::text::say(kScales[i]);
            if (!draw_as_usual_ && renderer_scale_for(i + 1) != i + 1) steps[i] += " " + qilin::text::say("(too much for this graphics card)");
            shown_steps[i] = steps[i].c_str();
        }
        if (ImGui::Combo("Render resolution", &at, shown_steps.data(), 4)) s_.render_resolution = unsigned(at + 1), renderer_try_scale_again();
        ImGui::TextDisabled("Sharper edges and detail; each step asks a lot more of the graphics card.");
        // (Said for as long as it is so: the notice at the start is gone before a player looks for it here, #53.)
        if (!draw_as_usual_ && renderer_scale_for(s_.render_resolution) != s_.render_resolution)
            ImGui::TextWrapped("This graphics device cannot use the requested render resolution. Using %ux.", renderer_scale_for(s_.render_resolution));
        if (draw_as_usual_) {
            ImGui::TextWrapped("The graphics driver stopped again and again. For now the game draws at 1x and 16:9, without pictures in between, FSR 3 or sharper textures, whatever is set here.");
            if (ImGui::Button("Draw as usual from the next start")) std::exchange(draw_as_usual_, nullptr)();
        }
        // The picture's shape (settings.hpp): the game's cameras widened to it, not stretched. Narrower screens than
        // 16:9 (4:3, 16:10) show the game's own 16:9 letterboxed: it has no narrower picture to give.
        static const char* const kAspectNames[] = {"auto", "16:9", "21:9", "32:9"};
        static const char* const kAspects[] = {"Auto (the screen's shape)", "16:9 (the game's)", "21:9 ultrawide", "32:9 super ultrawide"};
        int aspect = 1;
        for (int i = 0; i < 4; ++i)
            if (s_.aspect_ratio == kAspectNames[i]) aspect = i;
        if (ImGui::Combo("Aspect ratio", &aspect, kAspects, 4)) s_.aspect_ratio = kAspectNames[aspect];
        ImGui::TextDisabled("Wider: the race seen wider, not stretched; 4:3 and 16:10 screens show 16:9.");
        if (!width_refused_.empty()) ImGui::TextWrapped("%s", width_refused_.c_str());
        static const char* const kDistances[] = {"1x (original)", "2x", "4x", "8x", "16x"};
        int distance = std::countr_zero(s_.draw_distance);
        if (ImGui::Combo("Draw distance", &distance, kDistances, 5)) {
            s_.draw_distance = 1u << distance;
            set_draw_distance_patch(s_.draw_distance);
        }
        if (draw_distance_live())
            ImGui::TextDisabled("Camera updates when play resumes. Scene depth updates when a race loads.");
        else
            ImGui::TextDisabled("From the next start.");
        static const char* const kHudNames[] = {"edges", "middle", "stretched"};
        static const char* const kHuds[] = {"At the screen's edges", "In the middle 16:9 (as on a 16:9 TV)", "Stretched (as the game draws it)"};
        int hud = 0;
        for (int i = 0; i < 3; ++i)
            if (s_.hud == kHudNames[i]) hud = i;
        if (ImGui::Combo("HUD (wider than 16:9)", &hud, kHuds, 3)) s_.hud = kHudNames[hud];
        static const char* const kPlacement[] = {"Original", "Custom"};
        int placement = s_.hud_placement == "custom" ? 1 : 0;
        if (ImGui::Combo("HUD placement", &placement, kPlacement, 2)) s_.hud_placement = placement ? "custom" : "original";
        if (s_.hud_placement == "custom") {
            int x = int(s_.hud_inset_x), y = int(s_.hud_inset_y);
            if (ImGui::SliderInt("Horizontal inset", &x, 0, 25, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.hud_inset_x = unsigned(x);
            if (ImGui::SliderInt("Vertical inset", &y, 0, 25, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.hud_inset_y = unsigned(y);
        }
        if (ImGui::Button("The HUD back to its place")) s_.hud_placement = "original", s_.hud_inset_x = s_.hud_inset_y = 0;
        ImGui::TextDisabled("The race's HUD: each part at its side moves as one; menus and messages in the middle stay there.");
    }

    ImGui::SeparatorText("Graphics device");
    const std::string chosen = s_.gpu.empty() ? "The best one" : s_.gpu;
    if (ImGui::BeginCombo("Device", chosen.c_str())) {
        if (ImGui::Selectable("The best one", s_.gpu.empty())) s_.gpu.clear();
        for (const std::string& name : display_.gpu().usable)
            if (::ImGui::Selectable(name.c_str(), name == s_.gpu)) s_.gpu = name;
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("In use: %s. A change takes effect the next time the game starts.", display_.device_name().c_str());
    if (const std::string& why = display_.gpu().not_preferred; !why.empty()) ImGui::TextWrapped("%s", why.c_str());

    ImGui::Separator();
    // Asked first, as the controls' own.
    if (ImGui::Button("Back to the default picture settings")) ImGui::OpenPopup("Back to the default picture settings?");
    if (begin_question(static_cast<SDL_Window*>(display_.sdl_window()), "Back to the default picture settings?")) {
        ImGui::TextUnformatted(kPictureDefaults);
        (void)answered_no("Keep mine");
        if (ImGui::Button("Back to the defaults##picture")) {
            default_picture(s_);
            renderer_set_anisotropy(s_.anisotropy);
            set_draw_distance_patch(s_.draw_distance);
            display_.set_picture(picture_of(s_));
#if !defined(QILIN_IOS)
            if (display_.fullscreen()) display_.set_fullscreen(true);  // the mode for the refresh settings as they are now
#endif
            ImGui::CloseCurrentPopup();
        }
        ImGui::end_question();
    }
}

// The console's time zone, as the world writes it: it was asked in minutes, which nobody has in mind.
void Menu::time_zone_row() {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Time zone");
    ImGui::SameLine();
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    bool own = s_.time_zone == kComputerTimeZone;
    const ComputerTimeZone here = computer_time_zone();
    const int shown = own ? here.standard + here.summer : s_.time_zone;
    if (ImGui::Button("-##zone")) s_.time_zone = std::max(shown - 15, -720);
    ImGui::SameLine();
    if (ImGui::Button("+##zone")) s_.time_zone = std::min(shown + 15, 840);
    ImGui::PopItemFlag();
    ImGui::SameLine();
    ::ImGui::TextUnformatted(time_zone_words(shown).c_str());
    ImGui::SameLine();
    if (ImGui::Checkbox("As the computer", &own)) s_.time_zone = own ? kComputerTimeZone : shown;
    ImGui::TextDisabled("UTC-5:00: New York, UTC+0:00: London, UTC+9:00: Tokyo.");
}

void Menu::game_page() {
    ImGui::SeparatorText("Sound");
    int volume = int(s_.volume);
    if (ImGui::SliderInt("Volume", &volume, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.volume = unsigned(volume);
    ImGui::Checkbox("Mute (the volume stays as it is)", &s_.muted);
    if (ImGui::Button("Play a sound")) play_test_sound();
    ImGui::SameLine();
    ImGui::TextDisabled("(left, right and both, as the settings here are)");
#if !defined(QILIN_MENU_HANDHELD)
    ImGui::Checkbox("Mute when another window has the keyboard", &s_.mute_unfocused);
#endif
    ImGui::Checkbox("Mono", &s_.mono);
    ImGui::SameLine();
    ImGui::TextDisabled("(each ear hears both sides)");
    ImGui::Checkbox("Night mode", &s_.night_mode);
    ImGui::SameLine();
    ImGui::TextDisabled("(loud moments quieter, quiet ones louder)");
    ImGui::SliderInt("Balance (left, right)", &s_.balance, -100, 100, "%d", ImGuiSliderFlags_AlwaysClamp);
    {
        // (Asked as the page is first seen after the menu opened, and as the list opens: a headset may have come or gone. Each
        // frame is too slow.)
        std::vector<std::string>& devices = sound_devices_;
        if (!std::exchange(sound_devices_read_, true)) devices = qilin::host::AudioOut::playback_devices();
        const std::string shown = s_.sound_device.empty() ? "The system's default" : named_device(s_.sound_device, devices);
        if (ImGui::BeginCombo("Sound device", shown.c_str())) {
            if (ImGui::IsWindowAppearing()) devices = qilin::host::AudioOut::playback_devices();
            if (ImGui::Selectable("The system's default", s_.sound_device.empty())) s_.sound_device.clear();
            for (const std::string& name : devices)
                if (::ImGui::Selectable(name.c_str(), name == s_.sound_device)) s_.sound_device = name;
            ImGui::EndCombo();
        }
        int extra = int(s_.sound_extra_ms);
        if (ImGui::SliderInt("Extra sound latency", &extra, 0, int(kSoundExtraMost), "%d ms", ImGuiSliderFlags_AlwaysClamp)) s_.sound_extra_ms = unsigned(extra);
#if defined(QILIN_MENU_HANDHELD)
        ImGui::TextDisabled("If the sound crackles: more is kept ready, and heard that much later.");
#else
        ImGui::TextDisabled("For a computer whose sound crackles: more is kept ready, and heard that much later.");
#endif
    }

    qilin::text::language_list(s_.menu_language);

    ImGui::SeparatorText("The console's own settings (read the next time the game starts)");
    static constexpr size_t kLanguageCount = std::size(kLanguages);
    static constexpr auto kLanguageNames = [] {
        std::array<const char*, kLanguageCount> out{};
        for (size_t i = 0; i < kLanguageCount; ++i) out[i] = kLanguages[i].name;
        return out;
    }();
    static constexpr auto kLanguageLabels = [] {
        std::array<const char*, kLanguageCount> out{};
        for (size_t i = 0; i < kLanguageCount; ++i) out[i] = kLanguages[i].label;
        return out;
    }();
    static constexpr const char* kEnter[] = {"cross", "circle"};
    static constexpr const char* kEnterLabels[] = {"Cross (American and European consoles)", "Circle (Japanese consoles)"};
    combo("The game's language", s_.language, kLanguageNames.data(), kLanguageLabels.data(), static_cast<int>(kLanguageCount));
    combo("Confirm with", s_.enter_button, kEnter, kEnterLabels, 2);
    name_field("Console's nickname", s_.nickname, 127);
    name_field("User's name", s_.user_name, 63);
    time_zone_row();

    save_recovery();

    if (!banner_.said().empty()) {
        // (A notice is gone after some seconds, often before the game has its first picture.)
        ImGui::SeparatorText("Notices");
        if (ImGui::TreeNode("What was said since the start")) {
            for (const std::string& each : banner_.said()) ImGui::TextWrapped("%s", each.c_str());
            ImGui::TreePop();
        }
    }

    ImGui::SeparatorText("About");
#if defined(QILIN_MENU_HANDHELD)
    ImGui::TextWrapped("Ridge Racer 7 QilinRecomp %s: a static recompilation, the game's own code compiled for this device.",
                       RIDGERACER7_VERSION);
#else
    ImGui::TextWrapped("Ridge Racer 7 QilinRecomp %s: a static recompilation, the game's own code compiled for this computer.",
                       RIDGERACER7_VERSION);
#endif
    ImGui::TextWrapped("Graphics: Vulkan. Window, sound and input: SDL3 (zlib). Menu: Dear ImGui (MIT). SMAA (MIT, Jimenez et al.). "
                       "AMD FidelityFX FSR 1 and FSR 3 (MIT). Films and music: FFmpeg's libavcodec (LGPL-2.1-or-later). The "
                       "console's fonts drawn with FreeType (the FreeType Licence). Their licences are in the download's LICENSES folder.");
    ImGui::TextWrapped("Settings file: %s", qilin::shown_path(settings_file(folder_)).c_str());
    ImGui::TextWrapped("Saves: %s", qilin::shown_path(folder_ / "dev_hdd0").c_str());
#if !defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Open the data folder")) {
        // (Saves, screenshots, captures and texture packs are all in it.)
        std::string url = "file://";
        std::string generic = qilin::shown_path(folder_);
#if defined(_WIN32)
        std::ranges::replace(generic, '\\', '/');
#endif
        if (generic.empty() || generic.front() != '/') url += '/';
        if (generic.starts_with("//")) generic.erase(0, 2);  // (a network folder: file://server/share)
        for (const char each : generic) {
            const auto c = static_cast<unsigned char>(each);
            if ((c < 0x80 && SDL_isalnum(c)) || c == '/' || c == ':' || c == '-' || c == '_' || c == '.' || c == '~') {
                url += static_cast<char>(c);
            } else {
                char hex[4];
                std::snprintf(hex, sizeof hex, "%%%02X", c);
                url += hex;
            }
        }
        if (SDL_OpenURL(url.c_str())) data_note_.clear();
        else data_note_ = "The system couldn't open the folder.";
    }
    ImGui::SameLine();
#endif
#if defined(QILIN_MENU_HANDHELD)
    if (ImGui::Button("Save a screenshot")) screenshot();
#else
    if (ImGui::Button("Save a screenshot (F12)")) screenshot();
#endif
    ImGui::SameLine();
    if (ImGui::Button("Copy details for a report")) copy_details();
    if (!data_note_.empty()) ImGui::TextWrapped("%s", data_note_.c_str());
}

}  // namespace rr7
