// The settings menu (menu.hpp), WindWakerHD--QilinRecomp's with this game's
// pages. Runtime code: no std::format.
// <cfloat> first: imgui.h uses FLT_MAX, and Darwin's <math.h>, reached first through the headers below, includes
// <float.h> for its infinity and NaN alone, after which a later include of it gives nothing more.
#include <cfloat>

#include "menu.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <cmath>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <bit>
#include <cstdio>
#include <system_error>
#include <ctime>
#include <cstring>
#include <string>
#include <vector>

#include "pause.hpp"
#include "qilin/host/capture.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/path.hpp"
#include "renderer.hpp"
#include "qilin/rt/report.hpp"

#ifndef RIDGERACER7_VERSION
#define RIDGERACER7_VERSION "?"
#endif

namespace rr7 {
namespace host = qilin::host;

namespace {

constexpr uint64_t kHintMs = 8000;     // how long the hint shows at the start
constexpr uint64_t kCaptureMs = 6000;  // how long a control waits to be pressed
constexpr const char* kHint = "F1 or Esc (controller: Back + Start): settings";
constexpr uint64_t kBannerMs = 6000;   // how long the capture's banner shows
constexpr unsigned kCaptureFrames = 4; // F9: this many pictures in a row
// The menu waits this long for the game's frames to stop (pause.hpp) before it opens over a game that hasn't (one
// loading, say, with no flips to hold it at).
constexpr uint64_t kPauseWaitMs = 1000;

// ImGui's Vulkan backend loads its functions through volk's loader.
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkVoidFunction load(const char* name, void*) { return vkGetInstanceProcAddr(g_instance, name); }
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

// A name the console gives the game (settings.cpp's rule: printable ASCII, no #), kept as it was while it's empty.
void name_field(const char* label, std::string& value, size_t most) {
    char buffer[128];
    std::snprintf(buffer, sizeof buffer, "%s", value.c_str());
    const auto filter = [](ImGuiInputTextCallbackData* d) { return d->EventChar < 0x20 || d->EventChar >= 0x7f || d->EventChar == '#' ? 1 : 0; };
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);
    if (ImGui::InputText(label, buffer, std::min(sizeof buffer, most + 1), ImGuiInputTextFlags_CallbackCharFilter, filter)) {
        std::string typed = buffer;
        while (!typed.empty() && typed.front() == ' ') typed.erase(typed.begin());
        while (!typed.empty() && typed.back() == ' ') typed.pop_back();
        if (!typed.empty()) value = typed;
    }
}

float menu_scale(SDL_Window* window) {
    float dpi = SDL_GetWindowDisplayScale(window);
    // ImGui's framebuffer scale already accounts for physical pixels per window coordinate.
    const float density = SDL_GetWindowPixelDensity(window);
    if (std::isfinite(density) && density > 0.0f) dpi /= density;
    if (!std::isfinite(dpi) || dpi <= 0.0f) return 1.0f;
#if defined(QILIN_IOS)
    dpi = std::max(1.0f, dpi);
#endif
    return dpi;
}

void scale_style(float dpi) {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.ScaleAllSizes(1.25f * dpi);
    style.FontScaleMain = 1.25f;
    style.FontScaleDpi = dpi;
    ImGui::GetStyle() = style;
}

void follow_scale(SDL_Window* window, float& dpi) {
    const float current = menu_scale(window);
    if (current == dpi) return;
    scale_style(current);
    dpi = current;
}

}  // namespace

Menu::Menu(host::Display& display, Settings& settings, std::filesystem::path folder, std::mutex& queue)
    : display_(display), s_(settings), folder_(std::move(folder)), queue_(queue) {
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    dpi_ = menu_scale(window);
    scale_style(dpi_);

    sdl_backend_ = ImGui_ImplSDL3_InitForVulkan(window);
    // Every controller works the menu, not only the first one SDL lists (which can be a virtual pad, or a wheel's base).
    if (sdl_backend_) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    host::Gpu& gpu = display.gpu();
    g_instance = gpu.instance;
    if (!sdl_backend_ || !ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, load)) {
        qilin::rt::log("the settings menu can't start (its SDL or Vulkan side)");
        return;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = gpu.instance;
    ii.PhysicalDevice = gpu.physical;
    ii.Device = gpu.device;
    ii.QueueFamily = gpu.family;
    ii.Queue = gpu.queue;
    ii.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
    ii.MinImageCount = std::max(2u, display.swap_image_count());
    ii.ImageCount = ii.MinImageCount;
    ii.UseDynamicRendering = true;
    VkFormat format = display.swap_format();
    if (format != VK_FORMAT_UNDEFINED) {
        auto& rendering = ii.PipelineInfoMain.PipelineRenderingCreateInfo;
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
    }
    ii.CheckVkResultFn = check;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&ii);
    if (!vulkan_backend_) {
        qilin::rt::log("the settings menu can't start (its Vulkan side)");
        return;
    }
    // Drawn inside the window's presentation, while the display holds the queue's lock (Display::set_queue_lock): the
    // backend's own submissions (its font texture's uploads) are made under it too.
    display.set_overlay([this, format](VkCommandBuffer cb) mutable {
        if (!drawn_) return;
        const VkFormat current = display_.swap_format();
        if (current == VK_FORMAT_UNDEFINED) return;
        if (current != format) {
            // The old swapchain's draws have finished. Match the new attachment before recording.
            ImGui_ImplVulkan_PipelineInfo pipeline{};
            auto& rendering = pipeline.PipelineRenderingCreateInfo;
            rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &current;
            ImGui_ImplVulkan_CreateMainPipeline(&pipeline);
            format = current;
        }
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    });
    display.set_event_hook([this](const void* e) { return handle(e); });
    ok_ = true;
    hint_ = true;
    hint_until_ = SDL_GetTicks() + kHintMs;
    qilin::rt::log("%s", kHint);
}

Menu::~Menu() {
    display_.set_overlay(nullptr);
    display_.set_event_hook(nullptr);
    if (vulkan_backend_) {
        const std::lock_guard q(queue_);
        vkDeviceWaitIdle(display_.gpu().device);
        ImGui_ImplVulkan_Shutdown();
    }
    if (sdl_backend_) ImGui_ImplSDL3_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
    if (open_ || opening_) request_pause(false);
}

void Menu::notify(const std::string& text, uint64_t ms) {
    if (!ok_) return;
    banner_ = text;
    banner_until_ = SDL_GetTicks() + ms;
}

bool Menu::take_controls_changed() {
    const bool was = controls_changed_;
    controls_changed_ = false;
    return was;
}

void Menu::save() {
    s_.fullscreen = display_.fullscreen();
    if (!save_settings(folder_, s_)) qilin::rt::log("the settings can't be saved to %s", qilin::utf8_path(settings_file(folder_)).c_str());
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    const bool lost_focus = e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
                            e.type == SDL_EVENT_DID_ENTER_BACKGROUND;
    if (lost_focus) {
        menu_shortcut_.clear();
        preview_input_.clear();
    }
    const bool sync_backend = e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_WINDOW_MOUSE_ENTER ||
                              e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE || e.type == SDL_EVENT_WINDOW_FOCUS_GAINED ||
                              e.type == SDL_EVENT_WINDOW_FOCUS_LOST;
    if (sync_backend) ImGui_ImplSDL3_ProcessEvent(&e);
    if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND || e.type == SDL_EVENT_DID_ENTER_BACKGROUND)
        ImGui::GetIO().AddFocusEvent(false);
    if (e.type == SDL_EVENT_GAMEPAD_REMOVED || e.type == SDL_EVENT_GAMEPAD_REMAPPED)
        menu_shortcut_.remove(e.gdevice.which);

    bool pad_shortcut = false;
    if ((e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
        (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e.gbutton.button == SDL_GAMEPAD_BUTTON_START)) {
        pad_shortcut = menu_shortcut_.button(e.gbutton.which, e.gbutton.button == SDL_GAMEPAD_BUTTON_START,
                                             e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN, open_,
                                             display_.focused() && !peek_ && !preview_input_.waiting() && capture_ < 0 && !wait_release_);
    }
    if (capture_ >= 0 && lost_focus) {
        end_capture(0);
        note_ = "Binding cancelled: the window lost focus.";
    }
    // Not while another window has the keyboard: controllers send their events whichever window has it, so Back and
    // Start pressed in another program would open this menu and pause the game.
    if (!display_.focused() && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
        e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
        e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_WHEEL ||
        e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
        e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION || e.type == SDL_EVENT_TEXT_INPUT)) return false;
    const auto preview_event = preview_input_.update(e, peek_);
    if (preview_event.reveal) {
        peek_ = false;
        auto& io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
    }
    if (preview_event.consume) return true;
    // Setting a control: the key pressed (pad buttons and clicks are read in tick).
    if (capture_ >= 0 && e.type == SDL_EVENT_KEY_DOWN) {
        if (!capture_ready()) return true;
        if (!e.key.repeat) {
            const char* name = SDL_GetScancodeName(e.key.scancode);
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                end_capture(0);
                note_.clear();
            } else if (name && *name && !key_reserved(name)) {
                bind({Binding::kKey, 0, name});
            }
        }
        return true;
    }
    const bool shown = open_ || opening_;
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            // Give an active editor or popup the first chance to handle Escape.
            if (e.key.key == SDLK_ESCAPE && open_ &&
                (ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))) break;
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE)) {
                toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F9) {  // a capture of the next frames, for a report
                request_capture();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame-time readout, kept in the settings
                s_.performance_overlay = !s_.performance_overlay;
                save();
                return true;
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            if (capture_ >= 0 || wait_release_) break;
            // Back and Start together (alone they're SELECT and START); with the menu open, Start alone closes it too.
            if (pad_shortcut) {
                toggle();
                return true;
            }
            break;
        }
        default: break;
    }
    if (!sync_backend && (open_ || e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED))
        ImGui_ImplSDL3_ProcessEvent(&e);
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

void Menu::toggle() {
    if (open_ || opening_) {
        close();
        return;
    }
    opening_ = true;
    opening_since_ = SDL_GetTicks();
    request_pause(true);  // the game's frames, vertical blanks and sound stop at their next; tick() opens then
}

void Menu::close() {
    if (open_) save();
    if (open_) ImGui::SetWindowFocus(nullptr);
    open_ = opening_ = peek_ = false;
    preview_input_.clear();
    capture_ = -1;
    drawn_ = false;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
    wait_release_ = false;
    request_pause(false);
}

void Menu::begin_capture(int control) {
    capture_ = control;
    capture_until_ = SDL_GetTicks() + kCaptureMs;
    capture_held_ = display_.buttons();
    wait_release_ = false;
    note_.clear();
    auto& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
}

void Menu::end_capture(uint32_t release_buttons) {
    capture_ = -1;
    capture_held_ = release_buttons;
    wait_release_ = true;
}

bool Menu::capture_ready() {
    if (!display_.focused()) {
        end_capture(0);
        note_ = "Binding cancelled: the window lost focus.";
        return false;
    }
    if (SDL_GetTicks() >= capture_until_) {
        end_capture(0);
        note_ = "Nothing was pressed: unchanged.";
        return false;
    }
    return true;
}

void Menu::bind(const Binding& b) {
    note_.clear();
    for (unsigned c = 0; c < kControlCount; ++c) {
        auto& list = s_.controls[c];
        if (!std::erase(list, b)) continue;
        if (int(c) != capture_) note_ = binding_label(b) + " moved here from " + control_label(Control(c)) + ".";
    }
    s_.controls[static_cast<size_t>(capture_)].push_back(b);
    controls_changed_ = true;
    uint32_t release_buttons = 0;
    if (b.kind == Binding::kPad) release_buttons = b.pad;
    if (b.kind == Binding::kMouse) release_buttons = b.pad ? b.pad : host::kPadClick;
    end_capture(release_buttons);
}

void Menu::tick() {
    if (!ok_) return;
    if (opening_) {
        const bool stopped = frames_held();
        if (stopped || SDL_GetTicks() - opening_since_ >= kPauseWaitMs) {
            if (!stopped)
                qilin::rt::log("the settings menu opened while the game's frames haven't stopped (no flip within %llu ms): "
                               "it is held at its next",
                               static_cast<unsigned long long>(kPauseWaitMs));
            opening_ = false, open_ = true, hint_ = false;
            ImGui::GetIO().ClearEventsQueue();
            ImGui::GetIO().ClearInputKeys();
            ImGui::GetIO().ClearInputMouse();
        }
    }
    ImGuiIO& io = ImGui::GetIO();
    if (open_ && capture_ >= 0 && capture_ready()) {
        // A pad button or a click pressed since it began sets the control.
        const uint32_t held = display_.buttons();
        const uint32_t fresh = held & ~capture_held_;
        capture_held_ &= held;  // let go, a button counts again
        if (fresh) {
            const uint32_t bit = lowest_bit(fresh);
            bind(bit == host::kPadClick ? Binding{Binding::kMouse, 0, {}} : Binding{Binding::kPad, bit, {}});
        }
    }
    // The mouse and the pad's navigation come back once the press that set a control is let go.
    if (wait_release_ && (display_.buttons() & capture_held_) == 0) {
        io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
        wait_release_ = false;
    }
    if (hint_ && SDL_GetTicks() >= hint_until_) hint_ = false;
    // Finish partial reports if the game pauses or no readable frame arrives for a second.
    if (frames_wanted_) {
        const auto now = SDL_GetTicks();
        if (open_ || now - capture_last_picture_ms_ >= 1000) {
            capture_stuck_ = !open_ && now - capture_last_frame_ms_ >= 1000;
            if (!open_) {
                if (capture_stuck_) qilin::rt::log("F9: no new frame for a second: finishing the capture");
                else qilin::rt::log("F9: no readable frame for a second: finishing the capture");
            }
            if (frames_.empty()) take_capture_frame();
            finish_capture();
            capture_stuck_ = false;
        }
    }
    const bool banner = !banner_.empty() && SDL_GetTicks() < banner_until_;
    if (!open_ && !hint_ && !banner && !s_.performance_overlay) {
        drawn_ = false;
        return;
    }
    ImGui_ImplVulkan_NewFrame();
    follow_scale(static_cast<SDL_Window*>(display_.sdl_window()), dpi_);
    ImGui_ImplSDL3_NewFrame();
    if (!display_.focused() || peek_ || preview_input_.waiting())
        ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    ImGui::NewFrame();
    if (open_ && !peek_) draw_menu();
    if (!open_ && hint_) draw_hint();
    if (banner) draw_banner();
    if (s_.performance_overlay) draw_frame_times();
    ImGui::Render();
    drawn_ = true;
    if (!open_) return;
    display_.set_picture(picture_of(s_));  // shown at once, under the menu
    if (quit_) {
        save();
    } else if (close_asked_) {
        close_asked_ = false;
        close();
    }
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
        ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("worst %.1f ms", s.worst_ms);
        std::array<float, 240> samples;
        const auto recent = t.recent(samples);
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, 50.0f, ImVec2(240.0f, 48.0f));
    }
    if (const double hz = display_.refresh_hz(); hz > 0) ImGui::Text("display %.2f Hz", hz);
    ImGui::End();
}

void Menu::request_capture() {
    if (!frames_wanted_) frames_wanted_ = kCaptureFrames, frames_.clear(), capture_last_frame_ms_ = capture_last_picture_ms_ = SDL_GetTicks();
}

void Menu::frame_shown() {
    ++frames_shown_;
    if (!frames_wanted_) return;
    capture_last_frame_ms_ = SDL_GetTicks();
    if (!take_capture_frame()) return;
    capture_last_picture_ms_ = SDL_GetTicks();
    if (--frames_wanted_ == 0) finish_capture();
}

bool Menu::take_capture_frame() {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    if (frame_source_ && frame_source_(rgba, w, h)) {
        auto png = qilin::host::png_rgb(rgba, w, h);
        if (png.empty()) return false;
        frames_.push_back(std::move(png));
        return true;
    }
    return false;
}

// captures/capture-<date>-<time>.tar in the data folder: the pictures, the log so far, the settings, and what the
// program knows of the machine.
void Menu::finish_pending_capture() {
    if (!frames_wanted_) return;
    finish_capture(true);
}

void Menu::finish_capture(bool exiting) {
    frames_wanted_ = 0;
    std::fflush(nullptr);  // (the log, as far as it has got)
    const std::filesystem::path dir = folder_ / "captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string name = qilin::host::capture_archive_name();
    const std::filesystem::path file = dir / (name + ".tar");
    qilin::host::TarWriter tar(file);
    for (size_t i = 0; i < frames_.size(); ++i) tar.add(name + "/frame_" + std::to_string(i + 1) + ".png", frames_[i].data(), frames_[i].size());
    const std::string settings = settings_text(s_);
    tar.add(name + "/ridgeracer7.ini", settings.data(), settings.size());
    tar.add_file(name + "/ridgeracer7.log", folder_ / "ridgeracer7.log");
    std::string info = std::string("Ridge Racer 7 QilinRecomp ") + RIDGERACER7_VERSION + "\n";
    info += "graphics device: " + display_.device_name() + "\n";
    info += "render resolution: " + std::to_string(s_.render_resolution) + "x (as set; it takes effect at a start)\n";
    const qilin::host::FrameTimes::Summary ft = display_.frame_times().summary();
    char line[192];
    std::snprintf(line, sizeof line, "frame times: %.1f fps (%.2f ms), 1%% low %.1f, 0.1%% low %.1f, worst %.1f ms over %zu frames\n", ft.fps, ft.average_ms,
                  ft.low1_fps, ft.low01_fps, ft.worst_ms, ft.frames);
    info += line;
    info += "frames captured: " + std::to_string(frames_.size()) +
            (exiting ? " (capture ended when the game closed)\n"
             : open_ ?  " (capture ended while settings paused the game)\n"
             : capture_stuck_ ? " (the game stopped drawing before capture completed)\n"
                              : "\n");
    info += "frames shown so far: " + std::to_string(frames_shown_) + "\n";
    tar.add(name + "/info.txt", info.data(), info.size());
    const bool ok = tar.close();
    frames_.clear();
    banner_ = ok ? "Captured for a report: " + qilin::utf8_path(file) : "The capture couldn't be written to " + qilin::utf8_path(file);
    banner_until_ = SDL_GetTicks() + kBannerMs;
    qilin::rt::log("%s", banner_.c_str());
}

// Where F9's capture went, bottom left, for a few seconds.
void Menu::draw_banner() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + vp->WorkSize.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##banner", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(banner_.c_str());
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
    ImGui::TextUnformatted(kHint);
    ImGui::End();
}

void Menu::draw_menu() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(at);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("Ridge Racer 7 - settings (the game is paused)");
    // Close and Quit, top right on every page.
    const ImGuiStyle& st = ImGui::GetStyle();
    const float buttons = ImGui::CalcTextSize("Close (Esc)").x + ImGui::CalcTextSize("Quit the game").x +
                          4 * st.FramePadding.x + st.ItemSpacing.x;
    const float available = ImGui::GetContentRegionAvail().x;
    const float offset = available - buttons;
    if (offset >= ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x + st.ItemSpacing.x)
        ImGui::SameLine(ImGui::GetCursorPosX() + offset);
    if (ImGui::Button("Close (Esc)")) close_asked_ = true;  // tick() closes it, once the frame is built
    if (available >= buttons) ImGui::SameLine();
    if (ImGui::Button("Quit the game")) quit_ = true;
    ImGui::Separator();
    if (ImGui::BeginTabBar("pages")) {
        if (ImGui::BeginTabItem("Controls")) {
            controls_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Display")) {
            display_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Game")) {
            game_page();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

void Menu::controls_page() {
    ImGui::SeparatorText("Controllers");
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (n == 0) ImGui::TextDisabled("None connected: the keyboard plays the DualShock 3.");
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        ImGui::BulletText("%s%s", name ? name : "A controller", i == 0 ? " (plays the DualShock 3)" : "");
    }
    SDL_free(ids);
    ImGui::BeginDisabled();
    bool rumble = false;
    ImGui::Checkbox("Rumble", &rumble);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("(the game never asks for it: it came out before the DualShock 3, and sets no controller's motors)");

    {
        int zone = int(s_.stick_deadzone);
        if (ImGui::SliderInt("Stick dead zone", &zone, 0, 50, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.stick_deadzone = unsigned(zone);
        ImGui::SameLine();
        ImGui::TextDisabled("(how far a stick moves before it steers)");
    }
    ImGui::SeparatorText("The DualShock 3's controls (a controller's sticks are its sticks)");
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 0.28f);
        ImGui::TableSetupColumn("Pressed by (click one to remove it)", ImGuiTableColumnFlags_WidthStretch, 0.57f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.15f);
        ImGui::TableHeadersRow();
        for (unsigned c = 0; c < kControlCount; ++c) {
            ImGui::PushID(int(c));
            if (c == kButtonCount) {  // the stick directions, for keys
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Keys for the sticks");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(control_label(Control(c)));
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t left = capture_until_ > SDL_GetTicks() ? (capture_until_ - SDL_GetTicks() + 999) / 1000 : 0;
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Press a key, a pad button or click... (Esc: cancel, %u s)",
                                   unsigned(left));
            } else {
                auto& list = s_.controls[c];
                if (list.empty()) ImGui::TextDisabled("unused");
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    if (i) ImGui::SameLine();
                    if (ImGui::SmallButton(binding_label(list[i]).c_str())) {
                        list.erase(list.begin() + std::ptrdiff_t(i));
                        controls_changed_ = true;
                        note_.clear();
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(capture_ >= 0);
            if (ImGui::SmallButton("Add")) {
                begin_capture(int(c));
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!note_.empty()) ImGui::TextUnformatted(note_.c_str());
    if (ImGui::Button("Back to the defaults")) {
        s_.controls = default_settings().controls;
        controls_changed_ = true;
        note_.clear();
    }
    ImGui::TextDisabled("The face buttons are where they sit on the DualShock (cross is an Xbox pad's A). LT and RT give L2 and R2");
    ImGui::TextDisabled("their pressure (throttle and brake held part way). An input added to one control moves there from another.");
    ImGui::TextDisabled("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F11 or Alt+Enter: full screen.");
}

void Menu::display_page() {
    bool original = bool(s_.enhanced_display);
    if (ImGui::Checkbox("Original", &original)) set_original_display(s_, original);
    if (original) {
        ImGui::TextWrapped("Resume the game to compare. Untick Original to use your display settings.");
        return;
    }
#if !defined(QILIN_IOS)  // iPadOS: the whole screen, always
    ImGui::SeparatorText("Window");
    bool full = display_.fullscreen();
    if (ImGui::Checkbox("Full screen (F11 or Alt+Enter)", &full)) {
        display_.set_fullscreen(full);
        s_.fullscreen = full;
    }
    {
        const std::string current = s_.monitor.empty() ? "The main display" : s_.monitor;
        if (ImGui::BeginCombo("Display", current.c_str())) {
            if (ImGui::Selectable("The main display", s_.monitor.empty())) {
                s_.monitor.clear();
                display_.move_to("");
            }
            const std::vector<std::string> names = display_.monitors();
            for (size_t i = 0; i < names.size(); ++i) {
                ImGui::PushID(int(i));
                if (ImGui::Selectable(names[i].c_str(), names[i] == s_.monitor)) {
                    s_.monitor = names[i];
                    display_.move_to(names[i]);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
#endif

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
        // With FSR 3 on, the frame between can be FSR 3's own (frame generation: renderer_set_fsr3).
        static const char* const kRates[] = {"60 (original)", "120 (a frame drawn between each two of the game's)", "120 (AMD FSR 3 frame generation)"};
        const bool fsr3 = fsr3_ratio(s_) > 0.0f;
        int rate = fsr3 && s_.fsr3_frame_generation ? 2 : s_.interpolate ? 1 : 0;
        if (ImGui::Combo("Frame rate", &rate, kRates, fsr3 ? 3 : 2))
            s_.interpolate = rate == 1, s_.fsr3_frame_generation = rate == 2, renderer_set_interpolation(s_.interpolate);
        ImGui::TextDisabled(rate == 2 ? "(for a 120 Hz or faster display, with vsync; made from the last two frames, half a frame later)"
                            : rate == 1 ? "(for a 120 Hz or faster display, with vsync; twice the graphics work, half a frame later)"
                                        : "(each of the game's frames as it comes)");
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
        ImGui::TextDisabled(!renderer_fsr3_available() ? "(this graphics device lacks storage images without a format)"
                                                       : "(temporal anti-aliasing of the 3D, the HUD drawn after it)");
    }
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
        ImGui::TextDisabled("Kept for parity with the other recomps: this is an HD game, and its raster is the picture's own lines.");
    } else {
        ImGui::Checkbox("Smooth", &s_.smooth);
        ImGui::SameLine();
    }
    ImGui::Checkbox("Vsync (off: the lowest latency, may tear)", &s_.vsync);
    ImGui::BeginDisabled(!s_.vsync);
    ImGui::Checkbox("Low latency (with vsync: at most one frame waiting)", &s_.low_latency);
    ImGui::EndDisabled();
    ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay);
    if (ImGui::Button("Look at the picture")) peek_ = true;
    ImGui::SameLine();
    ImGui::TextDisabled("(any key or button comes back)");

#if !defined(QILIN_IOS)  // iPadOS: the display's own refresh, no modes to choose
    ImGui::SeparatorText("Refresh rate");
    const bool was_match = s_.match_refresh, was_vrr = s_.variable_refresh;
    ImGui::Checkbox("Fullscreen at a multiple of 60 Hz (120 Hz on a 144 Hz monitor)", &s_.match_refresh);
    ImGui::Checkbox("Variable refresh (G-Sync, FreeSync: on in the driver too)", &s_.variable_refresh);
    if ((was_match != s_.match_refresh || was_vrr != s_.variable_refresh) && display_.fullscreen()) {
        display_.set_picture(picture_of(s_));
        display_.set_fullscreen(true);  // the mode for the new choice
    }
    if (!display_.mode_note().empty()) ImGui::TextWrapped("%s", display_.mode_note().c_str());
#endif

    ImGui::SeparatorText("Enhancements");
    {
        static const char* const kScales[] = {"1x (the game's own, 1920 by 1080)", "2x (3840 by 2160)", "3x (5760 by 3240)", "4x (7680 by 4320)"};
        int at = int(std::clamp(s_.render_resolution, 1u, 4u)) - 1;
        if (ImGui::Combo("Render resolution", &at, kScales, 4)) s_.render_resolution = unsigned(at + 1);
        ImGui::TextDisabled("From the next start. Sharper edges and detail; each step asks a lot more of the graphics card.");
        // The picture's shape (settings.hpp): the game's cameras widened to it, not stretched. Narrower screens than
        // 16:9 (4:3, 16:10) show the game's own 16:9 letterboxed: it has no narrower picture to give.
        static const char* const kAspectNames[] = {"auto", "16:9", "21:9", "32:9"};
        static const char* const kAspects[] = {"Auto (the screen's shape)", "16:9 (the game's)", "21:9 ultrawide (64:27)", "32:9 super ultrawide"};
        int aspect = 1;
        for (int i = 0; i < 4; ++i)
            if (s_.aspect_ratio == kAspectNames[i]) aspect = i;
        if (ImGui::Combo("Aspect ratio", &aspect, kAspects, 4)) s_.aspect_ratio = kAspectNames[aspect];
        ImGui::TextDisabled("From the next start. Wider: the race seen wider, not stretched; 4:3 and 16:10 screens show 16:9.");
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
        if (ImGui::Button("Reset to original")) s_.hud_placement = "original", s_.hud_inset_x = s_.hud_inset_y = 0;
        ImGui::TextDisabled("The race's HUD: each part at its side moves as one; menus and messages in the middle stay there.");
    }

    ImGui::SeparatorText("Graphics device");
    const std::string chosen = s_.gpu.empty() ? "The best one" : s_.gpu;
    if (ImGui::BeginCombo("Device", chosen.c_str())) {
        if (ImGui::Selectable("The best one", s_.gpu.empty())) s_.gpu.clear();
        for (const std::string& name : display_.gpu().usable)
            if (ImGui::Selectable(name.c_str(), name == s_.gpu)) s_.gpu = name;
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("In use: %s. A change takes effect the next time the game starts.", display_.device_name().c_str());
}

void Menu::game_page() {
    ImGui::SeparatorText("Sound");
    int volume = int(s_.volume);
    if (ImGui::SliderInt("Volume", &volume, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.volume = unsigned(volume);
    ImGui::Checkbox("Mute when unfocused", &s_.mute_unfocused);
    {
        // (The devices listed when the menu first shows them: asking the system each frame is slow.)
        static std::vector<std::string> devices = qilin::host::AudioOut::playback_devices();
        const std::string shown = s_.sound_device.empty() ? "The system's default" : s_.sound_device;
        if (ImGui::BeginCombo("Sound device (from the next start)", shown.c_str())) {
            if (ImGui::Selectable("The system's default", s_.sound_device.empty())) s_.sound_device.clear();
            for (const std::string& name : devices)
                if (ImGui::Selectable(name.c_str(), name == s_.sound_device)) s_.sound_device = name;
            ImGui::EndCombo();
        }
    }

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
    combo("Language", s_.language, kLanguageNames.data(), kLanguageLabels.data(), static_cast<int>(kLanguageCount));
    combo("Confirm with", s_.enter_button, kEnter, kEnterLabels, 2);
    name_field("Console's nickname", s_.nickname, 127);
    name_field("User's name", s_.user_name, 63);
    int zone = s_.time_zone;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
    if (ImGui::InputInt("Time zone (minutes from UTC)", &zone, 15, 60)) s_.time_zone = std::clamp(zone, -720, 840);
    ImGui::TextDisabled("-300: New York, 0: London, 540: Tokyo.");

    ImGui::SeparatorText("About");
    ImGui::TextWrapped("Ridge Racer 7 QilinRecomp %s: a static recompilation, the game's own code compiled for this computer.",
                       RIDGERACER7_VERSION);
    ImGui::TextWrapped("Graphics: Vulkan. Window, sound and input: SDL3 (zlib). Menu: Dear ImGui (MIT). SMAA (MIT, Jimenez et al.). "
                       "AMD FidelityFX FSR 1 (MIT).");
    ImGui::TextWrapped("Settings file: %s", qilin::utf8_path(settings_file(folder_)).c_str());
    ImGui::TextWrapped("Saves: %s", qilin::utf8_path(folder_ / "dev_hdd0").c_str());
}

}  // namespace rr7
