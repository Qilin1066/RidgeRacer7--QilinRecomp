// ridgeracer7: the game, recompiled.
//
//   ridgeracer7 <game> [--flash <dev_flash>]
//     <game>: your copy: the disc's folder (the one holding PS3_GAME), or EBOOT.elf
//     --flash: a PS3's system software, for the console's own fonts (the dev_flash folder RPCS3 makes when it
//              installs Sony's system software file). Without it, it is looked for beside the game and in RPCS3's own
//              folder (title.hpp's flash_candidates).
//
// The executable is built from your own copy of the game (tools/build-ridgeracer7.ps1):
// it holds the lifted code of that copy's program, and at start-up checks
// that the program it is given is the one it was lifted from. The program's
// data is read from your copy each time; nothing of the game is in this
// repository.
#include <cstdio>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <tuple>
#include <atomic>
#include <string>
#include <string_view>
#include <utility>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <thread>
#include <vector>

#include "gcm.hpp"
#include "guest_thread.hpp"
#include "kernel_sched.hpp"
#include "machine.hpp"
#include "menu.hpp"
#include "pause.hpp"
#include "settings.hpp"
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>

#include "qilin/host/cache_file.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/pad.hpp"
#include "renderer.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/command_line.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/lifted.hpp"
#include "qilin/rt/report.hpp"
#include "sfo.hpp"
#include "title.hpp"
#include "trace.hpp"
#if defined(QILIN_IOS)
#include <exception>
#include "qilin/host/ios.hpp"
#include "qilin/rt/memory.hpp"
#endif

bool capture_number(std::string_view text, uint64_t& value) {
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    const auto begin = text.find_first_not_of(whitespace);
    if (begin == text.npos) return false;
    text = text.substr(begin, text.find_last_not_of(whitespace) - begin + 1);
    if (text.front() == '+') text.remove_prefix(1);
    if (text.empty()) return false;
    const char* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// Flip numbers from the environment variable, separated by commas.
std::set<uint64_t> flips_asked(const char* variable) {
    std::set<uint64_t> result;
    const char* value = std::getenv(variable);
    if (!value || !*value) return result;
    std::string_view list(value);
    for (;;) {
        const auto separator = list.find(',');
        uint64_t flip = 0;
        if (!capture_number(list.substr(0, separator), flip))
            qilin::rt::fatal("%s: expected comma-separated flip numbers, got \"%s\"", variable, value);
        result.insert(flip);
        if (separator == list.npos) return result;
        list.remove_prefix(separator + 1);
    }
}

bool capture_size(std::string_view text, uint32_t& width, uint32_t& height) {
    const auto separator = text.find('x');
    uint64_t w = 0, h = 0;
    if (separator == text.npos || !capture_number(text.substr(0, separator), w) ||
        !capture_number(text.substr(separator + 1), h) || !w || !h || w > 8192 || h > 8192) return false;
    width = static_cast<uint32_t>(w);
    height = static_cast<uint32_t>(h);
    return true;
}

// A picture as a 32-bit BMP (bottom row first, B, G, R, A), as <what>-<n>.bmp.
bool write_bmp(uint64_t n, std::span<const uint8_t> rgba, uint32_t width, uint32_t height, const char* what = "frame") {
    const std::string name = std::string(what) + "-" + std::to_string(n) + ".bmp";
    constexpr uint32_t header_size = 54;
    constexpr uint32_t max_pixels = (UINT32_MAX - header_size) / 4;
    const uint64_t pixels = uint64_t{width} * height;
    if (pixels == 0 || pixels > max_pixels || rgba.size() < pixels * 4) {
        qilin::rt::log("cannot write %s: invalid or missing %ux%u pixel data", name.c_str(), width, height);
        return false;
    }
    const uint32_t image_size = static_cast<uint32_t>(pixels * 4);
    const uint32_t file_size = header_size + image_size;
    std::string image(file_size, '\0');
    auto* bytes = reinterpret_cast<uint8_t*>(image.data());
    const auto put = [&](size_t at, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
    };
    bytes[0] = 'B';
    bytes[1] = 'M';
    put(2, file_size);
    put(10, header_size);
    put(14, 40);
    put(18, width);
    put(22, height);
    bytes[26] = 1;
    bytes[28] = 32;
    put(34, image_size);
    uint8_t* output = bytes + header_size;
    const size_t stride = size_t{width} * 4;
    for (uint32_t y = height; y-- > 0;) {
        const uint8_t* row = rgba.data() + size_t{y} * stride;
        for (size_t x = 0; x < stride; x += 4) {
            output[x] = row[x + 2];
            output[x + 1] = row[x + 1];
            output[x + 2] = row[x];
            output[x + 3] = row[x + 3];
        }
        output += stride;
    }
    if (!qilin::host::cache_file::write(name, image))
        qilin::rt::fatal("cannot publish capture %s", name.c_str());
    qilin::rt::log("flip %llu written to %s", static_cast<unsigned long long>(n), name.c_str());
    return true;
}

// The controller from the window's gamepad and the keyboard, through the settings' bindings (settings.hpp). `pressed` adds
// buttons a test asks for (RR7_PRESS).
rr7::PadState read_pad(const qilin::host::Display& display, const rr7::ControlTable& controls, uint16_t pressed1, uint16_t pressed2) {
    rr7::HostInput in;
    in.buttons = display.buttons();
    in.key_down = [&](int code) { return display.key_down(code); };
    display.left_stick(in.left_x, in.left_y);
    display.right_stick(in.right_x, in.right_y);
    display.triggers(in.left_trigger, in.right_trigger);
    rr7::PadState pad = rr7::compose(controls, in);
    pad.digital1 |= pressed1, pad.digital2 |= pressed2;
    return pad;
}

// The bindings' table for the window's keys. A key the window system doesn't know by the name the settings give stops the
// game, naming it, rather than leaving the control silently dead.
rr7::ControlTable control_table(const qilin::host::Display& display, const rr7::Settings& settings, const std::filesystem::path& folder) {
    std::vector<std::string> unknown;
    rr7::ControlTable t = rr7::control_table(settings, [&](const std::string& name) { return display.key_code(name.c_str()); }, unknown);
    if (!unknown.empty())
        qilin::rt::fatal("%s: [controls] names a key the window system doesn't know: \"%s\" (SDL's key names: A, 1, Return, Left Shift, Keypad 8...)",
                         qilin::utf8_path(rr7::settings_file(folder)).c_str(), unknown.front().c_str());
    return t;
}

// A development aid: RR7_PRESS=<button>@<flip>[,...] holds a button for six flips from that flip (cross, circle, square,
// triangle, start, select, up, down, left, right, l1, r1, l2, r2), for runs with nobody at the controller.
struct Press {
    uint64_t flip, last;  // held from flip to last, both counted (<button>@<flip>: six flips)
    bool second;
    uint16_t bit;
};
std::vector<Press> presses_asked() {
    std::vector<Press> out;
    const char* list = std::getenv("RR7_PRESS");
    if (!list) return out;
    struct Name {
        const char* name;
        bool second;
        uint16_t bit;
    };
    static constexpr Name kNames[] = {
        {"select", false, 0x01},
        {"start", false, 0x08},
        {"up", false, 0x10},
        {"right", false, 0x20},
        {"down", false, 0x40},
        {"left", false, 0x80},
        {"l2", true, 0x01},
        {"r2", true, 0x02},
        {"l1", true, 0x04},
        {"r1", true, 0x08},
        {"triangle", true, 0x10},
        {"circle", true, 0x20},
        {"cross", true, 0x40},
        {"square", true, 0x80},
    };
    std::string text = list;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(',', at), text.size());
        const std::string item = text.substr(at, end - at);
        at = end + 1;
        const size_t mark = item.find('@');
        bool found = false;
        for (const Name& n : kNames)
            if (mark != std::string::npos && item.substr(0, mark) == n.name) {
                char* end_of_first = nullptr;
                const uint64_t first = std::strtoull(item.c_str() + mark + 1, &end_of_first, 10);
                const uint64_t last = *end_of_first == '-' ? std::strtoull(end_of_first + 1, nullptr, 10) : first + 5;
                if (last < first) qilin::rt::fatal("RR7_PRESS: \"%s\" ends before it starts", item.c_str());
                out.push_back({first, last, n.second, n.bit});
                found = true;
            }
        if (!found) qilin::rt::fatal("RR7_PRESS: \"%s\" is not <button>@<flip> or <button>@<first>-<last>", item.c_str());
    }
    return out;
}

#if defined(QILIN_IOS)
// iPadOS: the app in the background (the display saw it at its last poll). The game is paused as the settings menu pauses
// it (pause.hpp: its frames, vertical blanks and sound held; its clock isn't), nothing is drawn, and it goes on once the app
// is in front again. A pause the menu asked for is left to the menu. The system allows no GPU work in the background, and
// the RSX's thread is held only at its next flip: the GPU's queue is kept here meanwhile, so what the renderer would
// still submit of the frame it is in waits until the app is in front.
bool park_in_background(qilin::host::Display& display, std::mutex& queue) {
    const bool ours = !rr7::pause_requested();
    if (ours) rr7::request_pause(true);
    {
        const std::lock_guard held(queue);
        while (display.in_background()) {
            if (!display.poll()) return false;
            SDL_Delay(50);  // the system suspends the app meanwhile: this runs only on the way out and back
        }
    }
    if (ours) rr7::request_pause(false);
    return true;
}

// iPadOS and iOS: started by main at the end of this file, which finds the game's folder in the app's Documents.
static int run_game(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    using qilin::rt::fatal;
    rr7::report_uncaught();  // (an exception nothing catches: said, in the log too)
    // Windows: the arguments in UTF-8 from the UTF-16 command line, not the ANSI code page (a game folder named in
    // Japanese, or one with accents the code page lacks).
    const qilin::CommandLine command_line(argc, argv);
    argc = command_line.count();
    argv = command_line.values();
    if (argc != 2 && !(argc == 4 && std::strcmp(argv[2], "--flash") == 0)) {
        std::fprintf(stderr, "usage: ridgeracer7 <game> [--flash <dev_flash>]   (<game>: the disc's folder, the one holding PS3_GAME, or the decrypted EBOOT.elf)\n");
        return 2;
    }
    // The host layer's fatal errors (Vulkan, SDL, the sound device) go through rt::fatal: into the log too.
    qilin::host::set_fatal_handler([](const char* message) { qilin::rt::fatal("%s", message); });
    const auto files = qilin::find_game(qilin::native_path(argv[1]));
    if (!files) fatal("%s", files.error().c_str());
    const auto elf = qilin::load_game_elf(*files);
    if (!elf) fatal("%s", elf.error().c_str());
    if (elf->sha256() != qilin::rt::kLiftedFrom) {
        // Named when known (the USA and the Japanese discs are different programs: one built from either plays only it).
        const auto named = [](std::string_view sha256) {
            const qilin::KnownBuild* known = qilin::known_build(sha256);
            if (!known) return std::string("another copy");
            const std::string_view d = known->name;
            return std::string(d.substr(0, d.find(':')));
        };
        fatal("This game was built from %s, but %s is %s's program (SHA-256 %s; the build's is %s). Build again from this copy.",
              named(qilin::rt::kLiftedFrom).c_str(), qilin::utf8_path(files->elf).c_str(), named(elf->sha256()).c_str(), elf->sha256().c_str(),
              qilin::rt::kLiftedFrom);
    }
    // The disc's data files: without one the game asks for it forever behind a black window (GitHub issue 2).
    if (!files->usrdir.empty())
        if (const std::string problems = qilin::check_disc_files(files->usrdir); !problems.empty()) fatal("%s", problems.c_str());
    // The disc's description of the game: the system hands parts of it to the game.
    rr7::GameInfo info;
    info.usrdir = files->usrdir;
    if (argc == 4) {
        info.flash = qilin::native_path(argv[3]);
        if (!std::filesystem::is_directory(info.flash / "data" / "font")) fatal("%s holds no data/font folder: it is not a PS3's system software", argv[3]);
    } else {
        // Beside the game, then RPCS3's own folder, then the data folder (title.hpp's flash_candidates).
        info.flash = qilin::find_flash(*files);
    }
#if !defined(QILIN_IOS)  // (an iPad runs one copy of an app, in a folder of its own)
    // One copy of the game to a data folder (paths.hpp; Billy Hatcher's), taken before the log is turned over. (Test runs
    // side by side give each its own folder: RIDGERACER7_SAVE_DIR.)
    if (!qilin::host::lock_user_folder(3000)) {
        const std::string text = "Ridge Racer 7 is already running with the data folder " + qilin::utf8_path(qilin::host::user_folder()) +
                                 ". Close it first: two copies would overwrite each other's saves and settings.";
        std::fprintf(stderr, "ridgeracer7: %s\n", text.c_str());
        if (!std::getenv("RR7_QUIET")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Ridge Racer 7", text.c_str(), nullptr);
        return 3;
    }
#endif
    info.hdd = qilin::host::user_folder() / "dev_hdd0";
    {
        std::error_code error;
        std::filesystem::create_directories(info.hdd / "game", error);
        if (error) fatal("can't create %s: %s", qilin::utf8_path(info.hdd / "game").c_str(), error.message().c_str());
    }
    // The settings file (ridgeracer7.ini), in the data folder with the saves; the console's settings the game reads from it.
    const std::filesystem::path data_folder = qilin::host::user_folder();
    // The log, beside the console's: ridgeracer7.log in the data folder for this run (F9's capture takes it), and
    // ridgeracer7.old.log the run before, so that starting the game again after a crash doesn't lose what the crash said.
    {
        const std::filesystem::path log = data_folder / "ridgeracer7.log";
        std::error_code ec;
        std::filesystem::rename(log, data_folder / "ridgeracer7.old.log", ec);
        // (By its wide name on Windows: a narrow one is read in the code page, and a user's folder may be outside it.)
        if (std::FILE* f = qilin::open_file(log, "w")) qilin::rt::set_log_file(f);  // open until the process ends
        else std::fprintf(stderr, "ridgeracer7: the log %s can't be written: only here\n", qilin::utf8_path(log).c_str());
    }
    rr7::run_above_background();  // (Windows: above the machine's other programs; RR7_PRIORITY=normal leaves it)
    std::vector<std::string> settings_problems;  // lines of the file that didn't read (shown once the window is up)
    static rr7::Settings settings = rr7::load_settings(data_folder, &settings_problems);
    rr7::set_console_settings(rr7::console_of(settings));
    rr7::renderer_set_anisotropy(settings.anisotropy);
    rr7::renderer_set_render_scale(settings.render_resolution);
    {
        std::error_code ec;  // (where texture packs go, made for the player to find)
        std::filesystem::create_directories(data_folder / "textures" / "load", ec);
    }
    if (files->sfo.empty()) fatal("%s: no PARAM.SFO was found for this copy (give the disc's folder, the one holding PS3_GAME)", argv[1]);
    const auto sfo = qilin::Sfo::load(files->sfo);
    if (!sfo) fatal("%s", sfo.error().c_str());
    info.title_id = sfo->text("TITLE_ID").value_or("");
    info.parental_level = sfo->number("PARENTAL_LEVEL").value_or(0);
    if (info.title_id.empty()) fatal("%s names no title id", qilin::utf8_path(files->sfo).c_str());
    // A development aid: RR7_QUIET=1 runs with no window (headless), no sound and no controller but RR7_PRESS's, so that a
    // test run disturbs nobody at the computer. Its dialogs must be answered by RR7_ANSWER.
    const bool quiet = std::getenv("RR7_QUIET") != nullptr;
    if (quiet && !std::getenv("RR7_ANSWER")) fatal("RR7_QUIET needs RR7_ANSWER: with no window, nobody can answer the system's dialogs");
    // The game's sound, to the host's output (none headless): opened by the mixer's thread when the game starts its sound
    // library. The mixer paces itself by it and is held there while the settings menu pauses the game (audio.cpp).
    if (quiet) rr7::set_audio_output(nullptr);
    else rr7::set_audio_output([device = settings.sound_device] { return std::make_unique<qilin::host::AudioOut>(48000, device); });
    rr7::set_audio_volume(settings.volume, false);
    // The window, on this thread (the window system wants its events here); the game on a thread of its own.
    namespace host = qilin::host;
    host::Display::Options o;
    o.title = "Ridge Racer 7";
    o.width = 1280, o.height = 720;
    // A development aid: RR7_SHOWN_SIZE=<w>x<h> sizes the picture a headless run shows (as a window that size would), and
    // RR7_SAVE_SHOWN=<n>[,<n>...] writes it, as shown (scaled, SMAA, FSR, the look), to shown-<n>.bmp after the nth flip.
    if (const char* size = std::getenv("RR7_SHOWN_SIZE"); quiet && size) {
        if (!capture_size(size, o.width, o.height)) fatal("RR7_SHOWN_SIZE is <width>x<height>, not \"%s\"", size);
    }
    o.headless = quiet;
    o.fullscreen = settings.fullscreen && !quiet;
    o.monitor = settings.monitor;
    o.picture = rr7::picture_of(settings);
    host::Gpu::prefer(settings.gpu);
    host::Display display(o);
    qilin::rt::log("graphics device: %s", display.device_name().c_str());
    {
        // The picture's shape (settings.hpp: aspect_ratio; auto, the screen's: its monitor's desktop, or a headless run's
        // picture), before the renderer starts and the game reads its cameras' (machine.hpp).
        float screen = static_cast<float>(o.width) / static_cast<float>(o.height);
        if (SDL_Window* window = static_cast<SDL_Window*>(display.sdl_window()))
            if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window)); mode && mode->w > 0 && mode->h > 0)
                screen = static_cast<float>(mode->w) / static_cast<float>(mode->h);
        const float wide = rr7::widescreen_factor(settings, screen);
        rr7::renderer_set_widescreen(wide);
        rr7::set_aspect_patch(wide);
        if (wide > 1.0f) qilin::rt::log("widescreen: the picture %.4g times as wide as the game's 16:9 (aspect_ratio %s)", wide, settings.aspect_ratio.c_str());
    }
    static std::mutex queue;  // the GPU's queue: the renderer's draws and the window's presentation take turns on it
    // (The window takes it only while it uses the queue, not while it waits for the screen: the RSX's thread, flushing the
    // game's next frame, would otherwise wait a refresh for the window's present each frame, on top of the game's own
    // pacing to the vertical blank.)
    display.set_queue_lock(&queue);
    rr7::renderer_start(display.gpu(), queue, data_folder);  // (its pipelines recorded there, made ahead at the next start)
    // The settings menu (F1 or Esc), over the game; none headless.
    rr7::Menu menu(display, settings, data_folder, queue);
    if (!settings_problems.empty()) {
        std::string text;
        for (const std::string& line : settings_problems) text += (text.empty() ? "" : "\n") + line;
        menu.notify(text);
    }
    rr7::ControlTable controls = quiet ? rr7::ControlTable{} : control_table(display, settings, data_folder);
    // Each flip's picture, kept for the window until it is shown.
    static std::mutex frame_mutex;
    static std::vector<uint8_t> frame;
    static uint32_t frame_width = 0, frame_height = 0;
    static int gpu_frame = -1;  // the last flip's picture, when the renderer keeps it on the GPU
    // F9's pictures: the game's last, as RR7_SAVE_FRAME writes it.
    menu.set_frame_source([](std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
        const std::lock_guard lock(frame_mutex);
        if (gpu_frame >= 0) rr7::renderer_frame_pixels(gpu_frame, rgba);
        else rgba = frame;
        width = frame_width, height = frame_height;
        return !rgba.empty() && rgba.size() >= size_t{width} * height * 4;
    });
    static std::atomic<uint64_t> flips{0};
    // Pictures handed to the window (flips, and interpolated frames between them), and a flip's held back until half a
    // frame after the interpolated frame before it was handed over (renderer_set_interpolation): its number on the GPU, its
    // size, when it is due.
    static std::atomic<uint64_t> pictures{0};
    // The latest guest flip represented by each picture slot.
    static uint64_t frame_flip = 0, held_flip = 0;
    static int held_frame = -1;
    static uint32_t held_width = 0, held_height = 0;
    static std::chrono::steady_clock::time_point held_due{}, between_at{}, last_flip{};
    static std::chrono::steady_clock::duration flip_period = std::chrono::microseconds(16683);
    // A development aid: RR7_SAVE_FRAME=<n>[,<n>...] writes the nth flip's picture to frame-<n>.bmp in the current folder.
    static std::set<uint64_t> save_frames = flips_asked("RR7_SAVE_FRAME");
    if (save_frames.contains(0)) fatal("RR7_SAVE_FRAME: the first flip is 1");
    std::set<uint64_t> save_shown = flips_asked("RR7_SAVE_SHOWN");
    if (!quiet && !save_shown.empty()) fatal("RR7_SAVE_SHOWN requires RR7_QUIET=1");
    const char* seconds = std::getenv("RR7_SECONDS");
    uint64_t run_seconds = 0;
    if (seconds && !capture_number(seconds, run_seconds)) fatal("RR7_SECONDS: expected whole seconds, got \"%s\"", seconds);
    rr7::set_present_sink([](const rr7::Frame& f) {
        {
            const std::lock_guard lock(frame_mutex);
            const auto now = std::chrono::steady_clock::now();
            if (f.between) {
                // An interpolated frame: shown now (a flip still held is passed by), the flip after it held back.
                held_frame = -1;
                gpu_frame = f.gpu_frame, frame.clear();
                frame_width = f.width, frame_height = f.height;
                frame_flip = flips.load();
                ++pictures, between_at = now;
                if (save_frames.contains(flips + 1)) {
                    std::vector<uint8_t> pixels;
                    rr7::renderer_frame_pixels(f.gpu_frame, pixels);
                    write_bmp(flips + 1, pixels, f.width, f.height, "between");
                }
                return;
            }
            // (The game's frames' period, from flip to flip, for the half of it a flip is held.)
            if (last_flip != std::chrono::steady_clock::time_point{})
                flip_period = std::clamp<std::chrono::steady_clock::duration>(now - last_flip, std::chrono::milliseconds(8), std::chrono::milliseconds(50));
            last_flip = now;
            const uint64_t n = flips.load() + 1;  // only this sink advances the flip counter
            if (!f.rgba && now - between_at < flip_period) {
                held_frame = f.gpu_frame, held_width = f.width, held_height = f.height, held_due = between_at + flip_period / 2;
                held_flip = n;
            } else {
                // (A picture on the GPU is kept as its number: the window shows it from there.)
                if (f.rgba) frame.assign(f.rgba, f.rgba + size_t{f.width} * f.height * 4);
                else frame.clear();
                gpu_frame = f.gpu_frame;
                frame_width = f.width, frame_height = f.height;
                frame_flip = n;
                held_frame = -1;
                ++pictures;
            }
            flips.store(n);
            if (n == 1 || n % 600 == 0) qilin::rt::log("flip %llu: %ux%u", static_cast<unsigned long long>(n), f.width, f.height);
            if (save_frames.contains(n)) {
                std::vector<uint8_t> pixels;
                if (!f.rgba) rr7::renderer_frame_pixels(f.gpu_frame, pixels);
                const bool written = f.rgba ? write_bmp(n, {f.rgba, size_t{f.width} * f.height * 4}, f.width, f.height)
                                            : write_bmp(n, pixels, f.width, f.height);
                if (written) save_frames.erase(n);
            }
        }
        // The RSX's thread is held here, its picture handed over, while the settings menu pauses the game (pause.hpp).
        rr7::hold_while_paused(rr7::HoldPoint::flip);
    });
    static rr7::GameInfo game_info = std::move(info);
    static const qilin::Elf* program = &*elf;
    // The game's first thread, on a stack of kGuestStackBytes (this thread, the window's, runs none of its code).
    rr7::GuestThread([] {
        rr7::run(*program, {qilin::rt::kLiftedFunctions, qilin::rt::kLiftedFunctionCount}, {qilin::rt::kLiftedSpuPrograms, qilin::rt::kLiftedSpuProgramCount}, std::move(game_info));
    }).detach();
    // Until the game's first flip, black.
    const uint8_t black[4] = {0, 0, 0, 255};
    display.present(1, 1, black, 16.0f / 9.0f, 1080);
    uint64_t shown = 0;
    int shown_gpu = -1;
    std::vector<uint8_t> picture;
    const std::vector<Press> presses = presses_asked();
    uint32_t width = 0, height = 0;
    // A development aid: RR7_SECONDS=<n> ends the run after n seconds, writing the last flip's picture (frame-0.bmp) and
    // where the renderer's time went.
    const auto run_started = std::chrono::steady_clock::now();
    // A thread that only watches, as the other recomps have: it says in the log when the game shows no new frame for
    // 10 s while not paused (stuck, or a long load), when this loop (input, the menu, presenting) stops for 5 s, and
    // when each goes again. It changes nothing: the log is for working out what happened.
    static std::atomic<uint64_t> main_passes{0};
    static std::atomic<bool> in_dialog{false};  // (a dialog of the system's holds this loop and the game: not stuck)
    std::thread([] {
        uint64_t seen_flips = flips.load(), seen_passes = main_passes.load();
        unsigned game_still = 0, main_still = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const bool held = rr7::pause_requested() || in_dialog.load();
            if (const uint64_t f = flips.load(); f != seen_flips || held) {
                if (game_still >= 10) qilin::rt::log("watchdog: the game shows frames again, after %u s without a new one", game_still);
                seen_flips = f, game_still = 0;
            } else if (++game_still == 10) {
                qilin::rt::log("watchdog: the game has shown no new frame for 10 s (stuck, or a long load), at flip %llu", static_cast<unsigned long long>(f));
            }
            if (const uint64_t p = main_passes.load(); p != seen_passes || in_dialog.load()) {
                if (main_still >= 5) qilin::rt::log("watchdog: the main loop runs again, after %u s stopped", main_still);
                seen_passes = p, main_still = 0;
            } else if (++main_still == 5) {
                qilin::rt::log("watchdog: the main loop (input, the menu, presenting) has been stopped for 5 s");
            }
        }
    }).detach();
    const auto show_gpu = [&](int slot, bool new_picture) {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t gpu_width = 0, gpu_height = 0;
        const std::lock_guard frames(rr7::renderer_frames_mutex());
        rr7::renderer_frame_image(slot, image, view, gpu_width, gpu_height);
        return display.present_image(image, view, gpu_width, gpu_height, 16.0f / 9.0f, gpu_height, new_picture);
    };
    while (display.poll()) {
        main_passes.fetch_add(1, std::memory_order_relaxed);
#if defined(QILIN_IOS)
        if (display.in_background()) {
            if (!park_in_background(display, queue)) break;
            continue;
        }
#endif
        menu.tick();
        if (menu.quit_requested()) {
            qilin::rt::log("quit from the settings menu");
            menu.finish_pending_capture();
            std::fflush(nullptr);
            rr7::exit_process(0);
        }
        if (menu.take_controls_changed()) controls = control_table(display, settings, data_folder);
        // Full screen as last left (F11, Alt+Enter), kept for the next start.
        if (display.take_fullscreen_changed() && display.fullscreen() != settings.fullscreen) {
            settings.fullscreen = display.fullscreen();
            if (!rr7::save_settings(data_folder, settings)) qilin::rt::log("the settings can't be saved");
        }
        // The sound's volume as the settings have it, silent while another window has the keyboard if they ask.
        rr7::set_audio_volume(settings.volume, settings.mute_unfocused && !display.focused());
        display.set_stick_deadzone(settings.stick_deadzone);
        rr7::renderer_set_anisotropy(settings.anisotropy);
        rr7::renderer_set_original_display(bool(settings.enhanced_display));
        rr7::renderer_set_interpolation(settings.interpolate);
        rr7::renderer_set_fsr3(rr7::fsr3_ratio(settings), static_cast<float>(settings.sharpness) / 100.0f, settings.fsr3_frame_generation);
        {
            float across = 0.0f, down = 0.0f;  // (where the HUD goes: the menu changes it as it shows)
            rr7::hud_insets(settings, across, down);
            rr7::renderer_set_hud(settings.hud == "middle" ? 1u : settings.hud == "stretched" ? 2u : 0u, across, down);
        }
        rr7::renderer_set_texture_packs(settings.texture_packs ? data_folder / "textures" / "load" : std::filesystem::path{},
                                        settings.dump_textures ? data_folder / "textures" / "dump" : std::filesystem::path{});
        const auto elapsed = std::chrono::steady_clock::now() - run_started;
        if (seconds && static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count()) >= run_seconds) {
            const std::lock_guard lock(frame_mutex);
            if (gpu_frame >= 0) rr7::renderer_frame_pixels(gpu_frame, frame);
            if (!frame.empty()) write_bmp(0, frame, frame_width, frame_height);
            rr7::renderer_report();
            rr7::profile_report();
            rr7::spu_report();
            rr7::rsx_report();
            rr7::trace::write();
            qilin::rt::log("stopped: RR7_SECONDS's %s seconds are over, at flip %llu", seconds, static_cast<unsigned long long>(flips.load()));
            std::fflush(nullptr);
            menu.finish_pending_capture();
            if (!save_frames.empty()) qilin::rt::log("RR7_SAVE_FRAME: %zu requested flips not saved", save_frames.size());
            if (!save_shown.empty()) qilin::rt::log("RR7_SAVE_SHOWN: %zu requested pictures not saved", save_shown.size());
            rr7::exit_process(save_frames.empty() && save_shown.empty() ? EXIT_SUCCESS : EXIT_FAILURE);
        }
        {
            uint16_t pressed1 = 0, pressed2 = 0;
            const uint64_t now = flips;
            for (const Press& p : presses)
                if (now >= p.flip && now <= p.last) (p.second ? pressed2 : pressed1) |= p.bit;
            if (quiet || menu.is_open()) {  // (the menu's input isn't the game's)
                rr7::PadState pad;
                pad.digital1 = pressed1, pad.digital2 = pressed2;
                rr7::set_pad_state(pad);
            } else {
                rr7::set_pad_state(read_pad(display, controls, pressed1, pressed2));
            }
        }
        // A dialog of the system's that asks the player something: a message box of the host's, over the window.
        {
            std::string text;
            uint32_t buttons = 0;
            // A development aid: RR7_ANSWER=<1 yes or OK, 2 no, 3 back> answers the system's dialogs without showing them.
            static const char* const answer = std::getenv("RR7_ANSWER");
            if (answer && rr7::take_dialog(text, buttons)) {
                rr7::answer_dialog(std::atoi(answer));
            } else if (!answer && rr7::take_dialog(text, buttons)) {
                const SDL_MessageBoxButtonData yes_no[] = {{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Yes"}, {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 2, "No"}};
                const SDL_MessageBoxButtonData ok[] = {{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 1, "OK"}};
                SDL_MessageBoxData box{};
                box.flags = SDL_MESSAGEBOX_INFORMATION;
                box.window = static_cast<SDL_Window*>(display.sdl_window());
                box.title = "Ridge Racer 7";
                box.message = text.c_str();
                box.numbuttons = buttons == 1 ? 2 : 1;
                box.buttons = buttons == 1 ? yes_no : ok;
                int chosen = -1;
                in_dialog = true;
                const bool shown_box = SDL_ShowMessageBox(&box, &chosen);
                in_dialog = false;
                if (!shown_box) qilin::rt::fatal("the host can't show the system's dialog: %s", SDL_GetError());
                rr7::answer_dialog(chosen < 0 ? 3 : chosen);
            }
        }
        // A development aid: RR7_CAPTURE=<n> captures as F9 does from the nth flip (headless too: its frames as they come).
        static const uint64_t capture_at = [] { const char* v = std::getenv("RR7_CAPTURE"); return v ? std::strtoull(v, nullptr, 10) : 0; }();
        static bool captured = false;
        if (capture_at && !captured && flips >= capture_at) captured = true, menu.request_capture();
        if (quiet && save_shown.empty()) {
            static uint64_t seen = 0;
            if (const uint64_t now = flips; now != seen) seen = now, menu.frame_shown();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (menu.is_open()) display.pause_frame_times();  // the pause isn't a frame time
        {
            // (A flip held back after an interpolated frame, once due.)
            const std::lock_guard lock(frame_mutex);
            if (held_frame >= 0 && std::chrono::steady_clock::now() >= held_due) {
                gpu_frame = held_frame;
                frame.clear();
                frame_width = held_width;
                frame_height = held_height;
                frame_flip = held_flip;
                held_frame = -1;
                ++pictures;
            }
        }
        if (pictures != shown) {
            int on_gpu = -1;
            uint64_t candidate, candidate_flip;
            {
                const std::lock_guard lock(frame_mutex);
                on_gpu = gpu_frame;
                if (on_gpu < 0) picture = frame;
                width = frame_width, height = frame_height;
                candidate = pictures;
                candidate_flip = frame_flip;
            }
            const bool presented = on_gpu >= 0 ? show_gpu(on_gpu, true) :
                display.present(width, height, picture.data(), 16.0f / 9.0f, height);
            if (!presented) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            shown = candidate;
            shown_gpu = on_gpu;
            menu.frame_shown();  // (F9: a capture takes it)
            // (The first picture shown at or after each flip asked for: the window shows the newest, so may pass one by.)
            if (quiet && !save_shown.empty() && candidate_flip >= *save_shown.begin()) {
                const std::vector<uint8_t> pixels = display.read_back();
                for (auto it = save_shown.begin(); it != save_shown.end() && *it <= candidate_flip;) {
                    if (!write_bmp(*it, pixels, o.width, o.height, "shown")) break;
                    it = save_shown.erase(it);
                }
            }
        } else if (shown_gpu >= 0) {
            show_gpu(shown_gpu, false);
        } else {
            display.present_again();
        }
    }
    qilin::rt::log("the window was closed");
    menu.finish_pending_capture();
    rr7::exit_process(0);
}

#if defined(QILIN_IOS)
// iPadOS and iOS: SDL's own main starts UIKit and calls this file's main (renamed SDL_main by SDL_main.h) on the main
// thread. docs/platforms.md, the iPad.
#include <SDL3/SDL_main.h>

namespace {

namespace ios = qilin::host::ios;
namespace fs = std::filesystem;

// The PS3's memory is 4 GiB of address space reserved in one piece (runtime/include/qilin/rt/memory.hpp), of which the
// game fills about half a gigabyte. Whether an iPad gives an app that much without the Extended Virtual Addressing
// entitlement isn't known (docs/platforms.md, the iPad); the kit asks for it (tools/player-kit/ios/QilinGame.entitlements),
// and a free Apple ID can't sign an app with it. Tried first, and given back: without it nothing else can work.
// `backed`: also that memory can be had inside it where the game's is (its program and heap low down, the RSX's
// memory at 0xC0000000), written and read back.
bool address_space_granted(bool backed) {
    qilin::rt::AddressSpace probe;
    if (!probe.base()) return false;
    if (!backed) return true;
    for (const uint32_t at : {0x00010000u, 0xC0000000u}) {
        constexpr uint32_t kBytes = 16u << 20;
        if (!probe.commit(at, kBytes)) return false;
        uint8_t* p = probe.base() + at;
        p[0] = 0x52, p[kBytes - 1] = 0x37;
        if (p[0] != 0x52 || p[kBytes - 1] != 0x37) return false;
    }
    return true;
}
constexpr const char* kNoAddressSpace =
    "This iPad didn't give the game the 4 GB of address space the PS3's memory needs (it is reserved in one piece, as on a "
    "computer, though only what the game uses is ever filled). iPadOS allows an app more address space with Apple's "
    "Extended Virtual Addressing capability, which the game asks for. Apple may let only a paid Apple Developer Program "
    "membership sign an app with it, so with a free Apple ID the Mac app may have installed the game without it. If so, "
    "choose a paid team in the Mac app and Play on iPad again. If it was signed with it, this iPad can't run the game.";

// The game's folder: there's no command line, so it's the one folder in the app's Documents that holds the game (the disc's
// folder, holding PS3_GAME, as title.hpp's find_game takes it), where the Mac app's "Play on iPad" copies it and the Files
// app shows it (On My iPad, Ridge Racer 7). The data folder (qilin) and a dev_flash there aren't candidates. None, or more
// than one: a message saying what to do, with "Check again". Empty in the self test.
fs::path game_in_documents() {
    const fs::path folder = ios::documents();
    for (;;) {
        std::vector<fs::path> found;
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = qilin::utf8_path(it->path().filename());
            // (Not "._" files and the like: the Mac's resource forks, made by some copies.)
            if (name.empty() || name[0] == '.' || name == "qilin" || name == "dev_flash" || !it->is_directory(ec)) continue;
            if (qilin::find_game(it->path())) found.push_back(it->path());
        }
        std::sort(found.begin(), found.end());
        if (found.size() == 1) return found[0];
        std::string text;
        if (found.empty()) {
            text = "No game here yet. Ridge Racer 7 is built from your own copy: put your game folder (the one holding PS3_GAME, with "
                   "the EBOOT.elf RPCS3 decrypts beside EBOOT.BIN in PS3_GAME/USRDIR) in this app's folder. The Mac app's \"Play on "
                   "iPad\" copies it there; or use the Files app (On My iPad, Ridge Racer 7). Then press Check again.";
        } else {
            text = "There's more than one game folder in this app's folder:";
            for (const fs::path& f : found) text += " " + qilin::utf8_path(f.filename()) + ",";
            text.back() = '.';
            text += " Leave only one there (the Files app: On My iPad, Ridge Racer 7), then press Check again.";
        }
        if (ios::self_test()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: no game: %s\n", text.c_str());
            return {};
        }
        if (!ios::ask(found.empty() ? "No game" : "More than one game", text.c_str(), "Check again", "Quit")) rr7::exit_process(0);
    }
}

// The console's fonts (title.hpp's find_flash: on the iPad, Documents/<the game's folder>/dev_flash or Documents/dev_flash),
// asked for until they are there: the game can't start without them.
void wait_for_fonts(const fs::path& game) {
    for (;;) {
        const auto files = qilin::find_game(game);
        if (!files) qilin::rt::fatal("%s", files.error().c_str());
        if (!qilin::find_flash(*files).empty()) return;
        if (!ios::ask("The PS3's fonts", qilin::how_to_get_fonts().c_str(), "Check again", "Quit")) rr7::exit_process(0);
    }
}

std::string g_program, g_game;
char* g_args[3];

}  // namespace

int main(int argc, char** argv) {
    ios::start();
    qilin::rt::set_fatal_hook(ios::show_fatal);
    const bool space = address_space_granted(ios::self_test());
    if (ios::self_test()) {
        std::fprintf(stderr, "QILIN_IOS_SELFTEST: the guest's 4 GiB of address space: %s\n", space ? "reserved, memory backed in it" : "refused");
    } else if (!space) {
        ios::tell("Not enough address space", kNoAddressSpace);
        rr7::exit_process(1);
    }
    const fs::path game = game_in_documents();
    // The window's thread on a stack as large as a desktop's (iOS gives the main thread 1 MB; the game's own threads are
    // GuestThreads of 8 MB already). The self test's window and drawing run there too, as the game's would.
    constexpr size_t kStack = 8u << 20;
    if (ios::self_test()) return ios::run_on_big_stack([](void*) { return ios::self_test_display(); }, nullptr, kStack);
    wait_for_fonts(game);
    g_program = argc > 0 && argv[0] ? argv[0] : "ridgeracer7";
    g_game = qilin::utf8_path(game);
    g_args[0] = g_program.data(), g_args[1] = g_game.data(), g_args[2] = nullptr;
    return ios::run_on_big_stack(
        [](void*) {
            try {
                return run_game(2, g_args);
            } catch (const std::exception& e) {  // nothing may be thrown past the stack's switch
                qilin::rt::fatal("%s", e.what());
            } catch (...) {
                qilin::rt::fatal("an exception nobody caught");
            }
        },
        nullptr, kStack);
}
#endif
