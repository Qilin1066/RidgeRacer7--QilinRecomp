// The settings menu's pages drawn (nowhere: no window, no graphics card) in its five languages at a
// phone's, a tablet's and a computer's size: no row wider than the window, no window past the screen's
// edge or under a phone's cutout. A failure names the size, the language and the page. Built twice:
// ridgeracer7_menu_layout_phone_test has QILIN_MENU_HANDHELD, a phone's or tablet's pages.
#include "../src/menu.cpp"

#include <cstring>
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
void* Display::sdl_window() const { return nullptr; }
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
bool Display::focused() const { return true; }
bool Display::cursor_hidden() const { return false; }
bool Display::fsr_available() const { return true; }
double Display::refresh_hz() const { return 144.0; }
std::vector<std::string> Display::monitors() const { return {"DELL U2723QE", "LG TV"}; }
void Display::move_to(const std::string&) {}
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
void renderer_set_anisotropy(uint32_t) {}
void renderer_reload_texture_packs() {}
void renderer_set_interpolation(bool) {}
uint32_t renderer_render_scale() { return 1; }
uint32_t renderer_scale_for(uint32_t) { return 1; }
void renderer_try_scale_again() {}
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
        menu.save_zips_ = {{{"BLJS10001GAME", "BLJS10001GAME, in ridgeracer7-saves.zip, dated 2026-12-30 18:04:06", "2026-12-24 18:03:22", {}},
                             {"BLJS10001GAME", "BLJS10001GAME, in savedata.zip, dated 2026-12-31 09:10:12", "2026-12-24 18:03:22", {}}},
                            {"old.zip can't be used: it is damaged, or wasn't copied whole."}};
        menu.zip_asked_ = 0;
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
        menu.save_zips_ = {{{"BLJS10001GAME", "BLJS10001GAME, in ridgeracer7-saves.zip, dated 2026-12-30 18:04:06", "2026-12-24 18:03:22", {}},
                             {"BLJS10001GAME", "BLJS10001GAME, in savedata.zip, dated 2026-12-31 09:10:12", "2026-12-24 18:03:22", {}}},
                            {"old.zip can't be used: it is damaged, or wasn't copied whole."}};
        menu.zip_asked_ = 0;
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
    constexpr Screen kScreens[] = {{"960x720", 960, 720, 1.0f}, {"1280x800", 1280, 800, 1.0f}, {"4K", 3840, 2160, 1.5f}};
#endif
    rr7::MenuLayoutTest test;
    for (const Screen& screen : kScreens)
        for (unsigned language = 1; language <= qilin::text::kLanguages.size(); ++language) test.run(screen, language);
    test.first_press();
    test.deleting();
    (void)qilin::host::wait_for_files();  // (the settings the Display page saved, as the game's own end waits for them)
    std::printf("%s: %d pages drawn\n", test.failures ? "FAILED" : "ok", test.drawn);
    return test.failures ? 1 : 0;
}
