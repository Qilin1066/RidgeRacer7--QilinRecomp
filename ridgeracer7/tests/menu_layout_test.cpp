// The settings menu's pages drawn (nowhere: no window, no graphics card) in its five languages at a
// phone's, a tablet's and a computer's size: no row wider than the window, no window past the screen's
// edge or under a phone's cutout. A failure names the size, the language and the page. Built twice:
// ridgeracer7_menu_layout_phone_test has QILIN_MENU_HANDHELD, a phone's or tablet's pages.
#include <cmath>

#include "../src/menu.cpp"

#include <cstring>
#include <fstream>
#include <functional>
#include <memory>

#include <imgui_internal.h>

// The host's display, as far as the menu asks it.
namespace qilin::host {
struct Display::Impl {
    Gpu gpu;
    FrameTimes times;
    std::string note = "fullscreen at 3840x2160 120.00 Hz: the desktop's 144.00 Hz isn't a multiple of 60 Hz (frames would be uneven)";
    std::string name = "NVIDIA GeForce RTX 4070 SUPER";
    std::vector<std::string> refused{"Nintendo Switch Pro Controller"};
    bool fullscreen = true;
};
Display::Display(const Options&) : impl_(std::make_unique<Impl>()) {
    impl_->gpu.usable = {impl_->name, "AMD Radeon RX 9070 XT"};
    impl_->gpu.not_preferred = "Intel HD Graphics 4000 is here but can't be used: no Vulkan 1.3.";
}
Display::~Display() = default;
void Display::set_overlay(std::function<void(VkCommandBuffer)>) {}
void Display::set_overlay_use(Overlay, bool) {}
void Display::set_idle_wait(std::function<void(std::chrono::nanoseconds)>) {}
void Display::set_event_hook(std::function<bool(const void*)>) {}
void Display::set_pad_filter(std::function<uint32_t(uint32_t, uint32_t)>) {}
SDL_Window* window_there = nullptr;
void* Display::sdl_window() const { return window_there; }
Gpu& Display::gpu() { return impl_->gpu; }
VkFormat Display::swap_format() const { return VK_FORMAT_UNDEFINED; }
uint32_t Display::swap_image_count() const { return 3; }
const FrameTimes& Display::frame_times() const { return impl_->times; }
const std::string& Display::mode_note() const { return impl_->note; }
const std::string& Display::device_name() const { return impl_->name; }
uint32_t Display::buttons_for_menu() const { return 0; }
const std::vector<std::string>& Display::refused_pads() { return impl_->refused; }
bool Display::has_wheel() const { return true; }
void Display::set_second_player(SecondPlayer) {}
bool Display::second_player_there() const { return true; }
int Display::player_of(uint32_t) const { return 2; }
void Display::reset_player_order() {}
std::string Display::test_wheel_force(uint32_t, bool) { return {}; }
void Display::stop_wheel_force_test() {}
uint32_t Display::last_pad() const { return 0; }
bool Display::pads_used_within(uint64_t) const { return false; }
std::vector<SDL_Gamepad*> Display::menu_pads() const { return {}; }
std::vector<std::string> Display::unusable_pads() const { return {"Wireless Controller is connected, but its buttons aren't known here: a gamecontrollerdb.txt with a line for it, in the game's data folder, makes it work."}; }
std::vector<PadShown> Display::pads_shown() const { return {shown_wheel(0, 1, 1, 0)}; }
WheelNote note_there = WheelNote::compatibility;
bool pedal_moved_there = false;
std::vector<AxesShown> Display::axes_shown() const {
    using Is = AxesShown::Is;
    return {{"Logitech G27 Racing Wheel USB", true, pedal_moved_there, note_there, {{0.5f, Is::wheel}, {1, Is::unused}, {1, Is::gas}, {0, Is::brake}, {0.5f, Is::both}}}};
}
bool Display::has_joystick() const { return true; }
PedalStep pedals_at = PedalStep::off;
void Display::learn_pedals(bool on) { pedals_at = on ? PedalStep::let_go : PedalStep::off; }
PedalStep Display::pedal_step() const { return pedals_at; }
std::string Display::learnt_pedals() const { return "the pedals"; }
bool in_front = true;
bool Display::focused() const { return in_front; }
bool Display::cursor_hidden() const { return false; }
bool Display::fsr_available() const { return true; }
double Display::refresh_hz() const { return 144.0; }
std::vector<std::string> Display::monitors() const { return {"DELL U2723QE", "LG TV"}; }
std::string moved_to;
void Display::move_to(const std::string& to) { moved_to = to; }
bool Display::fullscreen() const { return impl_->fullscreen; }
void Display::set_fullscreen(bool on) { impl_->fullscreen = on; }
void Display::set_picture(const Picture&) {}
VkPipelineCache Display::pipeline_cache() const { return VK_NULL_HANDLE; }
}  // namespace qilin::host

namespace rr7 {

// The game and its renderer behind the menu.
void request_pause(bool, PauseFor) {}
bool held_at(HoldPoint) { return true; }
void wait_for_flip(std::chrono::nanoseconds) {}
#if defined(_WIN32) || defined(__APPLE__)  // (phone.hpp has it inline elsewhere)
namespace phone {
bool sparing(bool) { return false; }
}  // namespace phone
#endif
int sounds_played = 0;
void play_test_sound() { ++sounds_played; }
void renderer_set_anisotropy(uint32_t) {}
void renderer_reload_texture_packs() {}
void renderer_set_interpolation(bool) {}
uint32_t renderer_render_scale() { return 1; }
uint32_t renderer_scale_for(uint32_t) { return 1; }
std::string system_name() { return "Windows 10.0.26100"; }
std::string processor_name() { return "Some Processor"; }
std::string processor_kinds() { return ""; }
bool two_players_now() { return false; }
int scale_tries = 0;
void renderer_try_scale_again() { ++scale_tries; }
GameInfo console;  // (no fonts of a console's, but where the test is told of some)
const GameInfo& game() { return console; }
float renderer_widescreen() { return 1.0f; }
bool renderer_fsr3_available() { return true; }
void set_draw_distance_patch(unsigned) {}
bool draw_distance_live() { return true; }
int game_controller_config() { return 0; }
bool game_mode_known() { return false; }
void say_two_play(bool) {}
bool said_two_play() { return false; }
DeleteScreen deletion;  // what the game's Delete Data asks (none with no id), and the answers it got
std::vector<std::string> deletion_answers;
bool delete_screen(DeleteScreen& shown) {
    if (!deletion.id) return false;
    shown = deletion;
    return true;
}
PickScreen pick;  // the game's list to pick from, and its question: shown while their id isn't 0
SystemDialog question;
std::vector<std::string> pick_answers;
std::vector<int32_t> dialog_answers;
// (As savedata.cpp: with nobody to draw it the save at the cursor is taken.)
void pick_screen_drawn(bool can) {
    if (!can && pick.id) pick_answers.push_back(pick.saves[pick.cursor].name), pick.id = 0;
}
bool pick_screen(PickScreen& shown) {
    if (pick.id && shown.id != pick.id) shown = pick;
    return pick.id != 0;
}
void answer_pick_screen(uint64_t, const std::string& name) { pick_answers.push_back(name), pick.id = 0; }
bool dialogs_drawn = false;
void system_dialog_drawn(bool can) { dialogs_drawn = can; }
bool system_dialog(SystemDialog& shown) {
    if (!question.id || !dialogs_drawn) return false;
    shown = question;
    return true;
}
void answer_dialog(uint64_t, int32_t button) { dialog_answers.push_back(button), question.id = 0; }
void answer_delete_screen(uint64_t id, const std::string& save) {
    if (id == deletion.id) deletion_answers.push_back(save);
}
uint64_t renderer_gpu_wait_ns() { return 0; }

struct Screen {
    const char* name;
    float w, h;  // what the system leaves free (a phone's cutout taken off)
    float dpi;
};

struct MenuLayoutTest {
    int failures = 0, drawn = 0;

    void run(const Screen& screen, unsigned language) {
        Settings s = default_settings();
        s.touch = TouchMode::always;
        s.menu_language = language;
        qilin::host::Display display({});
        std::mutex queue;
        Menu menu(display, s, "C:/Users/Player/Saved Games/Ridge Racer 7", queue);
        qilin::text::choose_language(language);  // (without a window the menu doesn't)
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(screen.w, screen.h);
        ImGuiStyle& style = ::ImGui::GetStyle();
#if defined(QILIN_MENU_HANDHELD)
        menu.finger_menu_ = true;
        room_for_fingers(style);
#endif
        style.FontScaleMain = 1.25f, style.FontScaleDpi = screen.dpi;
        style.ScaleAllSizes(1.25f * screen.dpi);
        menu.open_ = menu.save_copies_read_ = true;
        menu.save_copies_ = {{"BLUS30001-SYSTEM", 1, "BLUS30001-SYSTEM, replaced 2026-12-24 18:03:22", {}}, {"BLUS30001-SYSTEM", 2, "BLUS30001-SYSTEM, replaced 2026-12-23 21:15:02", {}}};
        const std::string words = "Play Data, User, 120.5km/74.9mi (BLJS10001GAME)", here = words + ", saved 2026-12-24 18:03:22";
        menu.save_zips_ = {{{"BLJS10001GAME", words + ", in ridgeracer7-saves.zip, packed 2026-12-22 18:04:06", here, true, true, {}, {}},
                             {"BLJS10001GAME", words + ", in savedata.zip, saved 2026-12-31 09:10:12", here, false, false, {}, {}}},
                            {"old.zip can't be used: it is damaged, or wasn't copied whole."}};
        menu.zip_asked_ = 0, menu.zips_wanted_ = true;
        menu.restores_asked_ = {"BLUS30001-SYSTEM"};
        menu.note_ = "Pad LB moved here from L3 (left stick, pressed).";
        menu.restore_note_ = "Asked: quit the game and start it again. What you save until then is kept as a copy too.";
        menu.data_note_ = "Copied: paste it into your report.";

        // A few frames (a window's size settles over two), then every window's.
        const auto page = [&](const char* name, const std::function<void()>& before, void (Menu::*draw)() = &Menu::draw_menu) {
            for (int frame = 0; frame < 6; ++frame) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                if (frame == 1 && before) before();
                (menu.*draw)();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
            ++drawn;
            const auto fail = [&](const ImGuiWindow& w, const char* what, float is, float room) {
                std::printf("FAIL %s, %s, %s: %s %s (%.0f of %.0f)\n", screen.name, qilin::text::kLanguages[language - 1].name, name, w.Name, what, double(is), double(room));
                ++failures;
            };
            for (const ImGuiWindow* w : ::ImGui::GetCurrentContext()->Windows) {
                if (!w->Active || w->Hidden) continue;
                if (w->ContentSize.x > w->WorkRect.GetWidth() + 1) fail(*w, "has a row wider than it", w->ContentSize.x, w->WorkRect.GetWidth());
                if (w->Flags & ImGuiWindowFlags_ChildWindow || w->Size.x < 60) continue;
                if (w->Pos.x < -0.5f || w->Pos.x + w->Size.x > screen.w + 0.5f) fail(*w, "is past the screen's side", w->Pos.x + w->Size.x, screen.w);
                if (w->Pos.y < -0.5f || w->Pos.y + w->Size.y > screen.h + 0.5f) fail(*w, "is past the screen's top or foot", w->Pos.y + w->Size.y, screen.h);
            }
        };
        const auto tab = [](int index) {
            return [index] {
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size) ::ImGui::TabBarQueueFocus(bar, &bar->Tabs[index]);
            };
        };
        // Pressed as by a click: `label` on the menu, or on page `index`.
        const auto press = [](const char* label) {
            return [label] { ::ImGui::ActivateItemByID(::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named(label).c_str())); };
        };
        const auto press_on = [](int index, const char* label) {
            return [index, label] {
                auto& bars = ::ImGui::GetCurrentContext()->TabBars;
                for (int b = 0; b < bars.GetMapSize(); ++b)
                    if (auto* bar = bars.TryGetMapData(b); bar && index < bar->Tabs.Size)
                        ::ImGui::ActivateItemByID(ImHashStr(qilin::widgets::named(label).c_str(), 0, bar->Tabs[index].ID));
            };
        };
        const auto asked = [&](const char* what) {
            if (::ImGui::GetCurrentContext()->OpenPopupStack.Size != 1) std::printf("FAIL the question didn't open: %s\n", what), ++failures;
            ::ImGui::ClosePopupToLevel(0, false);
        };
        page("the hint", {}, &Menu::draw_hint);
        menu.banner_.pause("Paused: another app is in front. Touch the picture to go on.");
        menu.banner_.say("ridgeracer7.ini: 2 lines didn't read and went back to the default (the old file is ridgeracer7.ini.bad):\n  line 3: vsync is true or false\n  Settings changes won't be saved this run.", SDL_GetTicks(), 600000);
        page("a notice", {}, &Menu::draw_banner);
        page("Controls", {});
        page("Controls, back to the defaults", press_on(0, "Back to the defaults"));
        asked("the controls");
        page("Display", tab(1));
#if defined(QILIN_MENU_HANDHELD)
        page("Leave full screen", press_on(1, "Full screen"));
        if (display.fullscreen() || s.fullscreen) {
            std::puts("FAIL the handheld Display page could not leave full screen");
            ++failures;
        }
        page("Enter full screen", press_on(1, "Full screen"));
        if (!display.fullscreen() || !s.fullscreen) {
            std::puts("FAIL the handheld Display page could not enter full screen");
            ++failures;
        }
#endif
        page("Display, back to the defaults", press_on(1, "Back to the default picture settings"));
        asked("the picture");
        s.look = qilin::host::Look::crt, s.fsr3 = "quality", s.hud_placement = "custom", s.gpu = "AMD Radeon RX 9070 XT";
        page("Display, a television", {});
        s.render_resolution = 2;  // (only 1x to be had: renderer_scale_for)
        menu.width_refused("This graphics device cannot use widescreen at this render resolution. Using 16:9.");
        page("Display, wishes the device can't meet", {});
        s.render_resolution = 1, menu.width_refused("");
        bool usual = false;
        menu.drawn_carefully([&] { usual = true; });
        page("Display, drawn carefully", {});
        page("Display, drawn as usual again", press_on(1, "Draw as usual from the next start"));
        if (!usual || menu.draw_as_usual_) std::puts("FAIL the Display page could not leave careful drawing"), ++failures;
        page("Display, the colours", press_on(1, "Colours"));
        page("The controls moved", {}, &Menu::draw_arranging);
        page("Game", tab(2));
        page("Game, previous saves", press_on(2, "Previous saves"));
        page("Quit?", press("Quit the game"));
        asked("quit");
        const auto choose = [] {
            ImGuiWindow* const w = ::ImGui::FindWindowByName("##delete saves");
            ::ImGui::ActivateItemByID(ImHashStr(qilin::widgets::named(kOwnSave).c_str(), 0, ImHashData(&kFirst, sizeof kFirst, w->ID)));
        };
        menu.deletion_ = {1, {{"BLJS10001GAME", kOwnSave, true}, {"BLUS30001REPLAY01", "Replay Data (BLUS30001REPLAY01), saved 2026-12-22 18:04:05", false}}, ""};
        page("Delete saves", {}, &Menu::draw_deletion);
        page("Delete saves, asked", choose, &Menu::draw_deletion);
        asked("a save to delete");
        menu.deletion_ = {2, {}, "The save BLUS30001REPLAY01 couldn't be deleted (another program may have it open): it is as it was."};
        page("Delete saves, none", {}, &Menu::draw_deletion);
        menu.pick_ = {1, true, {{"A", "A new save", true}, {"BLUS30001REPLAY01", "Replay Data, a long course's name in it, 2:31.123 (BLUS30001REPLAY01), saved 2026-12-22 18:04:05", false}}, 1};
        page("Pick a save", {}, &Menu::draw_pick);
        menu.dialog_ = {1, "There isn't enough free space on the hard disk. 2048 KB more are needed to save the game's data. Go on without saving?", true};
        page("The console asks", {}, &Menu::draw_dialog);
        ::ImGui::DestroyContext();
    }

    static constexpr const char* kOwnSave = "Play Data (BLJS10001GAME), saved 2026-12-22 18:04:05";
    static constexpr int kFirst = 0;

    // The screen for deleting saves, by keys and by a controller: the first press on a save asks, the next says No; only Delete
    // deletes, and that save; every way back is an answer.
    void deleting() {
        Settings s = default_settings();
        s.touch = TouchMode::always;
        s.menu_language = 1;
        qilin::host::Display display({});
        std::mutex queue;
        Menu menu(display, s, "C:/Users/Player/Saved Games/Ridge Racer 7", queue);
        qilin::text::choose_language(1);
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        const ImGuiContext& g = *::ImGui::GetCurrentContext();
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                menu.draw_deletion();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        menu.ok_ = true;
        for (const bool pad : {false, true}) {
            const ImGuiKey yes = pad ? ImGuiKey_GamepadFaceDown : ImGuiKey_Enter, right = pad ? ImGuiKey_GamepadDpadRight : ImGuiKey_RightArrow;
            const auto expect = [&](bool ok, const char* what) {
                if (!ok) std::printf("FAIL deleting saves, by %s: %s\n", pad ? "a controller" : "keys", what), ++failures;
            };
            deletion_answers.clear();
            deletion = {deletion.id + 1, {{"BLJS10001GAME", kOwnSave, true}, {"BLUS30001REPLAY01", "REPLAY", false}}, ""};
            menu.look_for_deletion();
            expect(menu.opening_ && menu.deleting_, "the game's Delete Data opens its screen");
            menu.opening_ = false, menu.open_ = menu.focus_next_ = true;  // (as tick() does once the game's frames stop)
            ::ImGui::SetWindowFocus(nullptr);
            frames(4);
            tap(yes);
            expect(g.OpenPopupStack.Size == 1 && deletion_answers.empty(), "choosing a save asks first");
            tap(yes);
            expect(g.OpenPopupStack.Size == 0 && deletion_answers.empty(), "the question's first answer is No");
            tap(yes);
            if (pad) tap(ImGuiKey_GamepadFaceRight);
            else tap(ImGuiKey_Escape);
            expect(g.OpenPopupStack.Size == 0 && deletion_answers.empty() && !menu.close_asked_, "the question is left without an answer");
            tap(yes), tap(right), tap(yes);
            expect(deletion_answers == std::vector<std::string>{"BLJS10001GAME"}, "Delete deletes the save asked about, once");
            tap(yes), tap(yes);
            expect(deletion_answers.size() == 1, "while it is being deleted nothing else is chosen");
            deletion = {deletion.id + 1, {{"BLUS30001REPLAY01", "REPLAY", false}}, "The save BLJS10001GAME was deleted."};
            menu.look_for_deletion(), frames(4);
            if (pad) {
                tap(ImGuiKey_GamepadFaceRight);
                expect(menu.close_asked_, "B (Circle) goes back to the game");
            }
            menu.close_asked_ = false;
            menu.close();
            expect(deletion_answers.size() == 2 && deletion_answers.back().empty() && !menu.open_, "closing it is the answer to go back");
            deletion.id = 0, menu.look_for_deletion();
            deletion.id = menu.deletion_.id + 1;
            expect(!menu.opening_ && !menu.deleting_, "it stays closed until the game asks again");
        }
        // A double tap on a save, its second where Delete has just come up, deletes nothing; a tap there later does.
        {
            const auto click = [&] {
                io.AddMouseButtonEvent(0, true), frames(2);
                io.AddMouseButtonEvent(0, false), frames(2);
            };
            deletion = {deletion.id + 1, {{"BLJS10001GAME", kOwnSave, true}}, ""}, deletion_answers.clear();
            menu.look_for_deletion();
            menu.opening_ = false, menu.open_ = menu.focus_next_ = true;
            ::ImGui::SetWindowFocus(nullptr), frames(4);
            tap(ImGuiKey_Enter), tap(ImGuiKey_RightArrow);
            const ImVec2 at = ::ImGui::WindowRectRelToAbs(g.NavWindow, g.NavWindow->NavRectRel[0]).GetCenter();
            tap(ImGuiKey_Escape);
            io.AddMousePosEvent(at.x, at.y), tap(ImGuiKey_Enter), click();
            if (g.OpenPopupStack.Size != 1 || !deletion_answers.empty()) std::puts("FAIL deleting saves: a double tap deletes"), ++failures;
            frames(40), click();
            if (deletion_answers.size() != 1) std::puts("FAIL deleting saves: Delete isn't pressed by a tap"), ++failures;
            menu.close(), deletion.id = 0, menu.look_for_deletion();
            deletion.id = menu.deletion_.id + 1;
        }
        // A button held since before the screen came up isn't a press of it, and a menu that can't be drawn answers by itself.
        menu.deletion_ = deletion, menu.close_asked_ = false, menu.deletion_back_ = false;
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true), frames(3);
        if (menu.close_asked_) std::puts("FAIL deleting saves: a button still held goes back"), ++failures;
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, false), frames(1);
        deletion_answers.clear(), ++deletion.id, menu.ok_ = false;
        menu.look_for_deletion();
        if (deletion_answers != std::vector<std::string>{""}) std::puts("FAIL deleting saves: without a menu the game waits for good"), ++failures;
        deletion = {};
        ::ImGui::DestroyContext();
        ++drawn;
    }

    // The way back: what is on top closes first, by Escape, Start and B, and B on a page goes back to the game; the shoulders
    // turn the pages; a notice lies over the open menu; a display nobody said they see is left again; and what the rows say.
    void ways_back() {
        Settings s = default_settings();
        s.menu_language = 1;
        qilin::host::Display display({});
        std::mutex queue;
        Menu menu(display, s, "C:/Users/Player/Saved Games/Ridge Racer 7", queue);
        qilin::text::choose_language(1);
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        ::ImGui::GetStyle().FontScaleMain = 1.25f;
        menu.open_ = menu.save_copies_read_ = menu.focus_next_ = true;
        const ImGuiContext& g = *::ImGui::GetCurrentContext();
        bool notice = false;
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                menu.draw_menu();
                if (notice) menu.draw_banner();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        const auto item = [&](const char* label) {  // on the page shown
            ImGuiID id = 0;
            auto& bars = ::ImGui::GetCurrentContext()->TabBars;
            for (int b = 0; b < bars.GetMapSize(); ++b)
                if (auto* bar = bars.TryGetMapData(b); bar && menu.page_ < bar->Tabs.Size) id = ImHashStr(qilin::widgets::named(label).c_str(), 0, bar->Tabs[menu.page_].ID);
            return id;
        };
        const auto use = [&](const char* label) { ::ImGui::ActivateItemByID(item(label)), frames(3); };
        const auto expect = [&](bool ok, const char* what) {
            if (!ok) std::printf("FAIL the way back: %s\n", what), ++failures;
        };
        frames(4);
        tap(ImGuiKey_GamepadR1);
        expect(menu.page_ == 1, "RB shows the next page");
        tap(ImGuiKey_GamepadL1), tap(ImGuiKey_GamepadL1);
        expect(menu.page_ == 2, "LB the one before, and round");
        tap(ImGuiKey_GamepadR1);
        expect(menu.page_ == 0 && !menu.close_asked_, "and on to the first");
        const struct { int page; const char* button; } kQuestions[] = {{0, "Back to the defaults"}, {1, "Back to the default picture settings"}};
        for (const auto& [page, button] : kQuestions) {
            while (menu.page_ != page) tap(ImGuiKey_GamepadR1);
            for (const ImGuiKey key : {ImGuiKey_GamepadFaceRight, ImGuiKey_Escape}) {
                use(button);
                expect(g.OpenPopupStack.Size == 1, "the question opens");
                tap(ImGuiKey_GamepadR1);
                expect(menu.page_ == page, "no page is turned behind a question");
                tap(key);
                expect(g.OpenPopupStack.Size == 0 && !menu.close_asked_, "B and Escape leave a question, and only that");
            }
            use(button);
            expect(menu.close_what_is_on_top(), "Start and Android's Back close a question");
            frames(3);
            expect(g.OpenPopupStack.Size == 0 && menu.open_ && !menu.close_what_is_on_top(), "and then the menu");
        }
#if !defined(QILIN_MENU_HANDHELD)
        use("Display");
        expect(g.OpenPopupStack.Size == 1, "the displays' list opens");
        tap(ImGuiKey_GamepadFaceRight);
        expect(g.OpenPopupStack.Size == 0 && !menu.close_asked_, "B closes a list, not the menu");
#endif
        // A notice is in front of the menu, also after a click on it.
        notice = true, menu.banner_.say("A save couldn't be written.", SDL_GetTicks(), 600000), frames(2);
        ::ImGui::SetWindowFocus("Settings"), frames(2);
        expect(g.Windows.back() == ::ImGui::FindWindowByName("##banner"), "a notice is in front of the open menu");
        use("Back to the default picture settings");
        expect(g.Windows.back() != ::ImGui::FindWindowByName("##banner"), "but not of a question");
        tap(ImGuiKey_Escape), notice = false, menu.banner_height_ = 0;
        // A display nobody said they see.
        s.monitor = "TV", menu.display_before_ = "", menu.window_was_on_ = "Desk", menu.display_until_ = SDL_GetTicks() + 60000;
        tap(ImGuiKey_GamepadFaceRight);
        expect(!menu.close_asked_, "B doesn't leave while a display waits for its answer");
        menu.display_back();
        expect(s.monitor.empty() && qilin::host::moved_to == "Desk" && !menu.display_until_, "the window is back where it was, and the setting as it was");
        qilin::host::moved_to.clear(), menu.display_back();
        expect(qilin::host::moved_to.empty(), "once");
        // The display the window is on already: the setting alone. (SDL's dummy has one display, the first.)
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        expect(SDL_InitSubSystem(SDL_INIT_VIDEO), "SDL's dummy display");
        qilin::host::window_there = SDL_CreateWindow("", 64, 64, SDL_WINDOW_HIDDEN);
        expect(!menu.choose_display("DELL U2723QE") && !menu.choose_display("") && s.monitor.empty() && qilin::host::moved_to.empty(), "the display it is on: no move, and nothing asked");
        expect(menu.choose_display("LG TV") && qilin::host::moved_to == "LG TV" && menu.window_was_on_ == "DELL U2723QE", "another: it goes there");
        SDL_DestroyWindow(std::exchange(qilin::host::window_there, nullptr));
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        s.monitor.clear(), qilin::host::moved_to.clear();
        // "Best" looks at the resolution anew, which the card may have refused for a while.
        scale_tries = 0, use("Best");
        expect(scale_tries == 1 && s.render_resolution == 2, "Best asks for its resolution again");
        // What the Game page's rows do.
        while (menu.page_ != 2) tap(ImGuiKey_GamepadR1);
        s.time_zone = 0, use("-##zone");
        expect(s.time_zone == -15, "the time zone's - is a quarter of an hour");
        use("As the computer");
        expect(s.time_zone == kComputerTimeZone, "the computer's own time zone can be chosen");
        use("As the computer");
        const ComputerTimeZone here = computer_time_zone();
        expect(s.time_zone == here.standard + here.summer, "and another begins where that is");
        use("Play a sound");
        expect(sounds_played == 1, "a sound to hear the settings by");
        expect(menu.sound_devices_read_, "the page asks for the sound devices");
        const auto words = [&](const char* what) {  // whether the next frame says it
            bool said = false;
            io.DeltaTime = 1.0f / 60, ::ImGui::NewFrame(), ::ImGui::LogToBuffer(99), menu.draw_menu();
            said = std::string_view(g.LogBuffer.c_str()).contains(what);
            ::ImGui::LogFinish(), ::ImGui::Render();
            return said;
        };
        s.nickname = "MyPS3", use("Console's nickname");
        io.AddInputCharacter(0xE9), frames(2);
        expect(words("the console's names have no other letters"), "a letter the names can't have is said");
        io.AddKeyEvent(ImGuiMod_Ctrl, true), tap(ImGuiKey_A), io.AddKeyEvent(ImGuiMod_Ctrl, false), frames(2);
        io.AddInputCharacter('a'), frames(2), tap(ImGuiKey_Backspace);
        expect(s.nickname == "MyPS3", "a name typed and taken away again is the one before");
        tap(ImGuiKey_Enter), tap(ImGuiKey_Escape);
        menu.close_asked_ = false;
        menu.started_ = s, s.language = s.language == "german" ? "french" : "german", s.nickname = "Other";
        expect(menu.waiting() == "The game's language, Console's nickname", "what waits for the next start is named");
        // A binding that moved says so in the row it was asked from, and which control is left with none.
        while (menu.page_ != 0) tap(ImGuiKey_GamepadR1);
        s.inputs(1).clear(), s.inputs(1).push_back({Binding::kKey, 0, "P"}), menu.capture_ = menu.note_row_ = 0;
        menu.bind({Binding::kKey, 0, "P"});
        expect(s.inputs(1).empty() && menu.note_.find("has nothing to press it now.") != std::string::npos, "a control left without any is named");
        menu.capture_ = -1, menu.wait_release_ = false, frames(2);
        menu.close_asked_ = false, qilin::host::in_front = false, tap(ImGuiKey_GamepadFaceRight), tap(ImGuiKey_GamepadR1);
        expect(!menu.close_asked_ && menu.page_ == 0, "not pressed for another window");
        qilin::host::in_front = true, frames(2), tap(ImGuiKey_GamepadFaceRight);
        expect(menu.close_asked_, "B on a page goes back to the game");
        // Closed and opened again, the page's buttons are its own only once it has been seen without them held.
        menu.page_free_ = menu.page_back_ = true, menu.close();
        expect(!menu.page_free_ && !menu.page_back_, "a closed menu keeps no button of its page");
        menu.close_asked_ = false, menu.page_free_ = menu.page_back_ = true, menu.opened();
        expect(!menu.page_free_ && !menu.page_back_ && !menu.sound_devices_read_, "an opened one has none yet, and asks for the sound devices anew");
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true), frames(3);
        expect(!menu.close_asked_, "B held as it opens doesn't close it");
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, false), frames(2);
        // What lies over the picture beside what.
        s.performance_overlay = true, menu.hint_ = true, menu.hint_until_ = 0;
        expect(!menu.over_picture(false).times && !menu.over_picture(false).hint, "F3's box and the hint aren't over the open menu");
        menu.close(), menu.hint_ = true, menu.hint_until_ = 0;
        expect(!menu.over_picture(true).hint && menu.hint_until_ > SDL_GetTicks() && menu.over_picture(true).times, "the hint waits for a notice, and has its whole time after it");
        expect(menu.over_picture(false).hint, "then it is there");
        menu.frames_shown_ = 0, menu.hint_until_ = 0, (void)menu.over_picture(false);
        expect(menu.hint_until_ > SDL_GetTicks(), "it has its time from the game's first picture on");
        menu.frames_shown_ = 1, menu.hint_until_ = 0, (void)menu.over_picture(false);
        expect(menu.hint_until_ == 0, "and no longer");
        menu.hint_ = false, s.performance_overlay = false;
        // F3's own rate: 40 flips in the last second.
        SDL_Delay(2), menu.rate_from_ms_ = 1, menu.rate_from_flips_ = 100;
        while (SDL_GetTicks() < 1001) SDL_Delay(10);
        menu.rate_from_ms_ = SDL_GetTicks() - 1000, menu.frame_shown(140);
        expect(menu.game_fps_ > 35 && menu.game_fps_ < 41, "F3 has the game's own rate");
        // The sound kept off from the last time.
        menu.ok_ = true, menu.banner_.say("", 0, 0), s.muted = true, menu.say_at_start();
        expect(menu.banner_.note(SDL_GetTicks()).starts_with("The sound is off") && !menu.banner_.any(SDL_GetTicks() + 4100), "the start says for a moment that the sound is off");
        menu.banner_.say("", 0, 0), s.muted = false, menu.say_at_start();
        expect(!menu.banner_.any(SDL_GetTicks()), "and nothing when it is on");
        menu.open_ = true;
        // A pause asked for under an open menu (or a list of the game's): said there, and the menu stays.
        menu.pause_for("A controller went.");
        expect(menu.open_ && menu.banner_.note(SDL_GetTicks()) == "A controller went.", "a lost controller is told of in the open menu too");
        menu.banner_.say("", 0, 0);
        // The words.
        expect(shown_key_name("\xD0\xAF").empty() && shown_key_name("\xC3\x89") == "\xC3\x89" && shown_key_name(nullptr).empty(), "a key whose name the font can't show has its place's");
        expect(time_zone_words(-300) == "UTC-5:00" && time_zone_words(345) == "UTC+5:45" && time_zone_words(-15) == "UTC-0:15", "the time zone as the world writes it");
        expect(named_device("TV", {"Desk"}) == "TV (not connected)" && named_device("Desk", {"Desk"}) == "Desk", "a device that isn't there is said to be away");
        // The explanations' grey against the menu (94% of it) over a white picture: 4.5 to 1 is what small words need.
        ImGuiStyle style;
        menu_colours(style);
        const auto light = [](float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
        const float behind = light(1.0f - style.Colors[ImGuiCol_WindowBg].w * (1.0f - style.Colors[ImGuiCol_WindowBg].x));
        expect((light(style.Colors[ImGuiCol_TextDisabled].x) + 0.05f) / (behind + 0.05f) >= 4.5f, "the explanations are light enough to read");
        // A list is as wide as the value it shows.
        io.DeltaTime = 1.0f / 60, ::ImGui::NewFrame();
        ::ImGui::SetNextWindowSize(ImVec2(700, 300)), ::ImGui::Begin("a list");
        const char* const kLong[] = {"A value with so many words that the box cut its end off"};
        int value = 0;
        (void)qilin::widgets::Combo("Short", &value, kLong, 1);
        expect(::ImGui::GetItemRectSize().x >= ::ImGui::CalcTextSize(kLong[0]).x + ::ImGui::GetFrameHeight(), "a list shows its whole value");
        ::ImGui::End(), ::ImGui::Render();
        ::ImGui::DestroyContext();
        ++drawn;
    }

    // What is said of the players, and to a report; the menu's size on a television.
    void words() {
        const auto expect = [&](bool ok, const char* what) {
            if (!ok) std::printf("FAIL the menu's words: %s\n", what), ++failures;
        };
        const std::vector<std::string> alike = numbered({"Pad", "Wheel", "Pad"});
        expect(alike == std::vector<std::string>{"Pad (1)", "Wheel", "Pad (2)"}, "two alike are numbered");
        TwoSeats seats = two_seats(alike, {1, 1, 2}, false, false);
        expect(seats.first == "Pad (1)" && seats.second == "Pad (2)", "each player's own controller");
        seats = two_seats({"Pad"}, {2}, false, false);
        expect(seats.first == "the keyboard" && seats.second == "Pad", "player one on the keyboard");
        expect(two_seats({"Pad"}, {2}, true, false).first == "the steering wheel" && two_seats({"Pad"}, {2}, false, true).first == "the touch controls", "a wheel, the screen");

#if defined(QILIN_MENU_HANDHELD)
        expect(menu_zoom(100, 1, 2752, 2064, false, false) == 100, "a tablet's menu doesn't grow");
#else
        expect(menu_zoom(100, 1, 3840, 2160, true, false) == 200 && menu_zoom(100, 1, 3840, 2160, false, false) == 150, "a 4K picture where no scale is reported");
        expect(menu_zoom(100, 1, 1440, 2560, false, false) == 100 && menu_zoom(100, 1, 1080, 1920, true, false) == 100, "a screen on its side");
        // 100% chosen on a 4K screen stays 100% (and one more), whatever was set before.
        expect(menu_zoom(kept_menu_size(100, menu_zoom(100, 1, 3840, 2160, false, false)), 1, 3840, 2160, false, false) == 101, "the player's own 100%");
#endif
        expect(kept_menu_size(100, 100) == 100 && kept_menu_size(120, 150) == 120, "other sizes are kept as chosen");
        expect(menu_zoom(100, 1, 2560, 1440, false, false) == 100 && menu_zoom(100, 1, 1920, 1080, true, false) == 100 && menu_zoom(100, 1, 1280, 720, true, false) == 100, "no other display changes");
#if !defined(QILIN_MENU_HANDHELD)
        expect(menu_zoom(100, 1, 3840, 2160, false, true) == 100 && menu_zoom(100, 1, 3840, 2160, true, true) == 200, "a 4K monitor the system was set to 100% for keeps the menu's usual size, a television in the game mode doesn't");
#endif
        expect(menu_zoom(100, 1.5f, 3840, 2160, false, false) == 100 && menu_zoom(120, 1, 3840, 2160, true, false) == 120, "nor one with a scale, nor the player's own size");

        // The .zip files in the data folder are looked at on the file worker: the window goes on while it is busy.
        {
            Settings quiet = default_settings();
            std::mutex held, queue_lock;
            qilin::host::Display display({});
            const std::filesystem::path folder = std::filesystem::temp_directory_path() / ("rr7-zips-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            std::filesystem::create_directories(folder);
            std::ofstream(folder / "x.zip") << "no zip";
            Menu menu(display, quiet, folder, queue_lock);
            held.lock();
            qilin::host::file_worker().post([&] { const std::lock_guard wait(held); });
            menu.list_zips(), menu.take_zips();
            expect(menu.zips_wanted_ && menu.save_zips_.refused.empty(), "the window doesn't wait for the .zip files");
            held.unlock();
            qilin::host::file_worker().wait();
            menu.zip_asked_ = 0;
            menu.take_zips();
            expect(!menu.zips_wanted_ && menu.save_zips_.refused.size() == 1 && !menu.zip_asked_, "and lists them once they are read");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
        }
        // The report, from the menu.
        Settings s = default_settings();
        s.muted = true;
        std::mutex queue;
        qilin::host::Display display({});
#if defined(_WIN32)
        const std::string data = "D:/Some Name/rr7";
#else
        const std::string data = "/media/Some Name/rr7";
#endif
        Menu menu(display, s, std::filesystem::path(data), queue);
        const char* const home = std::getenv(
#if defined(_WIN32)
            "USERPROFILE"
#else
            "HOME"
#endif
        );
        const std::string file = std::string(home ? home : "") + "/shot.png";
        menu.banner_.say("Screenshot saved: " + file, 0, 5000);
        menu.banner_.say("Captured for a report: " + data + "/captures/capture-1.tar", 0, 5000);
        console.title_id = "BLUS30001";
        const std::string text = menu.details();
        for (const char* each : {"Disc: BLUS30001", "System: Windows 10.0.26100", "Processor: Some Processor", "Memory: ", "Render resolution: ", "Aspect ratio: ", "Controllers: ", "Two play: no",
                                 "Frame times: ", "Screenshot saved: "})
            expect(text.contains(each), each);
        expect(!text.contains("Some Name") && text.contains("<data folder>/captures/capture-1.tar"), "nor the name over the data folder");
        expect(!home || !*home || !text.contains(home), "no folder of the player's");
        console = {};
        ++drawn;
    }

    // The controllers on ImGui's own queue of events: what a stick, a wheel or another window's presses do to the menu.
    void pads() {
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(1280, 800);
        MenuPads pads;
        MenuPad pad;
        bool front = true;
        float dead = 0.45f;
        const auto frame = [&] {
            pads.feed(io, {&pad, 1}, front, dead);
            io.DeltaTime = 1.0f / 60, ::ImGui::NewFrame(), ::ImGui::Render();
        };
        const auto expect = [&](bool ok, const char* what) {
            if (!ok) std::printf("FAIL the menu's controllers: %s\n", what), ++failures;
        };
        constexpr uint32_t a = 1u << SDL_GAMEPAD_BUTTON_SOUTH, b = 1u << SDL_GAMEPAD_BUTTON_EAST, down = 1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN;
        pad.axes[SDL_GAMEPAD_AXIS_LEFTX] = 0.4f;
        for (int i = 0; i < 300; ++i) frame();
        expect(!::ImGui::IsKeyDown(ImGuiKey_GamepadLStickRight), "a stick at rest within its dead zone");
        pad.buttons = a, frame();
        expect(::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false), "A counts in the frame it is pressed");
        expect(::ImGui::GetCurrentContext()->InputEventsQueue.Size == 0, "and no event waits");
        pad.axes[SDL_GAMEPAD_AXIS_LEFTX] = 0.9f, pad.buttons = 0, frame();
        expect(::ImGui::IsKeyDown(ImGuiKey_GamepadLStickRight), "pushed past it it moves");
        pad.axes[SDL_GAMEPAD_AXIS_LEFTX] = 0, dead = 0.25f, frame();
        // Another window in front.
        front = false, pad.buttons = b;
        for (int i = 0; i < 60; ++i) frame();
        expect(!::ImGui::IsKeyDown(ImGuiKey_GamepadFaceRight), "B pressed for another window");
        front = true, frame(), frame();
        expect(!::ImGui::IsKeyDown(ImGuiKey_GamepadFaceRight), "nor still held as the game comes to the front");
        pad.buttons = 0, frame(), pad.buttons = b, frame();
        expect(::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false), "pressed again it counts");
        // A wheel, turned and with a pedal at rest in the middle.
        pad = {down, {}, true}, pad.axes[SDL_GAMEPAD_AXIS_LEFTX] = -0.8f, pad.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = 0.5f, frame();
        expect(!::ImGui::IsKeyDown(ImGuiKey_GamepadLStickLeft) && !::ImGui::IsKeyDown(ImGuiKey_GamepadR2), "a wheel's axes move nothing");
        expect(::ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown) && (io.BackendFlags & ImGuiBackendFlags_HasGamepad), "its D-pad does");
        pad.buttons = a, frame();
        expect(::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false), "and its buttons");
        ::ImGui::DestroyContext();
        ++drawn;
    }

    // What the game asks by a list or a question of the console's, by a controller.
    void screens() {
        Settings s = default_settings();
        s.menu_language = 1;
        qilin::host::Display display({});
        std::mutex queue;
        Menu menu(display, s, "C:/Users/Player/Saved Games/Ridge Racer 7", queue);
        qilin::text::choose_language(1);
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        void (Menu::*draw)() = &Menu::draw_pick;
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                (menu.*draw)();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        const auto expect = [&](bool ok, const char* what) {
            if (!ok) std::printf("FAIL the game's screens: %s\n", what), ++failures;
        };
        const auto come_up = [&] {
            menu.close_asked_ = false, menu.look_for_screens();
            expect(menu.opening_, "the screen opens");
            menu.opened(), frames(5);
        };
        menu.ok_ = true;
        const std::vector<PickableSave> saves{{"ONE", "One", false}, {"TWO", "Two", false}, {"NEW", "A new save", true}};
        pick = {1, false, saves, 1}, come_up();
        tap(ImGuiKey_GamepadFaceDown);
        expect(pick_answers == std::vector<std::string>{"TWO"} && menu.close_asked_, "the first press loads the one the game's cursor is on");
        menu.close();
        expect(pick_answers.size() == 1, "answered once");
        pick = {2, true, saves, 1}, come_up();
        tap(ImGuiKey_GamepadFaceDown);
        expect(pick_answers.size() == 1 && ::ImGui::GetCurrentContext()->OpenPopupStack.Size == 1, "writing over a save asks first");
        tap(ImGuiKey_GamepadFaceDown);
        expect(pick_answers.size() == 1 && ::ImGui::GetCurrentContext()->OpenPopupStack.Size == 0, "No first");
        tap(ImGuiKey_GamepadFaceDown), tap(ImGuiKey_GamepadDpadRight), tap(ImGuiKey_GamepadFaceDown);
        expect(pick_answers.size() == 2 && pick_answers.back() == "TWO", "and then writes over it");
        menu.close();
        pick = {3, true, saves, 2}, come_up();
        tap(ImGuiKey_GamepadFaceDown);
        expect(pick_answers.size() == 3 && pick_answers.back() == "NEW", "a new one is written without a question");
        menu.close();
        pick = {4, false, saves, 0}, come_up();
        tap(ImGuiKey_GamepadFaceRight);
        expect(menu.close_asked_ && pick_answers.size() == 3, "B goes back");
        menu.close();
        expect(pick_answers.size() == 4 && pick_answers.back().empty(), "which the game is told");
        draw = &Menu::draw_dialog;
        question = {1, "Go on?", true}, come_up();
        tap(ImGuiKey_GamepadFaceDown);
        expect(dialog_answers == std::vector<int32_t>{1} && menu.close_asked_, "the first press says Yes");
        menu.close();
        question = {2, "Go on?", true}, come_up();
        tap(ImGuiKey_GamepadDpadRight), tap(ImGuiKey_GamepadFaceDown);
        expect(dialog_answers.size() == 2 && dialog_answers.back() == 2, "the second answer says No");
        menu.close();
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, true);
        question = {3, "Go on?", true}, come_up();
        expect(!menu.close_asked_, "B held since before it came up answers nothing");
        io.AddKeyEvent(ImGuiKey_GamepadFaceRight, false), frames(2), tap(ImGuiKey_GamepadFaceRight);
        menu.close();
        expect(dialog_answers.size() == 3 && dialog_answers.back() == 2, "B is No");
        question = {4, "Saved.", false}, come_up(), tap(ImGuiKey_GamepadFaceRight), menu.close();
        expect(dialog_answers.size() == 4 && dialog_answers.back() == 1, "and OK where that is the one answer");
        // Under the game's word on its network, that there is nothing to repair; not under another.
        const auto said = [&](const char* what) {
            io.DeltaTime = 1.0f / 60, ::ImGui::NewFrame(), ::ImGui::LogToBuffer(99), menu.draw_dialog();
            const bool there = std::string_view(::ImGui::GetCurrentContext()->LogBuffer.c_str()).contains(what);
            ::ImGui::LogFinish(), ::ImGui::Render();
            return there;
        };
        question = {11, "A PLAYSTATION\xC2\xAENetwork connection is required in order to continue.", false}, come_up();
        expect(said("Nothing is wrong with your connection"), "the network's message has the port's line");
        menu.close(), question = {12, "There is not enough space on the hard disk.", false}, come_up();
        expect(!said("Nothing is wrong with your connection"), "another message hasn't");
        menu.close();
        // Behind another window nothing is answered.
        question = {5, "Go on?", true}, come_up();
        qilin::host::in_front = false, tap(ImGuiKey_GamepadFaceRight);
        expect(!menu.close_asked_, "B pressed for another window leaves the question");
        qilin::host::in_front = true;
        // A notice has its room below the last rows.
        const auto content = [&](const char* name) { return ::ImGui::FindWindowByName(name)->ContentSize.y; };
        const float dialog_rows = content("##the console asks");
        menu.banner_height_ = 120, frames(3);
        expect(content("##the console asks") >= dialog_rows + 120, "the question scrolls clear of a notice");
        menu.close(), menu.banner_height_ = 0;
        draw = &Menu::draw_pick, pick = {5, true, saves, 1}, come_up();
        const float pick_rows = content("##pick a save");
        menu.banner_height_ = 120, frames(3);
        expect(content("##pick a save") >= pick_rows + 120, "the list to pick from too");
        draw = &Menu::draw_deletion, menu.banner_height_ = 0, menu.deletion_ = {77, {{"A", "A", false}}, ""}, frames(3);
        const float delete_rows = content("##delete saves");
        menu.banner_height_ = 120, frames(3);
        expect(content("##delete saves") >= delete_rows + 120, "and the one to delete from");
        menu.banner_height_ = 0, draw = &Menu::draw_pick;
        // The driver is lost with the list open, and there is no menu any more: nothing is written over.
        pick_answers.clear(), menu.not_drawn(), menu.look_for_screens();
        expect(pick_answers == std::vector<std::string>{""} && !menu.open_ && !menu.picking_, "a list nobody can see any more writes over nothing");
        // Nor one that came while the pages were open.
        menu.ok_ = menu.open_ = true, menu.look_for_screens(), pick = {6, true, saves, 1}, pick_answers.clear();
        menu.look_for_screens(), menu.not_drawn(), menu.look_for_screens();
        expect(pick_answers == std::vector<std::string>{""}, "nor one that wasn't drawn yet");
        // A question in letters no font here has is the computer's box's, and the next is the menu's again.
        menu.ok_ = true, question = {6, "\xE7\xB6\x9A\xE3\x81\x91\xE3\x81\xBE\xE3\x81\x99\xE3\x81\x8B", true};
        menu.look_for_screens();
        expect(!menu.opening_ && !dialogs_drawn, "a question that would be question marks is left to the computer's box");
        question = {7, "Continuer \xC3\xA0 jouer ?", true}, menu.look_for_screens();
        expect(menu.opening_ && dialogs_drawn, "the next is drawn here");
        menu.close(), question = {};
        // (By hand: RR7_TEST_FONTS=<dev_flash>.)
        if (const char* const fonts = std::getenv("RR7_TEST_FONTS")) {
            console.flash = fonts, menu.fonts_tried_ = 0;
            expect(menu.can_show("\xE7\xB6\x9A\xE3\x81\x91\xE3\x81\xBE\xE3\x81\x99\xE3\x81\x8B"), "Japanese with the console's fonts");
            expect(menu.can_show("\xD0\x94\xD0\xB0 \xEA\xB3\x84\xEC\x86\x8D \xE8\xBF\x99"), "Russian, Korean and Chinese");
            draw = &Menu::draw_dialog, question = {8, "\xE7\xB6\x9A\xE3\x81\x91\xE3\x81\xBE\xE3\x81\x99\xE3\x81\x8B", true}, come_up();
            expect(menu.asking_ && ::ImGui::GetIO().Fonts->Sources.Size > 1, "drawn by the menu with them");
            menu.close(), console.flash.clear();
        }
        // The wide picture is offered once, and only Yes changes anything.
        draw = &Menu::draw_offer, s.aspect_ratio = "16:9", s.wide_offered = false, menu.ok_ = true;
        menu.frames_shown_ = 500, menu.look_for_screens();
        expect(!menu.opening_, "no question on another screen");
        menu.width_on_offer(true), menu.frames_shown_ = 10, menu.look_for_screens();
        expect(!menu.opening_, "nor before the game's first pictures");
        menu.frames_shown_ = 500, come_up(), tap(ImGuiKey_GamepadFaceRight);
        expect(menu.close_asked_, "B leaves it");
        menu.close();
        expect(s.aspect_ratio == "16:9" && s.wide_offered, "B keeps 16:9");
        menu.look_for_screens();
        expect(!menu.opening_, "and it isn't asked again");
        s.wide_offered = false, come_up(), tap(ImGuiKey_GamepadDpadRight), tap(ImGuiKey_GamepadFaceDown), menu.close();
        expect(s.aspect_ratio == "16:9" && s.wide_offered, "No keeps 16:9");
        s.wide_offered = false, come_up(), tap(ImGuiKey_GamepadFaceDown), menu.close();
        expect(s.aspect_ratio == "auto" && s.wide_offered && !menu.offering_, "Yes takes the screen's shape");
        s.wide_offered = false, menu.look_for_screens();
        expect(!menu.opening_, "a player who has set it isn't asked");
        s.aspect_ratio = "16:9", s.wide_offered = true;
        // What is said of a wheel, each in its turn.
        menu.ok_ = true, draw = &Menu::draw_menu, menu.open_ = menu.save_copies_read_ = true;
        for (const auto note : {qilin::host::WheelNote::starting, qilin::host::WheelNote::no_pedals, qilin::host::WheelNote::none})
            qilin::host::note_there = note, frames(1);
        qilin::host::pedal_moved_there = true, frames(1);
        qilin::host::pedal_moved_there = false, qilin::host::note_there = qilin::host::WheelNote::compatibility;
        // The pedals, as the steps come.
        menu.ok_ = true, draw = &Menu::draw_menu, menu.open_ = menu.save_copies_read_ = true, frames(3);
        qilin::host::pedals_at = qilin::host::PedalStep::gas, frames(1);
        expect(!menu.pedal_note_ && s.wheel_pedals.empty(), "nothing is set half-way");
        qilin::host::pedals_at = qilin::host::PedalStep::done, frames(1);
        expect(s.wheel_pedals == "the pedals" && qilin::host::pedals_at == qilin::host::PedalStep::off, "the pedals shown are kept");
        menu.close();
        ::ImGui::DestroyContext();
        ++drawn;
    }

    // The menu, just opened, and its question answer the first press of a key or of a controller's button, the question
    // with its first answer, whatever opened it and whatever the mouse did before; what was held as the menu came up
    // presses nothing.
    void first_press() {
        Settings s = default_settings();
        s.touch = TouchMode::always;
        s.menu_language = 1;
        qilin::host::Display display({});
        std::mutex queue;
        Menu menu(display, s, "C:/Users/Player/Saved Games/Ridge Racer 7", queue);
        qilin::text::choose_language(1);  // (without a window the menu doesn't)
        IMGUI_CHECKVERSION();
        ::ImGui::CreateContext();
        ImGuiIO& io = ::ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_HasGamepad;
        io.DisplaySize = ImVec2(1280, 800);
        ImGuiStyle& style = ::ImGui::GetStyle();
#if defined(QILIN_MENU_HANDHELD)
        menu.finger_menu_ = true;
        room_for_fingers(style);
#endif
        style.FontScaleMain = 1.25f, style.FontScaleDpi = 1.0f;
        style.ScaleAllSizes(1.25f * 1.0f);
        menu.open_ = menu.save_copies_read_ = true;
        menu.save_copies_ = {{"BLUS30001-SYSTEM", 1, "BLUS30001-SYSTEM, replaced 2026-12-24 18:03:22", {}}, {"BLUS30001-SYSTEM", 2, "BLUS30001-SYSTEM, replaced 2026-12-23 21:15:02", {}}};
        const std::string words = "Play Data, User, 120.5km/74.9mi (BLJS10001GAME)", here = words + ", saved 2026-12-24 18:03:22";
        menu.save_zips_ = {{{"BLJS10001GAME", words + ", in ridgeracer7-saves.zip, packed 2026-12-22 18:04:06", here, true, true, {}, {}},
                             {"BLJS10001GAME", words + ", in savedata.zip, saved 2026-12-31 09:10:12", here, false, false, {}, {}}},
                            {"old.zip can't be used: it is damaged, or wasn't copied whole."}};
        menu.zip_asked_ = 0, menu.zips_wanted_ = true;
        menu.restores_asked_ = {"BLUS30001-SYSTEM"};
        menu.note_ = "Pad LB moved here from L3 (left stick, pressed).";
        menu.restore_note_ = "Asked: quit the game and start it again. What you save until then is kept as a copy too.";
        menu.data_note_ = "Copied: paste it into your report.";

        const ImGuiContext& g = *::ImGui::GetCurrentContext();
        const auto frames = [&](int count) {
            for (; count; --count) {
                io.DeltaTime = 1.0f / 60;
                ::ImGui::NewFrame();
                menu.draw_menu();
                ::ImGui::Render();
                if (auto* textures = ::ImGui::GetDrawData()->Textures)
                    for (ImTextureData* t : *textures)
                        if (t->Status != ImTextureStatus_OK) t->SetTexID(ImTextureID(1)), t->SetStatus(t->Status == ImTextureStatus_WantDestroy ? ImTextureStatus_Destroyed : ImTextureStatus_OK);
            }
        };
        const auto tap = [&](ImGuiKey key) {
            io.AddKeyEvent(key, true), frames(2);
            io.AddKeyEvent(key, false), frames(2);
        };
        const auto click = [&](float x, float y) {
            io.AddMousePosEvent(x, y), frames(2);
            io.AddMouseButtonEvent(0, true), frames(2);
            io.AddMouseButtonEvent(0, false), frames(2);
        };
        const auto visit = [&] {  // as tick() and close() begin and end one
            menu.close_asked_ = menu.quit_ = false;
            ::ImGui::SetWindowFocus(nullptr);
            io.ClearInputKeys(), io.ClearInputMouse();
            menu.focus_next_ = true;
        };
        const char* const kWays[] = {"the mouse", "the mouse, then moved", "the mouse, then clicked beside", "a key"};
        for (const ImGuiKey press : {ImGuiKey_Enter, ImGuiKey_GamepadFaceDown}) {
            const auto fail = [&](const char* where, const char* what) { std::printf("FAIL %s, %s: %s\n", where, ::ImGui::GetKeyName(press), what), ++failures; };
            for (int way = 0; way < 4; ++way) {
                visit(), frames(4);
                const ImGuiID quit = ::ImGui::FindWindowByName("Settings")->GetID(qilin::widgets::named("Quit the game").c_str());
                if (way == 3) {
                    for (int k = 0; k < 6 && g.NavId != quit; ++k) tap(k % 3 == 2 ? ImGuiKey_UpArrow : ImGuiKey_RightArrow);
                    if (g.NavId == quit) tap(ImGuiKey_Enter);
                } else {
                    bool found = false;  // (its place on the page's first lines, from the right)
                    for (float y = 14; y < 120 && !found; y += 14)
                        for (float x = 1270; x > 300 && !found; x -= 24) io.AddMousePosEvent(x, y), frames(1), found = g.HoveredId == quit;
                    click(io.MousePos.x, io.MousePos.y);
                }
                frames(3);
                if (g.OpenPopupStack.Size != 1) {
                    fail(kWays[way], "the question isn't there");
                    continue;
                }
                if (way == 1) io.AddMousePosEvent(300, 500), frames(2), io.AddMousePosEvent(320, 510), frames(2);
                if (way == 2) {
                    const ImGuiWindow& w = *g.OpenPopupStack[0].Window;
                    click(w.Pos.x + w.Size.x / 2, w.Pos.y + 4), click(5, 795);
                }
                if (!g.NavCursorVisible) fail(kWays[way], "no answer is highlighted");
                tap(press);
                if (menu.quit_) fail(kWays[way], "the first press quits");
                if (g.OpenPopupStack.Size) fail(kWays[way], "the first press does nothing"), ::ImGui::ClosePopupToLevel(0, false);
            }
            click(640, 790);  // (no highlight, as a mouse leaves it)
            visit(), io.AddKeyEvent(press, true), frames(30);
            if (menu.close_asked_ || menu.quit_ || g.OpenPopupStack.Size) fail("held as the menu opens", "it presses something");
            io.AddKeyEvent(press, false), frames(2);
            if (!g.NavCursorVisible || !g.NavId) fail("the menu opened", "nothing is highlighted");
        }
        ++drawn;
    }
};

}  // namespace rr7

int main() {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");  // (no sound device is asked for)
    using rr7::Screen;
#if defined(QILIN_MENU_HANDHELD)
    // A 2400x1080 phone with its cutout at the left, a 4:3 tablet with its bar at the top, a small tablet.
    constexpr Screen kScreens[] = {{"phone", 2280, 1080, 2.75f}, {"tablet", 2048, 1488, 2.0f}, {"small tablet", 1280, 800, 1.33f}};
#else
    // A small window, a handheld computer, a large monitor at 150%.
    constexpr Screen kScreens[] = {{"960x720", 960, 720, 1.0f}, {"1280x800", 1280, 800, 1.0f}, {"4K", 3840, 2160, 1.5f},
                                   {"1280x800, the menu at 150%", 1280, 800, 1.5f}, {"1920x1080, the menu at 200%", 1920, 1080, 2.0f}};
#endif
    rr7::MenuLayoutTest test;
    for (const Screen& screen : kScreens)
        for (unsigned language = 1; language <= qilin::text::kLanguages.size(); ++language) test.run(screen, language);
    test.first_press();
    test.deleting();
    test.ways_back();
    test.screens();
    test.pads();
    test.words();
    (void)qilin::host::wait_for_files();  // (the settings the Display page saved, as the game's own end waits for them)
    std::printf("%s: %d pages drawn\n", test.failures ? "FAILED" : "ok", test.drawn);
    return test.failures ? 1 : 0;
}
