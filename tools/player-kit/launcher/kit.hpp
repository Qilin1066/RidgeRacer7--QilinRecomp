// The download's layout, as the launcher finds it (each project's packaging
// scripts lay it out; ADOPTING.md). Windows and Linux:
//
//   <folder>/Play <Title>(.exe)    this launcher
//   <folder>/README.txt, LICENSES/
//   <folder>/kit/                  game.txt, VERSION, files.txt (every file the
//                                  release holds), build-flags.txt, qilin(.exe),
//                                  lib/, include/, toolchain/
//   <folder>/work/                 made here: the game, its logs (run.log,
//                                  run-errors.log) and the build (gen/, obj/,
//                                  logs/, build.log, built-with.txt)
//   <folder>/data/<game>/          Windows with game.txt's data_folder =
//                                  beside: saves, settings, runtime logs, the
//                                  chosen disc and the object cache
//
// macOS: <Title>.app, the launcher in Contents/MacOS, the kit in
// Contents/Resources/kit, and work/ in the data folder (an app may be
// read-only, or run from a copy Gatekeeper makes).
//
// The data folder is the game's too: %LOCALAPPDATA%\qilin\<game> on Windows
// (data/<game> beside the launcher with data_folder = beside),
// ~/Library/Application Support/qilin/<game> on macOS,
// ~/.local/share/qilin/<game> on Linux (or QILIN_SAVE_DIR). The launcher
// keeps the chosen disc or folder there (launcher-disc.txt), the compiled
// objects' cache (build-cache/) and unpacked discs (discs/); the last two are
// in a folder of the player's instead if one was chosen (files_folder.hpp).
// Updates leave data/ alone.
//
// Everything about the game is kit/game.txt's (ADOPTING.md lists its keys):
// nothing in the launcher's code names a game.
//
// A download may carry several games (game.txt's `games`, ADOPTING.md): one
// kit/ for all of them (the recompiler, the compiler, the runtime's
// libraries), and each game's own kit/games/<id>.txt, whose keys go over
// game.txt's. Each game is then a Kit of its own, with its own data folder
// (its remembered disc, its object cache, the game's saves) and
// its own work/<game>/ (macOS: the data folder's work/), so each is set up,
// built and removed on its own.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qilin::launcher {

// What the player gives the launcher: one file (a disc image), a folder
// (an extracted disc, a ROM set), or either (input = either).
enum class InputKind { File, Folder, Either };

struct Kit {
    std::filesystem::path top;       // the download's folder (macOS: the .app)
    std::filesystem::path kit;       // top/kit (macOS: in the app's resources)
    std::filesystem::path work;      // top/work (macOS: in the data folder)
    std::filesystem::path launcher;  // this program
    std::filesystem::path user;      // the game's data folder (Windows, data_folder = beside: top/data/<game>)
    // The folder the player chose for the big files (files_folder.hpp), and this
    // game's in it; both empty: they are in the data folder.
    std::filesystem::path files_base, files;
    // From kit/game.txt.
    std::string game;          // toycommander: the data folder's and the tags' name
    std::string save_env;      // BEATTHEBEAT_SAVE_DIR: the game's own name for its data folder's variable (optional)
    std::string title;         // Toy Commander
    std::string exe;           // ToyCommander.exe (ToyCommander on Linux and macOS)
    std::string boot;          // 1GUTH.BIN: what the recompiler reads, for the progress line (may be empty)
    std::string build;         // Toy Commander (USA): the supported build's name
    std::string product;       // MK-57020: its product number or ID (may be empty)
    std::string disc_version;  // 1.022: its version (may be empty)
    std::string package;       // ToyCommander--QilinRecomp: the download's folder, the release assets' name
    std::string repo;          // Qilin1066/ToyCommander--QilinRecomp: where releases are published (empty: no updates)
    std::string release_tag_prefix;    // "toycommander-v": the game's release tags, before X.Y.Z
    std::string release_asset_prefix;  // "ToyCommander--QilinRecomp-": the downloads' names, before X.Y.Z-<system>
    std::string compiler_path;               // in the kit, or absolute (macOS: Apple's clang++)
    std::vector<std::string> compiler_args;  // before every compiler call (zig's "c++")
    // runner_lib: an archive of this game's own in kit/lib, linked after the
    // lifted code (several games sharing one runtime); its lift must say
    // which game it lifted (work/gen/lift-game.txt). Empty: none.
    std::string runner_lib;
    // The player's data.
    InputKind input = InputKind::File;
    std::vector<std::string> input_extensions;  // a file's: cue, gdi, chd (lower case, no dot); empty: any
    std::string input_noun;    // "disc", "game folder", "ROM set": the player's word for it
    std::string input_hint;    // a sentence: how to choose it
    // input_inside (input = folder or either): paths the game folder holds, "sys/main.dol": a file
    // or folder chosen inside it (sys, sys/main.dol) stands for the folder (input_folder_for).
    std::vector<std::string> input_inside;
    // input_parent (input = folder): the folder of files several of the game's sets share ("apb" for an
    // arcade board's clones), beside the chosen folder or around it: its own files (not its folders')
    // count as the input's too, so a changed one is asked about and built again.
    std::string input_parent;
    // input_program (input = folder or either): the names of the files in the game folder that identify and the
    // steps read ("EBOOT.elf;PARAM.SFO"). Only they are read and remembered to tell whether the game must be built
    // again; the others the game reads itself, from the folder. Empty: every file in it.
    std::vector<std::string> input_program;
    // build_time: how long the first build takes, as the README says it ("about 10 minutes on a fast
    // 8-core PC, half an hour or more on a slower one"), shown while it builds.
    std::string build_time;
    // dolphin_images (input = folder only): disc images, "wbfs;iso;rvz", that
    // the player's Dolphin unpacks into discs/<disc ID>-<image key> to stand for the
    // folder (disc_image.hpp). Empty: folders only.
    std::vector<std::string> disc_images;
    // native_images (with dolphin_images): those of them the kit's own
    // recompiler unpacks (`{qilin} extract`), "rvz;wia"; its exit 4 hands one
    // it can't read to DolphinTool after all.
    std::vector<std::string> native_images;
    // extract_disc_images (input = either only): a file the player chooses is
    // a disc image the kit's own recompiler unpacks (`{qilin} extract`) into
    // discs/<key>/disc, which is then the input (disc_image.hpp).
    bool extract_disc_images = false;
    // Optional features, each off unless game.txt switches it on.
    bool prepare_shaders = false;  // prepare_shaders = 1: the new game warms its shader cache after a build
    bool library_scan = false;     // library_scan = 1: "Scan a folder for discs" (qilin library) in a list
    bool crash_report = false;     // crash_report = 1: "Save crash report" when the game stops with an error
    std::string crash_captures;    // where the game keeps its captures (F9), relative to its data folder
    // identify_images = 1 (with extract_disc_images): identify reads a disc image too, so a wrong
    // one, or a file that is none, is said before it is hashed and unpacked (refused_image).
    bool identify_images = false;
    // restarts = 1: exit status 5 is the game asking to be started again, and QILIN_LAUNCHED=1 in its
    // environment says that the launcher will.
    bool restarts = false;
    // companion (Windows): a PowerShell script in the kit, opened in a console of its own by the button
    // companion_label names (another program's game that comes with the download).
    std::string companion, companion_label;
    // content_check, content_unlock and content_label: content the player owns that the game can't use yet (a PS3
    // game's downloadable content, still encrypted). content_check prints a sentence when there is some (nothing when
    // not); the button content_label names runs content_unlock, whose last line is shown as it works and at its end
    // (exit 0: done). All three or none.
    std::string content_check, content_unlock, content_label;
    std::string texture_packs;    // where the game reads the player's texture packs, relative to its data folder
    bool saves_commands = false;   // saves_commands = 1: the game has --list-saves, --export-saves, --import-saves and --restore-saves
    std::string run_options;       // run_options: the More page's switches for the game's options (parse_run_options)
    std::string run_once;          // run_once: the same, each a button that starts the game with it once
    bool ios = true;               // ios = 0: no "Play on iPad" for this game
    // ios_extra and ios_extra_folder (both or neither): a command that prints a folder of files the game needs and finds
    // outside the player's folder on a Mac, and where "Play on iPad" copies them in it (a PS3's fonts: dev_flash/data/font).
    std::string ios_extra, ios_extra_folder;
    bool data_beside = false;      // data_folder = beside: Windows keeps data/<game> beside the launcher
    // Commands, as game.txt has them (placeholders and all; build.hpp runs them).
    std::string identify;            // prints the identify contract's JSON (ADOPTING.md)
    std::vector<std::string> steps;  // step.1 to step.9: the recompiler's work, in order
    std::string run_args;            // the game's arguments
    // What this project's downloads before the launcher left behind (paths
    // relative to the download folder; tidy.cpp removes them), and where one
    // remembered the player's data (its path is taken over, then removed).
    std::vector<std::string> old_files;
    std::vector<std::string> old_input_files;
    std::uint64_t compile_memory_mb = 1200;  // what one compiler needs at its peak
    std::uint64_t build_space_mb = 2048;     // free space a build needs on the work folder's drive
    std::uint64_t cache_mb = 2048;           // the object cache is trimmed to its newest this much
    std::vector<std::string> ios_settings;  // "Play on iPad": more build settings for xcodebuild (NAME=value each)
    std::map<std::string, std::string, std::less<>> about;  // every game.txt line, for {game:KEY}
    std::string version;       // kit/VERSION
    // A download with several games: this game's kit/games/<id>.txt, and the
    // download's own names, game.txt's `game` and `title` (the release tags,
    // the update, Play <title>, the window, the macOS app). For a download
    // of one game, no definition, and the download's names are the game's.
    std::filesystem::path definition;
    std::string download;        // wiisports-wiiplay (or the game's own name)
    std::string download_title;  // Wii Sports & Wii Play (or the game's own title)
    bool one_of_several() const { return !definition.empty(); }

    std::filesystem::path game_exe() const;  // work/<exe>
    // The game's own definition: kit/games/<id>.txt, or kit/game.txt.
    std::filesystem::path game_file() const { return definition.empty() ? kit / "game.txt" : definition; }
    std::filesystem::path flags_file() const { return kit / "build-flags.txt"; }
    std::filesystem::path run_log() const { return work / "run.log"; }
    std::filesystem::path run_errors() const { return work / "run-errors.log"; }
    std::filesystem::path compiler() const;
    std::filesystem::path qilin() const;
    // kit/<name> plus the system's executable suffix ({tool:NAME}).
    std::filesystem::path kit_tool(std::string_view name) const;
    std::filesystem::path build_log() const { return work / "build.log"; }
    std::filesystem::path disc_file() const { return user / "launcher-disc.txt"; }
    // Files that take gigabytes and can be made again: in the data folder, or where the player chose.
    std::filesystem::path big_files() const { return files.empty() ? user : files; }
    void keep_files_in(const std::filesystem::path& base);  // (empty: the data folder)
    std::filesystem::path cache() const { return big_files() / "build-cache"; }
    std::filesystem::path ios_cache() const { return big_files() / "build-cache-ios"; }  // "Play on iPad"'s own
    // The data folder the download's games share (a game's own, for a
    // download of one game), and the unpacked disc images (there, or where the player chose).
    std::filesystem::path shared_user() const { return one_of_several() ? user.parent_path() : user; }
    std::filesystem::path discs() const { return (one_of_several() ? big_files().parent_path() : big_files()) / "discs"; }
    // "Toy Commander (USA), MK-57020 version 1.022"
    std::string wanted() const;
    // "the disc" / "the game folder"
    std::string the_input() const { return "the " + input_noun; }
};

// A game.txt command (`identify`, `step.N`) as the program and its
// arguments, split by the launcher's own rules (kit_text.hpp's
// split_command, no shell), each placeholder replaced within its argument:
// {qilin}, {kit}, {input}, {gen}, {work}, {data} (the game's data folder), {tool:NAME}, {game:KEY}.
std::expected<std::vector<std::string>, std::string> expand_command(const Kit& kit, std::string_view text, const std::filesystem::path& input);

// Reads the kit beside `launcher`: every game it carries, in game.txt's
// order (one for a download of one game), or says what's missing or wrong.
std::expected<std::vector<Kit>, std::string> load_kits(const std::filesystem::path& launcher);
// The same, with the data folder given (the tests): a download of one game
// uses it as it is, one of several games a folder in it per game.
std::expected<std::vector<Kit>, std::string> load_kits(const std::filesystem::path& launcher, const std::filesystem::path& user);
// The first game (a download's only one).
std::expected<Kit, std::string> load_kit(const std::filesystem::path& launcher);
std::expected<Kit, std::string> load_kit(const std::filesystem::path& launcher, const std::filesystem::path& user);

// One launcher per folder at a time: false if another already has it.
bool claim_folder(const Kit& kit);

// input_parent's folder for the chosen one: around it by that name, or beside it. Empty: none.
std::filesystem::path input_parent_folder(std::string_view name, const std::filesystem::path& input);

// game.txt's companion: whether this download has it (Windows only), and its console opened, or why not.
bool has_companion(const Kit& kit);
std::expected<void, std::string> open_companion(const Kit& kit);

// The launcher's own path.
std::filesystem::path own_path();

// The folder made in the one the player chose for the big files, and what
// remembers that one (empty: forgets it): the data folder's launcher-files-folder.txt.
inline constexpr std::string_view kFilesFolderName = "QilinRecomp files";
std::expected<void, std::string> remember_files_folder(const Kit& kit, const std::filesystem::path& base);

// Small file helpers. Paths in messages are shown as the player knows them.
std::string show(const std::filesystem::path& path);
std::expected<std::string, std::string> read_file(const std::filesystem::path& path);
std::expected<std::string, std::string> read_file(const std::filesystem::path& path, std::size_t limit);
// A remembered input path, if the saved record can be read.
std::optional<std::filesystem::path> read_remembered_disc(const Kit& kit);
// Written to a temporary file beside it, then renamed over it.
std::expected<void, std::string> write_file(const std::filesystem::path& path, std::string_view text);
// A file, or a folder's files of at least `smallest` bytes, onto the drive itself
// before a note that calls them whole is written: a power cut soon after can leave
// the note, and files of the right length with nothing in them. Best effort (a
// drive that can't, a file another program holds). `done` counts the bytes of the files that are.
// It is done on a thread of its own, as a slow drive can take a minute for one large file, which
// nothing cuts short: `cancel` is answered at once all the same.
struct Settling {
    std::string failed;                // why the drive didn't take them (full, taken out), or ""
    std::shared_future<void> writing;  // set where `cancel` left a file being written: it is open until this is ready
};
Settling settle_on_disk(const std::filesystem::path& path, std::uintmax_t smallest = 0, const std::atomic<bool>* cancel = nullptr,
                        std::atomic<std::uint64_t>* done = nullptr);
// `read`: counts the bytes as they are read, for a bar.
std::expected<std::string, std::string> sha256_file(const std::filesystem::path& path, const std::atomic<bool>* cancel = nullptr,
                                                    std::atomic<std::uint64_t>* read = nullptr);
// The bytes this account can still write where `path` is ($QILIN_FREE_SPACE_MB in their place: the
// tests). A drive that can't say, or says it has no size at all (some network and FUSE file
// systems), is taken as having room: the writing itself then says if it hasn't.
std::uintmax_t room_at(const std::filesystem::path& path);
// The last `lines` lines of a text file ("" if it's missing).
std::string tail(const std::filesystem::path& path, int lines);

// The processor, as precisely as the system says: the game is compiled for
// this one (build-flags.txt's `native`), so another means a new build.
std::string cpu_identity();

}  // namespace qilin::launcher
