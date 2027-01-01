// Play <Title>: the downloads' launcher on Windows, Linux and macOS, one
// program for every game (kit/game.txt names the game and says what it
// needs: ADOPTING.md). It finds the player's data, a disc image or a folder
// (chosen or dragged onto the window, remembered in the per-user data
// folder), builds the game from it the first time and after an update
// (build.hpp), starts it, and updates the download from GitHub's releases
// (update.hpp).
//
// A download with several games (game.txt's `games`) shows them as a list:
// each game with its state (not set up, building, ready), its own disc,
// Play, Remove (the built game goes, its saves and settings stay) and its
// build's progress. A disc dropped onto the window is identified and sets up
// whichever game it is. One build runs at a time; the others wait their
// turn. `--game <name>` (a game's own shortcut) starts that game straight
// away when it is ready; started from the list, a game that ends brings the
// list back. With game.txt's library_scan, the recompiler finds the games'
// discs in a folder the player chooses. A download of one game has no list:
// one game's screens, as before.
//
// game.txt's optional features: input = either (a file or a folder), with
// extract_disc_images (the kit's extractor unpacks an image first);
// prepare_shaders (after a build); crash_report ("Save crash report" when
// the game stops with an error); ios = 0 (no "Play on iPad" for a game);
// run_options and run_once (switches for the game's own options) and
// saves_commands (its saves taken out, put in and put back), on the More page;
// content_check, content_unlock and content_label (a download of one game:
// content the player owns that the game can't use yet, and a button that
// makes it usable).
//
// Started again while it is open, it brings its window, or the running
// game's, forward and ends (bring_forward.hpp).
//
// Drawn with Dear ImGui over SDL_Renderer, on Vulkan or in software (the
// project's graphics are Vulkan only).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "build.hpp"
#if !defined(_WIN32)
#include "bring_forward.hpp"
#endif
#include "crash_report.hpp"
#include "desktop_text.hpp"
#include "disc_choice.hpp"
#include "disc_image.hpp"
#include "extras.hpp"
#include "files_folder.hpp"
#include "file_browser.hpp"
#include "first_press.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "input.hpp"
#include "kit.hpp"
#include "kit_text.hpp"
#include "launcher_text.hpp"
#include "read_aloud.hpp"
#include "launcher_widgets.hpp"
#include "own_crash.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "profile_redaction.hpp"
#include "shortcut.hpp"
#if defined(QILIN_LAUNCHER_SPEECH)
#include "speech.hpp"  // the project's (launcher.cmake's SPEECH): the system's voice
#endif
#include "tidy.hpp"
#include "update.hpp"
#include "vulkan_check.hpp"
#if defined(__APPLE__)
#include "apple_tools.hpp"  // Apple's compiler, checked before a build; the app's MoltenVK for the game
#include "ios_install.hpp"  // "Play on iPad", where the app has an iOS kit
#endif

namespace fs = std::filesystem;
using namespace qilin::launcher;

namespace {

namespace ImGui = qilin::launcher::widgets;  // its words in the player's language

// A game's state (a download of one game: the window's screen).
enum class Screen {
    Starting,    // checking the remembered input and the build
    NeedDisc,    // no usable disc (or folder) yet: not set up
    Waiting,     // its build waits for another's (several games)
    Building,
    BuildFailed,
    Ready,
    Playing,     // the window is hidden while the game runs
    GameFailed,
};

enum class UpdateState { Idle, Checking, Known, Offered, Installing, Failed };

fs::path path_from_utf8(const char* utf8) { return from_utf8(utf8); }

const ImVec4 kWarning(1.0f, 0.75f, 0.35f, 1.0f);
const ImVec4 kGood(0.55f, 0.9f, 0.55f, 1.0f);
ImVec4 g_quiet(0.7f, 0.7f, 0.7f, 1.0f);  // (white in high contrast)

// The window's look: the display's scale, the player's text size and high
// contrast (the More page, or the system's own settings).
struct Look {
    float scale = 1.0f;
    int text_percent = 100;
    bool contrast = false;
    float font_scale = 1.0f;  // the built-in pixel font is drawn larger
};

void apply_look(const Look& look) {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle();
    ImGui::StyleColorsDark();
    style.WindowPadding = ImVec2(20, 18);
    style.FramePadding = ImVec2(10, 6);
    style.ItemSpacing = ImVec2(10, 10);
    style.FrameRounding = 4;
    g_quiet = ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
    if (look.contrast) {
        const ImVec4 black(0, 0, 0, 1), white(1, 1, 1, 1), blue(0, 0.3f, 0.75f, 1), yellow(1, 1, 0, 1);
        g_quiet = white;
        style.FrameBorderSize = 1;
        style.DisabledAlpha = 0.75f;
        for (const ImGuiCol background : {ImGuiCol_WindowBg, ImGuiCol_ChildBg, ImGuiCol_FrameBg, ImGuiCol_Button}) style.Colors[background] = black;
        for (const ImGuiCol active : {ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive,
                                      ImGuiCol_PlotHistogram})
            style.Colors[active] = blue;
        for (const ImGuiCol line : {ImGuiCol_Text, ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_CheckMark}) style.Colors[line] = white;
        style.Colors[ImGuiCol_NavCursor] = yellow;
    }
    style.ScaleAllSizes(look.scale);
    style.FontScaleDpi = look.scale;
    style.FontSizeBase = 19.0f;
    style.FontScaleMain = look.font_scale * static_cast<float>(look.text_percent) / 100.0f;
}

// A Chinese, Japanese or Korean file or folder name was shown: the interface
// font has no such letters (they were boxes), so the system's font for them
// is loaded, once, before the next frame (main()): 10 to 30 MB, for few players.
bool g_east_asian = false;
void note_letters(std::string_view text) {
    // In UTF-8, U+2E80 to U+9FFF and U+AC00 to U+D7AF start with 0xE2 0xBA to 0xED.
    for (std::size_t i = 0; !g_east_asian && i + 1 < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        g_east_asian = (c >= 0xE3 && c <= 0xED) || (c == 0xE2 && static_cast<unsigned char>(text[i + 1]) >= 0xBA);
    }
}

bool big_button(const char* label, float width = 0) {
    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x * 2.5f, style.FramePadding.y * 2.0f));
    const bool pressed = ImGui::Button(label, ImVec2(width, 0));
    ImGui::PopStyleVar();
    return pressed;
}

// Next to the last item if `label`'s button fits on its line, else below it
// (`big`: a big_button's, with its wider padding).
void same_line_if_fits(const char* label, bool big = false) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize(label).x + style.FramePadding.x * (big ? 5.0f : 2.0f);
    const float right = ImGui::GetItemRectMax().x + style.ItemSpacing.x + width;
    // (The cursor is at the next line's start: the region's right edge is where it ends.)
    if (right <= ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) ImGui::SameLine();
}

// The system's fonts with those letters: one each for Japanese, Korean and
// Chinese on Windows, one for all of them elsewhere (the first there is).
std::vector<std::string> east_asian_fonts() {
#if defined(_WIN32)
    std::vector<std::string> out;
    const fs::path folder = system_fonts_folder();
    for (const char* name : {"YuGothR.ttc", "malgun.ttf", "msyh.ttc"}) out.push_back(show(folder / name));
    return out;
#else
#if defined(__APPLE__)
    const char* const places[] = {"/System/Library/Fonts/Hiragino Sans GB.ttc", "/System/Library/Fonts/PingFang.ttc",
                                  "/System/Library/Fonts/AppleSDGothicNeo.ttc"};
#else
    const char* const places[] = {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                                  "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
                                  "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
                                  "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"};
#endif
    for (const char* place : places) {
        std::error_code ec;
        if (fs::is_regular_file(place, ec)) return {place};
    }
    return {};
#endif
}

// Text that wraps at the window's edge, between words only. ImGui's own wrap also
// breaks after '.', ',' and ';', which split ".wbfs" into "(." and "wbfs"; so the
// lines are broken here, at spaces, and ImGui only splits a word wider than the
// window (a long path) further.
void wrapped(const std::string& english) {
    const std::string text = tr(english);
    note_letters(text);
    g_reading.line(text);
    const float width = ImGui::GetContentRegionAvail().x - 1.0f;  // 1 px for rounding: ImGui mustn't break again
    std::string out;
    out.reserve(text.size());
    std::size_t line = 0;  // where the current line starts in `out`
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t end = std::min(text.find_first_of(" \n", at), text.size());
        const std::string word = text.substr(at, end - at);
        if (out.size() > line && out.back() == ' ') {
            const std::string_view joined(out.data() + line, out.size() - line);
            const float wide = ImGui::CalcTextSize(joined.data(), joined.data() + joined.size()).x +
                               ImGui::CalcTextSize(word.c_str(), word.c_str() + word.size()).x;
            if (width > 0 && wide > width) {
                out.back() = '\n';
                line = out.size();
            }
        }
        out += word;
        if (end < text.size()) {
            out += text[end];
            if (text[end] == '\n') line = out.size();
        }
        at = end + 1;
    }
    ImGui::TextWrapped("%s", out.c_str());
}

void coloured(const ImVec4& colour, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    wrapped(text);
    ImGui::PopStyleColor();
}

// A quiet line that wraps at the window's edge (a path or a sentence may be
// longer than the window is wide).
void quiet(const std::string& text) { coloured(g_quiet, text); }

// The build's progress bar: its words and how far it is.
std::pair<std::string, float> build_progress(const Kit& kit, const BuildProgress& build) {
    const Stage stage = build.stage;
    const int done = build.done;
    const int total = build.total;
    switch (stage) {
        case Stage::Checking: {
            const std::uint64_t all = build.check_total, read = std::min<std::uint64_t>(build.check_bytes, all);
            if (!all) return {"Checking " + kit.the_input(), 0.01f};
            return {"Checking " + kit.the_input() + ": " + show_bytes(read) + " of " + show_bytes(all),
                    0.01f * static_cast<float>(static_cast<double>(read) / static_cast<double>(all))};
        }
        case Stage::Recompiling: {
            std::string label = kit.boot.empty() ? std::string("Recompiling into C++") : "Recompiling " + kit.boot + " into C++";
            if (total > 1) label += ": step " + std::to_string(std::min(done + 1, total)) + " of " + std::to_string(total);
            return {label, 0.01f + 0.06f * (total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f)};
        }
        case Stage::Compiling: {
            // By the size of the files compiled: by their number, the bar stood at the large first ones.
            const std::uint64_t bytes = build.compile_bytes;
            std::string label = "Compiling " + std::to_string(done) + " of " + std::to_string(total);
            if (const auto left = build.time_left()) label += ", " + time_left_text(*left);
            return {label, bytes ? 0.1f + 0.85f * static_cast<float>(static_cast<double>(build.compiled_bytes) / static_cast<double>(bytes))
                                 : 0.08f + 0.02f * (total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f)};
        }
        case Stage::Linking: return {"Linking", 0.96f};
        case Stage::PreparingShaders: return {"Preparing shaders", 0.98f};
        case Stage::Done: return {"Done", 1.0f};
    }
    return {"", 0.0f};
}

// The same for a disc image being prepared: no number where how much it will be isn't known, no words before it begins.
std::pair<std::string, std::optional<float>> prepare_progress(const PrepareProgress& prepare) {
    const auto step = prepare.step.load();
    const std::uint64_t total = prepare.total, done = total ? std::min<std::uint64_t>(prepare.done, total) : prepare.done.load();
    const std::string so_far = show_bytes(done) + " of " + show_bytes(total);
    std::optional<float> fraction;
    if (total) fraction = static_cast<float>(static_cast<double>(done) / static_cast<double>(total));
    switch (step) {
        case PrepareProgress::Step::None: break;
        case PrepareProgress::Step::Joining: return {"Joining the image's parts: " + so_far, fraction};
        case PrepareProgress::Step::Reading: return {"Reading " + so_far, fraction};
        case PrepareProgress::Step::Extracting: return {"Unpacking: " + (total ? so_far : show_bytes(done) + " written"), fraction};
        case PrepareProgress::Step::Checking: return {"Checking the image once more: " + so_far, fraction};
        case PrepareProgress::Step::Settling: return {"Writing to the drive: " + so_far, fraction};
    }
    return {};
}

// prepare_input with `say` told how far it is, now and then (its bytes move
// all the time, so not at each change), for who has no window.
template <typename Say>
Prepared prepare_saying(const Kit& kit, const fs::path& chosen, const std::optional<DolphinTool>& dolphin, bool frontend, std::chrono::milliseconds every,
                        const std::atomic<bool>* cancel, Say say) {
    PrepareProgress progress;
    auto work = std::async(std::launch::async, [&] { return prepare_input(kit, chosen, dolphin, frontend, cancel, &progress); });
    std::string last;
    while (work.wait_for(every) != std::future_status::ready)
        if (const std::string now = prepare_progress(progress).first; !now.empty() && now != last) say(last = now);
    return work.get();
}

// choose_files_folder with `say` told how far it is, in the same way: gigabytes, a minute or many.
template <typename Say>
std::expected<std::string, std::string> move_files_saying(std::vector<Kit>& kits, const fs::path& folder, std::chrono::milliseconds every,
                                                          const std::atomic<bool>* cancel, Say say) {
    FilesProgress progress;
    auto work = std::async(std::launch::async, [&] {
        const StayAwake awake;
        return choose_files_folder(kits, folder, &progress, cancel);
    });
    std::string last;
    while (work.wait_for(every) != std::future_status::ready)
        if (progress.total > 0)
            if (const std::string now = "Moving " + show_bytes(progress.done) + " of " + show_bytes(progress.total); now != last) say(last = now);
    return work.get();
}

// A launcher without a window that stops by itself leaves the same report as one with (own_crash.hpp), and a setup
// after it says that there is one (RecompLauncher or a terminal showed nothing but that it had ended). Said once
// there, it still stays for the window to say, which takes it: this may be read by nobody.
struct CrashesKept {
    explicit CrashesKept(const Kit& kit) {
        const fs::path folder = kit.shared_user();
        if (const fs::path report = own_crash_to_say(folder); !report.empty())
            std::fprintf(stderr, "The launcher stopped unexpectedly the last time. What happened is written in %s: send it with a problem report.\n",
                         show(report).c_str());
        keep_own_crashes(folder, crash_about(kit));
    }
    CrashesKept(const CrashesKept&) = delete;
    CrashesKept& operator=(const CrashesKept&) = delete;
    ~CrashesKept() { own_crashes_over(); }
    static std::string crash_about(const Kit& kit) {
        return "The launcher of " + kit.title + " QilinRecomp " + kit.version + " (launcher " + std::string(launcher_version()) + "), " +
               release_asset_suffix() + ", stopped:";
    }
};

// A message on one line of RecompLauncher's protocol: identify's message may hold line breaks,
// and a second line would reach the frontend as a line of the protocol it doesn't know.
std::string one_protocol_line(std::string text) {
    for (char& c : text)
        if (c == '\n' || c == '\r') c = ' ';
    return text;
}

// RecompLauncher's setup stopped (the frontend ends the prepare mode with SIGTERM, a terminal with
// SIGINT or SIGHUP): set by the handler, acted on by StopOnSignal's thread.
volatile std::sig_atomic_t g_stop_signal = 0;
void note_stop_signal(int) { g_stop_signal = 1; }

// While it lives, a stop signal stops the setup: what is running (the build's compilers, the disc's
// unpacking) is ended and `cancel` set. Before, the signal ended only the launcher: on macOS, which
// has no parent-death signal, the compilers it had started went on for minutes, orphaned.
struct StopOnSignal {
    std::atomic<bool>& cancel;
    std::atomic<bool> done{false};
    std::thread watcher;
    explicit StopOnSignal(std::atomic<bool>& flag) : cancel(flag) {
        // SIGPIPE too: RecompLauncher closed while the setup ran, so the next progress line has no
        // reader. Its default ended the launcher at once, leaving (on macOS, without a parent-death
        // signal) the compilers running; now it stops the setup as a stop signal does.
        for (const int sig : {SIGINT, SIGTERM
#if !defined(_WIN32)
                              , SIGHUP, SIGPIPE
#endif
             })
            std::signal(sig, note_stop_signal);
        watcher = std::thread([this] {
            while (!done) {
                if (g_stop_signal && !cancel.exchange(true)) stop_build_tools();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        });
    }
    StopOnSignal(const StopOnSignal&) = delete;
    StopOnSignal& operator=(const StopOnSignal&) = delete;
    ~StopOnSignal() {
        done = true;
        watcher.join();
    }
};

// restarts: the game's exit status when it asks to be started again. Asked this many times, each within
// a few seconds of starting, it fails at its start, and starting it again would go on for ever.
constexpr unsigned long kGameRestart = 5;
constexpr int kMostQuickRestarts = 3;
constexpr auto kQuickRestart = std::chrono::seconds(5);

// What the window shows above the disc's question, for the setups without one: the folder can't be written
// or its path is too long, its drive is too full, the big files' folder is gone. One line each.
// (folder_note first: it makes the work folder, whose drive room_note asks.)
std::vector<std::string> place_notes(const Kit& kit) {
    std::vector<std::string> all;
    remove_cut_unpackings(kit);  // (before the room is asked: they can be what fills the drive)
    for (std::string& note : std::array{folder_note(kit), room_note(kit), files_folder_note(kit), refusal_note()})
        if (!note.empty()) all.push_back(std::move(note));
    return all;
}

// room_note, where not one of the games has the room (one built before needs less).
std::string no_room_for_any(std::span<const Kit> kits) {
    std::string first;
    for (const Kit& kit : kits) {
        std::string note = room_note(kit);
        if (note.empty()) return {};
        if (first.empty()) first = std::move(note);
    }
    return first;
}

// Whether `kit`'s game is certain to be built: it isn't there, or was built with another kit.
bool must_build(const Kit& kit, const std::expected<std::string, std::string>& identity) {
    std::error_code ec;
    return !fs::exists(long_path(kit.game_exe()), ec) || (identity && built_with(kit) != *identity);
}

// Why none of `kits` (the games a disc may be of) can be built here, asked before minutes of unpacking:
// a game needs a Vulkan 1.3 device to start at all, and its build the room it asks for. "" if nothing is
// in the way. `slow`: what check_vulkan says of a software device.
std::string stops_a_build(std::span<const Kit> kits, std::string& slow) {
    auto vulkan = check_vulkan();
    if (!vulkan) {  // (nobody is there to press the button again: a driver that was just starting gets a moment)
        std::this_thread::sleep_for(std::chrono::seconds(1));
        vulkan = check_vulkan();
    }
    if (!vulkan) return vulkan.error();
    slow = *vulkan;
    return no_room_for_any(kits);
}

// RecompLauncher invokes these modes with a managed data folder and no GUI.
int recomplauncher_main(bool prepare, int argc, char** argv) {
    const auto fail = [](const std::string& message) {
        std::fprintf(stderr, "%s\n", message.c_str());
        return 1;
    };
    const char* data = SDL_getenv("RECOMPLAUNCHER_DATA");
    if (!data || !*data || !from_utf8(data).is_absolute())
        return fail("RecompLauncher must supply an absolute RECOMPLAUNCHER_DATA folder.");

    auto loaded = load_kits(own_path(), plain_path(from_utf8(data)));
    if (!loaded && restore_cut_off_update(own_path())) loaded = load_kits(own_path(), plain_path(from_utf8(data)));
    if (!loaded) return fail(loaded.error());
    auto& kits = *loaded;
    const bool several = kits.size() > 1;

    std::string_view wanted;
    std::string_view save_env_option;
    std::string_view dolphin_option;  // --dolphin=<path>: recomplauncher.json's optional Dolphin row
    std::string_view files_option;    // --files-folder=<folder>: its optional row for the big files
    std::vector<std::pair<std::string_view, std::string_view>> picks;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.starts_with("--dolphin=")) {
            if (!dolphin_option.empty()) return fail("Specify --dolphin only once.");
            dolphin_option = arg.substr(10);  // empty: the row left unset
            continue;
        }
        if (arg.starts_with("--files-folder=")) {
            if (!files_option.empty()) return fail("Specify --files-folder only once.");
            files_option = arg.substr(15);  // empty: the row left unset
            continue;
        }
        if (arg.starts_with("--game=")) {
            if (!wanted.empty()) return fail("Specify --game only once.");
            wanted = arg.substr(7);
            if (wanted.empty()) return fail("Expected --game=<game id>.");
            continue;
        }
        if (arg.starts_with("--save-env=")) {
            if (!save_env_option.empty()) return fail("Specify --save-env only once.");
            const auto name = arg.substr(11);
            if (!name.ends_with("_SAVE_DIR") || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string_view::npos)
                return fail("Invalid save folder environment variable.");
            save_env_option = name;
            continue;
        }
        if (!arg.starts_with("--disc=")) {
            // recomplauncher.json says what the frontend passes; a frontend may add
            // something of its own (macOS's -psn_ process number, a newer frontend's
            // option), which must not stop the game. A misspelling of one of ours does.
            for (const std::string_view ours : {"--disc", "--dolphin", "--files-folder", "--game", "--save", "--recomplauncher"})
                if (arg.starts_with(ours)) return fail("Unknown RecompLauncher argument: " + std::string(arg));
            std::fprintf(stderr, "Ignoring an argument this launcher doesn't use: %s\n", std::string(arg).c_str());
            continue;
        }
        arg.remove_prefix(7);
        const auto split = arg.find(':');
        // An empty path is an input the player left unset (a frontend that fills
        // `{input:toyracer}` with nothing for a game they don't own): that game is
        // skipped below, as one without a disc, rather than failing the others.
        if (split == std::string_view::npos || split == 0)
            return fail("Expected --disc=<input id>:<path>.");
        auto id = arg.substr(0, split);
        if (!several && id == kits.front().game) id = "game";
        if ((several || id != "game") &&
            std::none_of(kits.begin(), kits.end(), [&](const Kit& kit) { return kit.game == id; }))
            return fail("This release has no game for input " + std::string(id) + ".");
        if (std::any_of(picks.begin(), picks.end(), [&](const auto& pick) { return pick.first == id; }))
            return fail("Specify only one disc for input " + std::string(id) + ".");
        picks.emplace_back(id, arg.substr(split + 1));
    }

    if (!wanted.empty()) {
        if (std::none_of(kits.begin(), kits.end(), [&](const Kit& kit) { return kit.game == wanted; }))
            return fail("This release has no game named " + std::string(wanted) + ".");
        if (!picks.empty() && std::none_of(picks.begin(), picks.end(), [&](const auto& pick) {
                return pick.first == (several ? wanted : "game");
            }))
            return fail("No disc argument was supplied for the selected game " + std::string(wanted) + ".");
    } else if (!prepare && several) {
        return fail("Choose a game in RecompLauncher.");
    }

    // The Dolphin the player picked in RecompLauncher (for a disc image):
    // checked here, since RecompLauncher passes it unchecked, and remembered
    // like one dropped onto the launcher's window.
    // A wrong pick stops the setup only when a chosen disc needs Dolphin (an image
    // the kit's own recompiler doesn't read): an extracted folder, or an .rvz or
    // .wia, never uses it, and every game's setup failed over the optional row.
    std::optional<DolphinTool> dolphin;
    if (!dolphin_option.empty() && !kits.front().disc_images.empty()) {
        dolphin = dolphin_at(plain_path(from_utf8(dolphin_option)));
        if (!dolphin) {
            const bool needed = std::any_of(picks.begin(), picks.end(), [&](const auto& pick) {
                if (pick.second.empty()) return false;
                // (the kit of that input: each game's kit says which images it reads itself)
                const auto owner = std::find_if(kits.begin(), kits.end(), [&](const Kit& k) { return !several || k.game == pick.first; });
                if (owner == kits.end()) return false;
                const fs::path disc = plain_path(from_utf8(pick.second));
                return is_disc_image(*owner, disc) && !is_native_image(*owner, disc);
            });
            if (needed) {
                std::printf("wrong-input dolphin That isn't Dolphin: pick Dolphin itself (Dolphin.exe, Dolphin.app or dolphin-emu) or the folder "
                            "holding it and DolphinTool, from %s.\n",
                            std::string(kDolphinDownload).c_str());
                return 1;
            }
            std::fprintf(stderr, "Ignoring the Dolphin row (%s isn't Dolphin): no chosen disc needs it.\n",
                         std::string(dolphin_option).c_str());
        } else {
            (void)remember_dolphin_tool(kits.front(), *dolphin);
        }
    }

    if (!claim_folder(kits.front())) return fail("This folder's launcher is already open.");
    const CrashesKept crashes(kits.front());
    // The player's folder for the unpacked disc and the compiled files. The row left
    // empty changes nothing: what was chosen before, there or in the window, stays.
    if (prepare && !files_option.empty()) {
        std::puts("progress 0 Checking the folder for the big files");
        std::fflush(stdout);
        std::atomic<bool> cancel{false};
        const StopOnSignal stop_on_signal(cancel);
        const auto moved = move_files_saying(kits, plain_path(from_utf8(files_option)), std::chrono::seconds(1), &cancel, [](const std::string& now) {
            std::printf("progress 0 %s\n", now.c_str());
            std::fflush(stdout);
        });
        if (!moved && cancel) return fail(moved.error());  // (not a wrong folder)
        if (!moved) {
            std::printf("wrong-input files %s\n", one_protocol_line(moved.error()).c_str());
            return 1;
        }
        std::fprintf(stderr, "%s\n", moved->c_str());
    }
    const std::string save_env = save_env_option.empty() ? "QILIN_SAVE_DIR" : std::string(save_env_option);
    bool finished = false;
    bool built_game = false;
    for (Kit& kit : kits) {
        if (!wanted.empty() && wanted != kit.game) continue;
        kit.work = kit.user / "work";
        const std::string_view input_id = several ? std::string_view(kit.game) : "game";
        const auto pick = std::find_if(picks.begin(), picks.end(), [&](const auto& item) { return item.first == input_id; });
        if (!picks.empty() && pick == picks.end()) continue;

        const auto disc = pick == picks.end() ? read_remembered_disc(kit) : std::optional(plain_path(from_utf8(pick->second)));
        if (!disc || disc->empty()) continue;
        std::error_code ec;
        fs::path input = fs::absolute(*disc, ec);
        if (ec) return fail("Couldn't resolve the game input: " + ec.message());

        const auto identity = build_identity(kit);
        if (!identity) return fail(identity.error() + missing_files_note(kit));
        if (!prepare) {
            if (!fs::exists(long_path(input), ec))
                return fail("Your game input has moved. Choose it again in RecompLauncher setup.");
            if (!up_to_date(kit, *identity, input))
                return fail("Run RecompLauncher setup to build this version of the game from this input.");
            auto command = game_command(kit, input);
            if (!command) return fail(command.error());
#if defined(__APPLE__)
            // Added to the command's own (its save folder among them), not in place of it.
            for (auto& item : apple_game_environment(kit)) command->environment.push_back(std::move(item));
#endif
            std::erase_if(command->environment, [&](const auto& item) { return item.first == save_env; });
            command->environment.emplace_back(save_env, show(kit.user));
            // Exit status 5: the game asked to start again (the HOME Menu's Reset): started again.
            for (int quick = 0;;) {
                const auto started = std::chrono::steady_clock::now();
                const auto result = run(*command);
                if (!result) return fail("The game didn't start: " + result.error());
                if (!kit.restarts || *result != kGameRestart) return static_cast<int>(*result);
                quick = std::chrono::steady_clock::now() - started < kQuickRestart ? quick + 1 : 0;
                if (quick >= kMostQuickRestarts) return fail("The game asked to restart " + std::to_string(quick) + " times as it started: it was stopped.");
                std::fprintf(stderr, "The game restarts.\n");
            }
        }

        std::printf("progress 0 Checking %s\n", one_protocol_line(kit.title).c_str());
        std::fflush(stdout);
        // A disc image of another game, region or revision: said at once, before Dolphin unpacks it.
        if (const auto refused = refused_image({kit}, input)) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(refused->message).c_str());
            return 1;
        }
        // Before the disc is unpacked, not after it. (A game this kit built may need no build: then asked again below.)
        std::string slow, notes;
        for (const std::string& note : place_notes(kit)) {
            std::fprintf(stderr, "%s\n", note.c_str());
            std::printf("progress 0 %s\n", one_protocol_line(note).c_str());
            notes += " " + note;
        }
        std::fflush(stdout);
        const bool asked = must_build(kit, identity);
        if (asked)
            if (const std::string stops = stops_a_build({&kit, 1}, slow); !stops.empty()) return fail(stops);
        if (is_disc_image(kit, input) && !kit.extract_disc_images) {
            const std::string name = one_protocol_line(show(input.filename()));  // (a Linux name may hold a line break)
            if (!is_native_image(kit, input))
                std::printf("progress 0.005 %s: %s, a minute or two\n", std::string(kDolphinNote).c_str(), name.c_str());
            else
                std::printf("progress 0.005 Reading %s: a minute or two\n", name.c_str());
            std::fflush(stdout);
        }
        std::atomic<bool> cancel{false};
        const StopOnSignal stop_on_signal(cancel);
        const Prepared prepared = prepare_saying(kit, input, dolphin, true, std::chrono::seconds(1), &cancel, [](const std::string& now) {
            std::printf("progress 0.005 %s\n", now.c_str());
            std::fflush(stdout);
        });
        // (Stopped: said as that, not as a wrong input, which the frontend would ask to choose again.)
        if (cancel) return fail("Setup was stopped.");
        // (Not a wrong input either: a full drive, a tool that doesn't start. Another disc is no help there.)
        if (!prepared.ok && setup_at_fault(prepared.message)) return fail(prepared.message + missing_files_note(kit));
        if (!prepared.ok || prepared.input.empty()) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(prepared.message).c_str());
            return 1;
        }
        input = prepared.input;
        const auto check = check_input(kit, input);
        if (cancel) return fail("Setup was stopped.");
        if (!check.ok && check.setup_at_fault) return fail(check.message + missing_files_note(kit));
        if (!check.ok) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(check.message).c_str());
            return 1;
        }

        // A different copy can be a different supported region or revision.
        // Rebuild when the input changes even if the kit itself is unchanged.
        const std::string input_path = show(input);
        const bool rebuild = !up_to_date(kit, *identity, input);
        if (rebuild) {
            if (!asked)
                if (const std::string stops = stops_a_build({&kit, 1}, slow); !stops.empty()) return fail(stops);
            if (!slow.empty()) std::fprintf(stderr, "%s\n", slow.c_str());
            BuildOptions options;
            options.check_input = false;  // checked above, with the launcher's input error protocol
#if defined(__APPLE__)
            const auto apple = check_apple_tools(kit);
            if (apple.result != AppleToolsCheck::Result::Ready) return fail(apple.message);
            options.game_environment = apple_game_environment(kit);
#endif
            options.game_environment.emplace_back(save_env, show(kit.user));
            BuildProgress progress;
            auto build = std::async(std::launch::async, [&] { return build_game(kit, input, progress, cancel, options); });
            std::pair<std::string, float> last;
            while (build.wait_for(std::chrono::milliseconds(250)) != std::future_status::ready) {
                const auto status = build_progress(kit, progress);
                if (status == last || status.second >= 1.0f) continue;
                last = status;
                std::printf("progress %.3f %s\n", static_cast<double>(status.second), one_protocol_line(status.first).c_str());
                std::fflush(stdout);
            }
            if (const auto result = build.get(); !result) {
                // (With what was wrong with the place from the start: a path too long for the compiler, say.)
                const std::string report = failure_report(kit, result.error() + missing_files_note(kit) + notes, progress);
                keep_failed_build(kit);
                return fail(report);
            }
            if (const std::string note = cache_note(kit, progress); !note.empty()) std::fprintf(stderr, "%s\n", note.c_str());
        }

        if (const auto saved = write_file(kit.disc_file(), input_path); !saved) return fail(saved.error());
        built_game |= rebuild;
        finished = true;
    }

    if (!finished) return fail("Choose your game input in RecompLauncher setup first.");
    std::puts(built_game ? "progress 1 Ready to play" : "progress 1 Already built");
    return 0;
}

// `--setup <disc>`: the build without a window, for a computer without a
// screen, a script, or a player whose screen reader reads a terminal.
// `--files-folder <folder>`, alone or before it: where the big files go
// (files_folder.hpp; "": the usual place again).
int setup_main(const std::string& chosen, const std::string& wanted, const std::optional<std::string>& files) {
    const auto fail = [](const std::string& message) {
        std::fprintf(stderr, "%s\n", message.c_str());
        return 1;
    };
    auto kits = load_kits(own_path());
    if (!kits && restore_cut_off_update(own_path())) kits = load_kits(own_path());
    if (!kits) return fail(kits.error());
    int preferred = -1;
    for (std::size_t i = 0; i < kits->size(); ++i)
        if ((*kits)[i].game == wanted) preferred = static_cast<int>(i);
    if (!wanted.empty() && preferred < 0) return fail("This download has no game named " + wanted + ".");
    if (!claim_folder(kits->front())) return fail("This folder's launcher is already open.");
    const CrashesKept crashes(kits->front());
    std::atomic<bool> cancel{false};
    const StopOnSignal stop_on_signal(cancel);
    if (files) {
        const auto moved = move_files_saying(*kits, from_utf8(*files), std::chrono::seconds(5), &cancel, [](const std::string& now) {
            std::printf("%s\n", now.c_str());
            std::fflush(stdout);
        });
        if (!moved) return fail(moved.error());
        std::printf("%s\n", moved->c_str());
        std::fflush(stdout);
        if (chosen.empty()) return 0;
    }
    std::error_code ec;
    const fs::path disc = fs::absolute(from_utf8(chosen), ec);
    if (ec || !fs::exists(long_path(disc), ec)) return fail("There is no " + chosen + ".");
    std::printf("Checking %s\n", show(disc.filename()).c_str());
    std::fflush(stdout);
    if (const auto refused = refused_image(*kits, disc, preferred)) return fail(refused->message);
    std::string notes;
    for (const std::string& note : place_notes(kits->front())) {
        std::printf("%s\n", note.c_str());
        notes += " " + note;
    }
    std::fflush(stdout);
    // Before the disc is unpacked, not after it. (A game this kit built may need no build: then asked again below.)
    std::string slow;
    const bool asked = std::ranges::all_of(*kits, [](const Kit& kit) { return must_build(kit, build_identity(kit)); });
    if (asked)
        if (const std::string stops = stops_a_build(*kits, slow); !stops.empty()) return fail(stops);
    const Prepared prepared = prepare_saying(kits->front(), disc, std::nullopt, false, std::chrono::seconds(5), &cancel, [](const std::string& now) {
        std::printf("%s\n", now.c_str());
        std::fflush(stdout);
    });
    if (!prepared.ok || prepared.input.empty()) return fail(prepared.message + (prepared.ok ? std::string() : missing_files_note(kits->front())));
    const Routed routed = identify_input(*kits, prepared.input, preferred);
    if (routed.game < 0) return fail(routed.check.message);
    std::printf("%s\n", routed.check.message.c_str());
    const Kit& kit = (*kits)[static_cast<std::size_t>(routed.game)];
    if (const auto saved = remember_disc(kit, prepared.input); !saved) return fail(saved.error());
    const auto identity = build_identity(kit);
    if (!identity) return fail(identity.error() + missing_files_note(kit));
    if (up_to_date(kit, *identity, prepared.input)) {
        std::printf("%s is already built: %s\n", kit.title.c_str(), show(kit.game_exe()).c_str());
        return 0;
    }
    if (!asked)
        if (const std::string stops = stops_a_build({&kit, 1}, slow); !stops.empty()) return fail(stops);
    if (!slow.empty()) std::printf("%s\n", slow.c_str());
    std::fflush(stdout);
#if defined(__APPLE__)
    if (const auto apple = check_apple_tools(kit); apple.result != AppleToolsCheck::Result::Ready) return fail(apple.message);
#endif
    BuildOptions options;
    options.check_input = false;       // checked above
    options.prepare_shaders = false;   // (it starts the game, which needs the screen)
    BuildProgress progress;
    auto build = std::async(std::launch::async, [&] { return build_game(kit, prepared.input, progress, cancel, options); });
    std::string last;
    // A line now and then, not one a file.
    while (build.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        const auto [label, fraction] = build_progress(kit, progress);
        const std::string now = std::to_string(static_cast<int>(fraction * 100)) + "% " + label;
        if (now != last) std::printf("%s\n", now.c_str());
        std::fflush(stdout);
        last = now;
    }
    if (const auto built = build.get(); !built) {
        const std::string report = failure_report(kit, built.error() + missing_files_note(kit) + notes, progress);
        keep_failed_build(kit);
        return fail(report);
    }
    std::printf("%s is built, in %s: %s\n", kit.title.c_str(), duration_text(progress.seconds).c_str(), show(kit.game_exe()).c_str());
    if (const std::string note = cache_note(kit, progress); !note.empty()) std::printf("%s\n", note.c_str());
    return 0;
}

// One game of the download, and where it is.
struct Game {
    Kit kit;
    Screen screen = Screen::Starting;
    Screen drawn = Screen::Starting;  // the screen last drawn (a new one gets the keyboard's focus)
    std::optional<fs::path> disc;
    std::string notice;               // what the last disc check or step said
    bool notice_good = false;         // a download of several: shown in green, not as a warning
    std::string failure;              // BuildFailed's or GameFailed's text
    std::string errors;               // GameFailed: the end of run-errors.log; BuildFailed: what the failed tool said, else of build.log
    std::string disc_warning;         // the unpacked disc isn't whole any more
    bool paused = false;              // BuildFailed: the player stopped the build, which goes on from there
    std::optional<fs::path> lost;     // NeedDisc: the remembered disc, which isn't there (its drive is unplugged)
    RefusedDisc refused;              // the one chosen in this run that wasn't taken
    bool shortcut = false;            // a shortcut (or menu entry) to it exists
    std::string shortcut_error;
    bool with_options = false;               // it was started with options of the player's (run_options)
    std::optional<unsigned long> exit_code;  // GameFailed: how the game stopped (crash_report)
    fs::path crash_report;                   // the report saved for it
    std::string crash_message;               // what saving it said
    std::vector<fs::path> found;             // library_scan: its discs in the folder scanned
    std::optional<std::int64_t> build_took;  // the last whole build here, in seconds
    std::array<char, 1024> options{};        // the More page's line of options, as it is typed
    bool previous_playable = false;          // BuildFailed: the game in place was built from `disc` (built_from)
    std::string content_found;               // content_check's sentence: content_label's button is shown under it
    std::string content_said;                // content_unlock's newest line as it works, then how it ended
    bool content_good = false;               // content_said isn't a failure
    bool content_looked = false;             // content_check was run for this Ready screen
};

// One launcher per folder: whether it is this one. If another has it, its
// window (the game's while that runs, as the launcher's is hidden then) comes
// forward, `brought`; and the folder is asked for again for three seconds:
// after an update the old launcher starts this one, then quits, and holds the
// folder until it has closed its window.
bool claim_or_bring_forward(const std::vector<Kit>& kits, bool& brought) {
    if (claim_folder(kits.front())) return true;
    for (const Kit& kit : kits) brought = brought || bring_window_forward(kit.game_exe());
    brought = brought || bring_window_forward(own_path());
    for (int attempt = 0; attempt < 30; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (claim_folder(kits.front())) return true;
    }
    return false;
}

class App {
public:
    // `extra`: the launcher's own arguments after `--`, for the game.
    App(SDL_Window* window, std::string wanted_game, bool play_now, std::vector<std::string> extra)
        : window_(window), wanted_game_(std::move(wanted_game)), play_now_(play_now), extra_(std::move(extra)) {}

    void start(std::expected<std::vector<Kit>, std::string> loaded, bool claimed) {
        choose_language();  // (for a download that can't be read; again below, once the player's choice is known)
        if (!loaded) {
            fail_start(loaded.error());
            return;
        }
        for (Kit& k : *loaded) {
            Game g;
            g.kit = std::move(k);
            games_.push_back(std::move(g));
        }
        const Kit& first = games_.front().kit;
        settings_ = load_settings(first);
        choose_language();
        g_reading.set(settings_.read_aloud);
#if defined(QILIN_LAUNCHER_SPEECH)
        // (Said to who can't see it here; whoever has no screen reader finds it on the More page.)
        if (!settings_.read_aloud && qilin::platform::screen_reader_runs())
            say("Press F2 to have this window read aloud.", true);
#endif
        if (!claimed) {
            fail_start("Play " + first.download_title + " is already open for this folder. Look for its window; while the game runs it is "
                       "hidden, so close the game first.");
            return;
        }
        clean_after_update(first);
        if (settings_.look_for_updates && !first.repo.empty() && !managed()) check_updates(true);
        std::vector<Kit> kits;
        for (const Game& g : games_) kits.push_back(g.kit);
        // The remembered discs, and whether each game is built from this kit.
        run_task([this, kits] {
            // What older downloads unpacked over this one left behind. What
            // couldn't go (a file in use) is tried again next start, and said in
            // the data folder's tidy.log meanwhile; gone, so is that.
            {
                const Tidied tidied = tidy_folder(kits);
                const fs::path log = kits.front().shared_user() / "tidy.log";
                if (tidied.problems.empty()) {
                    std::error_code ec;
                    fs::remove(log, ec);
                } else {
                    std::string text = "What the launcher couldn't tidy away at its start (it tries again at the next):\n";
                    for (const std::string& problem : tidied.problems) text += problem + "\n";
                    (void)write_file(log, text);
                }
            }
            struct Found {
                bool shortcut = false, ready = false, unfinished = false;
                std::optional<std::int64_t> build_took;
                std::optional<fs::path> disc;
                InputCheck check;
                bool taken = false;
                std::string damage;
            };
            std::vector<Found> found(kits.size());
            for (std::size_t i = 0; i < kits.size(); ++i) {
                if (closing_) return;
                const Kit& kit = kits[i];
                Found& f = found[i];
                repair_desktop_shortcut(kit);
                f.shortcut = has_desktop_shortcut(kit);
                f.disc = find_remembered_disc(kit);
                f.build_took = last_build_time(kit);
                f.taken = game_taken(kit);
                if (f.disc) f.damage = damage_note(*f.disc);
                std::error_code ec;
                f.unfinished = fs::exists(long_path(kit.build_log()), ec) && !fs::exists(long_path(kit.work / "built-with.txt"), ec);
                // A game of several that isn't set up needs no identity yet.
                if (kits.size() == 1 || f.disc) {
                    auto identity = build_identity(kit, &closing_);
                    if (!identity) {
                        post([this, why = identity.error() + missing_files_note(kit)] {
                            fail_start(why);
                            repairable_ = true;
                        });
                        return;
                    }
                    if (f.disc) {
                        f.check = check_input(kit, *f.disc);
                        if (f.check.ok) f.ready = up_to_date(kit, *identity, *f.disc, &closing_, &reading_);
                    }
                }
            }
            // Said before a disc is chosen: what is wrong with this folder for a build.
            std::string place, driver;
            if (std::ranges::any_of(found, [](const Found& f) { return !f.ready; })) place = place_note(kits.front()), driver = driver_note();
            post([this, found, place, driver] {
                place_note_ = place;
                driver_note_ = driver;
                for (std::size_t i = 0; i < found.size(); ++i) {
                    Game& g = games_[i];
                    const Found& f = found[i];
                    g.build_took = f.build_took;
                    g.shortcut = f.shortcut;
                    g.disc_warning = f.damage;
                    if (!f.disc) {
                        g.screen = Screen::NeedDisc;
                        continue;
                    }
                    if (!f.check.ok) {
                        g.screen = Screen::NeedDisc;
                        g.notice_good = false;
                        if (std::error_code gone; !fs::exists(long_path(*f.disc), gone)) {
                            lose_disc(g, *f.disc);
                        } else {
                            g.notice = show(*f.disc) + ": " + f.check.message;
                        }
                        continue;
                    }
                    g.disc = *f.disc;
                    if (f.ready) {
                        g.screen = Screen::Ready;
                    } else {
                        // A new folder, an update or another CPU: build again.
                        std::error_code ec;
                        g.notice = f.taken                           ? kGameTaken
                                   : fs::exists(g.kit.game_exe(), ec) ? "This version needs the game built again."
                                   : f.unfinished                   ? "The last build didn't finish. It goes on from there."
                                                                    : "";
                        g.notice_good = true;
                        if (play_now_ && (!several() || find_game(wanted_game_) == static_cast<int>(i))) play_built_ = static_cast<int>(i);
                        request_build(i, true);
                    }
                }
                if (!several()) {
                    if (games_.front().screen != Screen::Ready) return;
                    if (play_now_) play(0);
                    else if (settings_.start_game) auto_start_at_ = SDL_GetTicks() + 5000;
                    return;
                }
                // The keyboard's first stop: a game ready to play, else one to set up.
                for (const Screen screen : {Screen::Ready, Screen::NeedDisc})
                    for (std::size_t i = 0; i < games_.size() && focus_game_ < 0; ++i)
                        if (games_[i].screen == screen) focus_game_ = static_cast<int>(i);
                // A game's own shortcut (--game): straight into it when it's
                // ready and no other game is being built (after an update).
                if (const int wanted = find_game(wanted_game_); wanted >= 0) {
                    focus_game_ = wanted;
                    if (games_[static_cast<std::size_t>(wanted)].screen == Screen::Ready && building_ < 0 && queue_.empty())
                        play(static_cast<std::size_t>(wanted));
                }
            });
        });
    }

    // Called every frame on the main thread.
    void frame() {
        std::function<void()> next;
        std::optional<std::pair<fs::path, int>> chosen;
        std::optional<fs::path> scan;
        {
            const std::lock_guard lock(mutex_);
            next = std::exchange(posted_, nullptr);
            if (scan_chosen_ && !chosen_ && can_take_disc()) scan = std::exchange(scan_chosen_, std::nullopt);
            if (chosen_ && can_take_disc()) chosen = std::exchange(chosen_, std::nullopt);
            // A disc is taken only when it can be; until then it waits.
            // (One game too: a disc dropped while the download is checked, a build runs or
            // updates are asked for was dropped without a word; it is taken once it can be.)
            else if (chosen_ && broken_) chosen_.reset();
            disc_waits_ = chosen_.has_value();
        }
        if (next) {
            in_post_ = true;
            next();
            in_post_ = false;
        }
        take_answer();
        if (chosen) take_disc(first_part(chosen->first), chosen->second);
        else if (scan) scan_folder(*scan);
        // The system had no chooser to open: the launcher's own, at once.
        if (const Browse wanted = browse_.exchange(Browse::Nothing); wanted != Browse::Nothing) {
            if (wanted == Browse::Disc || wanted == Browse::DiscFolder) no_dialog_ = true;  // (and a box for the path)
            open_browser(wanted);
        }
        if (auto_start_at_ && SDL_GetTicks() >= auto_start_at_) {
            auto_start_at_ = 0;
            if (!busy_ && playing_ < 0 && games_.front().screen == Screen::Ready) play(0);
        }
        if (playing_ >= 0) watch_game();
        look_for_content();
        show_state();
        if (worker_.joinable() && !busy_) worker_.join();
        // The next build waiting its turn (not while "Play on iPad" builds).
        bool ios_busy = false;
#if defined(__APPLE__)
        ios_busy = ios_.busy();
#endif
        if (!busy_ && building_ < 0 && playing_ < 0 && !broken_ && !ios_busy && !queue_.empty()) {
            bool pending = false;
            {
                const std::lock_guard lock(mutex_);
                pending = chosen_.has_value();
            }
            if (!pending) {
                const auto [index, use_cache] = queue_.front();
                queue_.pop_front();
                start_build(index, use_cache);
            }
        }
    }

    void draw();

    // A file or folder dropped onto the window or chosen in the dialog (any
    // thread); `game` is the game whose "Choose" was used, -1 for a drop.
    void offer_disc(fs::path path, int game = -1) {
        // A folder as some dialogs and drops give it, "C:\Games\X\": without the separator.
        if (!path.has_filename() && path.has_relative_path()) path = path.parent_path();
        // A typed relative path, made whole here: it was checked against the launcher's folder but
        // given to the tools, which run in work/, as relative to that (and remembered as typed, so
        // a start from another folder lost it). A name starting with "-" is no longer an option.
        if (path.is_relative()) {
            std::error_code ec;
            if (fs::path whole = fs::absolute(path, ec); !ec) path = std::move(whole);
        }
        const std::lock_guard lock(mutex_);
        // Several files dropped at once (a .cue with its .bin tracks) arrive one by one, before
        // the next frame takes any: the one this download reads is kept, whichever came last.
        if (game < 0 && chosen_ && chosen_->second < 0 && readable_input(chosen_->first) && !readable_input(path)) return;
        chosen_ = {std::move(path), game};
    }

    bool busy() const {
#if defined(__APPLE__)
        if (ios_.busy()) return true;
#endif
        return busy_ || playing_ >= 0;
    }
    bool playing() const { return playing_ >= 0; }
    bool counting_down() const { return auto_start_at_ != 0; }
    // Any key, button or click: the player is here, and decides.
    void keep_open() { auto_start_at_ = 0; }
    const LauncherSettings& settings() const { return settings_; }
    // F2, and the More page: the window read aloud by the system's voice.
    void read_aloud(bool on) {
#if defined(QILIN_LAUNCHER_SPEECH)
        if (games_.empty()) return;
        settings_.read_aloud = on;
        g_reading.set(on);
        if (!on) say("Not read aloud any more.", true);
        save_window_settings();
#else
        (void)on;
#endif
    }
    // A frame is drawn: what is new in it is said.
    void read_frame() {
        for (const ReadAloud::Words& words : g_reading.end(SDL_GetTicks())) say(words.text, words.now, false);
    }
    // Ctrl and +, - or 0, and the More page: the text larger or smaller, by tenths (0: as the system says).
    void change_text_size(int step) {
        if (games_.empty()) return;
        const int now = settings_.text_percent ? settings_.text_percent : system_text_percent();
        settings_.text_percent = step ? std::clamp((now + step * 10) / 10 * 10, 80, 250) : 0;
        save_window_settings();
    }
    // Ctrl+V: a path copied in the file manager or a terminal.
    void paste() {
        char* text = SDL_GetClipboardText();
        const std::string path = path_from_text(text ? text : "", home_folder());
        SDL_free(text);
        std::error_code ec;
        const bool there = !path.empty() && from_utf8(path).is_absolute() && fs::exists(long_path(from_utf8(path)), ec);
        if (there) return offer_disc(from_utf8(path));
        // (Nothing happened at all before: a path that isn't there, or only the end of one.)
        const std::string said = pasted_path_note(path, there);
        if (said.empty()) return;
        {
            const std::lock_guard lock(mutex_);
            if (!can_take_disc()) return;
        }
        if (several()) {
            list_notice_ = said;
            list_notice_good_ = false;
        } else {
            games_.front().notice = said;
            games_.front().notice_good = false;
        }
        page_ = Page::Main;
    }
    bool want_quit() const { return quit_; }
    void crashed_before(const fs::path& report) {
        crash_note_ = "The launcher stopped unexpectedly the last time. What happened is written in " + show(report) + ": send it with a problem report.";
    }
    // The window has the focus again: the player may have made room, or moved something.
    void look_again() {
#if defined(__APPLE__)
        ios_.look_again();
#endif
        if ((place_note_.empty() && driver_note_.empty()) || busy_ || broken_ || games_.empty()) return;
        run_task([this, kit = games_.front().kit] {
            const std::string now = place_note(kit), driver = driver_note();
            post([this, now, driver] { place_note_ = now, driver_note_ = driver; });
        });
    }

    // Closing the window: stop what's running (the build's tools with it).
    void stop() {
        be_quiet();
        cancel_ = true;
        closing_ = true;
#if !defined(_WIN32)
        // Ended from outside while the game plays (the session's end, Steam's "Exit game", the Dock's Quit): the
        // window is hidden then, so nobody closed only this one. The game was left running, unseen by who ended it.
        if (game_ && game_->running()) game_->ask_to_end();
#endif
        stop_build_tools(true);
        if (worker_.joinable()) worker_.join();
        stop_asking();
#if defined(__APPLE__)
        apple_tools_.stop();
        ios_.stop();
#endif
    }

private:
    SDL_Window* window_;
    std::string wanted_game_;   // --game: a game's own shortcut
    bool play_now_ = false;     // --play: a download of one game: straight into it when it is ready
    std::vector<std::string> extra_;   // the game's options given after `--`
    std::string place_note_;           // what is wrong with this folder for a build (folder_note, room_note, refusal_note)
    std::string crash_note_;           // this launcher's own crash in a run before, told once
    std::string driver_note_;          // what check_vulkan said, while a disc is still to be chosen
    std::int64_t build_started_ = 0;   // awake_ms
    LauncherSettings settings_;
    std::uint64_t auto_start_at_ = 0;  // settings_.start_game: when the game starts by itself (SDL_GetTicks)
    enum class Page { Main, More, Notes };
    Page page_ = Page::Main;
    Page drawn_page_ = Page::Main;
    bool popup_open_ = false;          // a list (the languages) was open the frame before
    float update_height_ = 0;          // what the update line at the bottom took, the frame before
    bool repairable_ = false;          // broken_: files of the download are missing or damaged
    std::optional<Storage> storage_;   // the More page's figures, once measured
    std::string more_notice_;          // what its last button did
    bool more_notice_good_ = true;
    bool confirm_uninstall_ = false;   // the More page's Remove asks to be sure
    bool focus_keep_ = false;          // either Remove's question just came: the keyboard's focus goes to "Keep it"
    std::string shown_title_;          // the window's title as it is
    int shown_bar_ = -2;               // the taskbar's: percent, -1 moving, -2 none
    std::optional<bool> awake_;        // the computer is kept from sleeping
    bool was_working_ = false;
    std::int64_t download_start_ = 0, download_drawn_ = 0;  // awake_ms, less what was waited for the connection
    PrepareProgress prepare_;
    bool returned_to_list_ = false;  // a game has ended back at the list (the shortcut's run is over)
    std::vector<Game> games_;
    bool broken_ = false;       // the download itself is incomplete: only a message
    bool broken_drawn_ = false;
    std::string broken_text_;
    bool quit_ = false;
    std::atomic<bool> no_dialog_{false};  // the system has no file dialog: the path is typed or pasted
    char typed_path_[2048] = {};
    std::string filter_name_, filter_any_, filter_pattern_;  // the file dialog's filter (game.txt's input_extensions)
    std::array<SDL_DialogFileFilter, 2> filters_{};
    std::atomic<int> dialog_game_{-1};  // whose "Choose" opened the dialog
    std::atomic<bool> dialog_scan_{false};  // the dialog is library_scan's: a folder to scan
    std::optional<fs::path> scan_chosen_;   // (with mutex_) the folder chosen to scan
    bool fitted_list_ = false;              // several games: the window grown once to show the whole list
    std::string scan_notice_;               // what the last scan found
    bool scan_notice_good_ = true;
    enum class Browse { Nothing, Disc, DiscFolder, Saves, Scan, Files };
    std::atomic<Browse> browse_{Browse::Nothing};  // the system's chooser couldn't open (any thread): what it was for
    std::atomic<bool> dialog_folder_{false};       // the disc's dialog was for a folder
    FileBrowser browser_;
    std::vector<std::string> dialog_extensions_;   // the files the disc's dialog shows
    fs::path dialog_start_;
    std::string open_failure_;              // why the last "Show build.log" (or a folder) couldn't be opened

    // Several games: one build at a time, the rest waiting in turn.
    std::deque<std::pair<std::size_t, bool>> queue_;  // (game, use the cache)
    int building_ = -1;          // the game being built (or waiting for Apple's compiler)
    int playing_ = -1;           // the game running
    int focus_game_ = -1;        // a list: the game whose first button gets the keyboard's focus
    int confirm_remove_ = -1;    // a list: the game whose Remove asks to be sure
    std::string list_notice_;    // a list: what the last dropped disc's check said
    bool list_notice_good_ = false;
    bool in_post_ = false;       // running a task's result: the task is over
    bool disc_waits_ = false;    // a list: a disc was given while a build runs, and waits for it

    BuildProgress build_;
    ReadingProgress reading_;  // while the screen is Starting: the disc's files read
    int play_built_ = -1;      // started with --play, and this game had to be built first: played once it is
    std::optional<Process> game_;
    std::chrono::steady_clock::time_point game_started_{};  // when game_ was started
    int quick_restarts_ = 0;  // restarts asked for, in a row, each soon after the start before it

    UpdateState update_ = UpdateState::Idle;
    UpdateState drawn_update_ = UpdateState::Idle;
    std::string update_message_;
    bool quiet_offer_ = false;  // the update was looked for as the launcher opened: it takes no focus
    std::optional<Release> release_;

    // GitHub is asked on a thread of its own: Play and everything else go on, and the window closes at once
    // (a computer that is offline can take a minute to say so). Its answer is run on the main thread.
    struct Asking {
        std::mutex mutex;
        std::function<void()> answer;
        std::atomic<bool> cancel{false};
    };
    std::shared_ptr<Asking> asking_;
    std::thread asker_;

    // The More page's saves (saves_commands).
    std::size_t saves_game_ = 0;                 // whose
    std::optional<fs::path> saves_from_;         // the file chosen to take saves from: asked about first
    std::vector<SavesBackup> backups_;           // the older copies, once listed
    std::optional<SavesBackup> restore_;         // the one chosen: asked about first
    std::optional<fs::path> saves_chosen_;       // (with mutex_) the file dialog's answer
    // The More page's folder for the big files (files_folder.hpp).
    std::optional<fs::path> files_chosen_;       // (with mutex_) the folder dialog's answer
    std::optional<fs::path> files_to_;           // the folder chosen (empty: the usual one): asked about first
    FilesProgress files_progress_;
    bool moving_files_ = false;
    bool files_moved_ = false;                   // more_notice_ is what the last move said (shown where a disc is chosen, too)
    UpdateProgress download_;

    std::mutex mutex_;
    std::function<void()> posted_;          // the worker's result, run on the main thread
    std::optional<std::pair<fs::path, int>> chosen_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> closing_{false};    // the window closes: no more reading of a whole disc, only to see whether the game is up to date
    std::atomic<bool> preparing_{false};  // a chosen disc being hashed or unpacked: Stop (cancel_) is offered
    std::thread worker_;
    std::future<std::string> content_check_;  // content_check's run (look_for_content)
#if defined(__APPLE__)
    AppleTools apple_tools_;
    IosInstall ios_;
    int ios_game_ = -1;  // the game "Play on iPad" is open for
#endif

    bool several() const { return games_.size() > 1; }

    static bool managed() {
        const char* by = SDL_getenv("RECOMPLAUNCHER");
        return by && std::string_view(by) == "1";
    }
    // The system's voice, where the project has one (QILIN_LAUNCHER_SPEECH). `english`: still to be translated.
    static void say([[maybe_unused]] const std::string& text, [[maybe_unused]] bool now, [[maybe_unused]] bool english = true) {
#if defined(QILIN_LAUNCHER_SPEECH)
        constexpr std::array<std::uint32_t, 5> voices{1, 3, 4, 5, 6};  // the Xbox's numbers for kLanguages
        qilin::platform::say(english ? tr(text) : text, now ? qilin::platform::Say::Now : qilin::platform::Say::After,
                             voices[static_cast<std::size_t>(g_language)], 100);
#endif
    }
    static void be_quiet() {
#if defined(QILIN_LAUNCHER_SPEECH)
        if (g_reading.on()) qilin::platform::stop_saying();
#endif
    }

    static constexpr const char* kGameTaken =
        "The built game is gone from this folder: an antivirus has probably taken it. It is put together again now. If it goes again, tell the "
        "antivirus to leave this folder alone.";
    static std::string damage_note(const fs::path& disc) {
        const auto damaged = disc_damage(disc);
        if (damaged.empty()) return {};
        std::string names;
        for (std::size_t i = 0; i < damaged.size() && i < 3; ++i) names += (i ? ", " : "") + damaged[i];
        return "The unpacked disc isn't whole any more: files are gone or cut short (" + names + (damaged.size() > 3 ? "..." : "") +
               "). Choose your disc image again, and it is unpacked anew.";
    }

    static std::string place_note(const Kit& kit) {
        std::string all;
        for (const std::string& note : place_notes(kit)) all += (all.empty() ? "" : "\n") + note;
        return all;
    }
    // A build asks this first and refuses without it, but by then the disc had been read and unpacked for minutes.
    static std::string driver_note() {
        const auto vulkan = check_vulkan();
        return vulkan ? *vulkan : vulkan.error();
    }
    // Each line by itself: the translations are of single notes.
    void draw_place_notes(bool driver) {
        for (std::string_view rest = place_note_; !rest.empty();) {
            const std::size_t end = rest.find('\n');
            coloured(kWarning, std::string(rest.substr(0, end)));
            rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
        }
        if (driver && !driver_note_.empty()) coloured(kWarning, driver_note_);
    }

    // `question` runs on the asking thread and gives what the main thread does with the answer.
    void ask(std::function<std::function<void()>(const std::atomic<bool>*)> question) {
        stop_asking();
        asking_ = std::make_shared<Asking>();
        asker_ = std::thread([asking = asking_, job = std::move(question)] {
            std::function<void()> answer = job(&asking->cancel);
            const std::lock_guard lock(asking->mutex);
            asking->answer = std::move(answer);
        });
    }
    void stop_asking() {
        if (!asking_) return;
        asking_->cancel = true;
#if defined(_WIN32)
        if (asker_.joinable()) asker_.detach();  // (WinHTTP answers in its own time; the thread holds nothing of this window)
#else
        if (asker_.joinable()) asker_.join();  // (curl is ended at once)
#endif
        asking_.reset();
    }
    void take_answer() {
        if (!asking_) return;
        std::function<void()> answer;
        {
            const std::lock_guard lock(asking_->mutex);
            answer = std::exchange(asking_->answer, nullptr);
        }
        if (!answer) return;
        asker_.join();
        asking_.reset();
        answer();
    }

    // A path some game of the download reads as its input (by its name, or a folder where one is taken).
    bool readable_input(const fs::path& path) const {
        std::error_code ec;
        const bool folder = fs::is_directory(long_path(path), ec);
        return std::any_of(games_.begin(), games_.end(), [&](const Game& g) {
            if (folder) return g.kit.input != InputKind::File;
            return (g.kit.input != InputKind::Folder && input_name_ok(g.kit, path)) || is_disc_image(g.kit, path) ||
                   is_split_image(g.kit, path) || input_folder_for(g.kit, path).has_value();
        });
    }
    bool task_running() const { return busy_ && !in_post_; }

    int find_game(const std::string& name) const {
        for (std::size_t i = 0; i < games_.size(); ++i)
            if (games_[i].kit.game == name) return static_cast<int>(i);
        return -1;
    }

    static std::string home_folder() {
        const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);
        std::string out = home ? home : "";
        while (out.size() > 1 && (out.ends_with('/') || out.ends_with('\\'))) out.pop_back();
        return out;
    }

    // The one chosen on the More page, else the first of the system's that the launcher has.
    void choose_language() {
        std::optional<Language> language = language_of(settings_.language);
        int count = 0;
        SDL_Locale** wanted = language ? nullptr : SDL_GetPreferredLocales(&count);
        for (int i = 0; wanted && !language && i < count; ++i)
            if (wanted[i]->language) language = language_of(wanted[i]->language);
        SDL_free(wanted);
        g_language = language.value_or(Language::English);
    }

    void save_window_settings() {
        if (const auto saved = save_settings(games_.front().kit, settings_); !saved) {
            more_notice_ = "The setting couldn't be saved: " + saved.error() + ".";
            more_notice_good_ = false;
        }
    }

    // What goes on, in the window's title (which screen readers read out) and
    // on the taskbar; and the computer kept awake while something runs, but
    // only then: SDL keeps the screen on for as long as a window is open.
    void show_state() {
        if (games_.empty()) return;
        const bool installing = update_ == UpdateState::Installing;
        bool ios_works = false;
#if defined(__APPLE__)
        ios_works = ios_.working();
#endif
        const bool working = building_ >= 0 || preparing_ || installing || ios_works;
        std::string title = games_.front().kit.download_title + " QilinRecomp";
        std::optional<float> fraction;
        if (building_ >= 0) {
            fraction = build_progress(games_[static_cast<std::size_t>(building_)].kit, build_).second;
            title = std::to_string(static_cast<int>(*fraction * 100)) + "% built - " + title;
        } else if (installing) {
            title = "Updating - " + title;
            if (const std::uint64_t total = download_.total; total && !download_.unpacking)
                fraction = static_cast<float>(static_cast<double>(download_.received) / static_cast<double>(total));
        } else if (preparing_) {
            title = "Reading the " + games_.front().kit.input_noun + " - " + title;
            fraction = prepare_progress(prepare_).second;
        } else if (ios_works) {
            title = "Building for the iPad - " + title;
        } else if (broken_) {
            title = "Can't start - " + title;
        } else if (!several()) {
            const Screen screen = games_.front().screen;
            if (screen == Screen::Ready) title = "Ready to play - " + title;
            else if (screen == Screen::BuildFailed) title = (games_.front().paused ? "Build paused - " : "The build failed - ") + title;
            else if (screen == Screen::GameFailed) title = "The game stopped - " + title;
        }
        title = tr(title);
        if (title != shown_title_) SDL_SetWindowTitle(window_, (shown_title_ = title).c_str());
        // (Only when it changes: on Linux each is a message to the desktop.)
        const int bar = fraction ? static_cast<int>(*fraction * 100) : working ? -1 : -2;
        if (bar != shown_bar_) {
            shown_bar_ = bar;
            SDL_SetWindowProgressState(window_, bar >= 0 ? SDL_PROGRESS_STATE_NORMAL : bar == -1 ? SDL_PROGRESS_STATE_INDETERMINATE : SDL_PROGRESS_STATE_NONE);
            if (bar >= 0) SDL_SetWindowProgressValue(window_, *fraction);
        }
        if (awake_ != working) {
            awake_ = working;
            if (working) SDL_DisableScreenSaver();
            else SDL_EnableScreenSaver();
        }
        // Done while the player was in another window: its taskbar button says so.
        if (std::exchange(was_working_, working) && !working && playing_ < 0 && !(SDL_GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS))
            SDL_FlashWindow(window_, SDL_FLASH_UNTIL_FOCUSED);
    }

    // A failure's text for a report or a search, without the account's folder name.
    void copy_button(const Game& g) {
        static const std::string system = system_description();  // (drawn every frame: asked once)
        copy_button(copied_message(g.kit.title + " QilinRecomp " + g.kit.version, launcher_version(), system, g.failure, g.errors));
    }
    void copy_button(std::string text) {
        same_line_if_fits("Copy the message");
        if (!ImGui::Button("Copy the message")) return;
        qilin::ProfileRedaction().redact(text);
        SDL_SetClipboardText(text.c_str());
    }

    // The version before this one, or this one again: asked for, then offered as an update is.
    void find_other(OtherRelease which) {
        update_ = UpdateState::Checking;
        update_message_ = "Asking GitHub...";
        quiet_offer_ = false;
        ask([this, which, kit = games_.front().kit](const std::atomic<bool>* cancel) -> std::function<void()> {
            auto found = find_release(kit, which, cancel);
            return [this, which, found] {
                if (!found) {
                    update_ = UpdateState::Failed;
                    update_message_ = found.error();
                    return;
                }
                release_ = *found;
                update_ = UpdateState::Offered;
                page_ = Page::Main;
                update_message_ = which == OtherRelease::Same
                                      ? "Version " + to_string(found->version) + " is downloaded again and replaces this download's files. Your saves, "
                                        "settings and " + games_.front().kit.input_noun + " stay."
                                      : "Version " + to_string(found->version) + " (the one before) replaces this one, and the game is built again. "
                                        "Your saves and settings stay, but an older version may not read newer ones: back them up first (More).";
            };
        });
    }

    // The More page's figures (a folder with thousands of files: not on this thread).
    std::vector<Kit> all_kits() const {
        std::vector<Kit> kits;
        for (const Game& g : games_) kits.push_back(g.kit);
        return kits;
    }
    void open_more() {
        page_ = Page::More;
        more_notice_.clear();
        files_moved_ = false;
        confirm_uninstall_ = false;
        storage_.reset();
        forget_saves();
        for (Game& g : games_) {
            g.crash_report.clear();  // (another one can be saved)
            g.crash_message.clear();
            const auto it = settings_.run_options.find(g.kit.game);
            show_options(g, it == settings_.run_options.end() ? std::string() : it->second);
        }
    }
    static void show_options(Game& g, const std::string& text) {
        g.options.fill('\0');
        text.copy(g.options.data(), g.options.size() - 1);
    }
    void save_options(Game& g, const std::string& text) {
        settings_.run_options[g.kit.game] = text;
        save_window_settings();
    }
    void forget_saves() {
        files_to_.reset();
        saves_from_.reset();
        backups_.clear();
        restore_.reset();
    }
    // The built game's own work on its saves, on the worker thread; what it returns is said on the page.
    void saves_task(std::string doing, std::function<std::expected<std::string, std::string>()> job) {
        forget_saves();
        more_notice_ = std::move(doing);
        more_notice_good_ = true;
        run_task([this, work = std::move(job)] {
            const auto done = work();
            post([this, done] {
                more_notice_ = done ? *done : done.error();
                more_notice_good_ = done.has_value();
            });
        });
    }
    static void saves_file_chosen(void* self, const char* const* files, int) {
        auto* app = static_cast<App*>(self);
        if (!files) app->browse_ = Browse::Saves;
        if (!files || !files[0]) return;
        const std::lock_guard lock(app->mutex_);
        app->saves_chosen_ = path_from_utf8(files[0]);
    }
    static void files_folder_chosen(void* self, const char* const* files, int) {
        auto* app = static_cast<App*>(self);
        if (!files) app->browse_ = Browse::Files;
        if (!files || !files[0]) return;
        const std::lock_guard lock(app->mutex_);
        app->files_chosen_ = path_from_utf8(files[0]);
    }
    void move_files(const fs::path& to) {
        files_to_.reset();
        more_notice_.clear();
        files_moved_ = true;
        files_progress_.done = 0, files_progress_.total = 0;
        cancel_ = false;
        moving_files_ = true;
        run_task([this, to, kits = all_kits(), ask_again = !place_note_.empty()]() mutable {
            const StayAwake awake;
            const auto moved = choose_files_folder(kits, to, &files_progress_, &cancel_);
            const std::string place = ask_again ? place_note(kits.front()) : std::string();
            post([this, moved, kits, place, ask_again] {
                moving_files_ = false;
                more_notice_ = moved ? *moved : moved.error();
                more_notice_good_ = moved.has_value();
                if (!moved) return;
                if (ask_again) place_note_ = place;
                for (std::size_t i = 0; i < games_.size(); ++i) {
                    games_[i].kit = kits[i];
                    // (The unpacked disc it plays from may have moved with them.)
                    if (games_[i].disc)
                        if (const auto disc = find_remembered_disc(kits[i])) games_[i].disc = *disc;
                }
                storage_.reset();
            });
        });
    }
    void draw_files_folder(bool idle);
    void draw_files_move();
    void draw_files_place();
    void draw_saves(Game& g, std::size_t index);
    void draw_run_options(Game& g, std::size_t index);
    // Runs `clean` (if any) and measures again; `done`: what to say after it.
    void free_space(std::function<std::string(const std::vector<Kit>&)> clean, std::string done) {
        run_task([this, work = std::move(clean), said = std::move(done), kits = all_kits()] {
            const std::string problem = work ? work(kits) : std::string();
            const Storage now = measure_storage(kits);
            post([this, now, problem, said] {
                storage_ = now;
                if (problem.empty() && said.empty()) return;
                more_notice_ = problem.empty() ? said : "Not everything could be removed (" + problem + ").";
                more_notice_good_ = problem.empty();
            });
        });
    }
    static fs::path documents() {
        const char* folder = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
        std::error_code ec;
        // (Linux names the one in the player's settings, there or not.)
        if (!folder || !fs::is_directory(long_path(from_utf8(folder)), ec)) folder = SDL_GetUserFolder(SDL_FOLDER_HOME);
        return from_utf8(folder ? folder : "");
    }
    void back_up(const Kit& kit) {
        more_notice_ = "Copying the saves...";
        more_notice_good_ = true;
        run_task([this, kit, into = documents()] {
            const auto saved = back_up_saves(kit, into);
            post([this, saved] {
                more_notice_ = saved ? "Saved " + show(*saved) + ". To put it back: close the game and unpack it into the saves folder."
                                     : "The saves couldn't be copied: " + saved.error() + ".";
                more_notice_good_ = saved.has_value();
            });
        });
    }

    // "Show build.log" and the crash report's folder: what the system says if it can't.
    void show_file(const fs::path& path) {
        const auto opened = open_with_system(path);
        open_failure_ = opened ? std::string() : "Can't open it: " + opened.error() + ".";
    }

    void fail_start(std::string why) {
        broken_ = true;
        broken_text_ = std::move(why);
    }

    // One task at a time on the worker thread; its result is posted back.
    void run_task(std::function<void()> task) {
        if (worker_.joinable()) worker_.join();
        busy_ = true;
        worker_ = std::thread([this, job = std::move(task)] {
            job();
            busy_ = false;
        });
    }
    void post(std::function<void()> f) {
        const std::lock_guard lock(mutex_);
        // One not yet run (a task that ended in the same frame as the queued build it let start,
        // which then failed at once) runs first: overwritten, its result was lost and its notice
        // stayed ("Looking for discs...").
        if (posted_) posted_ = [earlier = std::move(posted_), later = std::move(f)] { earlier(); later(); };
        else posted_ = std::move(f);
    }

    // (With mutex_ held.)
    bool can_take_disc() const {
#if defined(__APPLE__)
        if (ios_.busy()) return false;
#endif
        if (broken_ || busy_ || playing_ >= 0 || games_.empty()) return false;
        if (several()) return building_ < 0;
        const Screen screen = games_.front().screen;
        return screen == Screen::NeedDisc || screen == Screen::Ready || screen == Screen::BuildFailed || screen == Screen::GameFailed;
    }

    void take_disc(const fs::path& disc, int preferred) {
        std::vector<Kit> kits;
        for (const Game& g : games_) kits.push_back(g.kit);
        std::vector<Screen> before;
        for (const Game& g : games_) before.push_back(g.screen);
        const Kit& first = games_.front().kit;
        const std::string name = show(disc.filename());
        const std::string checking = !is_disc_image(first, disc) ? "Checking " + name + "..."
                                     : first.extract_disc_images ? "Extracting " + name + ": a minute or two, longer on a slow drive..."
                                     : is_native_image(first, disc) ? "Reading " + name + ": a minute or two..."
                                                                                   : std::string(kDolphinNote) + ": " + name + ", a minute or two...";
        if (!several()) {
            games_.front().notice = checking;
            games_.front().notice_good = true;  // (not a warning: the check is under way)
        } else if (preferred >= 0) {
            games_[static_cast<std::size_t>(preferred)].notice = checking;
            games_[static_cast<std::size_t>(preferred)].notice_good = true;
        } else {
            list_notice_ = checking;
            list_notice_good_ = true;
        }
        cancel_ = false;
        prepare_.step = PrepareProgress::Step::None;
        auto_start_at_ = 0;
        page_ = Page::Main;
        preparing_ = true;
        run_task([this, disc, preferred, kits, before] {
            // A disc image of none of the games is said at once, before Dolphin
            // unpacks it; else it is unpacked by Dolphin first, and its folder is the input.
            // Stop (cancel_) ends the hashing, Dolphin's download or its unpacking; closing the window too.
            const std::optional<InputCheck> refused = refused_image(kits, disc, preferred, &cancel_);
            // No room for the build that follows: said now, not after minutes of unpacking.
            std::string no_room;
            const std::span<const Kit> meant = preferred >= 0 ? std::span(kits).subspan(static_cast<std::size_t>(preferred), 1) : std::span(kits);
            if (std::error_code ec; !refused && is_disc_image(kits.front(), disc) &&
                std::ranges::none_of(meant, [&](const Kit& kit) { return fs::exists(long_path(kit.game_exe()), ec); })) no_room = no_room_for_any(meant);
            const Prepared prepared = refused            ? Prepared{{}, false, false, refused->message}
                                      : !no_room.empty() ? Prepared{{}, false, false, no_room}
                                                         : prepare_input(kits.front(), disc, std::nullopt, false, &cancel_, &prepare_);
            preparing_ = false;
            const fs::path input = prepared.input;
            Routed routed;
            if (input.empty()) {
                routed.check.ok = prepared.ok;
                routed.check.message = prepared.message;
                // (The recompiler gone from the kit since the start: an antivirus, most likely.)
                if (!prepared.ok && !refused && !cancel_) routed.check.message += missing_files_note(kits.front());
            } else {
                routed = identify_input(kits, input, preferred, &cancel_);
            }
            std::expected<std::string, std::string> identity = std::string();
            bool ready = false;
            if (routed.game >= 0) {
                const Kit& kit = kits[static_cast<std::size_t>(routed.game)];
                identity = build_identity(kit, &closing_);
                if (identity) ready = up_to_date(kit, *identity, input, &closing_);
            }
            if (routed.game >= 0 && prepared.unpacked && kits.front().extract_disc_images)
                routed.check.message += " It is unpacked on this computer: the image itself isn't needed any more.";
            routed.check.message += start_advice(routed.check.message);
            post([this, disc, input, preferred, routed, identity, before, ready, stopped = cancel_.load()] {
                if (!identity) {
                    fail_start(identity.error() + missing_files_note(games_.front().kit));
                    repairable_ = true;
                    return;
                }
                const InputCheck& check = routed.check;
                if (routed.game < 0) {
                    if (!several()) {
                        Game& g = games_.front();
                        g.notice = check.message;
                        g.notice_good = check.ok;
                        g.refused.answered(disc, check.ok, stopped);
                        // The game already built (or failed to build or run) from its own disc keeps
                        // its screen and buttons: the refused disc changes nothing there.
                        if (before.front() != Screen::Ready && before.front() != Screen::BuildFailed && before.front() != Screen::GameFailed)
                            g.screen = Screen::NeedDisc;
                    } else if (preferred >= 0) {
                        Game& g = games_[static_cast<std::size_t>(preferred)];
                        g.notice = check.message;
                        g.notice_good = check.ok;
                        g.refused.answered(disc, check.ok, stopped);
                    } else {
                        list_notice_ = check.message;
                        list_notice_good_ = check.ok;
                    }
                    return;
                }
                const auto index = static_cast<std::size_t>(routed.game);
                Game& g = games_[index];
                if (const auto saved = remember_disc(g.kit, input); !saved) {
                    g.notice = check.message + " (It can't be remembered: " + saved.error() + ".)";
                } else {
                    g.notice = check.message;
                }
                g.notice_good = true;
                if (several()) {
                    // Said at the top too when it wasn't the game whose Choose was used.
                    list_notice_ = preferred >= 0 && static_cast<std::size_t>(preferred) == index ? std::string() : g.kit.title + ": " + check.message;
                    list_notice_good_ = true;
                    if (preferred >= 0 && static_cast<std::size_t>(preferred) != index) games_[static_cast<std::size_t>(preferred)].notice.clear();
                    focus_game_ = routed.game;
                }
                g.disc = input;
                g.lost.reset();
                g.refused.answered(disc, true);
                g.disc_warning = damage_note(input);
                if (ready) {
                    // (Waiting in turn for a build it no longer needs: it would be built again.)
                    std::erase_if(queue_, [&](const auto& waiting) { return waiting.first == index; });
                    g.screen = Screen::Ready;
                } else {
                    request_build(index, true);
                }
            });
        });
    }

    // A build now, or (several games) when the one running is done.
    void request_build(std::size_t index, bool use_cache) {
        Game& g = games_[index];
        if (!g.disc) return;
        if (task_running() || building_ >= 0 || playing_ >= 0) {
            for (auto& waiting : queue_)
                if (waiting.first == index) {
                    waiting.second = waiting.second && use_cache;
                    return;
                }
            queue_.emplace_back(index, use_cache);
            g.screen = Screen::Waiting;
            return;
        }
        start_build(index, use_cache);
    }

    void start_build(std::size_t index, bool use_cache) {
        Game& g = games_[index];
        if (!g.disc) return;
        building_ = static_cast<int>(index);
#if defined(__APPLE__)
        if (!apple_tools_.ready(g.kit, [this, index, use_cache] { start_build(index, use_cache); }, [this, index] {
                // "Not now": it isn't being built any more, nor are those waiting behind it, which need the compiler too.
                building_ = play_built_ = -1;
                std::vector<std::size_t> waiting{index};
                for (const auto& [other, cache] : queue_) waiting.push_back(other);
                queue_.clear();
                for (const std::size_t each : waiting) {
                    Game& later = games_[each];
                    later.screen = Screen::BuildFailed;
                    later.paused = true;
                    later.failure = "The game isn't built yet: that needs Apple's compiler. Continue looks for it again.";
                    later.errors.clear();
                }
            }))
            return;
#endif
        g.screen = Screen::Building;
        g.exit_code.reset();
        g.crash_report.clear();
        g.crash_message.clear();
        cancel_ = false;
        build_started_ = awake_ms();
        // The last build's progress cleared now, not when the build starts checking: its "Done" at
        // 100% showed on the next game's row meanwhile.
        build_.stage = Stage::Checking, build_.done = 0, build_.total = 0, build_.cached = 0;
        build_.shaders = ShaderPreparation::NotRequested;
        run_task([this, index, kit = g.kit, disc = *g.disc, use_cache] {
            // No Vulkan 1.3 device: the game couldn't start, so don't build it.
            const auto vulkan = check_vulkan();
            if (!vulkan) {
                post([this, index, why = vulkan.error()] {
                    building_ = -1;
                    if (play_built_ == static_cast<int>(index)) play_built_ = -1;  // (a later Try again isn't Steam asking)
                    games_[index].screen = Screen::BuildFailed;
                    games_[index].failure = why;
                    games_[index].paused = false;
                    games_[index].errors.clear();
                    games_[index].previous_playable = false;  // (it couldn't start either)
                });
                return;
            }
            BuildOptions options;
            options.use_cache = use_cache;
#if defined(__APPLE__)
            options.game_environment = apple_game_environment(kit);
#endif
            const auto built = build_game(kit, disc, build_, cancel_, options);
            std::string missing, last_lines;
            if (!built && !cancel_) {
                missing = missing_files_note(kit);
                // What the tool that failed said: the log's end can be the other compilers'.
                last_lines = build_.cause.empty() ? tail(kit.build_log(), 12) : build_.cause;
                keep_failed_build(kit);
            }
            // A failed rebuild leaves the last game in place: playable from the disc it was built from.
            const bool previous = !built && !cancel_ && built_from(kit, disc);
            post([this, index, built, previous, missing, last_lines, slow = *vulkan, took = last_build_time(kit)] {
                building_ = -1;
                const bool meant = play_built_ == static_cast<int>(index);
                if (meant) play_built_ = -1;
                Game& done = games_[index];
                done.build_took = took;
                if (built) {
                    done.screen = Screen::Ready;
                    done.notice = "The game is built: it took " + duration_text(build_.seconds) + ".";
                    if (!slow.empty()) done.notice += " " + slow;
                    const std::string kept = cache_note(done.kit, build_);
                    if (!kept.empty()) done.notice += " " + kept;
                    done.notice_good = slow.empty() && kept.empty();
                    if (meant) play(index);  // (Steam or a frontend asked for the game: an update had to be built first)
                } else {
                    done.screen = Screen::BuildFailed;
                    done.paused = cancel_;
                    done.failure = done.paused ? "The build is stopped. What it has compiled is kept: Continue goes on from there."
                                               : built.error() + start_advice(built.error()) + missing;
                    done.errors = done.paused ? std::string() : last_lines;
                    done.previous_playable = previous;
                }
            });
        });
    }

    // The built game goes (work/<game>, its object cache, the remembered disc,
    // its unpacked image, its shortcut); its saves and settings stay.
    void remove(std::size_t index) {
        Game& g = games_[index];
        confirm_remove_ = -1;
        if (play_built_ == static_cast<int>(index)) play_built_ = -1;
        std::erase_if(queue_, [&](const auto& waiting) { return waiting.first == index; });
        g.notice = "Removing...";
        g.notice_good = true;
        run_task([this, index, kit = g.kit, kits = all_kits()] {
            std::error_code ec;
            const bool was_built = fs::exists(long_path(kit.game_exe()), ec);
            const fs::path behind = build_behind_link(kit);
            const std::string problem = remove_build(kit, kits);
            // Refused whole (the player's own disc is in the folder that would go, or a record can't be read): the game stays set up.
            const bool stays = !problem.empty() && fs::exists(long_path(kit.disc_file()), ec) && fs::exists(long_path(kit.game_exe()), ec) == was_built;
            post([this, index, problem, behind, stays] {
                Game& done = games_[index];
                if (stays) {
                    done.notice = "Not removed: " + problem + ".";
                    done.notice_good = false;
                    return;
                }
                done.build_took.reset();
                done.disc.reset();
                done.disc_warning.clear();
                done.shortcut = false;
                done.screen = Screen::NeedDisc;
                done.notice = problem.empty() ? "Removed. Its saves and settings are kept: choose the " + done.kit.input_noun + " again to play."
                                              : "Not all of it could be removed (" + problem + "). Close the game if it's running, then try again.";
                if (problem.empty() && !behind.empty())
                    done.notice = "Removed, but its folder was a link to " + show(behind) + ": what was built is still there, for you to delete.";
                done.notice_good = problem.empty();
            });
        });
    }

    // texture_packs: the folder the game reads the player's own from, made and opened.
    void draw_texture_packs(const Kit& kit) {
        ImGui::Spacing();
        if (ImGui::Button("Open texture packs folder")) {
            const fs::path load = kit.user / from_utf8(kit.texture_packs);
            std::error_code ec;
            fs::create_directories(long_path(load), ec);
            if (ec) open_failure_ = "Can't create the texture packs folder (" + ec.message() + ").";
            else show_file(load);
        }
        quiet("Extract compatible PNG texture packs into this folder, keeping their subfolders.");
    }

    // content_check (a download of one game): run as the game is ready to play, and again after an unlock or a game.
    void look_for_content() {
        if (several() || games_.empty()) return;
        Game& g = games_.front();
        if (content_check_.valid()) {
            if (content_check_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) g.content_found = content_check_.get();
            return;
        }
        if (g.screen != Screen::Ready) {
            g.content_looked = false;
            return;
        }
        if (g.kit.content_check.empty() || g.content_looked || busy_ || !g.disc) return;
        g.content_looked = true;
        content_check_ = std::async(std::launch::async, [kit = g.kit, disc = *g.disc] { return content_note(kit, disc); });
    }

    // content_check's sentence, content_label's button, and what content_unlock says as it works and at its end.
    void draw_content() {
        Game& g = games_.front();
        if (g.content_found.empty() && g.content_said.empty()) return;
        ImGui::Spacing();
        if (!g.content_found.empty()) {
            wrapped(g.content_found);
            ImGui::BeginDisabled(busy_);
            if (ImGui::Button(g.kit.content_label.c_str())) unlock_content_now();
            ImGui::EndDisabled();
        }
        if (!g.content_said.empty()) coloured(g.content_good ? kGood : kWarning, g.content_said);
    }

    void unlock_content_now() {
        Game& g = games_.front();
        if (busy_ || !g.disc) return;
        g.content_said = "Working on it: this can take a minute or two.";
        g.content_good = true;
        run_task([this, kit = g.kit, disc = *g.disc] {
            const ContentUnlock result = unlock_content(kit, disc, [this](const std::string& line) {
                post([this, line] { games_.front().content_said = line; });
            });
            post([this, result] {
                Game& done = games_.front();
                done.content_said = result.message;
                done.content_good = result.done;
                done.content_found.clear();
                done.content_looked = false;  // (looked at again: the button stays only for what is still to unlock)
            });
        });
    }

    // The remembered disc isn't there: asked for, with a button to look for it again.
    static void lose_disc(Game& g, fs::path disc) {
        g.screen = Screen::NeedDisc;
        g.notice = "Your " + g.kit.input_noun + " isn't at " + show(disc) +
                   " any more. If it is on a drive that isn't connected, connect it and press Look again; else choose it again.";
        g.notice_good = false;
        g.disc.reset();
        g.lost = std::move(disc);
    }

    // `once`: an option for this start only (run_once).
    void play(std::size_t index, const std::string& once = {}) {
        Game& g = games_[index];
        if (!g.disc) return;
        auto_start_at_ = 0;
        play_built_ = -1;
        g.exit_code.reset();
        g.crash_report.clear();
        g.crash_message.clear();
        // Taken since it was built: from the cache it is there again in a moment, where "can't start" helped nobody.
        if (game_taken(g.kit)) {
            g.notice = kGameTaken;
            g.notice_good = false;
            request_build(index, true);
            return;
        }
        // Its drive was taken out while this window was open: the game would only start and stop again.
        if (disc_gone(*g.disc)) {
            lose_disc(g, *g.disc);
            return;
        }
        auto command = game_command(g.kit, *g.disc);
        if (!command) {
            g.screen = Screen::GameFailed;
            g.failure = command.error();
            g.errors.clear();
            return;
        }
        Command c = std::move(*command);
#if defined(__APPLE__)
        for (auto& variable : apple_game_environment(g.kit)) c.environment.push_back(std::move(variable));  // (beside the saves' folder)
#endif
        // The player's options for the game, before its own arguments.
        const auto chosen = settings_.run_options.find(g.kit.game);
        auto options = split_command(chosen == settings_.run_options.end() ? std::string_view() : std::string_view(chosen->second));
        if (!options) {
            g.screen = Screen::GameFailed;
            g.failure = "The options for the game (More) can't be used: " + options.error() + ".";
            g.errors.clear();
            return;
        }
        if (!once.empty()) options->push_back(once);
        options->insert(options->end(), extra_.begin(), extra_.end());
        g.with_options = !options->empty();
        c.args.insert(c.args.begin(), options->begin(), options->end());
#if !defined(_WIN32)
        c.environment.emplace_back("QILIN_ICON", show(g.kit.kit / "icon.png"));  // its window's (Windows: in the program)
#endif
        auto started = Process::start(c);
        if (!started) {
            g.screen = Screen::GameFailed;
            g.failure = "The game didn't start: " + started.error() + "." + start_advice(started.error());
            g.errors.clear();
            return;
        }
        game_ = std::move(*started);
        game_started_ = std::chrono::steady_clock::now();
        g.screen = Screen::Playing;
        playing_ = static_cast<int>(index);
        be_quiet();
        SDL_HideWindow(window_);
    }

    void watch_game() {
        if (!game_ || game_->running()) return;
        const unsigned long code = game_->wait();
        game_.reset();
        Game& g = games_[static_cast<std::size_t>(playing_)];
        const bool restart = g.kit.restarts && code == kGameRestart;
        const bool quick = std::chrono::steady_clock::now() - game_started_ < kQuickRestart;
        quick_restarts_ = restart && quick ? quick_restarts_ + 1 : 0;
        if (restart && quick_restarts_ < kMostQuickRestarts) {
            // The game asked to start again (the HOME Menu's Reset, OSRestart): it did, with the
            // window kept hidden, instead of the "game stopped" screen for an unknown status 5.
            const auto index = static_cast<std::size_t>(playing_);
            playing_ = -1;
            play(index);
            if (playing_ >= 0) return;
            SDL_ShowWindow(window_);  // it didn't start: play() said why
            SDL_RaiseWindow(window_);
            return;
        }
        playing_ = -1;
        if (restart) {
            // Asked again and again as it started: it fails there, and isn't started for ever.
            quick_restarts_ = 0;
            SDL_ShowWindow(window_);
            SDL_RaiseWindow(window_);
            g.screen = Screen::GameFailed;
            g.failure = "The game asked to restart " + std::to_string(kMostQuickRestarts) + " times as it started, so it was stopped.";
            g.errors = tail(g.kit.run_errors(), 20);
            g.exit_code = code;
            return;
        }
        if (code == 0) {
            // The new build runs: the one kept in case it didn't can go.
            std::error_code ec;
            fs::remove(fs::path(g.kit.game_exe()).concat(L".previous"), ec);
            g.screen = Screen::Ready;
            // Started from the list: back to it. A game's own shortcut (or the
            // only game): done.
            // (Only the shortcut's own game: one played from the list after it, or the
            // shortcut's game started from the list after it had to be built, goes back to it.)
            if (!several() || (!wanted_game_.empty() && find_game(wanted_game_) == static_cast<int>(&g - games_.data()) && !returned_to_list_)) {
                quit_ = true;
                return;
            }
            returned_to_list_ = true;
            SDL_ShowWindow(window_);
            SDL_RaiseWindow(window_);
            return;
        }
        SDL_ShowWindow(window_);
        SDL_RaiseWindow(window_);
        g.screen = Screen::GameFailed;
        g.failure = "The game stopped with " + describe_exit(code) + ".";
        if (const std::string advice = exit_advice(code); !advice.empty()) g.failure += " " + advice;
        else if (code == 2 && g.with_options) g.failure += " It may not have understood its options: they are on the More page.";
        keep_failed_run(g.kit);
        g.errors = tail(g.kit.run_errors(), 20);
        g.exit_code = code;
    }

    // crash_report: the logs and the newest capture, packed for the player to send: after the game stopped, and
    // as well when a build failed, the game didn't start, or only looks wrong.
    void make_crash_report(std::size_t index) {
        Game& g = games_[index];
        g.crash_message = "Saving the report...";
        run_task([this, index, kit = g.kit, code = g.exit_code, updates = games_.front().kit.user] {
            auto saved = save_crash_report(kit, code, describe_graphics(), updates);
            post([this, index, report = std::move(saved)] {
                Game& done = games_[index];
                if (report) {
                    done.crash_report = *report;
                    done.crash_message = "Saved " + show(report->filename()) + " in " + show(report->parent_path()) + ".";
                } else {
                    done.crash_message = "The report couldn't be saved: " + report.error() + ".";
                }
            });
        });
    }

    void draw_crash_report(Game& g, std::size_t index) {
        if (!g.kit.crash_report) return;
        if (g.crash_report.empty()) {
            if (ImGui::Button(g.exit_code ? "Save crash report" : "Save a report")) make_crash_report(index);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Saves the game's logs and its newest capture on this computer, to send with a problem report.");
        } else if (ImGui::Button("Open the report's folder")) {
            show_file(g.crash_report.parent_path());
        }
        if (!g.crash_message.empty()) wrapped(g.crash_message);
    }

    // library_scan: the folder's discs, by game, from the recompiler.
    fs::path scan_folder_file() const { return games_.front().kit.shared_user() / "launcher-library-folder.txt"; }
    void choose_scan_folder() {
        dialog_scan_ = true;
        std::string start_folder;
        if (const auto saved = read_file(scan_folder_file(), 64 * 1024)) start_folder = std::string(trim(*saved));
        std::error_code ec;
        if (!start_folder.empty() && !fs::is_directory(from_utf8(start_folder), ec)) start_folder.clear();
        dialog_start_ = from_utf8(start_folder);
        if (own_chooser()) return open_browser(Browse::Scan);
        SDL_ShowOpenFolderDialog(dialog_done, this, window_, start_folder.empty() ? nullptr : start_folder.c_str(), false);
    }
    void scan_folder(const fs::path& folder) {
        scan_notice_ = "Looking for discs in " + show(folder) + "...";
        scan_notice_good_ = true;
        run_task([this, folder, kit = games_.front().kit, remember = scan_folder_file()] {
            auto found = scan_library(kit, folder);
            if (found) (void)write_file(remember, show(folder));
            post([this, scanned = std::move(found)] {
                if (!scanned) {
                    scan_notice_ = scanned.error();
                    scan_notice_good_ = false;
                    return;
                }
                int count = 0;
                for (Game& g : games_) {
                    g.found.clear();
                    for (const LibraryDisc& disc : *scanned)
                        if (disc.game == g.kit.game) g.found.push_back(disc.path);
                    count += g.found.empty() ? 0 : 1;
                }
                scan_notice_ = count == 0 ? "No discs of these games there."
                                          : "Found discs for " + std::to_string(count) + (count == 1 ? " game." : " games.");
                scan_notice_good_ = count > 0;
            });
        });
    }

    // `quietly`: as the launcher opens; only a newer version that wasn't declined yet is said.
    void check_updates(bool quietly = false) {
        update_ = UpdateState::Checking;
        update_message_ = quietly ? std::string() : "Asking GitHub...";
        quiet_offer_ = quietly;
        ask([this, quietly, kit = games_.front().kit](const std::atomic<bool>* cancel) -> std::function<void()> {
            auto checked = check_for_update(kit, cancel);
            return [this, quietly, checked] {
                if (quietly && (!checked || !checked->newer || to_string(checked->newer->version) == settings_.skip_update)) {
                    update_ = UpdateState::Idle;
                    return;
                }
                if (!checked) {
                    update_ = UpdateState::Failed;
                    update_message_ = checked.error();
                    return;
                }
                update_message_ = checked->message;
                release_ = checked->newer;
                update_ = release_ ? UpdateState::Offered : UpdateState::Known;
            };
        });
    }

    void install() {
        if (!release_) return;
        update_ = UpdateState::Installing;
        download_.received = 0;
        download_.total = 0;
        download_.waiting = false;
        download_.verifying = false;
        download_.unpacking = false;
        download_.stopped = false;
        download_.committing = false;
        cancel_ = false;
        download_start_ = download_drawn_ = awake_ms();
        run_task([this, kit = games_.front().kit, release = *release_] {
            auto installed = install_update(kit, release, download_, cancel_);
            post([this, installed, stopped = download_.stopped.load()] {
                if (!installed) {
                    // Stopped by the player: the offer again, not a failure in warning colours.
                    update_ = stopped ? UpdateState::Offered : UpdateState::Failed;
                    update_message_ = stopped ? "The download was stopped. Nothing was changed." : installed.error();
                    return;
                }
                // The new launcher sees the new version and builds the games set up again (a game's
                // own shortcut, --game, still goes straight into that game).
                if (const auto restarted = start_detached(*installed, restart_arguments(wanted_game_, play_now_, extra_)); restarted) {
                    quit_ = true;
                } else {
                    update_ = UpdateState::Known;
                    update_message_ = "Updated, but the new version didn't start (" + restarted.error() + "). Start " +
                                      show(installed->filename()) + " again to build it.";
                }
            });
        });
    }

    static void dialog_done(void* self, const char* const* files, int) {
        auto* app = static_cast<App*>(self);
        if (app->dialog_scan_.exchange(false)) {
            if (files && files[0]) {
                const std::lock_guard lock(app->mutex_);
                app->scan_chosen_ = path_from_utf8(files[0]);
            } else if (!files) {
                app->browse_ = Browse::Scan;  // opened by the window (frame()), not from this thread
            }
            return;
        }
        if (files && files[0]) app->offer_disc(path_from_utf8(files[0]), app->dialog_game_);
        else if (!files) app->browse_ = app->dialog_folder_ ? Browse::DiscFolder : Browse::Disc;  // no file dialog here (some Linux desktops)
    }

    // `folder`: a folder, where the kit also takes disc images (whose
    // chooser is a file's, its images first and any file after: Dolphin).
    void choose_disc(std::size_t index, bool folder = false) {
        const Game& g = games_[index];
        dialog_game_ = several() ? static_cast<int>(index) : -1;
        const std::string start_folder = show(g.refused.start(g.kit, g.disc));
        const char* start = start_folder.empty() ? nullptr : start_folder.c_str();
        dialog_start_ = from_utf8(start_folder);
        dialog_folder_ = false;
        const bool images = !g.kit.disc_images.empty();
        if ((g.kit.input == InputKind::Folder && (folder || !images)) || (g.kit.input == InputKind::Either && folder)) {
            dialog_folder_ = true;
            if (own_chooser()) return open_browser(Browse::DiscFolder);
            SDL_ShowOpenFolderDialog(dialog_done, this, window_, start, false);
            return;
        }
        // The chooser's filters: game.txt's extensions (kept for the dialog's life).
        auto extensions = images ? g.kit.disc_images : g.kit.input_extensions;
        std::string label = images || (folder_first(g.kit) && g.kit.extract_disc_images) ? std::string("Disc image") : capitalised(g.kit.input_noun);
        if (!extensions.empty()) {
            for (const auto& inside : g.kit.input_inside) {
                auto ext = show(fs::path(inside).extension());
                if (ext.size() < 2) continue;
                ext.erase(0, 1);
                if (std::ranges::find(extensions, ext) == extensions.end()) extensions.push_back(ext);
            }
            if (images && extensions.size() > g.kit.disc_images.size()) label = "Disc image or boot executable";
        }
        dialog_extensions_ = extensions;
        if (!extensions.empty()) dialog_extensions_.emplace_back("001");  // (a split image's first part: joined)
        if (own_chooser()) return open_browser(Browse::Disc);
        filter_name_ = label + " (" + list_extensions(extensions) + ")";
        filter_name_ = tr(filter_name_);
        filter_any_ = tr("Any file (Dolphin)");
        filter_pattern_.clear();
        for (const std::string& e : extensions) filter_pattern_ += (filter_pattern_.empty() ? "" : ";") + e;
        if (!extensions.empty()) filter_pattern_ += ";001";  // (a split image's first part: joined)
        filters_[0] = {filter_name_.c_str(), filter_pattern_.c_str()};
        // (identify_images: another kind of image, or one with another ending, is named and explained when chosen.)
        filters_[1] = {filter_any_.c_str(), "*"};
        const int count = extensions.empty() ? 0 : images || g.kit.identify_images ? 2 : 1;
        SDL_ShowOpenFileDialog(dialog_done, this, window_, count ? filters_.data() : nullptr, count, start, false);
    }
    // Where the system's chooser never shows: Steam's game mode, and a desktop that had none the last time.
    bool own_chooser() const { return no_dialog_ || game_mode(environment("XDG_CURRENT_DESKTOP"), environment("GAMESCOPE_WAYLAND_DISPLAY")); }
    void open_browser(Browse wanted) {
        const fs::path home = from_utf8(home_folder());
        switch (wanted) {
            case Browse::Nothing: break;
            case Browse::Disc:
            case Browse::DiscFolder: {
                const Kit& kit = games_[static_cast<std::size_t>(std::max(0, dialog_game_.load()))].kit;
                // (Titled as the button that opened it.)
                std::string title = choose_label(kit);
                for (const DiscButton& button : disc_buttons(kit))
                    if (button.folder == (wanted == Browse::DiscFolder)) title = button.label;
                browser_.open(title, dialog_start_, home, dialog_extensions_, wanted == Browse::DiscFolder,
                              [this](const fs::path& path) { offer_disc(path, dialog_game_); });
                break;
            }
            case Browse::Saves:
                browser_.open("Take in saves", documents(), home, {"zip"}, false, [this](const fs::path& path) {
                    const std::lock_guard lock(mutex_);
                    saves_chosen_ = path;
                });
                break;
            case Browse::Files:
                browser_.open("Choose a folder", files_folder(games_.front().kit), home, {}, true, [this](const fs::path& path) {
                    const std::lock_guard lock(mutex_);
                    files_chosen_ = path;
                });
                break;
            case Browse::Scan:
                browser_.open("Scan a folder for discs", dialog_start_, home, {}, true, [this](const fs::path& path) {
                    const std::lock_guard lock(mutex_);
                    scan_chosen_ = path;
                });
                break;
        }
    }
    // How long a build takes: as long as the last one did here, else game.txt's words.
    static std::string time_words(const Game& g) { return g.build_took ? "the last time it took " + duration_text(*g.build_took) + " here" : g.kit.build_time; }
    // "Choose your disc", "Choose your game folder"
    static std::string choose_label(const Kit& kit) { return disc_buttons(kit).front().label; }
    // "Choose another game folder", "Choose your disc image": the first beside the button before it, if there is one.
    void draw_another(std::size_t index, bool beside, bool big = false) {
        for (const DiscButton& button : disc_buttons(games_[index].kit, true)) {
            if (std::exchange(beside, true)) same_line_if_fits(button.label.c_str(), big);
            if (big ? big_button(button.label.c_str()) : ImGui::Button(button.label.c_str())) choose_disc(index, button.folder);
        }
    }
    static const char* thing(const Kit& kit) {
        if (kit.input == InputKind::Either) return kit.extract_disc_images ? "disc image or folder" : "file or folder";
        if (kit.input != InputKind::Folder) return "file";
        return kit.disc_images.empty() ? "folder" : "disc image or folder";
    }

    // Escape, or a controller's B: out of a page. (Not the press that closed an open list or left a text box.)
    bool back_pressed() {
        const bool list = std::exchange(popup_open_, ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup));
        return !list && !ImGui::IsAnyItemActive() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
    }
    void draw_path_box(const Kit& kit);
    void draw_disc_prompt(bool focus = false);
    void draw_update();
    void draw_one(bool focus_primary);
    void draw_list();
    void draw_row(std::size_t index);
    void draw_stop_preparing();
    void draw_steam_button(Game& g);
    void draw_build(const Game& g);
    void draw_failed_log(const Game& g, float height);
    void draw_more();
    void draw_notes();
    void draw_repair();
};

// A build's bar, with Stop: what is compiled stays in the cache, so it goes on from there.
void App::draw_build(const Game& g) {
    const auto [label, fraction] = build_progress(g.kit, build_);
    const float stop_width = ImGui::CalcTextSize("Stopping...").x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x;
    ImGui::ProgressBar(fraction, ImVec2(-stop_width, 0), label.c_str());
    ImGui::SameLine();
    ImGui::BeginDisabled(cancel_);
    if (ImGui::Button(cancel_ ? "Stopping..." : "Stop")) {
        cancel_ = true;
        stop_build_tools();
    }
    ImGui::EndDisabled();
    if (const std::int64_t passed = (awake_ms() - build_started_) / 1000; passed >= 10) quiet("Building for " + duration_text(passed) + " so far.");
    // A laptop's battery may not last a first build (asked every ten seconds).
    static std::uint64_t asked = 0;
    static bool on_battery = false;
    if (const std::uint64_t now = SDL_GetTicks(); !asked || now - asked > 10000) {
        asked = now;
        on_battery = SDL_GetPowerInfo(nullptr, nullptr) == SDL_POWERSTATE_ON_BATTERY;
    }
    if (on_battery) coloured(kWarning, "This computer runs on its battery: building is slower and uses a lot of it. Plug it in if you can.");
}

// The end of the log that says why, to read or select without opening it.
void App::draw_failed_log(const Game& g, float height) {
    if (g.errors.empty()) return;
    note_letters(g.errors);
    g_reading.line(g.errors);
    ImGui::BeginChild("errors", ImVec2(-1, height), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::TextUnformatted(g.errors.c_str());
    ImGui::EndChild();
}

void App::draw_repair() {
    const Kit& kit = games_.front().kit;
    if (kit.repo.empty()) return;
    if (ImGui::Button("Repair this download")) find_other(OtherRelease::Same);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Downloads this version again from GitHub and puts its files in place.");
}

// What a player needs now and then: the window's settings, saves, room on the
// disk, help, another version, and taking the game off the computer.
void App::draw_more() {
    const Kit& first = games_.front().kit;
    const bool idle = !busy_ && building_ < 0 && playing_ < 0 && queue_.empty();
    if (std::exchange(drawn_page_, page_) != page_) ImGui::SetKeyboardFocusHere();
    const bool back = back_pressed();
    if (ImGui::Button("Back") || back) page_ = Page::Main;
    if (!more_notice_.empty()) coloured(more_notice_good_ ? kGood : kWarning, more_notice_);
    draw_files_move();

    ImGui::SeparatorText("This window");
    ImGui::AlignTextToFramePadding();
    const int percent = settings_.text_percent ? settings_.text_percent : system_text_percent();
    ImGui::Text("Text size: %d%%", percent);
    same_line_if_fits("Smaller");
    if (ImGui::Button("Smaller")) change_text_size(-1);
    same_line_if_fits("Larger");
    if (ImGui::Button("Larger")) change_text_size(1);
    if (settings_.text_percent) {
        same_line_if_fits("As the system");
        if (ImGui::Button("As the system")) change_text_size(0);
    }
    // (Each language by its own name: who can't read this window finds theirs.)
    const std::optional<Language> chosen = language_of(settings_.language);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
    const std::string shown_language = chosen ? kLanguages[static_cast<std::size_t>(*chosen)].name : tr("As the system");
    const bool languages = ImGui::BeginCombo((tr("Language") + "###language").c_str(), shown_language.c_str());
    if (!languages) ImGui::read_item(tr("Language"), shown_language);
    if (languages) {
        if (ImGui::Selectable((tr("As the system") + "###system").c_str(), !chosen)) settings_.language.clear(), choose_language(), save_window_settings();
        for (const LanguageName& language : kLanguages)
            if (ImGui::Selectable(language.name, settings_.language == language.code))
                settings_.language = std::string(language.code), choose_language(), save_window_settings();
        ImGui::EndCombo();
    }
    if (ImGui::Checkbox("High contrast", &settings_.high_contrast)) save_window_settings();
#if defined(QILIN_LAUNCHER_SPEECH)
    if (qilin::platform::can_say()) {
        if (bool aloud = settings_.read_aloud; ImGui::Checkbox("Read this window aloud (F2)", &aloud)) read_aloud(aloud);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("The system's voice reads what is new in this window and the button the keyboard or controller is on.");
    }
#endif
    if (!several() && ImGui::Checkbox("Start the game when this opens", &settings_.start_game)) save_window_settings();
    if (!first.repo.empty() && !managed() && ImGui::Checkbox("Look for a newer version when this opens", &settings_.look_for_updates)) {
        settings_.skip_update.clear();
        save_window_settings();
    }

    for (std::size_t i = 0; i < games_.size(); ++i) draw_run_options(games_[i], i);

    ImGui::SeparatorText("Saves and settings");
    ImGui::BeginDisabled(!idle);
    for (std::size_t i = 0; i < games_.size(); ++i) {
        const Kit& kit = games_[i].kit;
        ImGui::PushID(static_cast<int>(i));
        if (several()) ImGui::TextUnformatted(kit.title.c_str());
        if (ImGui::Button("Open the saves folder")) show_file(kit.user);
        draw_saves(games_[i], i);
        ImGui::PopID();
    }

    ImGui::SeparatorText("Room on the disk");
    if (!storage_) {
        if (idle) free_space({}, {});  // (while a build runs: once it is done)
        quiet("Measuring...");
    } else {
        if (storage_->download) wrapped("This download itself: " + show_bytes(storage_->download) + ".");
        if (storage_->builds) {
            std::string built = "The built game, with what it was built from: " + show_bytes(storage_->builds) + ".";
            if (storage_->used_discs) built += " Its unpacked " + first.input_noun + ": " + show_bytes(storage_->used_discs) + ".";
            wrapped(built);
        }
        wrapped("Compiled files kept so that an update builds quickly: " + show_bytes(storage_->cache) + ".");
        if (storage_->cache && ImGui::Button("Remove them")) free_space(clear_cache, "Removed. The next build compiles everything again.");
        if (storage_->unused_discs) {
            wrapped("Unpacked disc images no game here uses any more: " + show_bytes(storage_->unused_discs) + ".");
            if (ImGui::Button("Remove the unused discs")) free_space(remove_unused_discs, "Removed.");
        }
        if (storage_->reports) {
            wrapped("Saved problem reports: " + show_bytes(storage_->reports) + ".");
            if (ImGui::Button("Remove the reports")) free_space(remove_reports, "Removed.");
        }
        if (storage_->update_leftovers) {
            wrapped("Left beside this download by updates that didn't finish: " + show_bytes(storage_->update_leftovers) +
                    ". The version before is in there: it isn't needed once this one starts the game.");
            if (ImGui::Button("Remove what they left"))
                free_space([](const std::vector<Kit>& kits) { return remove_update_leftovers(kits.front()); }, "Removed.");
        }
    }
    draw_files_folder(idle);

    ImGui::SeparatorText("This download");
    if (!managed() && !first.repo.empty()) {
        ImGui::BeginDisabled(update_ == UpdateState::Checking);
        draw_repair();
        same_line_if_fits("Go back to the version before");
        if (ImGui::Button("Go back to the version before")) find_other(OtherRelease::Previous);
        ImGui::EndDisabled();
    }
    if (github_repo(first.repo)) {
        same_line_if_fits("Report a problem");
        if (ImGui::Button("Report a problem")) {
            const std::string page = "https://github.com/" + first.repo + "/issues";
            open_failure_ = SDL_OpenURL(page.c_str()) ? std::string() : "No browser opened. The page is " + page;
        }
    }
    same_line_if_fits("Open its folder");
    if (ImGui::Button("Open its folder")) show_file(first.top);
    for (std::size_t i = 0; i < games_.size(); ++i) {
        if (!games_[i].kit.crash_report) continue;
        ImGui::PushID(static_cast<int>(i));
        if (several()) ImGui::TextUnformatted(games_[i].kit.title.c_str());
        draw_crash_report(games_[i], i);
        ImGui::PopID();
    }
    if (!several() && games_.front().screen != Screen::Starting) {
        if (!confirm_uninstall_) {
            if (ImGui::Button("Remove the game")) confirm_uninstall_ = focus_keep_ = true;
        } else {
            wrapped("Remove the built game, its unpacked disc and its shortcut from this computer? Your saves and settings stay in " + show(first.user) +
                    ". To remove everything, delete that folder and this download's folder too.");
            if (ImGui::Button("Remove it")) {
                confirm_uninstall_ = false;
                page_ = Page::Main;
                remove(0);
            }
            same_line_if_fits("Keep it");
            if (std::exchange(focus_keep_, false)) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button("Keep it")) confirm_uninstall_ = false;
        }
    }
    ImGui::EndDisabled();
    if (update_ == UpdateState::Checking) quiet(update_message_);
    else if (update_ == UpdateState::Failed) coloured(kWarning, update_message_);
}

// The big files on their way to another folder.
void App::draw_files_move() {
    if (!moving_files_) return;
    const std::uint64_t done = files_progress_.done, total = files_progress_.total;
    ImGui::ProgressBar(total ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 0.0f, ImVec2(-1, 0),
                       ("Moving " + show_bytes(done) + " of " + show_bytes(total)).c_str());
    ImGui::BeginDisabled(cancel_);
    if (ImGui::Button(cancel_ ? "Stopping..." : "Stop")) cancel_ = true;
    ImGui::EndDisabled();
}

// Where the big files go, said where a disc is chosen, before gigabytes are written: on the More page
// alone the choice came after the first disc was on C:, or was never found.
void App::draw_files_place() {
    const bool idle = !busy_ && building_ < 0 && playing_ < 0 && queue_.empty();
    ImGui::PushID("files");
    if (moving_files_) {
        draw_files_move();
    } else {
        ImGui::BeginDisabled(!idle);
        draw_files_folder(idle);
        ImGui::EndDisabled();
        // (Moved: the line above names the new folder. Not moved: why.)
        if (files_moved_ && !more_notice_good_ && !more_notice_.empty()) coloured(kWarning, more_notice_);
    }
    ImGui::PopID();
}

// Where the unpacked discs and the compiled files are kept, and another folder for them.
void App::draw_files_folder(bool idle) {
    const Kit& first = games_.front().kit;
    wrapped("Unpacked discs and compiled files are kept in " + show(files_folder(first)) + ".");
    if (ImGui::Button("Keep them in another folder...")) {
        files_to_.reset();
        if (own_chooser()) open_browser(Browse::Files);
        else SDL_ShowOpenFolderDialog(files_folder_chosen, this, window_, nullptr, false);
    }
    if (!first.files.empty()) {
        same_line_if_fits("Back to the usual folder");
        if (ImGui::Button("Back to the usual folder")) files_to_ = fs::path();
    }
    if (idle) {
        const std::lock_guard lock(mutex_);
        if (files_chosen_) files_to_ = std::exchange(files_chosen_, std::nullopt);
    }
    if (!files_to_) return;
    wrapped("Move them to " + show(files_to_->empty() ? first.shared_user() : *files_to_) +
            (storage_ ? " (" + show_bytes(storage_->cache + storage_->unused_discs + storage_->used_discs) + ")" : std::string()) +
            "? Your saves and settings stay in " + show(first.shared_user()) + ".");
    const bool yes = ImGui::Button("Move them");
    same_line_if_fits("Cancel");
    if (ImGui::Button("Cancel")) files_to_.reset();
    else if (yes) move_files(*files_to_);
}

// game.txt's run_options and run_once: the game's own options as switches,
// and the line they make, where any other option can be written too.
void App::draw_run_options(Game& g, std::size_t index) {
    const auto switches = parse_run_options(g.kit.run_options), once = parse_run_options(g.kit.run_once);  // (load_kits has checked both)
    if (!switches || !once || (switches->empty() && once->empty())) return;
    ImGui::SeparatorText(several() ? ("How " + g.kit.title + " starts").c_str() : "How the game starts");
    ImGui::PushID(static_cast<int>(index));
    std::string line = g.options.data();
    for (const auto& group : *switches) {
        for (std::size_t i = 0; i < group.size(); ++i) {
            bool on = has_option(line, group[i].option);
            if (i) same_line_if_fits((group[i].label + "    ").c_str());
            if (!ImGui::Checkbox(group[i].label.c_str(), &on)) continue;
            for (const RunOption& other : group) line = with_option(line, other.option, false);  // (one of them at most)
            line = with_option(line, group[i].option, on);
            show_options(g, line);
            save_options(g, line);
        }
    }
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Its options:");
    // (Below its label where a long word or large text leaves little of the line.)
    if (ImGui::GetItemRectMax().x + ImGui::GetFontSize() * 12 < ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##options", g.options.data(), g.options.size());
    if (!ImGui::IsItemActive()) ImGui::read_item(tr("Its options:"), g.options.data());
    if (ImGui::IsItemDeactivatedAfterEdit()) save_options(g, std::string(trim(g.options.data())));
    if (const auto words = split_command(g.options.data()); !words) coloured(kWarning, "There is " + words.error() + ".");
    ImGui::BeginDisabled(busy_ || g.screen != Screen::Ready);
    for (const auto& group : *once)
        for (const RunOption& option : group)
            if (ImGui::Button(option.label.c_str())) {
                page_ = Page::Main;
                play(index, option.option);
            }
    ImGui::EndDisabled();
    ImGui::PopID();
}

// The saves: a copy of them, and (saves_commands, with the game built, as it
// is what reads them) taken in from a copy, or an older state put back.
void App::draw_saves(Game& g, std::size_t index) {
    const Kit& kit = g.kit;
    const bool built = g.screen == Screen::Ready || g.screen == Screen::GameFailed;
    same_line_if_fits("Back up the saves");
    if (ImGui::Button("Back up the saves")) {
        if (!kit.saves_commands || !built) {
            back_up(kit);
        } else {
            saves_task("Copying the saves...", [kit, into = documents()]() -> std::expected<std::string, std::string> {
                const fs::path to = into.empty() ? fs::path() : saves_copy_path(kit, into, ".zip");
                if (to.empty()) return std::unexpected("The saves couldn't be copied: there is no folder to put them in, or a hundred copies from today.");
                const auto made = run_saves_command(kit, {"--export-saves", show(to)});
                if (!made) return std::unexpected("The saves couldn't be copied: " + made.error() + ".");
                return "Saved " + show(to) + ". Another computer's launcher takes it with \"Take in saves\".";
            });
        }
    }
    if (!kit.saves_commands) return;
    ImGui::BeginDisabled(!built);
    same_line_if_fits("Take in saves...");
    if (ImGui::Button("Take in saves...")) {
        forget_saves();
        saves_game_ = index;
        static const std::array<SDL_DialogFileFilter, 2> filters{{{"Saves (.zip)", "zip"}, {"Any file", "*"}}};
        static std::string folder;  // (kept for the dialog's life)
        folder = show(documents());
        if (own_chooser()) open_browser(Browse::Saves);
        else SDL_ShowOpenFileDialog(saves_file_chosen, this, window_, filters.data(), static_cast<int>(filters.size()), folder.empty() ? nullptr : folder.c_str(), false);
    }
    same_line_if_fits("Go back to older saves...");
    if (ImGui::Button("Go back to older saves...")) {
        forget_saves();
        saves_game_ = index;
        more_notice_ = "Looking for older copies...";
        more_notice_good_ = true;
        run_task([this, kit] {
            const auto said = run_saves_command(kit, {"--list-saves"});
            post([this, said] {
                backups_ = said ? parse_saves_backups(*said) : std::vector<SavesBackup>{};
                more_notice_ = !said             ? "The copies can't be listed: " + said.error() + "."
                               : backups_.empty() ? std::string("There are no older copies yet: the game makes one as it starts, when the saves changed.")
                                                  : std::string();
                more_notice_good_ = said.has_value();
            });
        });
    }
    ImGui::EndDisabled();
    if (!built) quiet("Taking saves in and going back needs the game built.");
    {
        const std::lock_guard lock(mutex_);
        if (saves_chosen_ && saves_game_ == index) saves_from_ = std::exchange(saves_chosen_, std::nullopt);
    }
    if (saves_game_ != index) return;
    // Both write over the saves there: asked first, in so many words.
    if (saves_from_) {
        wrapped("Put the saves in " + show(*saves_from_) + " in place? Yours of the same names are replaced; they are copied first, and \"Go back to older "
                "saves\" has them.");
        const bool yes = ImGui::Button("Put them in place");
        same_line_if_fits("Cancel");
        if (ImGui::Button("Cancel")) {
            saves_from_.reset();
        } else if (yes) {
            saves_task("Putting the saves in place...", [kit, from = *saves_from_]() -> std::expected<std::string, std::string> {
                const auto done = run_saves_command(kit, {"--import-saves", show(from)});
                if (!done) return std::unexpected("The saves weren't changed: " + done.error() + ".");
                return "The saves in " + show(from.filename()) + " are in place.";
            });
        }
    } else if (restore_) {
        wrapped("Go back to the saves of " + restore_->when + "? The ones there now are copied first, so you can come back to them.");
        const bool yes = ImGui::Button("Go back to them");
        same_line_if_fits("Cancel");
        if (ImGui::Button("Cancel")) {
            restore_.reset();
        } else if (yes) {
            saves_task("Putting the saves back...", [kit, wanted = *restore_]() -> std::expected<std::string, std::string> {
                // Its number may be another's by now (a copy made since the list was): found again by its time.
                const auto said = run_saves_command(kit, {"--list-saves"});
                if (!said) return std::unexpected("The saves weren't changed: " + said.error() + ".");
                int number = 0, same = 0;
                for (const SavesBackup& backup : parse_saves_backups(*said)) {
                    if (backup.when != wanted.when) continue;
                    if (!number || backup.number == wanted.number) number = backup.number;
                    ++same;
                }
                if (!number || (same > 1 && number != wanted.number)) return std::unexpected("The saves weren't changed: list the older copies again.");
                const auto done = run_saves_command(kit, {"--restore-saves", std::to_string(number)});
                if (!done) return std::unexpected("The saves weren't changed: " + done.error() + ".");
                return "The saves of " + wanted.when + " are back.";
            });
        }
    } else if (!backups_.empty()) {
        wrapped("The copies the game made as it started, newest first:");
        for (std::size_t i = 0; i < backups_.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (i) same_line_if_fits(backups_[i].when.c_str());
            if (ImGui::Button(backups_[i].when.c_str())) restore_ = backups_[i];
            ImGui::PopID();
        }
    }
}

// What the release's page says is new.
void App::draw_notes() {
    if (std::exchange(drawn_page_, page_) != page_) ImGui::SetKeyboardFocusHere();
    const bool back = back_pressed();
    if (ImGui::Button("Back") || back || !release_) page_ = Page::Main;
    if (!release_) return;
    // Nothing below to go to with the arrows or a controller's D-pad, so they turn the page itself: long notes couldn't be read without a mouse.
    const float line = ImGui::GetTextLineHeightWithSpacing(), page = ImGui::GetWindowHeight() * 0.8f;
    for (const auto& [key, by] : {std::pair<ImGuiKey, float>{ImGuiKey_DownArrow, 3 * line}, {ImGuiKey_UpArrow, -3 * line}, {ImGuiKey_GamepadDpadDown, 3 * line},
                                  {ImGuiKey_GamepadDpadUp, -3 * line}, {ImGuiKey_PageDown, page}, {ImGuiKey_PageUp, -page}, {ImGuiKey_GamepadR1, page},
                                  {ImGuiKey_GamepadL1, -page}, {ImGuiKey_End, 1e6f}, {ImGuiKey_Home, -1e6f}})
        if (ImGui::IsKeyPressed(key)) ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + by, 0.0f, ImGui::GetScrollMaxY()));
    ImGui::SeparatorText(("Version " + to_string(release_->version)).c_str());
    wrapped(release_->notes);
}

// A disc being prepared (hashed, Dolphin fetched, a Wii disc unpacked: minutes) can be stopped.
void App::draw_stop_preparing() {
    if (!preparing_) return;
    if (const auto [label, fraction] = prepare_progress(prepare_); !label.empty())
        ImGui::ProgressBar(fraction ? *fraction : -1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(-1, 0), label.c_str());
    ImGui::BeginDisabled(cancel_);
    if (ImGui::Button(cancel_ ? "Stopping..." : "Stop")) cancel_ = true;
    ImGui::EndDisabled();
}

// SteamOS and its like: into Steam's library, for the game mode, where nothing else can start it.
void App::draw_steam_button([[maybe_unused]] Game& g) {
#if defined(__linux__)
    static const bool offered = steam_adds_games() && !game_mode(environment("XDG_CURRENT_DESKTOP"), environment("GAMESCOPE_WAYLAND_DISPLAY"));
    if (!offered) return;
    same_line_if_fits("Add to Steam");
    if (!ImGui::Button("Add to Steam")) return;
    // Steam reads the menu entry, which is made first: its name, its icon and what it starts.
    auto done = make_desktop_shortcut(g.kit);
    g.shortcut = done.has_value();
    if (done) done = add_to_steam(desktop_shortcut(g.kit));
    g.shortcut_error = done ? std::string() : "It couldn't be added to Steam: " + done.error() + ".";
    if (done) {
        g.notice = "Steam is asked to add it: it is in the library, under Non-Steam, once Steam has opened.";
        g.notice_good = true;
    }
#endif
}

// No file dialog on this desktop: the path, typed or pasted.
void App::draw_path_box(const Kit& kit) {
    ImGui::Spacing();
    wrapped(std::string("This desktop has no file chooser. Type or paste the full path of your ") + kit.input_noun + ":");
    const std::string use = "Use this " + std::string(thing(kit));
    const float button = ImGui::CalcTextSize(use.c_str()).x + ImGui::GetStyle().FramePadding.x * 4;
    const bool beside = button < ImGui::GetContentRegionAvail().x * 0.6f;
    ImGui::SetNextItemWidth(beside ? -button : -1);
    const bool entered = ImGui::InputText("##path", typed_path_, sizeof typed_path_, ImGuiInputTextFlags_EnterReturnsTrue);
    if (!ImGui::IsItemActive()) ImGui::read_item(tr("This desktop has no file chooser. Type or paste the full path of your " + kit.input_noun + ":"), typed_path_);
    if (beside) ImGui::SameLine();
    if ((ImGui::Button(use.c_str()) || entered) && typed_path_[0]) {
        // (Quotes around it, ~/ and a file manager's file:// address are understood.)
        if (const std::string typed = path_from_text(typed_path_, home_folder()); !typed.empty()) offer_disc(from_utf8(typed), dialog_game_);
    }
}

void App::draw_disc_prompt(bool focus) {
    const Kit& kit = games_.front().kit;
    wrapped("This download builds the game from your own " + kit.input_noun + ": " + kit.wanted() + ". " + kit.input_hint);
    draw_place_notes(games_.front().screen == Screen::NeedDisc);
    ImGui::Spacing();
    if (games_.front().lost && big_button("Look again")) offer_disc(*games_.front().lost);
    if (focus) ImGui::SetKeyboardFocusHere();
    const std::vector<DiscButton> buttons = disc_buttons(kit);
    // (First, and with the keyboard's focus: what was missing may have been added.)
    if (const auto again = games_.front().refused.again(games_.front().lost); again) {
        if (big_button("Check again")) offer_disc(*again);
        same_line_if_fits(buttons.front().label.c_str(), true);
    }
    if (big_button(buttons.front().label.c_str())) choose_disc(0, buttons.front().folder);
    const std::string drag = std::string("or drag the ") + thing(kit) + " onto this window.";
    same_line_if_fits(drag.c_str());
    ImGui::AlignTextToFramePadding();
    quiet(drag);
    for (std::size_t i = 1; i < buttons.size(); ++i)
        if (ImGui::Button(buttons[i].label.c_str())) choose_disc(0, buttons[i].folder);
    if (no_dialog_) draw_path_box(kit);
}

void App::draw_update() {
    if (managed()) {
        ImGui::TextColored(g_quiet, "RecompLauncher keeps this game up to date.");
        return;
    }
    ImGui::Separator();
    const bool idle = !busy_;
    const bool building = building_ >= 0;
    // (One found by itself doesn't take the keyboard from Play: Enter would install it.)
    const bool focus_update = idle && std::exchange(drawn_update_, update_) != update_ && !quiet_offer_;
    switch (update_) {
        case UpdateState::Offered: {
            std::string label = "Download and install";
            if (release_ && release_->asset_size > 0) label += " (" + show_bytes(static_cast<std::uintmax_t>(release_->asset_size)) + ")";
            wrapped(update_message_);
            // (Not with builds waiting either: one could run the old program against the new kit.)
            ImGui::BeginDisabled(!idle || building || !queue_.empty());
            if (focus_update) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button(label.c_str())) install();
            same_line_if_fits("Not now");
            if (ImGui::Button("Not now")) {
                // (Not of the version before or this one again: the newer one declined earlier stays declined.)
                const auto here = parse_version(games_.front().kit.version);
                if (settings_.look_for_updates && release_ && (!here || release_->version > *here)) {
                    settings_.skip_update = to_string(release_->version);
                    save_window_settings();
                }
                update_ = UpdateState::Idle;
                update_message_.clear();
            }
            ImGui::EndDisabled();
            if (!broken_ && release_ && !release_->notes.empty()) {
                same_line_if_fits("What's new");
                if (ImGui::Button("What's new")) page_ = Page::Notes;
            }
            return;
        }
        case UpdateState::Installing: {
            const std::uint64_t total = download_.total;
            const std::uint64_t got = download_.received;
            const float stop_width = ImGui::CalcTextSize("Stop").x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x;
            if (download_.unpacking) {
                ImGui::ProgressBar(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(-stop_width, 0), "Unpacking and installing...");
            } else {
                // Its size unknown (GitHub gave none): moving, not stuck at nothing.
                const bool verifying = download_.verifying, waiting = download_.waiting;
                const std::int64_t now = awake_ms(), last = std::exchange(download_drawn_, now);
                if (waiting) download_start_ += now - last;
                std::string text = verifying ? "Verifying download..." : waiting ? "The connection was lost: trying again..." :
                    "Downloading " + show_bytes(got) + (total ? " of " + show_bytes(total) : std::string());
                // At the speed so far, once a few seconds have shown one.
                if (const std::int64_t passed = now - download_start_; !verifying && !waiting && total > got && got && passed > 3000)
                    text += ", " + time_left_text(static_cast<double>(total - got) / static_cast<double>(got) * static_cast<double>(passed) / 1000.0);
                ImGui::ProgressBar(!verifying && total ? static_cast<float>(static_cast<double>(got) / static_cast<double>(total))
                                         : -1.0f * static_cast<float>(ImGui::GetTime()),
                                   ImVec2(-stop_width, 0), text.c_str());
            }
            // Both can be stopped (install_update minds cancel_ until it puts the new version in place): nothing is changed then.
            ImGui::SameLine();
            ImGui::BeginDisabled(cancel_ || download_.committing);
            if (ImGui::Button("Stop")) cancel_ = true;
            ImGui::EndDisabled();
            return;
        }
        default: break;
    }
    ImGui::BeginDisabled(update_ == UpdateState::Checking);
    if (ImGui::Button("Check for updates")) check_updates();
    ImGui::EndDisabled();
    same_line_if_fits("More");
    if (ImGui::Button("More")) open_more();
    // With only a controller there is no window corner to close.
    if (ImGui::GetIO().BackendFlags & ImGuiBackendFlags_HasGamepad) {
        same_line_if_fits("Quit");
        if (ImGui::Button("Quit")) quit_ = true;
    }
    if (!update_message_.empty()) {
        if (update_ == UpdateState::Failed) {
            coloured(kWarning, update_message_);
        } else {
            // Beside the button where it fits, else wrapped below it.
            if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(update_message_.c_str()).x <=
                ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) {
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
            }
            quiet(update_message_);
        }
    }
}

void App::draw() {
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(view->WorkPos);
    ImGui::SetNextWindowSize(view->WorkSize);
    ImGui::Begin("launcher", nullptr,
                 // (With a scrollbar where the text, made larger, doesn't fit.)
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const ImGuiStyle& style = ImGui::GetStyle();
    const Kit* first = games_.empty() ? nullptr : &games_.front().kit;
    ImGui::PushFont(nullptr, style.FontSizeBase * 1.6f);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(first ? first->download_title.c_str() : "QilinRecomp");
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    g_reading.line(first ? first->download_title : std::string("QilinRecomp"));
    if (first && !first->version.empty()) {
        same_line_if_fits(("QilinRecomp " + first->version).c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(g_quiet, "QilinRecomp %s", first->version.c_str());
    }
    ImGui::Separator();
    ImGui::Spacing();
    if (!crash_note_.empty() && page_ == Page::Main) {
        coloured(kWarning, crash_note_);
        ImGui::Spacing();
    }

    if (broken_) {
        coloured(kWarning, broken_text_);
        ImGui::Spacing();
        if (!std::exchange(broken_drawn_, true)) ImGui::SetKeyboardFocusHere();
        if (big_button("Quit")) quit_ = true;
        copy_button("QilinRecomp" + (first ? " " + first->title + " " + first->version : std::string()) + "\n" + broken_text_);
        if (repairable_ && !games_.empty()) {
            if (update_ == UpdateState::Offered || update_ == UpdateState::Installing) {
                draw_update();
            } else {
                same_line_if_fits("Repair this download");
                ImGui::BeginDisabled(busy_ || update_ == UpdateState::Checking);
                draw_repair();
                ImGui::EndDisabled();
                if (!update_message_.empty()) coloured(update_ == UpdateState::Failed ? kWarning : g_quiet, update_message_);
            }
        }
        ImGui::End();
        return;
    }
    if (games_.empty()) {
        ImGui::End();
        return;
    }
#if defined(__APPLE__)
    const Kit& tools_kit = building_ >= 0 ? games_[static_cast<std::size_t>(building_)].kit : games_.front().kit;
    if (apple_tools_.draw(tools_kit)) {
        ImGui::End();
        return;
    }
    if (!several() && games_.front().screen == Screen::Ready && ios_.draw(games_.front().kit, games_.front().disc.value_or(fs::path()))) {
        ImGui::End();
        return;
    }
    if (several() && ios_game_ >= 0) {
        const Game& game = games_[static_cast<std::size_t>(ios_game_)];
        if (ios_.draw(game.kit, game.disc.value_or(fs::path()))) {
            ImGui::End();
            return;
        }
    }
#endif

    if (browser_.is_open()) {
        browser_.draw();
        drawn_page_ = Page::Main;  // (the page under it takes the keyboard again)
        ImGui::End();
        return;
    }

    if (page_ != Page::Main) {
        if (page_ == Page::More) draw_more();
        else draw_notes();
        if (!open_failure_.empty()) coloured(kWarning, open_failure_);
        ImGui::End();
        return;
    }
    drawn_page_ = Page::Main;

    if (several()) {
        draw_list();
    } else {
        // The window stays open as its contents change, so give the new screen
        // a primary action even when no mouse has been used.
        Game& g = games_.front();
        const bool focus_primary = !busy_ && std::exchange(g.drawn, g.screen) != g.screen;
        if (auto_start_at_) {
            const std::uint64_t now = SDL_GetTicks();
            wrapped("The game starts in " + std::to_string(auto_start_at_ > now ? (auto_start_at_ - now) / 1000 + 1 : 0) +
                    " seconds. Press any key or button to stay here.");
        }
        if (disc_waits_ && g.screen == Screen::Building)
            coloured(kGood, "The " + g.kit.input_noun + " you chose is checked once the build finishes or is stopped.");
        // "Can't open it" belongs to the screen whose button failed: it stayed under every later
        // screen, a finished build's too, until another button was clicked.
        if (focus_primary) open_failure_.clear();
        draw_one(focus_primary);
        draw_stop_preparing();
        if (!g.kit.texture_packs.empty() && g.screen != Screen::Starting) draw_texture_packs(g.kit);
        if (!g.kit.content_check.empty() && g.screen == Screen::Ready) draw_content();
    }

    if (const Kit& owner = games_.front().kit; !owner.companion.empty() && has_companion(owner)) {
        ImGui::BeginDisabled(update_ == UpdateState::Installing);
        if (ImGui::Button(owner.companion_label.c_str())) {
            const auto opened = open_companion(owner);
            open_failure_ = opened ? std::string() : "Can't open it: " + opened.error() + ".";
        }
        ImGui::EndDisabled();
    }
    if (!open_failure_.empty()) coloured(kWarning, open_failure_);

    // The update line at the bottom.
    const float bottom = ImGui::GetWindowHeight() - style.WindowPadding.y - std::max(update_height_, ImGui::GetFrameHeightWithSpacing());
    if (ImGui::GetCursorPosY() < bottom) ImGui::SetCursorPosY(bottom);
    const float update_top = ImGui::GetCursorPosY();
    draw_update();
    // (As tall as it was: with its message in several lines, large text or a long language it was half below the window.)
    update_height_ = ImGui::GetCursorPosY() - update_top;
    ImGui::End();
}

// A download of one game: its screens.
void App::draw_one(bool focus_primary) {
    const ImGuiStyle& style = ImGui::GetStyle();
    Game& g = games_.front();
    const Kit& kit = g.kit;
    if (!g.disc_warning.empty() && g.screen != Screen::Starting) coloured(kWarning, g.disc_warning);
    switch (g.screen) {
        case Screen::Starting: {
            // (Gigabytes at each start where the drive doesn't say which files changed: some network drives.)
            const std::uint64_t all = reading_.total, read = std::min<std::uint64_t>(reading_.done, all);
            if (read > 0) ImGui::ProgressBar(static_cast<float>(static_cast<double>(read) / static_cast<double>(all)), ImVec2(-1, 0),
                                             ("Checking " + kit.the_input() + ": " + show_bytes(read) + " of " + show_bytes(all)).c_str());
            else wrapped("Checking the download and your " + kit.input_noun + "...");
            break;
        }
        case Screen::NeedDisc:
            if (!g.notice.empty()) {
                coloured(g.notice_good ? kGood : kWarning, g.notice);
                ImGui::Spacing();
            }
            ImGui::BeginDisabled(busy_);
            draw_disc_prompt(focus_primary);
            ImGui::EndDisabled();
            ImGui::Spacing();
            if (!preparing_) draw_files_place();  // (outside: a move has its Stop)
            break;
        case Screen::Waiting: wrapped("Waiting to build the game..."); break;
        case Screen::Building: {
            if (!g.notice.empty()) wrapped(g.notice);
            ImGui::Spacing();
            wrapped("Building the game from your " + kit.input_noun + ". This happens once (and after an update): " + time_words(g) + ".");
            ImGui::Spacing();
            draw_build(g);
            ImGui::Spacing();
            quiet("Your game files never leave this computer. You can close this window: the build goes on from there the next time.");
            break;
        }
        case Screen::BuildFailed:
            coloured(g.paused ? g_quiet : kWarning, g.failure);
            if (!g.notice.empty() && !g.notice_good) coloured(kWarning, g.notice);  // a disc dropped here and refused
            draw_failed_log(g, ImGui::GetTextLineHeightWithSpacing() * 5);
            ImGui::Spacing();
            ImGui::BeginDisabled(busy_);
            if (focus_primary) ImGui::SetKeyboardFocusHere();
            if (g.disc) {
                if (big_button(g.paused ? "Continue" : "Try again")) request_build(0, true);
                same_line_if_fits("Show build.log", true);
            }
            if (big_button("Show build.log")) show_file(kit.build_log());
            if (!g.paused) {
                // (What the troubleshooting page says to try next: only a game that had run offered it.)
                if (g.disc) {
                    same_line_if_fits("Build again from scratch");
                    if (ImGui::Button("Build again from scratch")) request_build(0, false);
                }
                copy_button(g);
                draw_crash_report(g, 0);
            }
            // A failed rebuild (after an update, the disk full) leaves the last game in place
            // (build_game swaps only on success): it can still be played, from the disc it was
            // built from. (Offered after any failed build before, and a build of one region's
            // disc was started with another one chosen since, or another revision's.)
            if (g.disc && g.previous_playable) {
                same_line_if_fits("Play the previous build", true);
                if (big_button("Play the previous build")) play(0);
            }
            ImGui::Spacing();
            draw_disc_prompt();
            ImGui::EndDisabled();
            break;
        case Screen::Ready: {
            // (A disc dropped here and refused is a warning; the game stays ready.)
            if (!g.notice.empty()) coloured(g.notice_good ? kGood : kWarning, g.notice);
            if (const ShaderPreparation shaders = build_.shaders; kit.prepare_shaders && shaders != ShaderPreparation::NotRequested) {
                ImGui::TextColored(g_quiet, "%s", shaders == ShaderPreparation::Ready ? "Shader preparation finished." : "Shader preparation was skipped.");
                same_line_if_fits("Show build.log");
                if (ImGui::SmallButton("Show build.log")) show_file(kit.build_log());
            }
            if (g.disc) quiet(capitalised(kit.input_noun) + ": " + show(*g.disc));
            ImGui::Spacing();
            ImGui::BeginDisabled(busy_);
            ImGui::PushFont(nullptr, style.FontSizeBase * 1.4f);
            if (focus_primary) ImGui::SetKeyboardFocusHere();
            if (big_button("  Play  ")) play(0);
            ImGui::PopFont();
            ImGui::Spacing();
            draw_another(0, false);
            same_line_if_fits("Build again from scratch");
            if (ImGui::Button("Build again from scratch")) {
                g.notice.clear();
                request_build(0, false);
            }
            if (!g.shortcut && shortcut_label()) {
                same_line_if_fits(shortcut_label());
                if (ImGui::Button(shortcut_label())) {
                    const auto made = make_desktop_shortcut(kit);
                    g.shortcut = made.has_value();
                    g.shortcut_error = made ? std::string() : "The shortcut couldn't be made: " + made.error() + ".";
                }
            }
            draw_steam_button(g);
#if defined(__APPLE__)
            if (g.disc && kit.ios && IosInstall::available(kit)) {
                same_line_if_fits("Play on iPad");
                if (ImGui::Button("Play on iPad")) ios_.open(kit, *g.disc);
            }
#endif
            ImGui::EndDisabled();
            if (!g.shortcut_error.empty()) coloured(kWarning, g.shortcut_error);
            ImGui::TextColored(g_quiet, "Or drag another %s onto this window.", thing(kit));
            break;
        }
        case Screen::Playing: break;
        case Screen::GameFailed:
            coloured(kWarning, g.failure);
            if (!g.notice.empty() && !g.notice_good) coloured(kWarning, g.notice);  // a disc dropped here and refused
            if (!g.errors.empty()) {
                quiet(kit.crash_report ? "The end of run-errors.log (the report holds it, with the other logs):"
                                       : "The end of run-errors.log (send it with run.log when reporting a problem):");
                const float room = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 5;
                draw_failed_log(g, room > 80 ? room : 80);
            }
            ImGui::Spacing();
            ImGui::BeginDisabled(busy_);
            if (focus_primary) ImGui::SetKeyboardFocusHere();
            if (big_button("Play again")) play(0);
            same_line_if_fits("Build again from scratch", true);
            if (big_button("Build again from scratch")) {
                g.notice.clear();
                request_build(0, false);
            }
            draw_another(0, true, true);
            same_line_if_fits("Quit", true);
            if (big_button("Quit")) quit_ = true;
            copy_button(g);
            // The log the message asks for (work/ is hidden on macOS, in Application Support).
            if (ImGui::Button("Show run.log")) show_file(kit.run_log());
            draw_crash_report(g, 0);
            ImGui::EndDisabled();
            break;
    }
}

// A download of several games: every game, its state and its buttons.
void App::draw_list() {
    const ImGuiStyle& style = ImGui::GetStyle();
    const Kit& first = games_.front().kit;
    if (disc_waits_ && building_ >= 0) coloured(kGood, "The " + first.input_noun + " you chose is checked once the current build finishes.");
    else if (!list_notice_.empty()) coloured(list_notice_good_ ? kGood : kWarning, list_notice_);
    else quiet("Choose each game's " + first.input_noun + ", or drag one onto this window: the game it is gets set up.");
    if (std::ranges::any_of(games_, [](const Game& g) { return g.screen == Screen::NeedDisc; })) {
        draw_place_notes(true);
        if (!preparing_) draw_files_place();
    }
    draw_stop_preparing();
    if (no_dialog_) draw_path_box(first);
    if (first.library_scan) {
        ImGui::BeginDisabled(busy_ || building_ >= 0 || playing_ >= 0);
        if (ImGui::Button("Scan a folder for discs")) choose_scan_folder();
        ImGui::EndDisabled();
        if (!scan_notice_.empty()) coloured(scan_notice_good_ ? g_quiet : kWarning, scan_notice_);  // a path: wrapped below
    }
    ImGui::Spacing();
    const float room = ImGui::GetContentRegionAvail().y - style.WindowPadding.y - std::max(update_height_, ImGui::GetFrameHeightWithSpacing());
    ImGui::BeginChild("games", ImVec2(-1, room > 120 ? room : 120), ImGuiChildFlags_None);
    for (std::size_t i = 0; i < games_.size(); ++i) {
        if (i) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
        }
        draw_row(i);
    }
    // At the default size a list of games could end below the window (Toy Racer's "Choose your
    // disc" half hidden): once every game is checked, the window grows to show the whole list,
    // within the screen's room, one time only (a size the player chooses after that is kept).
    const float overflow = ImGui::GetCursorPosY() - ImGui::GetWindowHeight();
    ImGui::EndChild();
    const bool checked = std::none_of(games_.begin(), games_.end(), [](const Game& g) { return g.screen == Screen::Starting; });
    if (checked && !fitted_list_) {
        fitted_list_ = true;
        int w = 0, h = 0;
        SDL_Rect usable{};
        if (overflow > 0 && SDL_GetWindowSize(window_, &w, &h) && SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window_), &usable)) {
            const int wanted = h + static_cast<int>(overflow + style.ItemSpacing.y * 2 + 0.5f);
            const int most = usable.h - usable.h / 10;  // the title bar and some margin
            if (std::min(wanted, most) > h) SDL_SetWindowSize(window_, w, std::min(wanted, most));
        }
    }
}

void App::draw_row(std::size_t index) {
    const ImGuiStyle& style = ImGui::GetStyle();
    Game& g = games_[index];
    const Kit& kit = g.kit;
    ImGui::PushID(static_cast<int>(index));
    const bool focus = !busy_ && focus_game_ == static_cast<int>(index) && g.screen != Screen::Starting;
    if (focus) focus_game_ = -1;
    const bool queued = std::any_of(queue_.begin(), queue_.end(), [&](const auto& waiting) { return waiting.first == index; });
    const bool this_building = building_ == static_cast<int>(index);
    // Starting a task (a check, a removal): only when nothing runs.
    const bool idle = !busy_ && building_ < 0 && playing_ < 0;

    const char* state = "";
    switch (g.screen) {
        case Screen::Starting: state = "Checking..."; break;
        case Screen::NeedDisc: state = "Not set up"; break;
        case Screen::Waiting: state = "Waiting to build"; break;
        case Screen::Building: state = "Building"; break;
        case Screen::BuildFailed: state = "The build failed"; break;
        case Screen::Ready: state = "Ready"; break;
        case Screen::Playing: state = "Playing"; break;
        case Screen::GameFailed: state = "The game stopped"; break;
    }
    ImGui::PushFont(nullptr, style.FontSizeBase * 1.25f);
    ImGui::TextUnformatted(kit.title.c_str());
    ImGui::PopFont();
    g_reading.line(kit.title + ": " + tr(state));
    same_line_if_fits(state);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(g.screen == Screen::Ready ? kGood : g.screen == Screen::BuildFailed || g.screen == Screen::GameFailed ? kWarning : g_quiet,
                       "%s", state);
    if (!g.notice.empty() && g.screen != Screen::Building) coloured(g.notice_good ? kGood : kWarning, g.notice);

    if (!g.disc_warning.empty() && g.screen != Screen::Starting) coloured(kWarning, g.disc_warning);

    // Remove, made sure of first.
    const auto remove_button = [&] {
        same_line_if_fits("Remove");
        ImGui::BeginDisabled(!idle || this_building);
        if (ImGui::Button("Remove")) confirm_remove_ = static_cast<int>(index), focus_keep_ = true;
        ImGui::EndDisabled();
    };
    switch (g.screen) {
        case Screen::Starting: break;
        case Screen::NeedDisc:
            quiet("Built from your own " + kit.input_noun + ": " + kit.wanted() + ".");
            if (g.lost) {
                ImGui::BeginDisabled(!idle);
                if (ImGui::Button("Look again")) offer_disc(*g.lost, static_cast<int>(index));
                ImGui::EndDisabled();
                same_line_if_fits(choose_label(kit).c_str());
            }
            if (focus) ImGui::SetKeyboardFocusHere();
            if (const auto again = g.refused.again(g.lost); again) {
                ImGui::BeginDisabled(!idle);
                if (ImGui::Button("Check again")) offer_disc(*again, static_cast<int>(index));
                ImGui::EndDisabled();
                same_line_if_fits(choose_label(kit).c_str());
            }
            for (bool beside = false; const DiscButton& button : disc_buttons(kit)) {
                if (std::exchange(beside, true)) same_line_if_fits(button.label.c_str());
                if (ImGui::Button(button.label.c_str())) choose_disc(index, button.folder);
            }
            // library_scan: what the scan found for it.
            if (!g.found.empty()) {
                quiet("Found: " + show(g.found.front()));
                ImGui::BeginDisabled(!idle);
                if (ImGui::Button("Use the disc found")) offer_disc(g.found.front(), static_cast<int>(index));
                ImGui::EndDisabled();
                for (std::size_t other = 1; other < g.found.size(); ++other) {
                    ImGui::PushID(static_cast<int>(other));
                    ImGui::BeginDisabled(!idle);
                    if (ImGui::NameButton(tr("Use " + show(g.found[other].filename())), true)) offer_disc(g.found[other], static_cast<int>(index));
                    ImGui::EndDisabled();
                    ImGui::PopID();
                }
            }
            break;
        case Screen::Waiting:
            ImGui::TextColored(g_quiet, "Its build starts when the one running is done.");
            break;
        case Screen::Building: {
            if (!g.notice.empty()) wrapped(g.notice);
            draw_build(g);
            quiet(capitalised(time_words(g)) + ". Your game files never leave this computer. You can close this window: the build goes on from there "
                                                "the next time.");
            break;
        }
        case Screen::BuildFailed:
            coloured(g.paused ? g_quiet : kWarning, g.failure);
            draw_failed_log(g, ImGui::GetTextLineHeightWithSpacing() * 5);
            if (focus) ImGui::SetKeyboardFocusHere();
            ImGui::BeginDisabled(!g.disc || queued);
            if (ImGui::Button(g.paused ? "Continue" : "Try again")) request_build(index, true);
            ImGui::EndDisabled();
            same_line_if_fits("Show build.log");
            if (ImGui::Button("Show build.log")) show_file(kit.build_log());
            if (!g.paused) {
                same_line_if_fits("Build again from scratch");
                ImGui::BeginDisabled(!g.disc || queued);
                if (ImGui::Button("Build again from scratch")) request_build(index, false);
                ImGui::EndDisabled();
                ImGui::BeginDisabled(!idle);
                draw_crash_report(g, index);
                ImGui::EndDisabled();
            }
            draw_another(index, true);
            remove_button();
            break;
        case Screen::Ready: {
            if (g.disc) quiet(capitalised(kit.input_noun) + ": " + show(*g.disc));
            ImGui::BeginDisabled(!idle);
            if (focus) ImGui::SetKeyboardFocusHere();
            if (big_button("  Play  ")) play(index);
            ImGui::EndDisabled();
            draw_another(index, true);
            same_line_if_fits("Build again from scratch");
            if (ImGui::Button("Build again from scratch")) {
                g.notice.clear();
                request_build(index, false);
            }
            if (!g.shortcut && shortcut_label()) {
                same_line_if_fits(shortcut_label());
                if (ImGui::Button(shortcut_label())) {
                    const auto made = make_desktop_shortcut(kit);
                    g.shortcut = made.has_value();
                    g.shortcut_error = made ? std::string() : "The shortcut couldn't be made: " + made.error() + ".";
                }
            }
            draw_steam_button(g);
#if defined(__APPLE__)
            if (g.disc && kit.ios && IosInstall::available(kit)) {
                same_line_if_fits("Play on iPad");
                ImGui::BeginDisabled(!idle);
                if (ImGui::Button("Play on iPad")) {
                    ios_game_ = static_cast<int>(index);
                    ios_.open(kit, *g.disc);
                }
                ImGui::EndDisabled();
            }
#endif
            remove_button();
            if (!g.shortcut_error.empty()) coloured(kWarning, g.shortcut_error);
            break;
        }
        case Screen::Playing: break;
        case Screen::GameFailed:
            coloured(kWarning, g.failure);
            if (!g.errors.empty()) {
                quiet(kit.crash_report ? "The end of run-errors.log (the report holds it, with the other logs):"
                                       : "The end of run-errors.log (send it with run.log when reporting a problem):");
                draw_failed_log(g, ImGui::GetTextLineHeightWithSpacing() * 6);
            }
            ImGui::BeginDisabled(!idle);
            if (focus) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button("Play again")) play(index);
            ImGui::EndDisabled();
            same_line_if_fits("Build again from scratch");
            if (ImGui::Button("Build again from scratch")) {
                g.notice.clear();
                request_build(index, false);
            }
            copy_button(g);
            draw_another(index, true);
            remove_button();
            ImGui::BeginDisabled(!idle);
            draw_crash_report(g, index);
            ImGui::EndDisabled();
            break;
    }
    if (confirm_remove_ == static_cast<int>(index)) {
        wrapped("Remove " + kit.title + "'s build from this computer? Its saves and settings stay, and choosing its " + kit.input_noun +
                " again builds it again.");
        ImGui::BeginDisabled(!idle);
        if (ImGui::Button("Remove it")) remove(index);
        ImGui::EndDisabled();
        same_line_if_fits("Keep it");
        if (std::exchange(focus_keep_, false)) ImGui::SetKeyboardFocusHere();
        if (ImGui::Button("Keep it")) confirm_remove_ = -1;
    }
    ImGui::PopID();
}

// What a display has for windows (without the taskbar or the panels), in the window's own units; 0 where it isn't said.
WindowSize room_on(SDL_DisplayID display) {
    SDL_Rect usable{};
    return SDL_GetDisplayUsableBounds(display, &usable) ? WindowSize{usable.w, usable.h} : WindowSize{};
}

}  // namespace

int main(int argc, char** argv) {
    namespace ImGui = ::ImGui;  // (not the one above, with the words)
    leave_appimage(argv);
    if (argc > 1) {
        const std::string_view mode = argv[1];
        if (mode == "--recomplauncher-prepare" || mode == "--recomplauncher-play")
            return recomplauncher_main(mode == "--recomplauncher-prepare", argc, argv);
    }

    // `--game <name>`: a game's own shortcut, in a download of several.
    // `--play`: straight into the game when it is ready (Steam, a frontend).
    // After `--`: options for the game, given with those of the More page.
    std::string wanted_game, setup;
    std::optional<std::string> files;
    std::vector<std::string> extra;
    bool play_now = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--game" && i + 1 < argc) wanted_game = argv[++i];
        else if (arg == "--setup" && i + 1 < argc) setup = argv[++i];
        else if (arg == "--files-folder" && i + 1 < argc) files = argv[++i];
        else if (arg == "--play") play_now = true;
        else if (arg == "--") {
            extra.assign(argv + i + 1, argv + argc);
            break;
        }
        else if (arg == "--help" || arg == "-h") {
            std::puts("Without options: the launcher's window.\n"
                      "  --setup <disc image or folder>  build the game from it in the terminal, without a window\n"
                      "  --files-folder <folder>         keep the unpacked disc and the compiled files there, not in the data folder\n"
                      "                                  (\"\": in the data folder again); saves and settings stay where they are\n"
                      "  --play                          start the game straight away if it is built\n"
                      "  --game <name>                   the game meant, in a download of several\n"
                      "  -- <options>                    options for the game, each time it is started from this window");
            return 0;
        }
    }
    if (!setup.empty() || files) return setup_main(setup, wanted_game, files);
    // Before there is a window: started a second time, it brings the first one's forward, and none of its own flashes up.
    auto loaded = load_kits(own_path());
    if (!loaded && restore_cut_off_update(own_path())) loaded = load_kits(own_path());
    bool brought = false;
    const bool claimed = !loaded || claim_or_bring_forward(*loaded, brought);
    if (!claimed && brought) return 0;
#if defined(__linux__)
    // The menu entry's name (shortcut.hpp): the window gets its icon and groups with it.
    if (loaded) {
        const auto game = std::ranges::find(*loaded, wanted_game, &Kit::game);
        SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_IDENTIFIER_STRING, window_name(game == loaded->end() ? loaded->front() : *game).c_str());
    }
#endif
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "vulkan,software");  // Vulkan only for graphics; software where there's none
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        // (No screen: the message box can't show either.)
        std::fprintf(stderr, "No window can be opened: %s\nTo build the game without one: --setup <disc image or folder>\n", SDL_GetError());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "QilinRecomp", SDL_GetError(), nullptr);
        return 1;
    }
#if !defined(_WIN32)
    qilin::close_with_the_terminal();
#endif
    const bool gamepad_enabled = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (!(scale > 0.5f)) scale = 1.0f;
    int width = static_cast<int>(780 * scale), height = static_cast<int>(500 * scale);
    // Large text (the player's or the system's) in a window of the usual size showed a few words and a scrollbar: larger with it, as the screen has room.
    {
        const int chosen = loaded ? load_settings(loaded->front()).text_percent : 0;
        const int percent = std::max(100, chosen ? chosen : system_text_percent());
        const WindowSize usable = room_on(SDL_GetPrimaryDisplay());
        if (percent > 100 && usable.width > 0) {
            width = std::max(width, std::min(width * percent / 100, usable.width * 9 / 10));
            height = std::max(height, std::min(height * percent / 100, usable.height * 85 / 100));
        }
        const WindowSize fits = fit_window({width, height}, usable);
        width = fits.width, height = fits.height;
    }
#if !defined(_WIN32)
    // Retina, and Wayland's scales: the window's size in points, drawn at its
    // pixels (Dear ImGui takes the framebuffer's scale from SDL and renders
    // its fonts at it). Without it Wayland enlarged the picture, blurred.
    const SDL_WindowFlags density = SDL_WINDOW_HIGH_PIXEL_DENSITY;
#else
    const SDL_WindowFlags density = 0;
#endif
    // The Vulkan renderer needs a Vulkan window; without a Vulkan loader the
    // window can't be one, and the software renderer draws instead.
    SDL_Window* window = SDL_CreateWindow("QilinRecomp", width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | density);
    if (!window) {
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
        window = SDL_CreateWindow("QilinRecomp", width, height, SDL_WINDOW_RESIZABLE | density);
    }
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (window && !renderer) {
        // A Vulkan window can be made where its renderer can't (a broken driver, or an SDL_RENDER_DRIVER
        // this computer doesn't have): a plain window drawn by the processor still says what is wrong.
        SDL_DestroyWindow(window);
        window = SDL_CreateWindow("QilinRecomp", width, height, SDL_WINDOW_RESIZABLE | density);
        renderer = window ? SDL_CreateRenderer(window, "software") : nullptr;
    }
    if (!renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "QilinRecomp", SDL_GetError(), window);
        SDL_Quit();
        return 1;
    }
#if defined(__linux__) && SDL_VERSION_ATLEAST(3, 4, 0)
    // For a desktop without the menu entry (Wayland: where it takes a window's own icon).
    if (loaded) {
        if (SDL_Surface* icon = SDL_LoadPNG(show(loaded->front().kit / "icon.png").c_str())) {
            SDL_SetWindowIcon(window, icon);
            SDL_DestroySurface(icon);
        }
    }
#endif
    SDL_SetRenderVSync(renderer, 1);
    const auto hold_smallest = [&] {
        const WindowSize least = fit_window({static_cast<int>(560 * scale), static_cast<int>(400 * scale)}, room_on(SDL_GetDisplayForWindow(window)));
        SDL_SetWindowMinimumSize(window, least.width, least.height);
    };
    hold_smallest();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // The system's own interface font reads better than the built-in pixel
    // font: Segoe UI (Windows), the system font (macOS), DejaVu or Noto Sans
    // (Linux, where most desktops have one of them).
    std::vector<std::string> fonts;
#if defined(_WIN32)
    // The Windows folder as Windows itself says it: SDL_getenv minds the case, and a launcher started
    // from Git Bash or MSYS has SYSTEMROOT and WINDIR only, so Segoe UI went unfound and the pixel font
    // (larger, clipped) was used. The environment (looked up without case) and C:/Windows after it.
    if (const fs::path folder = system_fonts_folder(); !folder.empty()) fonts.push_back(show(folder / "segoeui.ttf"));
    for (const char* name : {"SystemRoot", "windir"})
        if (const std::string windows = environment(name); !windows.empty()) fonts.push_back(windows + "\\Fonts\\segoeui.ttf");
    fonts.emplace_back("C:\\Windows\\Fonts\\segoeui.ttf");
#elif defined(__APPLE__)
    fonts = {"/System/Library/Fonts/SFNS.ttf", "/System/Library/Fonts/Helvetica.ttc", "/Library/Fonts/Arial Unicode.ttf"};
#else
    fonts = {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
             "/usr/share/fonts/google-noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
             "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
             "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf", "/usr/share/fonts/truetype/NotoSans-Regular.ttf"};
    // Kept elsewhere (NixOS, another distribution's names): fontconfig knows.
    if (std::error_code ec; std::ranges::none_of(fonts, [&](const std::string& f) { return fs::is_regular_file(f, ec); }))
        fonts.push_back(show(system_interface_font()));
#endif
    bool font = false;
    for (const std::string& f : fonts) {
        std::error_code ec;
        if (!font && fs::is_regular_file(path_from_utf8(f.c_str()), ec)) font = io.Fonts->AddFontFromFileTTF(f.c_str(), 19.0f) != nullptr;
    }
    if (!font) {
        io.Fonts->AddFontDefault();
    }
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    // Steam Input can supply a virtual controller alongside a physical one.
    if (gamepad_enabled) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    ImGui_ImplSDLRenderer3_Init(renderer);

    App app(window, wanted_game, play_now, std::move(extra));
    if (loaded && claimed) {
        const Kit& kit = loaded->front();
        const fs::path folder = kit.shared_user();
        if (take_own_crash(folder)) app.crashed_before(folder / kOwnCrashReport);
        keep_own_crashes(folder, CrashesKept::crash_about(kit));
    }
    app.start(std::move(loaded), claimed);
#if defined(__linux__)
    qilin::raise_when_asked([window] {
        SDL_RunOnMainThread([](void* w) {
            auto* mine = static_cast<SDL_Window*>(w);
            const SDL_WindowFlags flags = SDL_GetWindowFlags(mine);
            if (flags & SDL_WINDOW_HIDDEN) return;  // (the game is running)
            if (flags & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(mine);
            SDL_RaiseWindow(mine);
        }, window, false);
    });
#endif
    // The look follows the display the window is on, the system's settings and the player's own.
    Look shown;
    shown.scale = 0;
    int system_text = system_text_percent();
    bool system_contrast = system_high_contrast();
    const auto look_now = [&] {
        Look look;
        look.scale = scale;
        look.text_percent = app.settings().text_percent ? app.settings().text_percent : system_text;
        look.contrast = app.settings().high_contrast || system_contrast;
        look.font_scale = font ? 1.0f : 1.4f;
        return look;
    };
    bool letters_loaded = false;
    FirstPress first_press;
    first_press.came(SDL_GetTicks());
    bool running = true;
    while (running) {
        SDL_Event event;
        // ImGui polls controller state, so sample short taps and held directions
        // at display speed while the launcher is visible.
        // (Only while it has the keyboard: a controller left plugged in kept a
        // window in the background drawing sixty times a second.)
        const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        const bool poll_gamepad = focused && !app.playing() && gamepad_enabled && SDL_HasGamepad();
        const int most_ms = poll_gamepad ? 16 : (app.busy() || app.counting_down() || g_reading.on() ? 100 : 500);
        const int wait_ms = app.playing() ? most_ms : first_press.wait(most_ms);
        if (SDL_WaitEventTimeout(&event, wait_ms)) {
            do {
                if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) first_press.came(SDL_GetTicks());
                if (event.type == SDL_EVENT_GAMEPAD_ADDED) first_press.controller_came(SDL_GetTicks());
                if (first_press.passes(event)) ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT ||
                    (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)))
                    running = false;
                if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) app.offer_disc(path_from_utf8(event.drop.data));
                if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                    app.keep_open();
                if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F2 && !event.key.repeat) app.read_aloud(!app.settings().read_aloud);
                if (event.type == SDL_EVENT_KEY_DOWN && (event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) && !(event.key.mod & SDL_KMOD_ALT)) {
                    const SDL_Keycode key = event.key.key;
                    if (key == SDLK_PLUS || key == SDLK_EQUALS || key == SDLK_KP_PLUS) app.change_text_size(1);
                    else if (key == SDLK_MINUS || key == SDLK_KP_MINUS) app.change_text_size(-1);
                    else if (key == SDLK_0 || key == SDLK_KP_0) app.change_text_size(0);
                    else if (key == SDLK_V && !event.key.repeat && !io.WantTextInput) app.paste();
                }
                // Moved to a display with another scale, or its scale changed.
                if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    if (const float now = SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(window)); now > 0.5f && now != scale) {
                        scale = now;
                        hold_smallest();
                    }
                }
                if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {  // (back from the system's settings, perhaps)
                    system_text = system_text_percent();
                    system_contrast = system_high_contrast();
                    app.look_again();
                }
            } while (SDL_PollEvent(&event));
        }
        const bool was_playing = app.playing();
        app.frame();
        if (app.want_quit()) running = false;
        if (was_playing || app.playing()) first_press.came(SDL_GetTicks());
        if (!running || app.playing()) continue;
        if (const Look look = look_now(); look.scale != shown.scale || look.text_percent != shown.text_percent || look.contrast != shown.contrast) {
            apply_look(look);
            shown = look;
        }
        if (g_east_asian && font && !std::exchange(letters_loaded, true)) {
            ImFontConfig more;
            more.MergeMode = true;
            for (const std::string& f : east_asian_fonts()) {
                std::error_code ec;
                if (fs::is_regular_file(path_from_utf8(f.c_str()), ec)) io.Fonts->AddFontFromFileTTF(f.c_str(), 19.0f, &more);
            }
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        first_press.frame(SDL_GetTicks(), gamepad_enabled);
        ImGui::NewFrame();
        g_reading.begin();
        app.draw();
        app.read_frame();
        ImGui::Render();
        if (shown.contrast) SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        else SDL_SetRenderDrawColor(renderer, 24, 26, 30, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }
    app.stop();
    own_crashes_over();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
