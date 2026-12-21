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
// the game stops with an error); ios = 0 (no "Play on iPad" for a game).
//
// Drawn with Dear ImGui over SDL_Renderer, on Vulkan or in software (the
// project's graphics are Vulkan only).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "build.hpp"
#include "crash_report.hpp"
#include "disc_image.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "input.hpp"
#include "kit.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "shortcut.hpp"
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
const ImVec4 kQuiet(0.7f, 0.7f, 0.7f, 1.0f);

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

// Text that wraps at the window's edge, between words only. ImGui's own wrap also
// breaks after '.', ',' and ';', which split ".wbfs" into "(." and "wbfs"; so the
// lines are broken here, at spaces, and ImGui only splits a word wider than the
// window (a long path) further.
void wrapped(const std::string& text) {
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
void quiet(const std::string& text) { coloured(kQuiet, text); }

// The build's progress bar: its words and how far it is.
std::pair<std::string, float> build_progress(const Kit& kit, const BuildProgress& build) {
    const Stage stage = build.stage;
    const int done = build.done;
    const int total = build.total;
    switch (stage) {
        case Stage::Checking: return {"Checking " + kit.the_input(), 0.01f};
        case Stage::Recompiling: {
            std::string label = kit.boot.empty() ? std::string("Recompiling into C++") : "Recompiling " + kit.boot + " into C++";
            if (total > 1) label += ": step " + std::to_string(std::min(done + 1, total)) + " of " + std::to_string(total);
            return {label, 0.01f + 0.06f * (total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f)};
        }
        case Stage::Compiling:
            return {"Compiling " + std::to_string(done) + " of " + std::to_string(total),
                    0.08f + 0.87f * (total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f)};
        case Stage::Linking: return {"Linking", 0.96f};
        case Stage::PreparingShaders: return {"Preparing shaders", 0.98f};
        case Stage::Done: return {"Done", 1.0f};
    }
    return {"", 0.0f};
}

// A message on one line of RecompLauncher's protocol: identify's message may hold line breaks,
// and a second line would reach the frontend as a line of the protocol it doesn't know.
std::string one_protocol_line(std::string text) {
    for (char& c : text)
        if (c == '\n' || c == '\r') c = ' ';
    return text;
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
    if (!loaded) return fail(loaded.error());
    auto& kits = *loaded;
    const bool several = kits.size() > 1;

    std::string_view wanted;
    std::string_view save_env_option;
    std::string_view dolphin_option;  // --dolphin=<path>: recomplauncher.json's optional Dolphin row
    std::vector<std::pair<std::string_view, std::string_view>> picks;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.starts_with("--dolphin=")) {
            if (!dolphin_option.empty()) return fail("Specify --dolphin only once.");
            dolphin_option = arg.substr(10);  // empty: the row left unset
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
            for (const std::string_view ours : {"--disc", "--dolphin", "--game", "--save", "--recomplauncher"})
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
    std::optional<DolphinTool> dolphin;
    if (!dolphin_option.empty() && !kits.front().disc_images.empty()) {
        dolphin = dolphin_at(plain_path(from_utf8(dolphin_option)));
        if (!dolphin) {
            std::printf("wrong-input dolphin That isn't Dolphin: pick Dolphin itself (Dolphin.exe, Dolphin.app or dolphin-emu) or the folder "
                        "holding it and DolphinTool, from %s.\n",
                        std::string(kDolphinDownload).c_str());
            return 1;
        }
        (void)remember_dolphin_tool(kits.front(), *dolphin);
    }

    if (!claim_folder(kits.front())) return fail("This folder's launcher is already open.");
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
        if (!identity) return fail(identity.error());
        if (!prepare) {
            if (!fs::exists(long_path(input), ec))
                return fail("Your game input has moved. Choose it again in RecompLauncher setup.");
            if (!up_to_date(kit, *identity, input))
                return fail("Run RecompLauncher setup to build this version of the game from this input.");
            auto command = game_command(kit, input);
            if (!command) return fail(command.error());
#if defined(__APPLE__)
            command->environment = apple_game_environment(kit);
#endif
            std::erase_if(command->environment, [&](const auto& item) { return item.first == save_env; });
            command->environment.emplace_back(save_env, show(kit.user));
            const auto result = run(*command);
            if (!result) return fail("The game didn't start: " + result.error());
            return static_cast<int>(*result);
        }

        std::printf("progress 0 Checking %s\n", kit.title.c_str());
        std::fflush(stdout);
        // A disc image of another game, region or revision: said at once, before Dolphin unpacks it.
        if (const auto refused = refused_image({kit}, input)) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(refused->message).c_str());
            return 1;
        }
        if (is_disc_image(kit, input) && !kit.extract_disc_images) {
            const std::string name = show(input.filename());
            if (!is_native_image(kit, input))
                std::printf("progress 0.005 %s: %s, a minute or two\n", std::string(kDolphinNote).c_str(), name.c_str());
            else
                std::printf("progress 0.005 Reading %s: a minute or two\n", name.c_str());
            std::fflush(stdout);
        }
        const Prepared prepared = prepare_input(kit, input, dolphin, true);
        if (!prepared.ok || prepared.input.empty()) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(prepared.message).c_str());
            return 1;
        }
        input = prepared.input;
        const auto check = check_input(kit, input);
        if (!check.ok) {
            std::printf("wrong-input %s %s\n", std::string(input_id).c_str(), one_protocol_line(check.message).c_str());
            return 1;
        }

        // A different copy can be a different supported region or revision.
        // Rebuild when the input changes even if the kit itself is unchanged.
        const std::string input_path = show(input);
        const bool rebuild = !up_to_date(kit, *identity, input);
        if (rebuild) {
            BuildOptions options;
            options.check_input = false;  // checked above, with the launcher's input error protocol
#if defined(__APPLE__)
            const auto apple = check_apple_tools(kit);
            if (apple.result != AppleToolsCheck::Result::Ready) return fail(apple.message);
            options.game_environment = apple_game_environment(kit);
#endif
            options.game_environment.emplace_back(save_env, show(kit.user));
            BuildProgress progress;
            const std::atomic<bool> cancel{false};
            auto build = std::async(std::launch::async, [&] { return build_game(kit, input, progress, cancel, options); });
            std::pair<std::string, float> last;
            while (build.wait_for(std::chrono::milliseconds(250)) != std::future_status::ready) {
                const auto status = build_progress(kit, progress);
                if (status == last || status.second >= 1.0f) continue;
                last = status;
                std::printf("progress %.3f %s\n", static_cast<double>(status.second), one_protocol_line(status.first).c_str());
                std::fflush(stdout);
            }
            if (const auto result = build.get(); !result) return fail(result.error());
        }

        if (const auto saved = write_file(kit.disc_file(), input_path); !saved) return fail(saved.error());
        built_game |= rebuild;
        finished = true;
    }

    if (!finished) return fail("Choose your game input in RecompLauncher setup first.");
    std::puts(built_game ? "progress 1 Ready to play" : "progress 1 Already built");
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
    std::string errors;               // GameFailed: the end of run-errors.log
    bool shortcut = false;            // a shortcut (or menu entry) to it exists
    std::string shortcut_error;
    std::optional<unsigned long> exit_code;  // GameFailed: how the game stopped (crash_report)
    fs::path crash_report;                   // the report saved for it
    std::string crash_message;               // what saving it said
    std::vector<fs::path> found;             // library_scan: its discs in the folder scanned
};

class App {
public:
    App(SDL_Window* window, std::string wanted_game) : window_(window), wanted_game_(std::move(wanted_game)) {}

    void start() {
        auto loaded = load_kits(own_path());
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
        SDL_SetWindowTitle(window_, (first.download_title + " QilinRecomp").c_str());
        // After an update the old launcher starts this one, then quits: it holds the folder
        // until it has closed its window, which can take a moment. Asked again for three
        // seconds (under Windows' five-second "not responding" mark) before giving up.
        bool claimed = claim_folder(first);
        for (int attempt = 0; !claimed && attempt < 30; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            claimed = claim_folder(first);
        }
        if (!claimed) {
            fail_start("This folder's launcher is already open.");
            return;
        }
        clean_after_update(first);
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
                    fs::remove(long_path(log), ec);
                } else {
                    std::string text = "What the launcher couldn't tidy away at its start (it tries again at the next):\n";
                    for (const std::string& problem : tidied.problems) text += problem + "\n";
                    (void)write_file(log, text);
                }
            }
            struct Found {
                bool shortcut = false, ready = false;
                std::optional<fs::path> disc;
                InputCheck check;
            };
            std::vector<Found> found(kits.size());
            for (std::size_t i = 0; i < kits.size(); ++i) {
                const Kit& kit = kits[i];
                Found& f = found[i];
                f.shortcut = has_desktop_shortcut(kit);
                f.disc = read_remembered_disc(kit);
                // A game of several that isn't set up needs no identity yet.
                if (kits.size() == 1 || f.disc) {
                    auto identity = build_identity(kit);
                    if (!identity) {
                        post([this, why = identity.error()] { fail_start(why); });
                        return;
                    }
                    if (f.disc) {
                        f.check = check_input(kit, *f.disc);
                        if (f.check.ok) f.ready = up_to_date(kit, *identity, *f.disc);
                    }
                }
            }
            post([this, found] {
                for (std::size_t i = 0; i < found.size(); ++i) {
                    Game& g = games_[i];
                    const Found& f = found[i];
                    g.shortcut = f.shortcut;
                    if (!f.disc) {
                        g.screen = Screen::NeedDisc;
                        continue;
                    }
                    if (!f.check.ok) {
                        g.screen = Screen::NeedDisc;
                        g.notice = show(*f.disc) + ": " + f.check.message;
                        g.notice_good = false;
                        continue;
                    }
                    g.disc = *f.disc;
                    if (f.ready) {
                        g.screen = Screen::Ready;
                    } else {
                        // A new folder, an update or another CPU: build again.
                        std::error_code ec;
                        g.notice = fs::exists(long_path(g.kit.game_exe()), ec) ? "This version needs the game built again: a few minutes." : "";
                        g.notice_good = true;
                        request_build(i, true);
                    }
                }
                if (!several()) return;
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
        if (chosen) take_disc(chosen->first, chosen->second);
        else if (scan) scan_folder(*scan);
        if (no_folder_dialog_.exchange(false)) {
            scan_notice_ = std::string("This desktop has no folder chooser to scan with: choose each game's ") + games_.front().kit.input_noun +
                           " instead, or type its path.";
            scan_notice_good_ = false;
            no_dialog_ = true;
        }
        if (playing_ >= 0) watch_game();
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
    bool want_quit() const { return quit_; }

    // Closing the window: stop what's running (the build's tools with it).
    void stop() {
        cancel_ = true;
        stop_build_tools();
        if (worker_.joinable()) worker_.join();
#if defined(__APPLE__)
        ios_.stop();
#endif
    }

private:
    SDL_Window* window_;
    std::string wanted_game_;   // --game: a game's own shortcut
    std::vector<Game> games_;
    bool broken_ = false;       // the download itself is incomplete: only a message
    bool broken_drawn_ = false;
    std::string broken_text_;
    bool quit_ = false;
    std::atomic<bool> no_dialog_{false};  // the system has no file dialog: the path is typed or pasted
    char typed_path_[2048] = {};
    std::string filter_name_, filter_pattern_;  // the file dialog's filter (game.txt's input_extensions)
    std::array<SDL_DialogFileFilter, 2> filters_{};
    std::atomic<int> dialog_game_{-1};  // whose "Choose" opened the dialog
    std::atomic<bool> dialog_scan_{false};  // the dialog is library_scan's: a folder to scan
    std::optional<fs::path> scan_chosen_;   // (with mutex_) the folder chosen to scan
    bool fitted_list_ = false;              // several games: the window grown once to show the whole list
    std::string scan_notice_;               // what the last scan found
    bool scan_notice_good_ = true;
    std::atomic<bool> no_folder_dialog_{false};  // the scan's folder chooser couldn't open (any thread)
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
    std::optional<Process> game_;

    UpdateState update_ = UpdateState::Idle;
    UpdateState drawn_update_ = UpdateState::Idle;
    std::string update_message_;
    std::optional<Release> release_;
    UpdateProgress download_;

    std::mutex mutex_;
    std::function<void()> posted_;          // the worker's result, run on the main thread
    std::optional<std::pair<fs::path, int>> chosen_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<bool> preparing_{false};  // a chosen disc being hashed or unpacked: Stop (cancel_) is offered
    std::thread worker_;
#if defined(__APPLE__)
    AppleTools apple_tools_;
    IosInstall ios_;
    int ios_game_ = -1;  // the game "Play on iPad" is open for
#endif

    bool several() const { return games_.size() > 1; }

    // A path some game of the download reads as its input (by its name, or a folder where one is taken).
    bool readable_input(const fs::path& path) const {
        std::error_code ec;
        const bool folder = fs::is_directory(long_path(path), ec);
        return std::any_of(games_.begin(), games_.end(), [&](const Game& g) {
            if (folder) return g.kit.input != InputKind::File;
            return (g.kit.input != InputKind::Folder && input_name_ok(g.kit, path)) || is_disc_image(g.kit, path);
        });
    }
    bool task_running() const { return busy_ && !in_post_; }

    int find_game(const std::string& name) const {
        for (std::size_t i = 0; i < games_.size(); ++i)
            if (games_[i].kit.game == name) return static_cast<int>(i);
        return -1;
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
                                     : first.extract_disc_images ? "Extracting " + name + ": a minute or two..."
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
        preparing_ = true;
        run_task([this, disc, preferred, kits, before] {
            // A disc image of none of the games is said at once, before Dolphin
            // unpacks it; else it is unpacked by Dolphin first, and its folder is the input.
            // Stop (cancel_) ends the hashing, Dolphin's download or its unpacking; closing the window too.
            const std::optional<InputCheck> refused = refused_image(kits, disc, preferred);
            const Prepared prepared =
                refused ? Prepared{{}, false, false, refused->message} : prepare_input(kits.front(), disc, std::nullopt, false, &cancel_);
            preparing_ = false;
            const fs::path input = prepared.input;
            Routed routed;
            if (input.empty()) {
                routed.check.ok = prepared.ok;
                routed.check.message = prepared.message;
            } else {
                routed = identify_input(kits, input, preferred);
            }
            std::expected<std::string, std::string> identity = std::string();
            bool ready = false;
            if (routed.game >= 0) {
                const Kit& kit = kits[static_cast<std::size_t>(routed.game)];
                identity = build_identity(kit);
                if (identity) ready = up_to_date(kit, *identity, input);
            }
            post([this, input, preferred, routed, identity, before, ready] {
                if (!identity) {
                    fail_start(identity.error());
                    return;
                }
                const InputCheck& check = routed.check;
                if (routed.game < 0) {
                    if (!several()) {
                        Game& g = games_.front();
                        g.notice = check.message;
                        g.notice_good = check.ok;
                        // The game already built (or failed to build or run) from its own disc keeps
                        // its screen and buttons: the refused disc changes nothing there.
                        if (before.front() != Screen::Ready && before.front() != Screen::BuildFailed && before.front() != Screen::GameFailed)
                            g.screen = Screen::NeedDisc;
                    } else if (preferred >= 0) {
                        Game& g = games_[static_cast<std::size_t>(preferred)];
                        g.notice = check.message;
                        g.notice_good = check.ok;
                    } else {
                        list_notice_ = check.message;
                        list_notice_good_ = check.ok;
                    }
                    return;
                }
                const auto index = static_cast<std::size_t>(routed.game);
                Game& g = games_[index];
                if (const auto saved = write_file(g.kit.disc_file(), show(input)); !saved) {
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
        if (!apple_tools_.ready(g.kit, [this, index, use_cache] { start_build(index, use_cache); })) return;
#endif
        g.screen = Screen::Building;
        cancel_ = false;
        run_task([this, index, kit = g.kit, disc = *g.disc, use_cache] {
            // No Vulkan 1.3 device: the game couldn't start, so don't build it.
            if (auto vulkan = check_vulkan(); !vulkan) {
                post([this, index, why = vulkan.error()] {
                    building_ = -1;
                    games_[index].screen = Screen::BuildFailed;
                    games_[index].failure = why;
                });
                return;
            }
            BuildOptions options;
            options.use_cache = use_cache;
#if defined(__APPLE__)
            options.game_environment = apple_game_environment(kit);
#endif
            const auto built = build_game(kit, disc, build_, cancel_, options);
            post([this, index, built] {
                building_ = -1;
                Game& done = games_[index];
                if (built) {
                    done.screen = Screen::Ready;
                    done.notice = "The game is built.";
                    done.notice_good = true;
                } else {
                    done.screen = Screen::BuildFailed;
                    done.failure = built.error();
                }
            });
        });
    }

    // A list: the built game goes (work/<game>, its object cache, the
    // remembered disc); its saves and settings stay.
    void remove(std::size_t index) {
        Game& g = games_[index];
        confirm_remove_ = -1;
        std::erase_if(queue_, [&](const auto& waiting) { return waiting.first == index; });
        g.notice = "Removing...";
        g.notice_good = true;
        run_task([this, index, kit = g.kit] {
            std::error_code ec;
            std::string problem;
            for (const fs::path& p : {kit.work, kit.cache()}) {
                fs::remove_all(long_path(p), ec);
                if (ec && problem.empty()) problem = show(p) + ": " + ec.message();
            }
            fs::remove(long_path(kit.disc_file()), ec);
            if (ec && problem.empty()) problem = show(kit.disc_file()) + ": " + ec.message();
            post([this, index, problem] {
                Game& done = games_[index];
                done.disc.reset();
                done.screen = Screen::NeedDisc;
                done.notice = problem.empty() ? "Removed. Its saves and settings are kept: choose the " + done.kit.input_noun + " again to play."
                                              : "Not all of it could be removed (" + problem + "). Close the game if it's running, then try again.";
                done.notice_good = problem.empty();
            });
        });
    }

    void play(std::size_t index) {
        Game& g = games_[index];
        if (!g.disc) return;
        g.exit_code.reset();
        g.crash_report.clear();
        g.crash_message.clear();
        auto command = game_command(g.kit, *g.disc);
        if (!command) {
            g.screen = Screen::GameFailed;
            g.failure = command.error();
            g.errors.clear();
            return;
        }
        Command c = std::move(*command);
#if defined(__APPLE__)
        c.environment = apple_game_environment(g.kit);
#endif
        auto started = Process::start(c);
        if (!started) {
            g.screen = Screen::GameFailed;
            g.failure = "The game didn't start: " + started.error() + ".";
            g.errors.clear();
            return;
        }
        game_ = std::move(*started);
        g.screen = Screen::Playing;
        playing_ = static_cast<int>(index);
        SDL_HideWindow(window_);
    }

    void watch_game() {
        if (!game_ || game_->running()) return;
        const unsigned long code = game_->wait();
        game_.reset();
        Game& g = games_[static_cast<std::size_t>(playing_)];
        playing_ = -1;
        if (code == 0) {
            // The new build runs: the one kept in case it didn't can go.
            std::error_code ec;
            fs::remove(long_path(fs::path(g.kit.game_exe()).concat(L".previous")), ec);
            g.screen = Screen::Ready;
            // Started from the list: back to it. A game's own shortcut (or the
            // only game): done.
            if (!several() || !wanted_game_.empty()) {
                quit_ = true;
                return;
            }
            SDL_ShowWindow(window_);
            SDL_RaiseWindow(window_);
            return;
        }
        SDL_ShowWindow(window_);
        SDL_RaiseWindow(window_);
        g.screen = Screen::GameFailed;
        g.failure = "The game stopped with " + describe_exit(code) + ".";
        g.errors = tail(g.kit.run_errors(), 20);
        g.exit_code = code;
    }

    // crash_report: the logs and the newest capture, packed for the player to send.
    void make_crash_report(std::size_t index) {
        Game& g = games_[index];
        if (!g.exit_code) return;
        g.crash_message = "Saving the crash report...";
        run_task([this, index, kit = g.kit, code = *g.exit_code] {
            auto saved = save_crash_report(kit, code);
            post([this, index, report = std::move(saved)] {
                Game& done = games_[index];
                if (report) {
                    done.crash_report = *report;
                    done.crash_message = "Saved " + show(report->filename()) + " in " + show(report->parent_path()) + ".";
                } else {
                    done.crash_message = "The crash report couldn't be saved: " + report.error() + ".";
                }
            });
        });
    }

    void draw_crash_report(Game& g, std::size_t index) {
        if (!g.kit.crash_report || !g.exit_code) return;
        if (g.crash_report.empty()) {
            if (ImGui::Button("Save crash report")) make_crash_report(index);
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
        if (!start_folder.empty() && !fs::is_directory(long_path(from_utf8(start_folder)), ec)) start_folder.clear();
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

    void check_updates() {
        update_ = UpdateState::Checking;
        update_message_ = "Asking GitHub...";
        run_task([this, kit = games_.front().kit] {
            auto checked = check_for_update(kit);
            post([this, checked] {
                if (!checked) {
                    update_ = UpdateState::Failed;
                    update_message_ = checked.error();
                    return;
                }
                update_message_ = checked->message;
                release_ = checked->newer;
                update_ = release_ ? UpdateState::Offered : UpdateState::Known;
            });
        });
    }

    void install() {
        if (!release_) return;
        update_ = UpdateState::Installing;
        download_.received = 0;
        download_.total = 0;
        download_.verifying = false;
        download_.unpacking = false;
        cancel_ = false;
        run_task([this, kit = games_.front().kit, release = *release_] {
            auto installed = install_update(kit, release, download_, cancel_);
            post([this, installed] {
                if (!installed) {
                    update_ = UpdateState::Failed;
                    update_message_ = installed.error();
                    return;
                }
                // The new launcher sees the new version and builds the games set up again.
                if (start_detached(*installed)) {
                    quit_ = true;
                } else {
                    update_ = UpdateState::Known;
                    update_message_ = "Updated. Start " + show(installed->filename()) + " again to build the new version.";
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
                app->no_folder_dialog_ = true;  // said in the window (frame()), not from this thread
            }
            return;
        }
        if (files && files[0]) app->offer_disc(path_from_utf8(files[0]), app->dialog_game_);
        else if (!files) app->no_dialog_ = true;  // no file dialog here (some Linux desktops): a path box instead
    }

    // `folder`: a folder, where the kit also takes disc images (whose
    // chooser is a file's, its images first and any file after: Dolphin).
    void choose_disc(std::size_t index, bool folder = false) {
        const Game& g = games_[index];
        dialog_game_ = several() ? static_cast<int>(index) : -1;
        std::string start_folder;
        // Not the data folder's unpacked discs: the player never chose that.
        if (g.disc && g.disc->parent_path() != g.kit.discs()) start_folder = show(g.disc->parent_path());
        const char* start = start_folder.empty() ? nullptr : start_folder.c_str();
        const bool images = !g.kit.disc_images.empty();
        if ((g.kit.input == InputKind::Folder && (folder || !images)) || (g.kit.input == InputKind::Either && folder)) {
            SDL_ShowOpenFolderDialog(dialog_done, this, window_, start, false);
            return;
        }
        // The chooser's filters: game.txt's extensions (kept for the dialog's life).
        const std::vector<std::string>& extensions = images ? g.kit.disc_images : g.kit.input_extensions;
        filter_name_ = (images ? std::string("Disc image") : capitalised(g.kit.input_noun)) + " (" + list_extensions(extensions) + ")";
        filter_pattern_.clear();
        for (const std::string& e : extensions) filter_pattern_ += (filter_pattern_.empty() ? "" : ";") + e;
        filters_[0] = {filter_name_.c_str(), filter_pattern_.c_str()};
        filters_[1] = {"Any file (Dolphin)", "*"};
        const int count = extensions.empty() ? 0 : images ? 2 : 1;
        SDL_ShowOpenFileDialog(dialog_done, this, window_, count ? filters_.data() : nullptr, count, start, false);
    }
    // "Choose your disc", "Choose your game folder"
    static std::string choose_label(const Kit& kit) { return "Choose your " + kit.input_noun; }
    static std::string another_label(const Kit& kit) { return "Choose another " + kit.input_noun; }
    static const char* thing(const Kit& kit) {
        if (kit.input == InputKind::Either) return kit.extract_disc_images ? "disc image or folder" : "file or folder";
        if (kit.input != InputKind::Folder) return "file";
        return kit.disc_images.empty() ? "folder" : "disc image or folder";
    }
    // A second button for a folder, where the first chooses a file (an image).
    static const char* folder_label(const Kit& kit) {
        if (!kit.disc_images.empty() || kit.extract_disc_images) return "Choose an extracted disc's folder";
        return kit.input == InputKind::Either ? "Choose a folder" : nullptr;
    }

    void draw_path_box(const Kit& kit);
    void draw_disc_prompt(bool focus = false);
    void draw_update();
    void draw_one(bool focus_primary);
    void draw_list();
    void draw_row(std::size_t index);
    void draw_stop_preparing();
};

// A disc being prepared (hashed, Dolphin fetched, a Wii disc unpacked: minutes) can be stopped.
void App::draw_stop_preparing() {
    if (!preparing_) return;
    ImGui::BeginDisabled(cancel_);
    if (ImGui::Button(cancel_ ? "Stopping..." : "Stop")) cancel_ = true;
    ImGui::EndDisabled();
}

// No file dialog on this desktop: the path, typed or pasted.
void App::draw_path_box(const Kit& kit) {
    ImGui::Spacing();
    wrapped(std::string("This desktop has no file chooser. Type or paste the full path of your ") + kit.input_noun + ":");
    const std::string use = "Use this " + std::string(thing(kit));
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize(use.c_str()).x - ImGui::GetStyle().FramePadding.x * 4);
    const bool entered = ImGui::InputText("##path", typed_path_, sizeof typed_path_, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((ImGui::Button(use.c_str()) || entered) && typed_path_[0]) {
        std::string typed = std::string(trim(typed_path_));
        if (typed.size() > 1 && (typed.front() == '\'' || typed.front() == '"') && typed.back() == typed.front())
            typed = typed.substr(1, typed.size() - 2);  // pasted with quotes
        offer_disc(from_utf8(typed), dialog_game_);
    }
}

void App::draw_disc_prompt(bool focus) {
    const Kit& kit = games_.front().kit;
    wrapped("This download builds the game from your own " + kit.input_noun + ": " + kit.wanted() + ". " + kit.input_hint);
    ImGui::Spacing();
    if (focus) ImGui::SetKeyboardFocusHere();
    if (big_button(choose_label(kit).c_str())) choose_disc(0);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kQuiet, "or drag the %s onto this window.", thing(kit));
    if (const char* folder = folder_label(kit); folder && ImGui::Button(folder)) choose_disc(0, true);
    if (no_dialog_) draw_path_box(kit);
}

void App::draw_update() {
    if (const char* managed = SDL_getenv("RECOMPLAUNCHER"); managed && std::string_view(managed) == "1") {
        ImGui::TextColored(kQuiet, "RecompLauncher keeps this game up to date.");
        return;
    }
    ImGui::Separator();
    const bool idle = !busy_;
    const bool building = building_ >= 0;
    const bool focus_update = idle && std::exchange(drawn_update_, update_) != update_;
    switch (update_) {
        case UpdateState::Offered: {
            std::string label = "Download and install";
            if (release_ && release_->asset_size > 0) label += " (" + show_bytes(static_cast<std::uintmax_t>(release_->asset_size)) + ")";
            wrapped(update_message_);
            ImGui::BeginDisabled(!idle || building);
            if (focus_update) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button(label.c_str())) install();
            ImGui::SameLine();
            if (ImGui::Button("Not now")) update_ = UpdateState::Idle;
            ImGui::EndDisabled();
            return;
        }
        case UpdateState::Installing: {
            const std::uint64_t total = download_.total;
            const std::uint64_t got = download_.received;
            if (download_.unpacking) {
                ImGui::ProgressBar(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(-1, 0), "Unpacking and installing...");
            } else {
                // Its size unknown (GitHub gave none): moving, not stuck at nothing.
                const bool verifying = download_.verifying;
                const std::string text = verifying ? "Verifying download..." :
                    "Downloading " + show_bytes(got) + (total ? " of " + show_bytes(total) : std::string());
                const float stop_width = ImGui::CalcTextSize("Stop").x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x;
                ImGui::ProgressBar(!verifying && total ? static_cast<float>(static_cast<double>(got) / static_cast<double>(total))
                                         : -1.0f * static_cast<float>(ImGui::GetTime()),
                                   ImVec2(-stop_width, 0), text.c_str());
                // The download can be stopped (install_update minds cancel_): nothing is changed then.
                ImGui::SameLine();
                ImGui::BeginDisabled(cancel_);
                if (ImGui::Button("Stop")) cancel_ = true;
                ImGui::EndDisabled();
            }
            return;
        }
        default: break;
    }
    const bool starting = std::any_of(games_.begin(), games_.end(), [](const Game& g) { return g.screen == Screen::Starting; });
    ImGui::BeginDisabled(!idle || building || !queue_.empty() || starting);
    if (ImGui::Button("Check for updates")) check_updates();
    ImGui::EndDisabled();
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
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const ImGuiStyle& style = ImGui::GetStyle();
    const Kit* first = games_.empty() ? nullptr : &games_.front().kit;
    ImGui::PushFont(nullptr, style.FontSizeBase * 1.6f);
    ImGui::TextUnformatted(first ? first->download_title.c_str() : "QilinRecomp");
    ImGui::PopFont();
    if (first && !first->version.empty()) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kQuiet, "QilinRecomp %s", first->version.c_str());
    }
    ImGui::Separator();
    ImGui::Spacing();

    if (broken_) {
        coloured(kWarning, broken_text_);
        ImGui::Spacing();
        if (!std::exchange(broken_drawn_, true)) ImGui::SetKeyboardFocusHere();
        if (big_button("Quit")) quit_ = true;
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
    if (!several() && games_.front().screen == Screen::Ready && ios_.draw(games_.front().kit)) {
        ImGui::End();
        return;
    }
    if (several() && ios_game_ >= 0 && ios_.draw(games_[static_cast<std::size_t>(ios_game_)].kit)) {
        ImGui::End();
        return;
    }
#endif

    if (several()) {
        draw_list();
    } else {
        // The window stays open as its contents change, so give the new screen
        // a primary action even when no mouse has been used.
        Game& g = games_.front();
        const bool focus_primary = !busy_ && std::exchange(g.drawn, g.screen) != g.screen;
        draw_one(focus_primary);
        draw_stop_preparing();
    }

    if (!open_failure_.empty()) coloured(kWarning, open_failure_);

    // The update line at the bottom.
    const float line = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y * 2;
    const float bottom = ImGui::GetWindowHeight() - style.WindowPadding.y - line * (update_ == UpdateState::Failed ? 2.5f : 1.0f);
    if (ImGui::GetCursorPosY() < bottom) ImGui::SetCursorPosY(bottom);
    draw_update();
    ImGui::End();
}

// A download of one game: its screens.
void App::draw_one(bool focus_primary) {
    const ImGuiStyle& style = ImGui::GetStyle();
    Game& g = games_.front();
    const Kit& kit = g.kit;
    switch (g.screen) {
        case Screen::Starting: wrapped("Checking the download and your " + kit.input_noun + "..."); break;
        case Screen::NeedDisc:
            if (!g.notice.empty()) {
                coloured(g.notice_good ? kGood : kWarning, g.notice);
                ImGui::Spacing();
            }
            ImGui::BeginDisabled(busy_);
            draw_disc_prompt(focus_primary);
            ImGui::EndDisabled();
            break;
        case Screen::Waiting: wrapped("Waiting to build the game..."); break;
        case Screen::Building: {
            if (!g.notice.empty()) wrapped(g.notice);
            const auto [label, fraction] = build_progress(kit, build_);
            ImGui::Spacing();
            wrapped("Building the game from your " + kit.input_noun + ". This happens once (and after an update): " + kit.build_time + ".");
            ImGui::Spacing();
            ImGui::ProgressBar(fraction, ImVec2(-1, 0), label.c_str());
            ImGui::Spacing();
            quiet("Your game files never leave this computer. Closing this window stops the build.");
            break;
        }
        case Screen::BuildFailed:
            coloured(kWarning, g.failure);
            if (!g.notice.empty() && !g.notice_good) coloured(kWarning, g.notice);  // a disc dropped here and refused
            ImGui::Spacing();
            ImGui::BeginDisabled(busy_);
            if (focus_primary) ImGui::SetKeyboardFocusHere();
            if (g.disc) {
                if (big_button("Try again")) request_build(0, true);
                same_line_if_fits("Show build.log", true);
            }
            if (big_button("Show build.log")) show_file(kit.build_log());
            ImGui::Spacing();
            draw_disc_prompt();
            ImGui::EndDisabled();
            break;
        case Screen::Ready: {
            // (A disc dropped here and refused is a warning; the game stays ready.)
            if (!g.notice.empty()) coloured(g.notice_good ? kGood : kWarning, g.notice);
            if (const ShaderPreparation shaders = build_.shaders; kit.prepare_shaders && shaders != ShaderPreparation::NotRequested) {
                ImGui::TextColored(kQuiet, "%s", shaders == ShaderPreparation::Ready ? "Shader preparation finished." : "Shader preparation was skipped.");
                ImGui::SameLine();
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
            if (ImGui::Button(another_label(kit).c_str())) choose_disc(0);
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
#if defined(__APPLE__)
            if (g.disc && kit.ios && IosInstall::available(kit)) {
                same_line_if_fits("Play on iPad");
                if (ImGui::Button("Play on iPad")) ios_.open(kit, *g.disc);
            }
#endif
            ImGui::EndDisabled();
            if (!g.shortcut_error.empty()) coloured(kWarning, g.shortcut_error);
            ImGui::TextColored(kQuiet, "Or drag another %s onto this window.", thing(kit));
            break;
        }
        case Screen::Playing: break;
        case Screen::GameFailed:
            coloured(kWarning, g.failure);
            if (!g.notice.empty() && !g.notice_good) coloured(kWarning, g.notice);  // a disc dropped here and refused
            if (!g.errors.empty()) {
                ImGui::TextColored(kQuiet, "The end of run-errors.log (send it with run.log when reporting a problem):");
                const float room = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 4;
                ImGui::BeginChild("errors", ImVec2(-1, room > 80 ? room : 80), ImGuiChildFlags_Borders);
                ImGui::TextUnformatted(g.errors.c_str());
                ImGui::EndChild();
            }
            ImGui::Spacing();
            ImGui::BeginDisabled(busy_);
            if (focus_primary) ImGui::SetKeyboardFocusHere();
            if (big_button("Play again")) play(0);
            same_line_if_fits(another_label(kit).c_str(), true);
            if (big_button(another_label(kit).c_str())) choose_disc(0);
            same_line_if_fits("Quit", true);
            if (big_button("Quit")) quit_ = true;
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
    draw_stop_preparing();
    if (no_dialog_) draw_path_box(first);
    if (first.library_scan) {
        ImGui::BeginDisabled(busy_ || building_ >= 0 || playing_ >= 0);
        if (ImGui::Button("Scan a folder for discs")) choose_scan_folder();
        ImGui::EndDisabled();
        if (!scan_notice_.empty()) coloured(scan_notice_good_ ? kQuiet : kWarning, scan_notice_);  // a path: wrapped below
    }
    ImGui::Spacing();
    const float line = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y * 2;
    const float room = ImGui::GetContentRegionAvail().y - style.WindowPadding.y - line * (update_ == UpdateState::Failed ? 2.5f : 1.0f);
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
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(g.screen == Screen::Ready ? kGood : g.screen == Screen::BuildFailed || g.screen == Screen::GameFailed ? kWarning : kQuiet,
                       "%s", state);
    if (!g.notice.empty() && g.screen != Screen::Building) coloured(g.notice_good ? kGood : kWarning, g.notice);

    // Remove, made sure of first.
    const auto remove_button = [&] {
        same_line_if_fits("Remove");
        ImGui::BeginDisabled(!idle || this_building);
        if (ImGui::Button("Remove")) confirm_remove_ = static_cast<int>(index);
        ImGui::EndDisabled();
    };
    switch (g.screen) {
        case Screen::Starting: break;
        case Screen::NeedDisc:
            quiet("Built from your own " + kit.input_noun + ": " + kit.wanted() + ".");
            if (focus) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button(choose_label(kit).c_str())) choose_disc(index);
            if (const char* folder = folder_label(kit)) {
                same_line_if_fits(folder);
                if (ImGui::Button(folder)) choose_disc(index, true);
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
                    if (ImGui::SmallButton(("Use " + show(g.found[other].filename())).c_str())) offer_disc(g.found[other], static_cast<int>(index));
                    ImGui::EndDisabled();
                    ImGui::PopID();
                }
            }
            break;
        case Screen::Waiting:
            ImGui::TextColored(kQuiet, "Its build starts when the one running is done.");
            break;
        case Screen::Building: {
            if (!g.notice.empty()) wrapped(g.notice);
            const auto [label, fraction] = build_progress(kit, build_);
            ImGui::ProgressBar(fraction, ImVec2(-1, 0), label.c_str());
            quiet(capitalised(kit.build_time) + ". Your game files never leave this computer. Closing this window stops the build.");
            break;
        }
        case Screen::BuildFailed:
            coloured(kWarning, g.failure);
            if (focus) ImGui::SetKeyboardFocusHere();
            ImGui::BeginDisabled(!g.disc || queued);
            if (ImGui::Button("Try again")) request_build(index, true);
            ImGui::EndDisabled();
            same_line_if_fits("Show build.log");
            if (ImGui::Button("Show build.log")) show_file(kit.build_log());
            same_line_if_fits(another_label(kit).c_str());
            if (ImGui::Button(another_label(kit).c_str())) choose_disc(index);
            remove_button();
            break;
        case Screen::Ready: {
            if (g.disc) quiet(capitalised(kit.input_noun) + ": " + show(*g.disc));
            ImGui::BeginDisabled(!idle);
            if (focus) ImGui::SetKeyboardFocusHere();
            if (big_button("  Play  ")) play(index);
            ImGui::EndDisabled();
            same_line_if_fits(another_label(kit).c_str());
            if (ImGui::Button(another_label(kit).c_str())) choose_disc(index);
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
                ImGui::TextColored(kQuiet, "The end of run-errors.log (send it with run.log when reporting a problem):");
                ImGui::BeginChild("errors", ImVec2(-1, ImGui::GetTextLineHeightWithSpacing() * 6), ImGuiChildFlags_Borders);
                ImGui::TextUnformatted(g.errors.c_str());
                ImGui::EndChild();
            }
            ImGui::BeginDisabled(!idle);
            if (focus) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button("Play again")) play(index);
            ImGui::EndDisabled();
            same_line_if_fits(another_label(kit).c_str());
            if (ImGui::Button(another_label(kit).c_str())) choose_disc(index);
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
        ImGui::SameLine();
        if (ImGui::Button("Keep it")) confirm_remove_ = -1;
    }
    ImGui::PopID();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        const std::string_view mode = argv[1];
        if (mode == "--recomplauncher-prepare" || mode == "--recomplauncher-play")
            return recomplauncher_main(mode == "--recomplauncher-prepare", argc, argv);
    }

    // `--game <name>`: a game's own shortcut, in a download of several.
    std::string wanted_game;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string_view(argv[i]) == "--game") wanted_game = argv[i + 1];
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "vulkan,software");  // Vulkan only for graphics; software where there's none
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "QilinRecomp", SDL_GetError(), nullptr);
        return 1;
    }
    const bool gamepad_enabled = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (!(scale > 0.5f)) scale = 1.0f;
    const int width = static_cast<int>(780 * scale), height = static_cast<int>(500 * scale);
#if defined(__APPLE__)
    // Retina: the window's size in points, drawn at its pixels (Dear ImGui
    // takes the framebuffer's scale from SDL and renders its fonts at it).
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
    if (!renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "QilinRecomp", SDL_GetError(), window);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    SDL_SetWindowMinimumSize(window, static_cast<int>(560 * scale), static_cast<int>(400 * scale));

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (gamepad_enabled) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowPadding = ImVec2(20, 18);
    style.FramePadding = ImVec2(10, 6);
    style.ItemSpacing = ImVec2(10, 10);
    style.FrameRounding = 4;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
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
             "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
#endif
    bool font = false;
    for (const std::string& f : fonts) {
        std::error_code ec;
        if (!font && fs::is_regular_file(path_from_utf8(f.c_str()), ec)) font = io.Fonts->AddFontFromFileTTF(f.c_str(), 19.0f) != nullptr;
    }
    if (!font) {
        io.Fonts->AddFontDefault();
        style.FontScaleMain = 1.4f;
    }
    style.FontSizeBase = 19.0f;
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    // Steam Input can supply a virtual controller alongside a physical one.
    if (gamepad_enabled) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    ImGui_ImplSDLRenderer3_Init(renderer);

    App app(window, wanted_game);
    app.start();
    bool running = true;
    while (running) {
        SDL_Event event;
        // ImGui polls controller state, so sample short taps and held directions
        // at display speed while the launcher is visible.
        const bool poll_gamepad = !app.playing() && gamepad_enabled && SDL_HasGamepad();
        const int wait_ms = poll_gamepad ? 16 : (app.busy() ? 100 : 500);
        if (SDL_WaitEventTimeout(&event, wait_ms)) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT ||
                    (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)))
                    running = false;
                if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) app.offer_disc(path_from_utf8(event.drop.data));
            } while (SDL_PollEvent(&event));
        }
        app.frame();
        if (app.want_quit()) running = false;
        if (!running || app.playing()) continue;
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        io.ConfigNavCursorVisibleAlways = (io.BackendFlags & ImGuiBackendFlags_HasGamepad) != 0;
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 24, 26, 30, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }
    app.stop();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
