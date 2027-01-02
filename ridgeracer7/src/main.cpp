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
#include <cerrno>
#include <csignal>
#include <charconv>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <iterator>
#include <cmath>
#include <tuple>
#include <atomic>
#include <string>
#include <utility>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

#include "computer.hpp"
#include "disturb.hpp"
#include "documents_game.hpp"
#include "freeze_watch.hpp"
#include "gcm.hpp"
#include "graphics_care.hpp"
#include "guest_thread.hpp"
#include "heap_guard.hpp"
#include "kernel.hpp"
#include "kernel_sched.hpp"
#include "last_stop.hpp"
#include "stop_state.hpp"
#include "test_driver.hpp"
#include "machine.hpp"
#include "menu.hpp"
#include "pad_words_said.hpp"
#include "pause.hpp"
#include "phone.hpp"
#include "read_ahead.hpp"
#include "save_files.hpp"
#include "save_screens.hpp"
#include "settings.hpp"
#include "sound_calls.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/host/capture.hpp"
#include <SDL3/SDL.h>

#include "qilin/host/display.hpp"
#include "qilin/host/file_worker.hpp"
#include "qilin/host/pad.hpp"
#include "qilin/host/quit_request.hpp"
#include "qilin/host/screen_rest.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/host/writes_under_way.hpp"
#include "renderer.hpp"
#include "interpolation_cadence.hpp"
#include "interpolation_ease.hpp"
#include "let_go.hpp"
#include "picture_schedule.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/player_language.hpp"
#include "qilin/host/picture_rate.hpp"
#include "qilin/command_line.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/lifted.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"
#include "sfo.hpp"
#include "title.hpp"
#include "trace.hpp"
#include "two_players.hpp"
#include "usb_wheel.hpp"
#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

#if defined(QILIN_IOS)
#include <exception>
#include "qilin/host/ios.hpp"
#include "qilin/rt/memory.hpp"
#endif

std::optional<uint64_t> unsigned_number(std::string_view text) {
    uint64_t value = 0;
    const char* const end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    return value;
}

// Flip numbers from the environment variable `variable`, separated by commas (RR7_SAVE_FRAME, RR7_SAVE_SHOWN).
std::set<uint64_t> flips_asked(const char* variable) {
    std::set<uint64_t> s;
    const char* text = std::getenv(variable);
    if (!text) return s;
    std::string_view remaining(text);
    while (!remaining.empty()) {
        const size_t comma = remaining.find(',');
        const auto flip = unsigned_number(remaining.substr(0, comma));
        if (!flip) qilin::rt::fatal("%s: invalid flip number in \"%s\"", variable, text);
        s.insert(*flip);
        if (comma == remaining.npos) break;
        remaining.remove_prefix(comma + 1);
    }
    return s;
}
std::atomic<unsigned> g_pairs_wanted{0};  // RR7_DRIVER's: of the next flips so many written as RR7_SAVE_FRAME's are

// A whole number from the environment variable `variable` (RR7_SECONDS, RR7_CAPTURE), or `otherwise` if it isn't set. A
// value that isn't one stops the run, naming it: read as 0, RR7_SECONDS's run ended at once and RR7_CAPTURE's never came.
uint64_t number_asked(const char* variable, uint64_t otherwise) {
    const char* text = std::getenv(variable);
    if (!text) return otherwise;
    const auto n = unsigned_number(text);
    if (!n) qilin::rt::fatal("%s is a whole number, not \"%s\"", variable, text);
    return *n;
}

// A picture as a 32-bit BMP (bottom row first, B, G, R, A), as <what>-<n>.bmp.
void write_bmp(uint64_t n, std::span<const uint8_t> rgba, uint32_t width, uint32_t height, const char* what = "frame") {
    char name[64];
    std::snprintf(name, sizeof name, "%s-%llu.bmp", what, static_cast<unsigned long long>(n));
    const uint64_t pixels = uint64_t{width} * height;
    constexpr uint32_t kHeader = 54;
    if (!pixels || pixels > (UINT32_MAX - kHeader) / 4 || rgba.size() != pixels * 4) {
        qilin::rt::log("flip %llu can't be written to %s: no complete picture", static_cast<unsigned long long>(n), name);
        return;
    }
    const auto image = static_cast<uint32_t>(rgba.size());
    uint8_t header[kHeader] = {'B', 'M'};
    const auto put = [&](size_t at, uint32_t v) { for (unsigned i = 0; i < 4; ++i) header[at + i] = static_cast<uint8_t>(v >> (8 * i)); };
    put(2, kHeader + image), put(10, kHeader), put(14, 40), put(18, width), put(22, height);
    header[26] = 1, header[28] = 32;
    put(34, image);
    std::vector<uint8_t> row(size_t{width} * 4);
    const bool written = qilin::host::replace_capture(name, [&](std::FILE* f) {
        if (std::fwrite(header, 1, sizeof header, f) != sizeof header) return false;
        for (uint32_t y = height; y-- > 0;) {
            const uint8_t* p = rgba.data() + size_t{y} * row.size();
            for (size_t x = 0; x < row.size(); x += 4) {
                row[x] = p[x + 2], row[x + 1] = p[x + 1], row[x + 2] = p[x], row[x + 3] = p[x + 3];
            }
            if (std::fwrite(row.data(), 1, row.size(), f) != row.size()) return false;
        }
        return true;
    });
    if (!written) {
        qilin::rt::log("flip %llu can't be written to %s", static_cast<unsigned long long>(n), name);
        return;
    }
    qilin::rt::log("flip %llu written to %s", static_cast<unsigned long long>(n), name);
}

// RR7_SAVE_FRAME's pictures, each written by a thread of its own and waited for before the process ends. They were written
// on the RSX's thread under the frame's lock, so a slow disk held the game's flips (and the timed run's end, the watchdog
// saying the main loop stopped for 5 s) for as long as the write took.
std::mutex g_saves_mutex;
std::vector<std::thread> g_saves;
void write_bmp_later(uint64_t n, std::vector<uint8_t> rgba, uint32_t width, uint32_t height, const char* what = "frame") {
    const std::lock_guard lock(g_saves_mutex);
    const auto pixels = std::make_shared<const std::vector<uint8_t>>(std::move(rgba));
    const auto write = [=] { write_bmp(n, *pixels, width, height, what); };
    if (!qilin::rt::wanted_thread("writing a picture", [&] { g_saves.emplace_back(write); })) write();
}
void finish_saves() {
    std::vector<std::thread> saves;
    {
        const std::lock_guard lock(g_saves_mutex);
        saves.swap(g_saves);
    }
    for (std::thread& t : saves) t.join();
    // (A save the disk refused, tried a last time: what was played since the one before goes with the program else.)
    if (!rr7::write_refused_saves()) qilin::rt::log("a save the disk refused still can't be written: the one before it is kept");
}

// Whether a file can be made in `folder` (written, then deleted): empty if so, else why not.
std::string writable(const std::filesystem::path& folder) {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const auto probe = folder / ("write-check-" + std::to_string(tick) + "-" + std::to_string(attempt) + ".tmp");
        std::FILE* f = qilin::open_file(probe, "wbx");
        if (!f) {
            if (errno == EEXIST) continue;
            return std::strerror(errno);
        }
        const bool written = std::fputc('1', f) != EOF;
        const bool closed = std::fclose(f) == 0;
        std::error_code ec;
        std::filesystem::remove(probe, ec);
        return written && closed ? std::string() : std::string("a write to it failed: a full disk?");
    }
    return std::strerror(EEXIST);
}

// How long the start took, part by part, said in the log with the game's first picture.
struct StartTimes {
    using Time = std::chrono::steady_clock::time_point;
    Time begun = std::chrono::steady_clock::now(), program, settings, window, game;
    void say() const {
        const auto ms = [](Time from, Time to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
        const Time now = std::chrono::steady_clock::now();
        qilin::rt::log("the start: %.0f ms to the first picture (%.0f the program and the disc's files, %.0f the settings and saves, %.0f the window and the "
                       "graphics device, %.0f the renderer, %.0f the game's own)",
                       ms(begun, now), ms(begun, program), ms(program, settings), ms(settings, window), ms(window, game), ms(game, now));
    }
} g_start;

// The file a start leaves in the data folder until the game's first picture (main, below).
std::filesystem::path starting_file(const std::filesystem::path& folder) { return folder / "ridgeracer7.starting"; }

// One player's controllers, as the bindings take them.
rr7::HostInput pads_input(const qilin::host::Display::PadsHeld& held) {
    rr7::HostInput in;
    in.buttons = held.buttons;
    in.left_x = held.left_x, in.left_y = held.left_y, in.right_x = held.right_x, in.right_y = held.right_y;
    in.left_trigger = held.left_trigger, in.right_trigger = held.right_trigger;
    in.gas = held.gas, in.brake = held.brake;
    return in;
}

// The controller from the window's gamepad and the keyboard, through the settings' bindings (settings.hpp). `pressed` adds
// buttons a test asks for (RR7_PRESS). `wheel`, if the game reads a steering wheel (usb_wheel.hpp), is given the same as one.
// `split`: two play (two_players.hpp), and this is player one's: the keyboard, the mouse, the touch controls and their own controller.
rr7::PadState read_pad(const qilin::host::Display& display, const rr7::ControlTable& controls, const rr7::PadState& pressed,
                       const rr7::TouchState& touch, rr7::WheelState* wheel = nullptr, bool split = false) {
    rr7::HostInput in;
    if (split) {
        in = pads_input(display.player_pads(1));
        in.buttons |= display.buttons() & qilin::host::kPadClick;
    } else {
        in.buttons = display.buttons();
        display.left_stick(in.left_x, in.left_y);
        display.right_stick(in.right_x, in.right_y);
        display.triggers(in.left_trigger, in.right_trigger);
        display.pedals(in.gas, in.brake);
    }
    const auto keyboard = display.keyboard_state();
    in.key_down = [&](int code) { return keyboard.down(code); };
    in.game_config = rr7::game_controller_config();
    rr7::touch_input(in, touch);
    // (The game reads a steering wheel's pedals as pedals: they press no button then.)
    const float gas = in.gas, brake = in.brake;
    if (wheel) in.gas = in.brake = 0;
    rr7::PadState pad = rr7::compose(controls, in);
    if (wheel) {
        in.gas = gas, in.brake = brake;
        *wheel = rr7::compose_wheel(pad, in);
    }
    if (pressed.digital1 || pressed.digital2) {
        pad.digital1 |= pressed.digital1, pad.digital2 |= pressed.digital2;
        for (size_t i = 0; i < std::size(pad.pressure); ++i) pad.pressure[i] = std::max(pad.pressure[i], pressed.pressure[i]);
    }
    return pad;
}

// The bindings' table for the window's keys. A key the window system doesn't know by the name the settings give (a typo in
// the file) is left out, its control keeping its other inputs, and named in the log and in `problems` (shown over the
// game with the settings file's other problems), rather than leaving the control silently dead. (It stopped the game
// before, where every other line of the file that doesn't read only goes back to its default.)
rr7::ControlTable control_table(const qilin::host::Display& display, const rr7::Settings& settings, const std::filesystem::path& folder,
                                std::vector<std::string>* problems = nullptr) {
    std::vector<std::string> unknown;
    rr7::ControlTable t = rr7::control_table(settings, [&](const std::string& name) { return display.key_code(name.c_str()); }, unknown);
    if (!unknown.empty()) {
        std::string names;
        for (const std::string& key : unknown) names += (names.empty() ? "\"" : ", \"") + key + "\"";
        qilin::rt::log("%s: [controls] names keys the window system doesn't know, left out: %s (SDL's key names: A, 1, Return, Left Shift, Keypad 8...)",
                       qilin::utf8_path(rr7::settings_file(folder)).c_str(), names.c_str());
        if (problems) {
            problems->push_back("ridgeracer7.ini: [controls] names keys the window system doesn't know, left out: " + names + ".");
            problems->push_back("  Set those controls again in the settings menu (F1, Controls).");
        }
    }
    return t;
}

std::string no_memory_for_it(uint32_t drawn) {
    return "The graphics card's memory doesn't hold that render resolution. The game draws at " + std::to_string(drawn) + "x now.";
}

// A development aid: RR7_SET=<setting>=<value>@<flip>[,...] changes a setting from that flip on as the menu does while the game
// runs, so that one run can go through several (docs/runtime.md). Nothing is saved.
// RR7_DRIVER's run asks for its own as it goes (asked_settings).
std::vector<std::pair<uint64_t, std::string>>& asked_settings() {
    static std::vector<std::pair<uint64_t, std::string>> asked = [] {
        std::vector<std::pair<uint64_t, std::string>> out;
        const char* const list = std::getenv("RR7_SET");
        std::istringstream items(list ? list : "");
        for (std::string item; std::getline(items, item, ',');) {
            const size_t at = item.rfind('@');
            uint64_t flip = 0;
            const char* const end = item.data() + item.size();
            if (at == item.npos || std::from_chars(item.data() + at + 1, end, flip).ptr != end) qilin::rt::fatal("RR7_SET: \"%s\" is not <setting>=<value>@<flip>", item.c_str());
            out.emplace_back(flip, item.substr(0, at));
        }
        return out;
    }();
    return asked;
}
bool change_settings_when_asked(rr7::Settings& settings, uint64_t flips) {
    bool changed = false;
    auto& asked = asked_settings();
    for (auto at = asked.begin(); at != asked.end();) {
        if (flips < at->first) {
            ++at;
            continue;
        }
        // (The settings as their file would have them, with this line in its own's place.)
        const std::string name = at->second.substr(0, at->second.find('=')) + " =";
        std::istringstream lines(rr7::settings_text(settings));
        std::string text, error;
        for (std::string line; std::getline(lines, line);) text += (line.starts_with(name) ? at->second : line) + "\n";
        if (!rr7::parse_settings(text, settings, error)) {
            if (at->first) qilin::rt::fatal("RR7_SET: %s", error.c_str());
            // (RR7_DRIVER's, typed as the run goes: that goes on.)
            qilin::rt::log("RR7_SET: %s", error.c_str());
            at = asked.erase(at);
            continue;
        }
        qilin::rt::log("RR7_SET: %s at flip %llu", at->second.c_str(), static_cast<unsigned long long>(flips));
        at = asked.erase(at), changed = true;
    }
    return changed;
}

// The controller's buttons by name, for the development aids below.
// (Each with its pressure, as a controller pressing it all the way gives: a DualShock 3 reports one for each of its
// pressure-sensitive buttons, the game's accelerator among them.)
struct ButtonName {
    const char* name;
    bool second;
    uint16_t bit;
    int pressure;
};
constexpr ButtonName kButtonNames[] = {
    {"select", false, 0x01, -1},
    {"start", false, 0x08, -1},
    {"up", false, 0x10, 2},
    {"right", false, 0x20, 0},
    {"down", false, 0x40, 3},
    {"left", false, 0x80, 1},
    {"l2", true, 0x01, 10},
    {"r2", true, 0x02, 11},
    {"l1", true, 0x04, 8},
    {"r1", true, 0x08, 9},
    {"triangle", true, 0x10, 4},
    {"circle", true, 0x20, 5},
    {"cross", true, 0x40, 6},
    {"square", true, 0x80, 7},
};

// A development aid: RR7_PRESS=<button>@<flip>[,...] holds a button for six flips from that flip (cross, circle, square,
// triangle, start, select, up, down, left, right, l1, r1, l2, r2), for runs with nobody at the controller.
struct Press {
    uint64_t flip, last;  // held from flip to last, both counted (<button>@<flip>: six flips)
    bool second;
    uint16_t bit;
    int pressure;  // its place among the pressures (machine.hpp's PadState), or -1
};
std::vector<Press> presses_asked() {
    std::vector<Press> out;
    const char* list = std::getenv("RR7_PRESS");
    if (!list) return out;
    std::string text = list;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(',', at), text.size());
        const std::string item = text.substr(at, end - at);
        at = end + 1;
        const size_t mark = item.find('@');
        bool found = false;
        for (const ButtonName& n : kButtonNames)
            if (mark != std::string::npos && item.substr(0, mark) == n.name) {
                const std::string_view range = std::string_view(item).substr(mark + 1);
                const size_t dash = range.find('-');
                const auto first = unsigned_number(range.substr(0, dash));
                if (!first) break;
                const auto last = dash == range.npos ? std::optional(*first + std::min<uint64_t>(5, UINT64_MAX - *first))
                                                     : unsigned_number(range.substr(dash + 1));
                if (!last) break;
                if (*last < *first) qilin::rt::fatal("RR7_PRESS: \"%s\" ends before it starts", item.c_str());
                out.push_back({*first, *last, n.second, n.bit, n.pressure});
                found = true;
            }
        if (!found) qilin::rt::fatal("RR7_PRESS: \"%s\" is not <button>@<flip> or <button>@<first>-<last>", item.c_str());
    }
    return out;
}

// A development aid: FSR 3's own frame between each two of the game's. At speed it shows the car's bumper twice and dark blurs behind
// it (docs/runtime.md, "FSR 3"), so no setting turns it on.
static bool fsr3_generates() {
    static const bool on = std::getenv("RR7_FSR3_FRAME_GENERATION") != nullptr;
    return on;
}

// RR7_DRIVER's run (test_driver.hpp): null without the variable, or outside a timed run (RR7_SECONDS). `picture` writes the last flip's.
class DriverRun {
public:
    static std::unique_ptr<DriverRun> asked(std::function<void(uint64_t)> picture) {
        const char* const file = rr7::driver_file(std::getenv("RR7_DRIVER"), std::getenv("RR7_SECONDS"));
        return file ? std::unique_ptr<DriverRun>(new DriverRun(qilin::native_path(file), std::move(picture))) : nullptr;
    }
    // The buttons its commands hold now, added to `pad`; `second` is given those of the second controller.
    void step(uint64_t flip, rr7::PadState& pad, rr7::PadState& second) {
        if (const auto now = std::chrono::steady_clock::now(); now >= next_look_) {
            next_look_ = now + std::chrono::milliseconds(50);
            if (std::FILE* const f = qilin::open_file(file_, "rb")) {
                char bytes[4096];
                if (std::fseek(f, read_, SEEK_SET) == 0)
                    for (size_t n; (n = std::fread(bytes, 1, sizeof bytes, f)) > 0; read_ += static_cast<long>(n)) driver_.add({bytes, n});
                std::fclose(f);
            }
        }
        unplugged_ = false;
        for (std::string_view held : driver_.step(flip)) {
            const bool other = held.starts_with("2.");
            if (other) held.remove_prefix(2), two_ = true;
            if (other && held == kUnplugged) unplugged_ = true;
            rr7::PadState& its = other ? second : pad;
            for (const ButtonName& n : kButtonNames)
                if (held == n.name) {
                    (n.second ? its.digital2 : its.digital1) |= n.bit;
                    if (n.pressure >= 0) its.pressure[n.pressure] = 255;
                }
        }
    }
    bool second_there() const { return two_ && !unplugged_; }

private:
    static constexpr std::string_view kUnplugged = "unplugged";  // (as a button: the second controller is gone while it is held)
    DriverRun(std::filesystem::path file, std::function<void(uint64_t)> picture)
        : file_(std::move(file)), driver_({.readable = [](uint32_t at) { return there(at, 4) == 4; },
                                           .read = [](uint32_t at) { return rr7::load32(at); },
                                           .write = [](uint32_t at, uint32_t value) { rr7::store32(at, value); },
                                           .picture = std::move(picture),
                                           .dump = dump,
                                           .say = [](const std::string& text) { qilin::rt::log("driver: %s", text.c_str()); },
                                           .speed = rr7::set_vblank_scale,
                                           .set = [](const std::string& setting) { asked_settings().emplace_back(0, setting); },
                                           .pair = [](unsigned many) { g_pairs_wanted = many; },
                                           .end = [] { qilin::host::request_quit(); }},
                                          names()) {}
    static std::vector<std::string> names() {
        std::vector<std::string> out;
        for (const ButtonName& n : kButtonNames) out.emplace_back(n.name), out.push_back(std::string("2.") + n.name);  // (2.: the second controller's)
        out.push_back("2." + std::string(kUnplugged));
        return out;
    }
    // How many of the game's `bytes` from `at` can be read (known on Windows only; elsewhere nothing is).
    static uint32_t there([[maybe_unused]] uint32_t at, [[maybe_unused]] uint32_t bytes) {
#if defined(_WIN32)
        MEMORY_BASIC_INFORMATION info{};
        const uint8_t* const p = rr7::guest_memory() + at;
        if (!VirtualQuery(p, &info, sizeof info) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        return static_cast<uint32_t>(std::min<uint64_t>(bytes, static_cast<uint64_t>(static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - p)));
#else
        return 0;
#endif
    }
    // The game's main memory (all below the RSX's), as a run of pieces: address and size, eight bytes, big-endian, then the bytes.
    static void dump(const std::string& name) {
        std::FILE* const f = std::fopen(name.c_str(), "wb");
        if (!f) return qilin::rt::log("driver: %s can't be written", name.c_str());
        for (uint32_t at = 0; at < 0xC0000000u;) {
            const uint32_t n = there(at, 0xC0000000u - at);
            if (!n) {
                at += 0x10000;
                continue;
            }
            uint8_t head[8];
            for (unsigned i = 0; i < 4; ++i) head[i] = static_cast<uint8_t>(at >> (24 - 8 * i)), head[4 + i] = static_cast<uint8_t>(n >> (24 - 8 * i));
            std::fwrite(head, 1, 8, f), std::fwrite(rr7::guest_memory() + at, 1, n, f);
            at += n;
        }
        const bool written = std::fclose(f) == 0;
        qilin::rt::log("driver: the game's memory %s %s", written ? "written to" : "couldn't be written to", name.c_str());
    }
    std::filesystem::path file_;
    long read_ = 0;
    bool two_ = false;  // a second controller is there, from its first button on
    bool unplugged_ = false;
    std::chrono::steady_clock::time_point next_look_{};
    rr7::TestDriver driver_;
};

// Seconds on a clock that counts the time the computer sleeps (Linux's steady clock doesn't).
double clock_with_sleep() {
#if defined(_WIN32)
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    timespec t{};
#if defined(__APPLE__)
    clock_gettime(CLOCK_MONOTONIC, &t);
#else
    clock_gettime(CLOCK_BOOTTIME, &t);
#endif
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
#endif
}

#if defined(QILIN_IOS) || defined(__ANDROID__)
// iPadOS and Android: the app in the background (the display saw it at its last poll). The game is paused as the settings
// menu pauses it (pause.hpp: its frames, vertical blanks and sound held; its clock isn't), nothing is drawn, and it goes on
// once the app is in front again; the menu's own pause is left to the menu. iPadOS allows no GPU work in the background, and
// the RSX's thread is held only at its next flip: the GPU's queue is kept here meanwhile, so what the renderer would
// still submit of the frame it is in waits until the app is in front. False if the app was closed there (the queue given
// back: the way out writes the pipelines, and may need it).
bool park_in_background(qilin::host::Display& display, std::atomic<uint64_t>& passes) {
    rr7::request_pause(true, rr7::PauseFor::background);
    display.hold_queue(true);
    bool open = true;
    while (display.in_background() && (open = display.poll())) {
        passes.fetch_add(1, std::memory_order_relaxed);  // (for the watchdog)
        SDL_Delay(50);  // (iPadOS stops the app meanwhile: this runs only on the way out and back)
    }
    display.hold_queue(false);
    if (open) rr7::request_pause(false, rr7::PauseFor::background);
    return open;
}
#endif

#if !defined(QILIN_IOS)
namespace {
// What is there to see while the last run still writes its files (rr7::take_over): a small window that says so. Closed, the
// start is given up. (Not on Android, where the game's own window is the only one.)
class LastRunWindow {
public:
    LastRunWindow() = default;
    LastRunWindow(const LastRunWindow&) = delete;
    LastRunWindow& operator=(const LastRunWindow&) = delete;
    ~LastRunWindow() {
        if (!begun_) return;
        SDL_DestroyRenderer(renderer_), SDL_DestroyWindow(window_);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    // Called each second: false once the player has closed it.
    bool show() {
#if !defined(__ANDROID__)
        if (!tried_) {
            tried_ = true;
            std::fputs("ridgeracer7: the last run is still writing its saves and settings: waiting for it\n", stderr);
            if (std::getenv("RR7_QUIET") || !SDL_InitSubSystem(SDL_INIT_VIDEO)) return true;
            begun_ = true;
            window_ = SDL_CreateWindow("Ridge Racer 7", 640, 120, 0);
            if (window_) renderer_ = SDL_CreateRenderer(window_, "software");
        }
        if (!window_) return true;
        for (SDL_Event event; SDL_PollEvent(&event);)
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
        if (renderer_) {
            SDL_SetRenderDrawColor(renderer_, 20, 20, 24, 255), SDL_RenderClear(renderer_);
            SDL_SetRenderDrawColor(renderer_, 235, 235, 235, 255), SDL_SetRenderScale(renderer_, 1.5f, 1.5f);
            SDL_RenderDebugText(renderer_, 16, 24, "The last run is still writing its files.");
            SDL_RenderDebugText(renderer_, 16, 42, "The game starts as soon as it is done.");
            SDL_RenderPresent(renderer_);
        }
#endif
        return true;
    }

private:
    [[maybe_unused]] bool tried_ = false;  // (not on phones, which have no window for it)
    bool begun_ = false;
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
};
int stay_out(const std::string& text) {
    std::fprintf(stderr, "ridgeracer7: %s\n", text.c_str());
    if (!std::getenv("RR7_QUIET")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Ridge Racer 7", text.c_str(), nullptr);
    return 3;
}
}  // namespace
#endif

#if defined(QILIN_IOS)
// iPadOS and iOS: started by main at the end of this file, which finds the game's folder in the app's Documents.
static int run_game(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    using qilin::rt::fatal;
#if !defined(QILIN_IOS)  // (on the iPad, main below has said it)
    qilin::rt::set_build("Ridge Racer 7", RIDGERACER7_VERSION);  // the log's first line: which build this is
#endif
    rr7::report_uncaught();  // (an exception nothing catches: said, in the log too)
    qilin::rt::ask_again_for_memory();
#if !defined(_WIN32) && !defined(QILIN_IOS)
    std::signal(SIGPIPE, SIG_IGN);  // (the launcher or terminal reading our lines gone: the next line ended the game)
#endif
    // Windows: the arguments in UTF-8 from the UTF-16 command line, not the ANSI code page (a game folder named in
    // Japanese, or one with accents the code page lacks).
    const qilin::CommandLine command_line(argc, argv);
    argc = command_line.count();
    argv = command_line.values();
    // <game> and --flash <dev_flash>, in either order. (--help was taken for the game's folder, and an option it doesn't
    // know or --flash at the end got the usage with nothing said of what was wrong.)
    static constexpr const char* kUsage =
        "usage: ridgeracer7 <game> [--flash <dev_flash>]   (<game>: the disc's folder, the one holding PS3_GAME, or the decrypted EBOOT.elf)\n";
    const char* game_arg = nullptr;
    const char* flash_arg = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        if (arg == "--version") {
            std::printf("Ridge Racer 7 QilinRecomp %s\n", RIDGERACER7_VERSION);
            return 0;
        }
        const char* problem = nullptr;
        if (arg == "--flash") {
            if (i + 1 == argc) problem = "--flash needs the dev_flash folder after it";
            else if (flash_arg) problem = "--flash is given twice";
            else flash_arg = argv[++i];
        } else if (arg.starts_with("--")) {
            problem = "an option it doesn't know";
        } else if (game_arg) {
            problem = "a second game";
        } else {
            game_arg = argv[i];
        }
        if (problem) {
            std::fprintf(stderr, "ridgeracer7: %s (%s)\n%s", problem, argv[i], kUsage);
            return 2;
        }
    }
    if (!game_arg) {
        std::fputs(kUsage, stderr);
        return 2;
    }
    // The host layer's fatal errors (Vulkan, SDL, the sound device) go through rt::fatal: into the log too.
    qilin::host::set_fatal_handler([](const char* message) { qilin::rt::fatal("%s", message); });
    // A fatal stop waits (briefly) for the settings, a save and a capture being written: they were lost half written.
    qilin::rt::set_before_fatal([] { (void)qilin::host::settle_writes(std::chrono::seconds(3)); });
    qilin::rt::set_after_fatal(rr7::say_where_and_state);
    const auto files = qilin::find_game(qilin::native_path(game_arg));
    if (!files) fatal("%s", files.error().c_str());
    // The program (read, hashed and its tables read) on a thread of its own, while this one looks for the
    // fonts: the two waits for the disk side by side, each error said in the order it always was.
    auto loading = std::async([&files] { return qilin::load_game_elf(*files); });
    const std::filesystem::path flash_found = flash_arg ? std::filesystem::path() : qilin::find_flash(*files);
    const auto elf = loading.get();
    if (!elf) fatal("%s", elf.error().c_str());
    g_start.program = std::chrono::steady_clock::now();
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
    // The disc's data files: without one the game asks for it forever behind a black window (GitHub issue 2), and for an RR7.DAT of
    // another length than its program's too.
    const std::string disc_problems =
        files->usrdir.empty() ? std::string() : qilin::check_disc_files(files->usrdir, qilin::known_disc_file_size(elf->sha256(), "RR7.DAT"));
    if (!disc_problems.empty()) fatal("%s", disc_problems.c_str());
    // The disc's description of the game: the system hands parts of it to the game.
    rr7::GameInfo info;
    info.usrdir = files->usrdir;
    // (The log names it where its drive goes; F9 packs the log for others to read.)
    qilin::host::hide_from_reports(files->usrdir.empty() ? files->elf.parent_path() : files->usrdir.parent_path().parent_path(), "<game folder>");
    if (flash_arg) {
        info.flash = qilin::native_path(flash_arg);
        // (The fonts the game opens, as the launcher's check looks for them: a data/font folder without them passed, and the
        // game stopped later, once its window was up.)
        if (!qilin::holds_game_fonts(info.flash))
            fatal("%s doesn't hold the PS3's fonts (data/font/SCE-PS3-NR-R-JPN.TTF and SCE-PS3-NR-R-EXT.TTF). %s", flash_arg, qilin::how_to_get_fonts().c_str());
    } else {
        // Beside the game, then RPCS3's own folder, then the data folder (title.hpp's flash_candidates).
        info.flash = flash_found;
#if !defined(QILIN_IOS)  // (the iPad waits for them: wait_for_fonts)
        // (Said now, how to get them: the game stopped at its first text, pointing to docs/runtime.md, which a download hasn't.)
        if (info.flash.empty()) fatal("%s", qilin::how_to_get_fonts().c_str());
#endif
    }
#if !defined(QILIN_IOS)  // (an iPad runs one copy of an app, in a folder of its own)
    // One copy of the game to a data folder (paths.hpp; Billy Hatcher's), taken before the log is turned over. (Test runs
    // side by side give each its own folder: RIDGERACER7_SAVE_DIR.)
    // (The window of a run just closed is gone before its last files are written: started again at once, there was nothing to
    // close. Its log says that it is at them; it has twenty seconds and some for a save, begin_end.)
    {
        LastRunWindow window;
        switch (rr7::take_over([] { return qilin::host::lock_user_folder(1000); }, [] { return rr7::log_end(qilin::host::user_folder() / "ridgeracer7.log"); },
                               [&] { return window.show(); })) {
        case rr7::Restart::had: break;
        case rr7::Restart::leave: std::fputs("ridgeracer7: another start was first, or the wait was given up\n", stderr); return 0;
        case rr7::Restart::running: return stay_out("Ridge Racer 7 is already running with the data folder " + qilin::shown_path(qilin::host::user_folder()) +
                                                    ". Close it first: two copies would overwrite each other's saves and settings.");
        case rr7::Restart::still_ending: return stay_out("Ridge Racer 7 was closed a moment ago and is still writing its last files. Wait a little, then start it again.");
        }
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
    std::string last_stop;  // what stopped the run before this one, if it didn't end as asked
    bool last_cut = false;  // it ended without a word
    // The log, beside the console's: ridgeracer7.log in the data folder for this run (F9's capture takes it), and
    // ridgeracer7.old.log the run before, so that starting the game again after a crash doesn't lose what the crash said.
    {
        const std::filesystem::path log = data_folder / "ridgeracer7.log";
        std::error_code ec;
        std::filesystem::rename(log, data_folder / "ridgeracer7.old.log", ec);
        const std::filesystem::path old_log = data_folder / "ridgeracer7.old.log", crash_log = data_folder / "ridgeracer7.crash.log";
#if defined(QILIN_IOS)
        // (The iPad shows the stops the runtime decides on as they come, and no fault of the game's: that one is told now.)
        if (!ec && !rr7::stop_was_shown(old_log)) last_stop = rr7::stop_in_log(old_log);
#elif defined(_WIN32)
        if (!ec && rr7::stop_was_unseen(old_log)) last_stop = rr7::stop_in_log(old_log);
#elif !defined(__ANDROID__)
        // (Windows has a message box for it, and Android its own. Told once: the log is turned over each start.)
        if (!ec) last_stop = rr7::stop_in_log(old_log);
#endif
        // A run that ended without a word, which nobody was told of and whose log was gone a start later. (A phone's or an
        // iPad's system ends an app in the background, which is no fault.)
#if defined(QILIN_IOS) || defined(__ANDROID__)
        constexpr bool kTellsCut = false;
#else
        constexpr bool kTellsCut = true;
#endif
        last_cut = kTellsCut && !ec && rr7::log_end(old_log) == rr7::LogEnd::cut;
        // The last log that ended with a stop is kept as ridgeracer7.crash.log, however many starts come after it: started
        // twice more, what a crash said was gone before anybody asked for it.
        if (!ec) rr7::keep_stop_log(old_log, crash_log, kTellsCut);
        const bool append = ec && ec != std::errc::no_such_file_or_directory;
        if (append) {
            std::fprintf(stderr, "ridgeracer7: can't rotate %s (%s), appending this session\n",
                         qilin::utf8_path(log).c_str(), ec.message().c_str());
        }
        // (By its wide name on Windows: a narrow one is read in the code page, and a user's folder may be outside it.)
        if (std::FILE* f = qilin::open_file(log, append ? "a" : "w")) {
            if (append) std::fputc('\n', f);
            qilin::rt::set_log_file(f, qilin::utf8_path(log).c_str());  // open until the process ends
        } else {
            std::fprintf(stderr, "ridgeracer7: the log %s can't be written: only here\n", qilin::utf8_path(log).c_str());
        }
        // (What it said, in this run's log too: a report made now holds only this run's.)
        if (const auto earlier = rr7::stop_report(data_folder / "ridgeracer7.crash.log"); !earlier.empty()) {
            qilin::rt::log("an earlier run stopped by itself (%s; its log is ridgeracer7.crash.log):", rr7::log_time(data_folder / "ridgeracer7.crash.log").c_str());
            for (const std::string& line : earlier) qilin::rt::log("  | %s", line.c_str());
        }
        if (last_cut) {
            qilin::rt::log("the last run ended without a word, neither closed nor stopped by an error (its log is ridgeracer7.old.log). Its last lines:");
            for (const std::string& line : rr7::last_lines(old_log)) qilin::rt::log("  | %s", line.c_str());
        }
    }
    // The host layer's notes (a wait for the GPU that goes on and on) into the log too.
    qilin::host::set_log_handler([](const char* line) { qilin::rt::log("%s", line); });
    rr7::run_above_background();  // (Windows: above the machine's other programs; RR7_PRIORITY=normal leaves it)
    std::vector<std::string> settings_problems;  // lines of the file that didn't read (shown once the window is up)
    if (!last_stop.empty()) {
        settings_problems.push_back("The game stopped by itself the last time:");
        settings_problems.push_back("  " + last_stop);
        settings_problems.push_back("  To report it, send " + qilin::shown_path(data_folder / "ridgeracer7.old.log"));
    }
    if (last_cut && !std::getenv("RR7_QUIET")) {
        settings_problems.push_back("The game ended the last time without being closed (it vanished, it was ended from outside, or the computer went off).");
        settings_problems.push_back("  If it vanished or stood still by itself, report it with " + qilin::shown_path(data_folder / "ridgeracer7.old.log"));
    }
    // A data folder that can't be written (full, read-only, or kept from the game by a virus scanner's folder guard) keeps
    // nothing past this run: saves, settings, the log, the pipelines made (so each start makes them again). It was only
    // logged where each file failed: said on screen too.
    if (const std::string why = writable(data_folder); !why.empty()) {
        qilin::rt::log("the data folder %s can't be written (%s): this run's saves, settings, log and pipelines won't be kept",
                       qilin::utf8_path(data_folder).c_str(), why.c_str());
        settings_problems.push_back("The data folder " + qilin::shown_path(data_folder) + " can't be written (" + why + "):");
        settings_problems.push_back("  nothing of this run is kept (saves, settings, the pipelines made).");
        settings_problems.push_back("  Free some space, or make sure the folder isn't read-only or blocked by a virus scanner (Windows: Controlled folder access).");
    }
    // A start that never shows the game's first picture leaves ridgeracer7.starting in the data folder (it goes at the
    // first flip). The start after one leaves other programs' Vulkan overlays out of the game, as QILIN_VULKAN_LAYERS=off
    // always does (=on: never): an implicit layer that misbehaves (an overlay, a recorder, a shader cache; GitHub issue
    // 2's log had Steam's in it) can keep a window black with nothing said.
    std::string layers_note;
    {
        const char* asked = std::getenv("QILIN_VULKAN_LAYERS");
        if (asked && std::strcmp(asked, "on") != 0 && std::strcmp(asked, "off") != 0) fatal("QILIN_VULKAN_LAYERS is on or off, not \"%s\"", asked);
        std::error_code ec;
        if (asked && std::strcmp(asked, "off") == 0) {
            qilin::host::Gpu::leave_out_overlays();
            layers_note = "QILIN_VULKAN_LAYERS=off";
        } else if (!asked && std::filesystem::exists(starting_file(data_folder), ec)) {
            qilin::host::Gpu::leave_out_overlays();
            layers_note = "the last start didn't get as far as the game's first picture";
        }
        if (std::FILE* f = qilin::open_file(starting_file(data_folder), "w")) {
            std::fputs("Ridge Racer 7 started and hasn't shown its first picture yet (or it never did: then the next start leaves other "
                       "programs' Vulkan overlays out of the game). The game deletes this file at its first picture.\n", f);
            std::fclose(f);
        }
    }
    // Downloadable content that is there and that the game can't be given (GitHub issue 9: DISC 2 greyed out, with nothing
    // said on screen): each reason, in the log and over the window.
    {
        const qilin::ContentReport content = qilin::check_content(info.hdd);
        if (content.music || content.stickers || content.events)
            qilin::rt::log("downloadable content ready for the game: %zu music track(s) for DISC 2: Net DISC, %zu sticker(s), %zu event(s)", content.music,
                           content.stickers, content.events);
        for (const std::string& problem : content.problems) {
            qilin::rt::log("downloadable content: %s", problem.c_str());
            // (The banner draws lines as they come: broken at the spaces, as the other lines here are by hand.)
            for (size_t at = 0; at < problem.size();) {
                size_t end = problem.size();
                if (end - at > 110) end = std::min(problem.find(' ', at + 100), problem.size());
                settings_problems.push_back((at ? "  " : "") + problem.substr(at, end - at));
                at = end + 1;
            }
        }
    }
    if (const std::string names = files->usrdir.empty() ? std::string() : qilin::short_disc_files(files->usrdir, elf->sha256()); !names.empty()) {
        qilin::rt::log("shorter than on the disc: %s", names.c_str());
        settings_problems.push_back("The copy of the disc is cut short: " + names + ".");
        settings_problems.push_back("  Its music or films stop before their end. Copy PS3_GAME from your disc again, whole.");
    }
    // An older copy of a save the player asked back (the settings menu's Save recovery), before the game reads its saves.
    for (const std::string& said : rr7::apply_save_restores(rr7::savedata_folder(info.hdd), data_folder / "save-history")) {
        qilin::rt::log("%s", said.c_str());
        settings_problems.push_back(said);
    }
    // (Also where nothing is taken from it this time: the log of an earlier run that did is packed by F9 too.)
    for (const std::filesystem::path& folder : qilin::rpcs3_folders(*files, data_folder)) qilin::host::hide_from_reports(folder, "<RPCS3 folder>");
    // No save of this game here, and one in the RPCS3 the program and the fonts came from: offered in Save recovery. (That folder
    // is only read.)
    for (const std::filesystem::path& flash : qilin::flash_candidates(*files)) {
        const std::filesystem::path theirs = flash.parent_path() / "dev_hdd0";
        std::error_code error;
        if (std::filesystem::equivalent(theirs, info.hdd, error) || !std::filesystem::is_directory(theirs / "home", error)) continue;
        if (!rr7::offer_found_save(rr7::savedata_folder(info.hdd), data_folder / "save-history", theirs / "home", "BLJS10001GAME", "GAME", 0x77)) continue;
        qilin::rt::log("a save of the game was found in %s and copied for Save recovery", qilin::utf8_path(theirs).c_str());
        settings_problems.push_back("A save of this game was found in RPCS3. To go on with it: in the menu, Save recovery, Previous saves,");
        settings_problems.push_back("  Restore at the next start; then quit the game and start it again.");
        break;
    }
    static rr7::Settings settings = rr7::load_settings(data_folder, &settings_problems);
    {
        const std::string kinds = rr7::processor_kinds();
        int percent = -1;
        const SDL_PowerState power = SDL_GetPowerInfo(nullptr, &percent);
        qilin::rt::log("computer: %s, %s, %d threads%s, %d MB of memory%s%s", rr7::system_name().c_str(), rr7::processor_name().c_str(),
                       SDL_GetNumLogicalCPUCores(), kinds.c_str(), SDL_GetSystemRAM(), rr7::power_mode().c_str(), power == SDL_POWERSTATE_ON_BATTERY ? ", on battery" : "");
        std::string changed;
        for (const std::string& line : rr7::settings_changed(settings)) changed += (changed.empty() ? "" : ", ") + line;
        qilin::rt::log("settings not at their defaults: %s", changed.empty() ? "none" : changed.c_str());
        rr7::stop_state::computer.set("the computer: " + rr7::system_name() + ", " + rr7::processor_name() + ", " + std::to_string(SDL_GetNumLogicalCPUCores()) + " threads" + kinds + ", " +
                                      std::to_string(SDL_GetSystemRAM()) + " MB");
        rr7::stop_state::settings.set("settings not at their defaults: " + (changed.empty() ? std::string("none") : changed));
    }
    // The graphics card's memory not enough: the next start asks for less, where it can.
    qilin::host::set_memory_out_handler([]() -> const char* {
        static std::string said;
        said = rr7::lower_render_resolution(qilin::host::user_folder());
        return said.empty() ? nullptr : said.c_str();
    });
    rr7::set_console_settings(rr7::console_of(settings));
    rr7::renderer_set_anisotropy(settings.anisotropy);
    rr7::renderer_set_render_scale(settings.render_resolution);
    {
        std::error_code ec;  // (where texture packs go, made for the player to find)
        std::filesystem::create_directories(data_folder / "textures" / "load", ec);
    }
    if (files->sfo.empty()) fatal("%s: no PARAM.SFO was found for this copy (give the disc's folder, the one holding PS3_GAME)", game_arg);
    const auto sfo = qilin::Sfo::load(files->sfo);
    if (!sfo) fatal("%s", sfo.error().c_str());
    info.title_id = sfo->text("TITLE_ID").value_or("");
    info.parental_level = sfo->number("PARENTAL_LEVEL").value_or(0);
    if (info.title_id.empty()) fatal("%s names no title id", qilin::utf8_path(files->sfo).c_str());
    {
        const qilin::KnownBuild* const known = qilin::known_build(elf->sha256());
        rr7::stop_state::game.set("the disc: " + info.title_id + ", " + (known ? std::string(known->name) : std::string("a program not known")));
    }
    // No settings yet: the game in the computer's own language. English and Japanese are on every disc, the others on the European one's.
    if (settings.first_start && !std::getenv("RR7_QUIET")) {
        const bool european = info.title_id.starts_with("BCES");
        const int own = qilin::host::players_language({"en", "ja", "fr", "es", "de", "it"}, [&](unsigned place) { return place < 2 || european; });
        if (own >= 0 && settings.language != rr7::kLanguages[own].name) {
            settings.language = rr7::kLanguages[own].name;
            rr7::save_settings(data_folder, settings);
            rr7::set_console_settings(rr7::console_of(settings));
            qilin::rt::log("settings: the first start, in this computer's language (%s)", settings.language.c_str());
        }
    }
    // A development aid: RR7_QUIET=1 runs with no window (headless), no sound and no controller but RR7_PRESS's, so that a
    // test run disturbs nobody at the computer. Its dialogs must be answered by RR7_ANSWER.
    const bool quiet = std::getenv("RR7_QUIET") != nullptr;
    if (quiet && !std::getenv("RR7_ANSWER")) fatal("RR7_QUIET needs RR7_ANSWER: with no window, nobody can answer the system's dialogs");
    // The game's sound, to the host's output (none headless): opened by the mixer's thread when the game starts its sound
    // library. The mixer paces itself by it and is held there while the settings menu pauses the game (audio.cpp).
    if (quiet) rr7::set_audio_output(nullptr);
    else rr7::set_audio_output([device = settings.sound_device] { return std::make_unique<qilin::host::AudioOut>(48000, device); });
    std::pair published_volume{settings.volume, settings.muted};
    rr7::set_audio_volume(published_volume.first, published_volume.second);
    rr7::set_audio_shape(settings.mono, settings.night_mode, settings.balance);
    rr7::set_audio_extra_latency(settings.sound_extra_ms);
    // The window, on this thread (the window system wants its events here); the game on a thread of its own.
    namespace host = qilin::host;
    host::Display::Options o;
    o.title = "Ridge Racer 7";
    o.width = 1280, o.height = 720;
    // The window as the player last left it (a size too large for the display is fitted to it: display.cpp).
    if (settings.window_width >= 320 && settings.window_height >= 200)
        o.width = static_cast<int>(settings.window_width), o.height = static_cast<int>(settings.window_height);
    o.x = settings.window_x == rr7::kWindowCentered ? o.kCentered : settings.window_x;
    o.y = settings.window_y == rr7::kWindowCentered ? o.kCentered : settings.window_y;
    o.maximized = settings.window_maximized;
    o.remembered = settings.window_width >= 320 && settings.window_height >= 200;
    // A development aid: RR7_SHOWN_SIZE=<w>x<h> sizes the picture a headless run shows (as a window that size would;
    // ,<w>x<h>@<flip> after it: another size from that flip on, as a window dragged to it), and
    // RR7_SAVE_SHOWN=<n>[,<n>...] writes it, as shown (scaled, SMAA, FSR, the look), to shown-<n>.bmp after the nth flip.
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> shown_sizes;
    if (const char* sizes = std::getenv("RR7_SHOWN_SIZE"); quiet && sizes) {
        std::istringstream items(sizes);
        for (std::string item; std::getline(items, item, ',');) {
            const std::string_view all(item);
            const auto flip_at = std::min(all.find('@'), all.size()), split = all.substr(0, flip_at).find('x');
            const auto w = unsigned_number(all.substr(0, split));
            const auto h = unsigned_number(split == all.npos ? std::string_view() : all.substr(split + 1, flip_at - split - 1));
            const auto flip = unsigned_number(flip_at == all.size() ? std::string_view("0") : all.substr(flip_at + 1));
            if (!w || !h || !flip || !*w || !*h || *w > 8192 || *h > 8192) fatal("RR7_SHOWN_SIZE is <width>x<height>[,<width>x<height>@<flip>...], not \"%s\"", sizes);
            shown_sizes[*flip] = {static_cast<uint32_t>(*w), static_cast<uint32_t>(*h)};
        }
        if (const auto first = shown_sizes.find(0); first != shown_sizes.end()) o.width = static_cast<int>(first->second.first), o.height = static_cast<int>(first->second.second);
    }
    o.headless = quiet;
    o.fullscreen = settings.fullscreen && !quiet;
    o.monitor = settings.monitor;
    o.picture = rr7::picture_of(settings);
    host::Gpu::prefer(settings.gpu);
    std::optional<rr7::GraphicsCare> care_kept;  // (what the file says of the card drawn with; none: as usual)
    if (std::FILE* const kept = qilin::open_file(data_folder / rr7::kGraphicsCareFile, "rb")) {
        std::array<char, 1024> text;
        const size_t bytes = std::fread(text.data(), 1, text.size(), kept);
        std::fclose(kept);
        care_kept = rr7::care_from_text({text.data(), bytes});
        if (care_kept) host::Gpu::careful_with(care_kept->vendor, care_kept->device, care_kept->driver, care_kept->level);
    }
    if (!quiet && host::use_controller_db(qilin::utf8_path(data_folder / "").c_str()))
        qilin::rt::log("controllers: gamecontrollerdb.txt in the data folder is read");
    g_start.settings = std::chrono::steady_clock::now();
    // While the window and the graphics device come up, the disc's drive has nothing to do: what the start and the menus load
    // is read into the system's file cache from here on, and later whatever the game is about to load (read_ahead.hpp).
    // (Not sooner: the many small files looked at above would wait behind it.)
    if (!files->usrdir.empty()) {
        std::vector<rr7::PackOrder::Memory> parts;
        std::vector<std::pair<uint32_t, uint32_t>> writable_parts;
        for (const qilin::ElfSegment& s : elf->segments()) {
            if (s.type != qilin::kPtLoad) continue;
            if (const auto bytes = elf->bytes_at(s.address, s.file_size); !bytes.empty()) parts.push_back({static_cast<uint32_t>(s.address), bytes});
            if ((s.flags & qilin::kPfWrite) && s.memory_size) writable_parts.emplace_back(static_cast<uint32_t>(s.address), static_cast<uint32_t>(s.memory_size));
        }
        if (std::FILE* const archive = qilin::open_file(files->usrdir / "RR7.DAT", "rb")) {
            rr7::prepare_read_ahead(parts, std::move(writable_parts), archive, SDL_GetSystemRAM() <= 3072);
            std::fclose(archive);
        }
    }
    host::Display display(o);
    g_start.window = std::chrono::steady_clock::now();
    qilin::rt::log("graphics device: %s", display.device_name().c_str());
    {
        // What the GPU's driver is, and what layers Vulkan loads with the game, for a report of a start that goes wrong.
        const host::Gpu& gpu = display.gpu();
        qilin::rt::log("graphics driver: %s", gpu.driver.c_str());
        rr7::stop_state::graphics.set("graphics: " + gpu.name + ", " + gpu.driver);
        if (gpu.software)  // (said in the log as the device was chosen: vulkan.cpp)
            settings_problems.push_back(gpu.name + " is a software renderer: the processor draws everything, slowly.\n"
                                        "  Install the graphics card's own driver, one with Vulkan 1.3.");
        std::string offered;
        for (const std::string& layer : gpu.layers) offered += (offered.empty() ? "" : "; ") + layer;
        qilin::rt::log("Vulkan layers the loader offers (another program's implicit ones load into the game unasked): %s", offered.empty() ? "none" : offered.c_str());
        for (const char* variable : {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_DISABLE"})
            if (const char* value = std::getenv(variable); value && *value) qilin::rt::log("Vulkan: %s=%s", variable, value);
        if (host::Gpu::overlays_left_out()) {
            qilin::rt::log("Vulkan: other programs' overlay layers (Steam's, OBS's, RivaTuner's...) are left out of this run: %s", layers_note.c_str());
            if (layers_note != "QILIN_VULKAN_LAYERS=off")
                settings_problems.push_back("The last start didn't get as far as the game's first picture, so this one leaves other programs' overlays "
                                            "(Steam's, OBS's, RivaTuner's...) out of the game. If this start works, one of those was the cause.");
        }
    }
    // The picture's shape (settings.hpp: aspect_ratio; auto, the screen's: its monitor's desktop, or a headless run's
    // picture): how many times 16:9's width it asks for.
    const bool cameras_known = rr7::camera_aspect_known(*elf);
    const auto screen_shape = [&] {
        float screen = static_cast<float>(o.width) / static_cast<float>(o.height);
        if (SDL_Window* window = static_cast<SDL_Window*>(display.sdl_window()))
            if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window)); mode && mode->w > 0 && mode->h > 0)
                screen = static_cast<float>(mode->w) / static_cast<float>(mode->h);
        return screen;
    };
    const auto width_asked = [&] { return rr7::widescreen_factor(settings, screen_shape()); };
    // ...and why it can't be that wide ("" where it can).
    const auto why_no_width = [&](float asked) -> std::string {
        if (asked <= 1.0f) return "";
        if (!cameras_known) return "This game build's cameras are unsupported in widescreen. Using 16:9.";
        return rr7::renderer_widescreen_for(asked) > 1.0f ? "" : "This graphics device cannot use widescreen at this render resolution. Using 16:9.";
    };
    float requested_width = width_asked();
    {
        // (Before the renderer starts and the game reads its cameras' shape: machine.hpp. Another build than those whose cameras
        // are known is played at 16:9 rather than stopped, as it was.)
        if (requested_width > 1.0f && !cameras_known)
            qilin::rt::log("widescreen: this copy's program keeps its cameras' shape where this port doesn't know: the picture stays 16:9 (aspect_ratio %s)",
                           settings.aspect_ratio.c_str());
        else if (requested_width > 1.0f)
            qilin::rt::log("widescreen: the picture %.4g times as wide as the game's 16:9 (aspect_ratio %s)", static_cast<double>(requested_width), settings.aspect_ratio.c_str());
        rr7::renderer_set_widescreen(cameras_known ? requested_width : 1.0f);
    }
    static std::mutex queue;  // the GPU's queue: the renderer's draws and the window's presentation take turns on it
    // (The window takes it only while it uses the queue, not while it waits for the screen: the RSX's thread, flushing the
    // game's next frame, would otherwise wait a refresh for the window's present each frame, on top of the game's own
    // pacing to the vertical blank.)
    display.set_queue_lock(&queue);
    // (What else takes graphics memory by the picture's size, for the render resolution that fits.)
    rr7::renderer_set_fsr3(rr7::fsr3_ratio(settings), static_cast<float>(settings.sharpness) / 100.0f, fsr3_generates());
    rr7::renderer_expect_interpolation(settings.interpolate ? std::max(120.0, display.refresh_hz()) : 0.0);
    rr7::renderer_start(display.gpu(), queue, data_folder);  // (its pipelines recorded there, made ahead at the next start)
    if (!display.gpu().care) care_kept.reset();  // (another card's, or another driver's)
    if (rr7::renderer_render_scale() != settings.render_resolution) {
        if (display.gpu().care > 1) settings_problems.push_back("This graphics device's driver stopped again and again, so the game draws at 1x for now. Settings, Display: a button draws as usual again.");
        else if (const uint32_t instead = rr7::renderer_take_refused_scale()) settings_problems.push_back(no_memory_for_it(instead));
        else settings_problems.push_back("This graphics device cannot use the requested render resolution. Using " + std::to_string(rr7::renderer_render_scale()) + "x.");
    }
    const std::string no_width = why_no_width(requested_width);
    if (!no_width.empty()) settings_problems.push_back(no_width);
    display.set_pipeline_cache(rr7::renderer_pipeline_cache());
    const auto configure_texture_packs = [&](bool load, bool dump) {
        rr7::renderer_set_texture_packs(load ? data_folder / "textures" / "load" : std::filesystem::path{},
                                       dump ? data_folder / "textures" / "dump" : std::filesystem::path{});
    };
    auto texture_pack_settings = std::pair{settings.texture_packs, settings.dump_textures};
    configure_texture_packs(texture_pack_settings.first, texture_pack_settings.second);
    // The cameras as wide as the renderer draws: as asked, or 16:9 where the GPU's images can't be that wide (the cameras
    // were widened regardless: the 3D squeezed into a 16:9 picture).
    rr7::set_aspect_patch(rr7::renderer_widescreen());
    rr7::set_draw_distance_patch(settings.draw_distance);
    // The settings menu (F1 or Esc), over the game; none headless.
    rr7::Menu menu(display, settings, data_folder, queue);
    menu.width_refused(no_width);
    rr7::ControlTable controls = quiet ? rr7::ControlTable{} : control_table(display, settings, data_folder, &settings_problems);
    if (!settings_problems.empty()) {
        std::string text;
        for (const std::string& line : settings_problems) text += (text.empty() ? "" : "\n") + line;
        menu.notify(text);
    }
    // Each flip's picture, kept for the window until it is shown.
    static std::mutex frame_mutex;
    static std::vector<uint8_t> frame;
    static uint32_t frame_width = 0, frame_height = 0;
    static int gpu_frame = -1;  // the last flip's picture, when the renderer keeps it on the GPU
    // F9's pictures: the game's last, as RR7_SAVE_FRAME writes it.
    menu.set_frame_source([](std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
        const std::lock_guard lock(frame_mutex);
        if (host::device_lost()) return false;
        if (gpu_frame >= 0) {
            try {
                rr7::renderer_frame_pixels(gpu_frame, rgba, width, height);
            } catch (const host::DeviceLost&) {
                return false;
            }
        } else {
            rgba = frame;
            width = frame_width;
            height = frame_height;
        }
        return !rgba.empty() && rgba.size() >= size_t{width} * height * 4;
    });
    static std::atomic<uint64_t> flips{0};
    // The RSX sends synthesized pictures and then a native flip as a batch.
    // Keep their phase offsets so the window can present each due picture in order.
    using FrameClock = std::chrono::steady_clock;
    static std::atomic<uint64_t> pictures{0};
    static std::array<rr7::Frame, rr7::InterpolationCadence::kMaxExtraFrames> between_frames{};
    static size_t between_count = 0;
    static rr7::PictureSchedule<rr7::Frame> due_frames;
    static rr7::FlipPeriod flip_period;
    // frame_mutex is held. A stalled window needs only the newest due picture.
    const auto publish_due = [](FrameClock::time_point now) {
        due_frames.take_due(now, [](const rr7::Frame& image) {
            gpu_frame = image.gpu_frame;
            frame.clear();
            frame_width = image.width;
            frame_height = image.height;
            ++pictures;
        });
    };
    // A development aid: RR7_SAVE_FRAME=<n>[,<n>...] writes the nth flip's picture to frame-<n>.bmp in the current folder.
    static const std::set<uint64_t> save_frames = flips_asked("RR7_SAVE_FRAME");
    rr7::set_present_sink([publish_due](const rr7::Frame& f) {
        {
            const std::lock_guard lock(frame_mutex);
            const auto now = std::chrono::steady_clock::now();
            if (f.between) {
                if (between_count < between_frames.size()) between_frames[between_count++] = f;
                if (between_count == 1 && (g_pairs_wanted || save_frames.contains(flips + 1))) {
                    std::vector<uint8_t> pixels;
                    uint32_t width = 0, height = 0;
                    rr7::renderer_frame_pixels(f.gpu_frame, pixels, width, height);
                    write_bmp_later(flips + 1, std::move(pixels), width, height, "between");
                }
                return;
            }
            flip_period.flip(now);
            publish_due(now);
            if (f.paced && !f.rgba) {
                for (size_t i = 0; i < between_count; ++i)
                    due_frames.add(between_frames[i], now, flip_period.period(), double{between_frames[i].phase}, double{between_frames[i].lead});
                if (!f.between_samples) due_frames.add(f, now, flip_period.period(), 1.0, double{f.lead});
                publish_due(now);
            } else {
                due_frames.clear();  // (nothing between: shown at once)
                if (f.rgba) frame.assign(f.rgba, f.rgba + size_t{f.width} * f.height * 4);
                else frame.clear();
                gpu_frame = f.gpu_frame;
                frame_width = f.width;
                frame_height = f.height;
                ++pictures;
            }
            between_count = 0;
            const uint64_t n = ++flips;
            rr7::stop_state::flipped();
            if (n == 1 || n % 600 == 0) qilin::rt::log("flip %llu: %ux%u", static_cast<unsigned long long>(n), f.width, f.height);
            if (n == 1) {
                g_start.say();
                // (This start got as far as a picture. Not removed here: this is the RSX's thread, with the window's lock held.)
                qilin::host::file_worker().post([] {
                    std::error_code ec;
                    std::filesystem::remove(starting_file(qilin::host::user_folder()), ec);
                });
            }
            const bool of_pair = g_pairs_wanted != 0;
            if (of_pair) --g_pairs_wanted;
            if (of_pair || save_frames.contains(n)) {
                std::vector<uint8_t> pixels;
                uint32_t width = f.width, height = f.height;
                if (f.rgba) pixels.assign(f.rgba, f.rgba + size_t{width} * height * 4);
                else rr7::renderer_frame_pixels(f.gpu_frame, pixels, width, height);
                write_bmp_later(n, std::move(pixels), width, height);
            }
        }
        // The RSX's thread is held here, its picture handed over, while the settings menu pauses the game (pause.hpp).
        rr7::renderer_while_away([] { rr7::hold_while_paused(rr7::HoldPoint::flip); });
    });
    host::recover_lost_devices(true);  // (from here on draw_again, below, makes everything again)
    // A development aid: RR7_DRIVER=<file> plays the run from the file's commands (test_driver.hpp).
    const std::unique_ptr<DriverRun> driver = DriverRun::asked([](uint64_t n) {
        std::vector<uint8_t> pixels;
        uint32_t width = 0, height = 0;
        {
            const std::lock_guard lock(frame_mutex);
            if (gpu_frame >= 0) rr7::renderer_frame_pixels(gpu_frame, pixels, width, height);
            else pixels = frame, width = frame_width, height = frame_height;
        }
        if (!pixels.empty()) write_bmp_later(n, std::move(pixels), width, height);
    });
    static rr7::GameInfo game_info = std::move(info);
    g_start.game = std::chrono::steady_clock::now();
    static const qilin::Elf* program = &*elf;
    // The game's first thread, on a stack of kGuestStackBytes (this thread, the window's, runs none of its code).
    rr7::GuestThread([] {
        rr7::run(*program, {qilin::rt::kLiftedFunctions, qilin::rt::kLiftedFunctionCount}, {qilin::rt::kLiftedSpuPrograms, qilin::rt::kLiftedSpuProgramCount}, std::move(game_info));
    }).detach();
    // Until the game's first flip, black.
    const uint8_t black[4] = {0, 0, 0, 255};
    try {
        display.present(1, 1, black, 16.0f / 9.0f, 1080);
    } catch (const host::DeviceLost&) {
    }
    display.pause_frame_times();
    uint64_t shown = 0;
    int shown_gpu_frame = -1;
    const auto present_gpu_frame = [&](bool new_picture) {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t image_width = 0, image_height = 0, lines = 0;
        const std::lock_guard frames(rr7::renderer_frames_mutex());
        float aspect = 16.0f / 9.0f;
        rr7::renderer_frame_image(shown_gpu_frame, image, view, image_width, image_height, aspect, lines);
        display.present_image(image, view, image_width, image_height, aspect, lines,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, new_picture);
    };
    std::vector<uint8_t> picture;
    const std::vector<Press> presses = presses_asked();
    uint32_t width = 0, height = 0;
    // A development aid: RR7_SECONDS=<n> ends the run after n seconds, writing the last flip's picture (frame-0.bmp) and
    // where the renderer's time went.
    const char* seconds = std::getenv("RR7_SECONDS");
    const uint64_t duration = number_asked("RR7_SECONDS", 0);
    rr7::disturb::check();
    const auto run_started = std::chrono::steady_clock::now();
    // (Headless, the pictures are shown only while some are still to be written: RR7_SAVE_SHOWN, above.)
    std::set<uint64_t> save_shown = flips_asked("RR7_SAVE_SHOWN");
    // A thread that only watches, as the other recomps have: it says in the log when the game shows no new frame for
    // 10 s while not paused (stuck, or a long load), when this loop (input, the menu, presenting) stops for 5 s, and
    // when each goes again. It changes nothing: the log is for working out what happened.
    static std::atomic<uint64_t> main_passes{0};
    static std::atomic<bool> in_dialog{false};  // (a dialog of the system's holds this loop and the game: not stuck)
    // No picture yet 20 s after the start (not paused, no dialog open): said in the log with where each of the game's
    // threads is, and on screen, which stayed black with nothing said (GitHub issue 2). A dialog of the system's left
    // unanswered for 20 s is said in the log too: it is a window of its own, which another may hide.
    static std::atomic<bool> no_picture{false};
    static std::atomic<bool> stands_still{false};  // no new frame for half a minute, in the middle of the game
    static std::atomic<bool> slept{false};  // (it woke more than ten seconds late: the computer slept)
    const auto watch = [] {
        uint64_t seen_flips = flips.load(), seen_passes = main_passes.load();
        unsigned main_still = 0, waiting = 0, dialog_open = 0;
        rr7::FreezeWatch freeze;
        for (;;) {
            const double before = clock_with_sleep();
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (clock_with_sleep() - before > 10.0) slept = true;
            rr7::clock_beat();
            if (in_dialog.load()) {
                if (++dialog_open == 20)
                    qilin::rt::log("watchdog: the system's dialog has waited 20 s for an answer (a message box of its own: if it can't be seen, "
                                   "another window may be over it; Alt+Tab finds it)");
            } else {
                dialog_open = 0;
            }
            // (A wait for the disc's drive has words of its own: that it is to be connected, and the game goes on then.)
            const bool held = rr7::pause_requested() || in_dialog.load() || rr7::fs_waits_for_disc.load() > 0;
            if (flips.load() == 0 && !held && ++waiting == 20) {
                qilin::rt::log("watchdog: no picture from the game 20 s after its start; where its threads are:");
                rr7::log_where_all_are();
                no_picture = true;
            }
            {
                const uint64_t f = flips.load();
                const rr7::FreezeWatch::Say say = freeze.look(f != seen_flips, held, f != 0);
                seen_flips = f;
                if (say.again_after) qilin::rt::log("watchdog: the game shows frames again, after %u s without a new one", say.again_after);
                if (say.still)
                    qilin::rt::log("watchdog: the game has shown no new frame for 10 s (stuck, or a long load), at flip %llu", static_cast<unsigned long long>(f));
                if (say.list) rr7::log_where_all_are();
                if (say.player) {
                    qilin::rt::log("watchdog: no new frame for 30 s: the player is told");
                    stands_still = true;
                }
                if (say.player_again) stands_still = false;
            }
            if (const uint64_t p = main_passes.load(); p != seen_passes || in_dialog.load()) {
                if (main_still >= 5) qilin::rt::log("watchdog: the main loop runs again, after %u s stopped", main_still);
                seen_passes = p, main_still = 0;
            } else if (++main_still == 5) {
                qilin::rt::log("watchdog: the main loop (input, the menu, presenting) has been stopped for 5 s");
            }
        }
    };
    qilin::rt::wanted_thread("the watchdog", [&] { std::thread(watch).detach(); });
    rr7::PadState published_pad;
    // The window as it is left (its size and place, and whether maximized), kept for the next start as the game ends. It
    // opened at 1280 by 720 in the middle every time.
    const auto remember_window = [&] {
        int x = settings.window_x, y = settings.window_y;
        int w = static_cast<int>(settings.window_width), h = static_cast<int>(settings.window_height);
        bool maximized = settings.window_maximized;
        if (quiet || !display.window_geometry(x, y, w, h, maximized)) return;
        if (!maximized && (w < 320 || h < 200 || w > 8192 || h > 8192)) return;
        const auto place = [](int v) { return v == rr7::kWindowCentered ? v : std::clamp(v, -32767, 32767); };
        x = place(x), y = place(y);
        const auto width_now = static_cast<unsigned>(w), height_now = static_cast<unsigned>(h);
        if (x == settings.window_x && y == settings.window_y && width_now == settings.window_width && height_now == settings.window_height &&
            maximized == settings.window_maximized)
            return;
        settings.window_x = x, settings.window_y = y, settings.window_maximized = maximized;
        settings.window_width = width_now, settings.window_height = height_now;
        rr7::save_settings_later(data_folder, settings);  // (exit_process waits for it)
    };
    // Asked to quit: the window is gone at once, and what is still to be written (a save, the pipelines) is written behind it.
    const auto hide_window = [&] {
        rr7::begin_end();  // (the sound goes with the window)
        qilin::rt::log("%.*s", static_cast<int>(rr7::kEnding.size()), rr7::kEnding.data());  // (the next start looks for it)
        display.stop_wheel_force_test();
        display.use_wheel_forces(false);  // (no push goes on while the last things are written)
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
        if (auto* const window = static_cast<SDL_Window*>(display.sdl_window())) SDL_HideWindow(window);
#endif
    };
    // The newest of the game's pictures, shown: once a pass of the loop below, and while the window is dragged or resized
    // (which holds that loop on Windows).
    const auto new_to_show = [&] {
        const std::lock_guard lock(frame_mutex);
        const auto due = due_frames.next_due();
        return pictures != shown || (due && *due <= FrameClock::now());
    };
    const auto show_picture_now = [&] {
        while (!shown_sizes.empty() && flips.load() >= shown_sizes.begin()->first) {
            const auto [w, h] = shown_sizes.begin()->second;
            display.resize_headless(w, h), o.width = static_cast<int>(w), o.height = static_cast<int>(h);
            shown_sizes.erase(shown_sizes.begin());
        }
        // (What a new picture waits for doesn't hold up the controllers: they are looked at in time for the game, and the newest
        // picture there is then is the one shown.)
        if (new_to_show() && !display.ready_for_picture(rr7::next_look_at_controllers())) return;
        if (rr7::pause_requested()) display.pause_frame_times();  // the pause (the menu's, another window's) isn't a frame time
        {
            const std::lock_guard lock(frame_mutex);
            publish_due(FrameClock::now());
        }
        if (pictures != shown) {
            int on_gpu = -1;
            {
                const std::lock_guard lock(frame_mutex);
                on_gpu = gpu_frame;
                if (on_gpu < 0) picture = frame;
                width = frame_width, height = frame_height;
                shown = pictures;
            }
            shown_gpu_frame = on_gpu;
            if (shown_gpu_frame >= 0) {
                present_gpu_frame(true);
            } else {
                display.present(width, height, picture.data(), 16.0f / 9.0f, height);
            }
            menu.frame_shown(flips);  // (F9: a capture takes it)
            // (The first picture shown at or after each flip asked for: the window shows the newest, so may pass one by.)
            // (By the flips: `shown` counts the interpolated and generated frames too, and wrote shown-600 at flip 300.)
            if (quiet && !save_shown.empty() && flips.load() >= *save_shown.begin()) {
                const std::vector<uint8_t> pixels = display.read_back();
                write_bmp(*save_shown.begin(), pixels, o.width, o.height, "shown");
                save_shown.erase(save_shown.begin());
            }
        } else if (shown_gpu_frame >= 0) {
            // The renderer may have replaced the image stored for this frame slot.
            present_gpu_frame(false);
        } else {
            display.present_again();
        }
    };
    const auto show_picture = [&] {
        if (host::device_lost()) return;
        try {
            show_picture_now();
        } catch (const host::DeviceLost&) {  // (the loop below has it made again)
        }
    };
    // The graphics device lost (vulkan.hpp): the game held, all that draws let go of and made again on the device there is,
    // looked for once a second, the window answering meanwhile. True once it is done. The controllers, the sound and an open
    // menu stay as they are.
    bool graphics_gone = false;
    uint32_t scale_in_memory = UINT32_MAX;  // (the most this run draws at, once the graphics memory has run out)
    std::vector<std::chrono::steady_clock::time_point> losses;  // of the last two minutes
    std::chrono::steady_clock::time_point next_look{}, gone_since{};
    unsigned looks = 0;
    // How carefully the next starts draw (graphics_care.hpp), kept in the data folder; nothing: as usual.
    uint64_t calm_from = 0;  // the flip of the last loss
    const auto draw_as_usual = [&] {
        care_kept.reset();
        std::error_code ec;
        std::filesystem::remove(data_folder / rr7::kGraphicsCareFile, ec);
        if (ec) qilin::rt::log("%s can't be removed (%s): the next start draws carefully too", rr7::kGraphicsCareFile, ec.message().c_str());
        else qilin::rt::log("the next start draws as usual with this card and driver");
        menu.drawn_carefully({});
    };
    if (care_kept) menu.drawn_carefully(draw_as_usual);
    const auto let_go_of_graphics = [&] {
        rr7::renderer_let_go();
        {
            const std::lock_guard lock(frame_mutex);
            // (The last picture went with the device: black until the game's next.)
            gpu_frame = -1, frame = {0, 0, 0, 255}, frame_width = frame_height = 1, ++pictures;
            due_frames.clear();
            between_count = 0;
            flip_period.forget_last();
        }
        shown_gpu_frame = -1;
        menu.graphics_gone();
        display.graphics_gone();
    };
    const auto draw_again = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (!graphics_gone) {
            std::erase_if(losses, [&](const auto& t) { return now - t > std::chrono::minutes(2); });
            losses.push_back(now);
            const bool no_memory = host::lost_to_memory();
            if (no_memory) {
                const uint32_t drawn = std::min(settings.render_resolution, scale_in_memory);
                scale_in_memory = rr7::scale_after_shortage(drawn);
                rr7::renderer_set_render_scale(scale_in_memory);
                if (scale_in_memory < drawn) menu.notify(no_memory_for_it(scale_in_memory));
                else menu.notify("The graphics card's memory ran out. The game goes on; closing other programs helps.");
            }
            // (Memory used up is no fault of the card's or its driver's: nothing is done more carefully for it.)
            if (!no_memory) calm_from = flips, rr7::renderer_note_loss();
            // Made again more carefully each time, and from the second in two minutes at every start, until the driver is
            // another (graphics_care.hpp).
            if (!no_memory) {
                const host::Gpu& gpu = display.gpu();
                const rr7::GraphicsCare care{gpu.properties.vendorID, gpu.properties.deviceID, gpu.properties.driverVersion, rr7::next_care(gpu.care, losses.size())};
                host::Gpu::careful_with(0, 0, 0, care.level);
                if (losses.size() == 2) {
                    const bool kept = host::cache_file::write(data_folder / rr7::kGraphicsCareFile, rr7::to_text(care));
                    qilin::rt::log(kept ? "this card and driver are drawn with carefully from now on, at the next starts too (%s)" : "%s couldn't be written",
                                   rr7::kGraphicsCareFile);
                    care_kept = care, menu.drawn_carefully(draw_as_usual);
                }
            }
            if (losses.size() >= rr7::kLossesTooMany && no_memory) {
                const std::string next = rr7::lower_render_resolution(qilin::host::user_folder());
                qilin::rt::fatal("The graphics card's memory ran out again and again, and the game can't go on drawing. Your saves are safe: close other "
                                 "programs and start the game again.%s%s", next.empty() ? "" : " ", next.c_str());
            }
            if (losses.size() >= rr7::kLossesTooMany)
                qilin::rt::fatal("The graphics driver stopped, and the game can't go on drawing. Your saves are safe: start the game again. If it keeps "
                                 "happening, update the graphics driver.");
            qilin::rt::log("the graphics device is lost: the game is held while everything on it is made again");
            rr7::request_pause(true, rr7::PauseFor::lost_device);
            let_go_of_graphics();
            graphics_gone = true, next_look = gone_since = now, looks = 0;
        }
        if (now < next_look) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return false;
        }
        next_look = now + std::chrono::seconds(1);
        std::string why;
        try {
            if (display.graphics_back(why)) {
                rr7::renderer_start(display.gpu(), queue, data_folder, /*recovering=*/!host::lost_to_memory());
                configure_texture_packs(texture_pack_settings.first, texture_pack_settings.second);
                display.set_pipeline_cache(rr7::renderer_pipeline_cache());
                menu.graphics_back();
                graphics_gone = false;
                qilin::rt::log("the game draws again, on %s, %.1f s after the loss", display.device_name().c_str(),
                               std::chrono::duration<double>(std::chrono::steady_clock::now() - gone_since).count());
                host::device_made_again();
                rr7::request_pause(false, rr7::PauseFor::lost_device);
                return true;
            }
        } catch (const host::DeviceLost&) {
            let_go_of_graphics();
            why = "it was lost again";
        }
        if (looks++ == 0) qilin::rt::log("no graphics device yet (%s): looked for once a second", why.c_str());
        if (quiet && now - gone_since > std::chrono::seconds(90)) qilin::rt::fatal("no graphics device came back within 90 seconds (%s)", why.c_str());
        return false;
    };
    // A picture that is in the window already isn't presented again: the loop waits for the game's next one, or until the next
    // of those between is due. (It looked for one every millisecond: up to that much late, and a thousand wakes a second, also
    // where none are made.)
    if (!quiet)
        display.set_idle_wait([](std::chrono::nanoseconds most) {
            std::optional<FrameClock::time_point> due;
            {
                const std::lock_guard lock(frame_mutex);
                due = due_frames.next_due();
            }
            if (due) most = std::clamp<std::chrono::nanoseconds>(*due - FrameClock::now(), std::chrono::nanoseconds(0), most);
            // (And for a look at the controllers just before the game's own: it was given what they were up to 4 ms before.)
            most = std::min<std::chrono::nanoseconds>(most, rr7::next_look_at_controllers() - FrameClock::now());
            rr7::wait_for_flip(most);
        });
    if (!quiet)
        display.set_live_resize([&] {
            main_passes.fetch_add(1, std::memory_order_relaxed);
            show_picture();
        });
    // Put away, the app may be ended without another word: the menu's changes, a save being written and the log's last lines
    // are on the disk before the system hears that the app is ready for it. (Limited waits: the system ends one that takes
    // more than some five seconds.)
    display.set_background_step([&] {
        menu.save_if_open();
        rr7::renderer_pipelines_keep(true);
        (void)qilin::host::wait_for_files(std::chrono::seconds(1));
        if (rr7::save_commit_lock().try_lock_for(std::chrono::seconds(1))) rr7::save_commit_lock().unlock();
        qilin::rt::flush_log();
    });
    // The host's other ways of asking the program to end (quit_request.hpp: Ctrl+C, the console closed, signing out): from
    // now, the loop below takes them. (The sign-out's window after the game's own: SDL has set the DPI awareness by then.)
    qilin::host::take_quit_requests(!quiet);
    if (!quiet) qilin::host::watch_session_end();
#if !defined(QILIN_IOS)
    bool away = false;                          // (pause_unfocused holds the game)
#endif
    bool was_split = false;                     // two play
    rr7::PadsAway pads_away, players_away;      // the controllers that went; whose, while two play
    while (display.poll() && !qilin::host::quit_requested()) {
        main_passes.fetch_add(1, std::memory_order_relaxed);
        rr7::clock_beat();
#if !defined(QILIN_IOS) && !defined(__ANDROID__)  // (an app put away is the system's own pause)
        if (slept.exchange(false) && !quiet && settings.pause_asleep) menu.pause_for("Paused: the computer slept. Close this menu to go on.");
#endif
#if defined(_WIN32)
        {
            // (A turn of the loop later: the window may have lost the focus with it, which is a pause of its own.)
            static bool left = false;
            if (rr7::pause_for_it(left, !quiet && settings.pause_asleep, menu.is_open() || away, rr7::pause_requested()))
                menu.pause_for("Paused: the computer was locked. Close this menu to go on.");
            left |= qilin::host::take_session_left();
        }
#endif
#if !defined(QILIN_IOS)  // (iPadOS: out of the front is the background)
        if (const bool gone = !quiet && settings.pause_unfocused && !display.focused() && (away || flips > 0); gone != away) {
            // (Not before the first picture: it would stand on a black screen, with nothing to say why.)
            away = gone;
            qilin::rt::log(away ? "the window lost the focus: the game is paused (pause_unfocused)" : "the window has the focus: the game goes on");
            rr7::request_pause(away, rr7::PauseFor::unfocused);
#if defined(__ANDROID__)
            menu.pause_note(away ? "Paused: another app is in front. Touch the picture to go on." : "");
#else
            menu.pause_note(away ? "Paused: another window is in front." : "");
#endif
        }
#endif
        for (const qilin::host::PadNews& news : display.take_pad_news()) {
            if (quiet) continue;
            if (news.kind == qilin::host::PadNews::Kind::lost) pads_away.lost(news.name, SDL_GetTicks(), news);
            else if (news.kind == qilin::host::PadNews::Kind::back) menu.unsay(pads_away.back(news.name));
            else menu.notify(rr7::pad_words(news, false, was_split).text, 8000);
        }
        for (const rr7::PadWords& said : pads_away.due(SDL_GetTicks(), settings.pause_on_disconnect, was_split,
                                                       display.pads_used_within(10'000) || display.keyboard_used_within(10'000))) {
            if (said.pauses) menu.pause_for(said.text);
            else menu.notify(said.text, 8000);
        }
        for (const rr7::PadWords& said : players_away.due(SDL_GetTicks(), false, true, false)) menu.notify(said.text, 12000);
#if defined(QILIN_IOS) || defined(__ANDROID__)
        if (display.take_low_memory()) rr7::renderer_low_memory();
        if (display.in_background()) {
            if (!park_in_background(display, main_passes)) {
                rr7::little_time_left();
                break;
            }
            continue;
        }
#endif
        if (host::device_lost() && !draw_again()) continue;
        {
            // (The watchdog's word, above: shown until the first picture comes.)
            static const std::string no_picture_text =
                "Ridge Racer 7 has shown no picture in the 20 s since it started. What it is doing is written to ridgeracer7.log in\n" + qilin::shown_path(data_folder) +
                ".\nIf it stays black, close it and start it again: the next start leaves out other programs' overlays (Steam's, OBS's,\n"
                "RivaTuner's...), which can stop a game starting. If that doesn't help, please report it with that log.";
            static const std::string still_text =
                "The game has stood still for half a minute. If it doesn't go on, close it and start it again: what was saved is safe.\n"
                "To report it, send ridgeracer7.old.log, which is there after that start, from\n" + qilin::shown_path(data_folder) + ".";
            static bool told = false, told_still = false;
            if (no_picture && !told) {
                told = true;
                menu.notify(no_picture_text, 600000);
            } else if (told && flips > 0) {
                told = false, no_picture = false;
                menu.unsay(no_picture_text);
            }
            if (const bool still = stands_still; still != told_still) {
                told_still = still;
                if (still) menu.notify(still_text, 600000);
                else menu.unsay(still_text);
            }
        }
        if (const std::string note = rr7::take_save_note(); !note.empty()) menu.notify(note);
        menu.tick();
#if defined(QILIN_IOS)
        qilin::host::rest_screen(menu.is_open());  // (the game and its sound wait: the screen may go off)
#else
        qilin::host::rest_screen(menu.is_open() || away || display.minimized());  // (minimised, it is another program's screen)
#endif
        // The pipelines made since the last time, to disk while the game waits (asked once a second: most find nothing to do).
#if defined(QILIN_IOS)
        const bool waiting = menu.is_open();
#else
        const bool waiting = menu.is_open() || away;
#endif
        static bool was_waiting = false;
        static auto next_keep = std::chrono::steady_clock::time_point{};
        if (const auto now = std::chrono::steady_clock::now(); waiting && (!was_waiting || now >= next_keep))
            next_keep = now + std::chrono::seconds(1), rr7::renderer_pipelines_keep(!was_waiting);
        was_waiting = waiting;
        if (menu.quit_requested()) {
            qilin::rt::log("quit from the settings menu");
            remember_window();
            hide_window();
            finish_saves();
            std::fflush(nullptr);
            rr7::exit_process(0);
        }
        // (One step a run: the next start is what shows whether that one holds.)
        if (care_kept && flips - calm_from >= rr7::kCalmFlips) {
            if (const auto less = rr7::less_careful(*care_kept)) {
                (void)host::cache_file::write(data_folder / rr7::kGraphicsCareFile, rr7::to_text(*less));
                qilin::rt::log("half an hour without the graphics driver stopping: the next start draws less carefully, step %u", less->level);
                care_kept.reset();
            } else {
                draw_as_usual();
            }
        }
        if (menu.take_controls_changed()) controls = control_table(display, settings, data_folder);
        // Full screen as last left (F11, Alt+Enter), kept for the next start.
        if (display.take_fullscreen_changed() && display.fullscreen() != settings.fullscreen) {
            settings.fullscreen = display.fullscreen();
            rr7::save_settings_later(data_folder, settings);
        }
        // The sound's volume as the settings have it, silent while another window has the keyboard if they ask.
        const std::pair volume{settings.volume, settings.muted || (settings.mute_unfocused && !display.focused())};
        if (volume != published_volume) {
            rr7::set_audio_volume(volume.first, volume.second);
            published_volume = volume;
        }
        rr7::set_audio_shape(settings.mono, settings.night_mode, settings.balance);
        rr7::set_audio_device(settings.sound_device);
        display.set_stick_deadzone(settings.stick_deadzone);
        display.set_wheel(settings.wheel_pedals, settings.wheel_turn);
        rr7::set_audio_extra_latency(settings.sound_extra_ms);
        rr7::renderer_set_anisotropy(settings.anisotropy);
        if (change_settings_when_asked(settings, flips)) display.set_picture(rr7::picture_of(settings));  // (as the menu does)
        if (static uint32_t chosen = settings.render_resolution; chosen != settings.render_resolution) chosen = settings.render_resolution, scale_in_memory = UINT32_MAX;  // (the player's new choice: tried)
        rr7::renderer_set_render_scale(std::min(settings.render_resolution, scale_in_memory));
        // The graphics memory didn't hold the render resolution asked for, or wouldn't by what the graphics card says it has. The
        // setting stays the player's: another program may have taken the memory, and is gone at the next start.
        if (const uint32_t lowered = rr7::renderer_take_lowered_scale(); lowered && lowered < settings.render_resolution) menu.notify(no_memory_for_it(lowered));
        if (const uint32_t instead = rr7::renderer_take_refused_scale()) menu.notify(no_memory_for_it(instead));
        if (rr7::renderer_take_lowered_width()) menu.notify("The graphics card's memory doesn't hold the wide picture. The game draws 16:9 now.");
        if (rr7::renderer_take_fsr3_given_up()) menu.notify("FSR 3 is off until the next start: the graphics card couldn't run it.");
        rr7::renderer_set_in_front(quiet || display.focused());
        // Another shape of the picture, by the setting or as the window goes to another monitor: the renderer's from its next
        // flip, and the game's cameras' as soon as it is so.
        static auto next_shape = std::chrono::steady_clock::time_point{};
        static std::string shape_seen = settings.aspect_ratio;
        if (const auto now = std::chrono::steady_clock::now(); settings.aspect_ratio != shape_seen || now >= next_shape) {
            next_shape = now + std::chrono::seconds(1), shape_seen = settings.aspect_ratio;
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
            // An ultrawide screen had the game's 16:9 between two bars until the player found the setting: asked about once.
            int w = 0, h = 0;
            if (!quiet && !settings.wide_offered && SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(display.sdl_window()), &w, &h) && h > 0) {
                const float wide = rr7::width_to_offer(screen_shape(), static_cast<float>(w) / static_cast<float>(h));
                menu.width_on_offer(wide > 1.0f && cameras_known && rr7::cameras_follow_the_width() && rr7::renderer_widescreen_for(wide) > 1.0f);
            }
#endif
            if (const float asked = width_asked(); asked != requested_width) {
                requested_width = asked;
                menu.width_refused(why_no_width(asked));
                // (Lifted code older than this doesn't say when a camera is updated: from the next start there.)
                if (cameras_known && rr7::cameras_follow_the_width()) rr7::renderer_set_widescreen(asked);
            }
        }
        static float cameras_width = rr7::renderer_widescreen();
        if (const float now = rr7::renderer_widescreen(); now != cameras_width) rr7::set_aspect_patch(cameras_width = now);
        rr7::renderer_set_original_display(bool(settings.enhanced_display));
        rr7::renderer_set_motion_blur(settings.motion_blur);
        // A phone or tablet that is hot or saves its battery draws the game's own pictures only, until it is itself again.
        static bool sparing = false;
        static auto next_heat = std::chrono::steady_clock::time_point{};
        if (const auto now = std::chrono::steady_clock::now(); now >= next_heat) {
            next_heat = now + std::chrono::seconds(1);
            if (const bool is = rr7::phone::sparing(settings.interpolate_saving); is != sparing) {
                sparing = is;
                qilin::rt::log(is ? "the device is hot or saves its battery: no pictures between the game's" : "the device is itself again");
            }
        }
        // Headless replay runs can exercise the same cadence without a high-refresh monitor.
        static const uint64_t test_refresh = number_asked("RR7_INTERPOLATION_HZ", 0);
        const double display_hz = test_refresh > 0 ? static_cast<double>(test_refresh) : display.refresh_hz();
        const double interpolation_hz = std::isfinite(display_hz) && display_hz > 0.0 ? rr7::InterpolationCadence::for_display(display_hz, settings.vsync && !settings.variable_refresh) : 120.0;
#if !defined(QILIN_IOS) && !defined(__ANDROID__)
        // (Only to a player who loses pictures by it: a 60 Hz display has none in between.)
        static bool told = false;
        if (sparing && settings.interpolate && interpolation_hz > 60.5 && !std::exchange(told, true))
            menu.notify("The computer's battery saver is on: the game draws its own 60 pictures a second and none between them until it is off or plugged in. A box below Frame rate on the Display page keeps them.", 8000);
#endif
        // Minimised, or wholly behind other windows, the game goes on but draws nothing between its own pictures.
        const bool unseen = !quiet && display.out_of_sight();
        // Fewer where drawing them all makes the game itself late (a second of play at a time: none while it is paused).
        static rr7::InterpolationEase ease;
        static double eased_hz = 0;
        static uint64_t eased_flips = 0, eased_films = 0;
        static auto eased_at = std::chrono::steady_clock::time_point{};
        const double wanted_hz = settings.interpolate && !sparing ? interpolation_hz : 0.0;
        static double eased_from = -1;
        rr7::renderer_expect_interpolation(wanted_hz);
        if (const auto now = std::chrono::steady_clock::now(); waiting || unseen || wanted_hz != eased_from) {
            if (wanted_hz != eased_from) eased_hz = ease.next(wanted_hz, 0), eased_from = wanted_hz;
            eased_flips = flips, eased_films = rr7::renderer_film_pictures(), eased_at = now;
        } else if (now - eased_at >= std::chrono::seconds(1)) {
            const uint64_t made = flips, films = rr7::renderer_film_pictures();
            const double before = eased_hz;
            eased_hz = ease.next(wanted_hz, static_cast<double>(made - eased_flips) / std::chrono::duration<double>(now - eased_at).count(), films != eased_films);
            if (eased_hz != before)
                qilin::rt::log("pictures between the game's: %.0f a second in all%s", eased_hz > 0 ? eased_hz : 60.0,
                               eased_hz < before ? " (the game itself was late with more)" : "");
            eased_flips = made, eased_films = films, eased_at = now;
        }
        rr7::renderer_set_interpolation(eased_hz > 0 && !unseen, eased_hz);
        // What F3 and F9 say of the frame times is of the picture as it is set now: it held twenty seconds of the one before.
        // (Not as the rate is eased: the late frames that did it are what is looked for.)
        static auto timed = std::tuple<bool, bool, bool, unsigned, bool, std::string, bool, bool, double>{};
        if (auto now = std::tuple<bool, bool, bool, unsigned, bool, std::string, bool, bool, double>{
                settings.vsync, settings.variable_refresh, settings.low_latency, settings.render_resolution, settings.interpolate, settings.fsr3, settings.smaa, settings.fsr, display_hz};
            now != timed) {
            timed = std::move(now);
            display.forget_frame_times();
        }
        rr7::renderer_set_fsr3(rr7::fsr3_ratio(settings), static_cast<float>(settings.sharpness) / 100.0f, fsr3_generates() && !sparing);
        const bool generated = fsr3_generates() && rr7::fsr3_ratio(settings) > 0.0f;
        const double asked_hz = sparing ? 60.0 : generated ? 120.0 : settings.interpolate ? std::max(120.0, interpolation_hz) : 60.0;
        qilin::host::ask_picture_rate(static_cast<int>(std::lround(asked_hz)));
        {
            float across = 0.0f, down = 0.0f;  // (where the HUD goes: the menu changes it as it shows)
            rr7::hud_insets(settings, across, down);
            rr7::renderer_set_hud(settings.hud == "middle" ? 1u : settings.hud == "stretched" ? 2u : 0u, across, down);
        }
        const auto requested_packs = std::pair{settings.texture_packs, settings.dump_textures};
        if (requested_packs != texture_pack_settings) {
            configure_texture_packs(requested_packs.first, requested_packs.second);
            texture_pack_settings = requested_packs;
        }
        if (seconds && static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - run_started).count()) >= duration) {
            const std::lock_guard lock(frame_mutex);
            uint32_t saved_width = frame_width, saved_height = frame_height;
            try {
                if (gpu_frame >= 0) rr7::renderer_frame_pixels(gpu_frame, frame, saved_width, saved_height);
            } catch (const host::DeviceLost&) {
            }
            if (!frame.empty()) write_bmp(0, frame, saved_width, saved_height);
            rr7::renderer_report();
            rr7::profile_report();
            rr7::spu_report();
            rr7::disturb::report();
            rr7::rsx_report();
            rr7::fs_report();
            qilin::rt::log_write_report();
            rr7::trace::write();
            finish_saves();
            rr7::stop_state::report([](const char* line) { qilin::rt::log("  %s", line); });
            qilin::rt::log("stopped: RR7_SECONDS's %s seconds are over, at flip %llu", seconds, static_cast<unsigned long long>(flips.load()));
            std::fflush(nullptr);
            rr7::exit_process(0);  // (which writes a profiling build's counts: cmake/toolchain.cmake)
        }
        {
            rr7::PadState pressed;
            const uint64_t now = flips;
            for (const Press& p : presses)
                if (now >= p.flip && now <= p.last) {
                    (p.second ? pressed.digital2 : pressed.digital1) |= p.bit;
                    if (p.pressure >= 0) pressed.pressure[p.pressure] = 255;
                }
            rr7::PadState pressed_second;
            if (driver) driver->step(now, pressed, pressed_second);
            rr7::heap_marks_look(now);
            // The menu's input does not reach the game.
            static rr7::LetGo let_go, let_go_second;  // (the press that closes the menu isn't the game's)
            if (menu.is_open()) let_go.ask(), let_go_second.ask();
            // A second player's controller is there for the game as soon as it is connected, but is player one's too until the
            // game is in Multi Battle or Pair Time Attack (two_players.hpp).
            display.set_second_player(settings.second_player);
            const bool second_pad = !quiet && display.second_player_there();
            const bool second_there = second_pad || (driver && driver->second_there());
            const bool first_away = !quiet && display.first_player_away();
            static rr7::TwoPlay two_play;
            const rr7::TwoPlay::Now players = two_play.look(rr7::two_players_now(), settings.second_player, second_there, first_away);
            const bool split = players.split;
            if (players.changed) let_go.ask(), let_go_second.ask();  // (a button held as a controller changes hands isn't pressed by the other player)
            if (split != was_split) {
                was_split = split;
                qilin::rt::log(split ? "(controllers) two play: the second player's controller is their own" : "(controllers) one plays: every controller is player one's");
                if (split) menu.two_play_begin();
            }
            // (The game says nothing of it in a race: that player's car only rolls to a stop.)
            static const std::string second_lost_text =
                "Player two's controller was disconnected. Connect it again to go on. If they had paused the game, hold Start to end the pause.";
            static const std::string first_lost_text =
                "Player one's controller was disconnected. Connect it again to go on. If they had paused the game, hold Start to end the pause.";
            if (players.second_lost) {
                qilin::rt::log("(controllers) player two's was disconnected");
                players_away.lost(second_lost_text, SDL_GetTicks(), {}, second_lost_text);
            } else if (players.first_lost) {
                qilin::rt::log("(controllers) player one's was disconnected");
                players_away.lost(first_lost_text, SDL_GetTicks(), {}, first_lost_text);
            }
            if (second_there || !split)
                if (const std::string over = players_away.back(second_lost_text); !over.empty()) menu.unsay(over);
            if (!first_away || !split)
                if (const std::string over = players_away.back(first_lost_text); !over.empty()) menu.unsay(over);
            const rr7::PlayersPads asked_for = rr7::players_pads(pressed, pressed_second, split);
            pressed = asked_for.first, pressed_second = asked_for.second;
            // A steering wheel that can be given forces is the game's own to read and to push; while the menu is open, or
            // the game doesn't run, nothing pushes it.
            const bool forces = display.use_wheel_forces(settings.wheel_force && !quiet);
            rr7::set_wheel(forces);
            const bool as_wheel = rr7::wheel_read();
            rr7::WheelState wheel = rr7::compose_wheel(pressed, {});
            rr7::PadState current = quiet || menu.is_open() ? pressed : let_go.look(read_pad(display, controls, pressed, menu.touch_state(), as_wheel ? &wheel : nullptr, split), SDL_GetTicks());
            rr7::PadState second = pressed_second;
            if (second_pad && split && !menu.is_open())
                second = let_go_second.look(rr7::players_pads(rr7::compose(controls, pads_input(display.player_pads(2))), pressed_second, false).first, SDL_GetTicks());
            static rr7::StandIn stand_in;
            if (split) stand_in.look(current, second, first_away, !second_there, SDL_GetTicks());
            rr7::set_second_pad(players.second_port ? &second : nullptr);
            if (as_wheel) {
                wheel.digital1 = current.digital1, wheel.digital2 = current.digital2;  // (let_go's and RR7_PRESS's)
                rr7::set_wheel_state(wheel);
            }
            static qilin::host::WheelForceGate gate;
            qilin::host::WheelForces asked = rr7::wheel_forces();
            const float part = gate.look(asked, !forces || menu.is_open() || rr7::pause_requested() || !display.focused(), flips, SDL_GetTicks());
            if (forces)
                display.play_wheel_forces(asked, part * static_cast<float>(settings.wheel_force_strength) / 100.0f, settings.wheel_force_reverse);
            if (current != published_pad) {
                rr7::set_pad_state(current);
                published_pad = current;
            }
        }
        // A dialog of the system's that asks the player something: a message box of the host's, over the window.
        {
            std::string text;
            uint32_t buttons = 0;
            // A development aid: RR7_ANSWER=<1 yes or OK, 2 no, 3 back> answers the system's dialogs without showing them.
            static const char* const answer = [] {
                const char* const a = std::getenv("RR7_ANSWER");
                // (Read by atoi, anything else answered with button 0, which none of its dialogs offers.)
                if (a && !(a[0] >= '1' && a[0] <= '3' && !a[1])) qilin::rt::fatal("RR7_ANSWER is 1 (yes or OK), 2 (no) or 3 (back), not \"%s\"", a);
                return a;
            }();
            const uint64_t dialog = rr7::take_dialog(text, buttons);
            if (dialog && answer) {
                rr7::answer_dialog(dialog, answer[0] - '0');
            } else if (dialog) {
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
                // (Over the game's window, which comes forward for it; and flashed in the taskbar while another program
                // has the focus, so that a box behind it is found.)
                if (box.window) {
                    SDL_RaiseWindow(box.window);
                    if (!display.focused()) SDL_FlashWindow(box.window, SDL_FLASH_UNTIL_FOCUSED);
                }
                qilin::rt::log("the system's dialog is shown in a message box of its own over the window");
                in_dialog = true;
                const bool shown_box = SDL_ShowMessageBox(&box, &chosen);
                in_dialog = false;
                if (!shown_box) qilin::rt::fatal("the host can't show the system's dialog: %s", SDL_GetError());
                rr7::answer_dialog(dialog, chosen < 0 ? 3 : chosen);
            }
        }
        // The game's Delete Data: the menu's screen for it (menu.cpp); answered by RR7_ANSWER too, the newest save deleted (1) or none.
        if (static const char* const answer = std::getenv("RR7_ANSWER"); answer) {
            static rr7::DeleteScreen asked;
            static uint64_t answered = 0;
            if (rr7::delete_screen(asked) && asked.id != answered) {
                const bool deletes = answer[0] == '1' && std::getenv("RR7_SECONDS") && answered == 0 && !asked.saves.empty();
                rr7::answer_delete_screen(answered = asked.id, deletes ? asked.saves.front().name : std::string());
            }
        } else {
            menu.look_for_screens();
        }
        // A development aid: RR7_CAPTURE=<n> captures as F9 does from the nth flip (headless too: its frames as they come).
        static const uint64_t capture_at = number_asked("RR7_CAPTURE", 0);
        static bool captured = false;
        if (capture_at && !captured && flips >= capture_at) captured = true, menu.request_capture();
        if (quiet && save_shown.empty()) {
            static uint64_t seen = 0;
            if (const uint64_t now = flips; now != seen) seen = now, menu.frame_shown(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        show_picture();
    }
    qilin::rt::log(qilin::host::quit_requested() ? "asked to end (Ctrl+C, the console closed or the session ending)" : "the window was closed");
    menu.save_if_open();
    remember_window();
    hide_window();
    finish_saves();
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
        const auto [found, not_whole] = rr7::games_in(folder);
        if (found.size() == 1) return found[0];
        std::string text;
        if (found.empty() && !not_whole.empty()) {
            text = "The game's folder here can't be used yet: " + not_whole + " Then press Check again.";
        } else if (found.empty()) {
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
    qilin::rt::set_build("Ridge Racer 7", RIDGERACER7_VERSION);  // the log's first line: which build this is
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
