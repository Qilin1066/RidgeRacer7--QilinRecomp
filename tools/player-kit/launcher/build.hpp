// Building the game from the player's data: game.txt's steps run in order
// (by default `qilin lift`, which writes the lifted C++ to work/gen), the
// kit's compiler compiles every .cpp under work/gen (a pool of worker
// threads, the largest files first; objects come from the per-user cache
// when their inputs are unchanged), and the objects are linked with the
// kit's prebuilt library into the game's program, staged and swapped in as
// work/<exe>. Every tool's output goes to work/build.log.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kit.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

enum class Stage { Checking, Recompiling, Compiling, Linking, PreparingShaders, Done };

// game.txt's prepare_shaders: not asked for, done, or skipped (build.log says why).
enum class ShaderPreparation { NotRequested, Ready, Skipped };

struct BuildProgress {
    std::atomic<Stage> stage{Stage::Checking};
    std::atomic<int> done{0};   // files compiled (or taken from the cache); while Recompiling, steps done
    std::atomic<int> total{0};  // files to compile; while Recompiling, steps
    std::atomic<int> cached{0};
    std::atomic<int> uncached{0};  // compiled, but the cache couldn't take them: the next build compiles them again
    std::atomic<std::uint64_t> check_bytes{0}, check_total{0};  // while Checking: a disc's folder read, of its size
    // The files that have to be compiled (none from the cache), by their
    // size, for a bar and a time left that mean something: the largest go
    // first, and one can take as long as fifty small ones.
    std::atomic<std::uint64_t> compile_bytes{0}, compiled_bytes{0};
    std::atomic<std::uint64_t> compiler_ms{0};      // the compilers' own time so far, for compiled_bytes
    std::atomic<unsigned> compilers{0};             // how many run at once
    std::atomic<std::int64_t> compile_started{0};   // awake_ms (platform.hpp)
    std::atomic<std::int64_t> seconds{0};           // Done: how long it all took
    // Seconds until everything is compiled, once that can be told.
    std::optional<double> time_left() const;
    std::atomic<ShaderPreparation> shaders{ShaderPreparation::NotRequested};
    std::string cause;  // once it has failed: what the tool that failed printed (error_lines), "" where none did. Not to be read before
};

// What a failed tool printed that says why: from its first line with an error on, at most
// `most` lines, or its last ones where none says "error".
std::string error_lines(std::string_view printed, std::size_t most = 12);
// A failed build for a frontend or a terminal, which have no log to show: what the tool
// printed, then in one line `error`, the first of those lines and where the log is.
std::string failure_report(const Kit& kit, const std::string& error, const BuildProgress& progress);

struct BuildOptions {
    bool check_input = true;                      // run game.txt's identify first
    std::optional<std::uintmax_t> need_bytes;     // free space a build needs (default: game.txt's build_space_mb)
    std::optional<std::uintmax_t> cache_bytes;    // the cache is trimmed to its newest this much (default: cache_mb)
    std::string native = "-march=native";         // the game is compiled for this PC's CPU
    unsigned jobs = 0;                            // 0: one per core
    bool use_cache = true;                        // false: compile everything again (and refill the cache)
    bool prepare_shaders = true;                  // false: no shader preparation even where game.txt asks for it
    std::vector<std::pair<std::string, std::string>> game_environment;  // for the game when it prepares its shaders (macOS: MoltenVK)
};

// What the game's .exe is built from: the kit's version, the CPU and the
// SHA-256 of everything the build reads from the kit (and of this launcher).
// A different one at start-up means the build is out of date. `cancel` stops
// the hashing (an error then).
std::expected<std::string, std::string> build_identity(const Kit& kit, const std::atomic<bool>* cancel = nullptr);
// The SHA-256 of the player's files (the input, the game's program),
// remembered in a file by each file's path and file_stamp: checking whether
// the game is up to date then reads only what changed, not gigabytes of disc
// at every start and every Play. An edit that keeps the size and sets the
// write time back still changes the file's change time, so it is read again.
// A digest is remembered only for a file last changed more than two seconds
// before it was read (the change time's resolution: an edit in the same tick
// as the reading can't hide). On a drive without change times (FAT, exFAT) the
// size, the write time and a few samples of it decide; where file_stamp knows nothing at all, they do
// too, but only for this object, so within one build.
// A build reads everything once (reuse = false: nothing remembered from
// before is believed), then only what changed during it.
class FileDigests {
public:
    explicit FileDigests(std::filesystem::path file, bool reuse = true);
    std::expected<std::string, std::string> digest(const std::filesystem::path& path, const std::atomic<bool>* cancel = nullptr,
                                                  std::atomic<std::uint64_t>* read = nullptr);
    // Writes the entries used since loading, and those loaded for other
    // files that are still there, if that differs from what was loaded.
    void save() const;

private:
    std::filesystem::path file_;
    bool reuse_;
    std::map<std::string, std::string, std::less<>> known_, used_;  // "path|stamp" -> digest
    std::map<std::string, std::string, std::less<>> this_run_;       // "path|size|write time" -> digest, where there is no stamp
};

// The selected input's contents, including tracks named by a disc descriptor,
// by the names the descriptor gives them: moved, it is the same input. `digests`: remembered digests used where they still hold.
// `parent_set`: game.txt's input_parent. `program`: its input_program: of a folder holding files of these names
// only they are read, and count.
// `read`: counts the bytes read (and those of files whose digest is remembered).
std::expected<std::string, std::string> build_input_identity(const std::filesystem::path& input,
                                                             const std::atomic<bool>* cancel = nullptr,
                                                             FileDigests* digests = nullptr,
                                                             std::atomic<std::uint64_t>* read = nullptr,
                                                             std::string_view parent_set = {});
std::expected<std::string, std::string> build_input_identity(const std::filesystem::path& input, const std::atomic<bool>* cancel,
                                                             FileDigests* digests, std::atomic<std::uint64_t>* read,
                                                             std::string_view parent_set, std::span<const std::string> program);
// Why the download's own file `path` couldn't be read (`why`: sha256_file's or read_file's words), for the
// player: the download is incomplete only if the file is gone; one that is there is in another program's hands,
// or this account may not read it.
std::string unreadable_kit_file(const std::filesystem::path& path, std::string_view why);
// LAUNCHER_VERSION's number.
std::string_view launcher_version();
// What the last build recorded (work\built-with.txt), if any.
std::optional<std::string> built_with(const Kit& kit);
// Whether the recorded executable still matches the kit and, when supplied, the input.
// `cancel` stops the reading (false then): the first time, that is the whole disc, and every time
// where its drive gives files no stamp (some network drives): `reading` says how far it is.
struct ReadingProgress {
    std::atomic<std::uint64_t> done{0}, total{0};  // total: a folder's size (0: not known)
};
bool up_to_date(const Kit& kit, const std::string& identity, const std::filesystem::path& input = {}, const std::atomic<bool>* cancel = nullptr,
                ReadingProgress* reading = nullptr);
// Whether the game in work/ is the one built-with.txt records and was built from `input`,
// whatever kit built it: the previous build, which can still be played from that input after a
// rebuild failed (not from another disc chosen since, another region's or revision's).
bool built_from(const Kit& kit, const std::filesystem::path& input);

// Builds; the error is a plain message for the player (pointing to
// build.log where there's more). `cancel` stops it between steps and during input hashing.
std::expected<void, std::string> build_game(const Kit& kit, const std::filesystem::path& input, BuildProgress& progress,
                                            const std::atomic<bool>& cancel, const BuildOptions& options = {});

// The game, started with game.txt's run_args (by default the input's path)
// from the download's folder, its output to work/run.log and run-errors.log.
std::expected<Command, std::string> game_command(const Kit& kit, const std::filesystem::path& input);

// "1.4 GB", "35 MB", "12 KB"
std::string show_bytes(std::uintmax_t bytes);
// "drive C:" (Windows) or "the disk holding <folder>", for messages about room.
std::string disk_of(const std::filesystem::path& work);
// What a finished build says where its cache couldn't take what was compiled ("" where it did).
std::string cache_note(const Kit& kit, const BuildProgress& progress);
// The size of a folder's files (0 if there is none).
std::uintmax_t folder_size(const std::filesystem::path& root);

// A build's log (work\build.log; the iPad's work/ios/build.log): what every
// tool printed, one tool after another, without the home folder's path (it is
// sent with reports). Safe from several threads.
class BuildLog {
public:
    // (Through long_path: a data folder deep enough put build.log past 260 characters, and every
    // build refused with "Is the drive full or read-only?".)
    explicit BuildLog(const std::filesystem::path& path) : file_(long_path(path), std::ios::binary | std::ios::trunc) {}
    // Whether the log could be made (a full or read-only drive: no).
    bool ok() const { return file_.is_open() && file_.good(); }
    void line(std::string_view text);
    // A tool's command and output (its own log file, then removed).
    void tool(const Command& command, const std::filesystem::path& output, std::string_view result);

private:
    std::mutex mutex_;
    std::ofstream file_;
};

// The files a C++ text may include, as it names them ("qilin/rt/cpu.hpp", '/' for '\'): those of any #include,
// #include_next and __has_include in it, whatever #if it is under (and in its comments, which costs nothing but a
// compile). Nothing where it can't be told from the text: an include by a macro, #pragma include_alias, #embed, a
// module, a trigraph. What the compiler does read is always among them, or named by one of them.
// `library`: a header of the toolchain's, which speaks of includes in its comments and error messages too.
std::optional<std::set<std::string>> included_names(std::string_view text, bool library = false);

// Compiling the lifted C++ (every .cpp under `gen`, in subfolders too, each
// object at the same relative path under `obj`) with a pool of workers and
// the object cache: the game's build for this computer, and the iPad's
// (ios_install.cpp) with another compiler, flags and cache.
struct CompileJob {
    std::filesystem::path cwd;               // where the compiler runs (work/); `gen` and `obj` are relative to it
    std::string gen = "gen";
    std::string obj = "obj";
    std::filesystem::path logs;              // each compiler's own output, before it goes into the log
    std::filesystem::path cache;
    std::filesystem::path compiler;
    std::vector<std::string> compiler_args;  // before every compiler call (zig's "c++"; xcrun's "--sdk iphoneos clang++")
    std::vector<std::string> cxxflags;
    std::vector<std::pair<std::string, std::string>> environment;  // set for the compiler (macOS: DEVELOPER_DIR)
    // What the objects are for, first in each cache key: "cpu\n<cpu_identity()>\n"
    // for this computer's game, another target's name for another's.
    std::string target;
    std::filesystem::path include;           // the kit's headers: an object depends on those its source includes
    // The toolchain's own folder (its headers, the compiler, its libraries), in
    // each cache key by every file's path and contents: a new toolchain whose
    // `--version` says the same (patched headers, a rebuilt compiler) mustn't
    // reuse objects made by the old one. Empty: only the compiler file itself
    // (one outside the kit, such as Apple's).
    std::filesystem::path toolchain;
    bool use_cache = true;
    unsigned jobs = 0;                       // 0: one per core (no more than memory allows)
    std::uint64_t memory_mb = 1200;          // one compiler's peak (game.txt's compile_memory_mb), until the first ones have shown theirs
    std::string see_log;                    // added to a failure's message
};

// The objects (relative to `cwd`, sorted), or a plain message. progress.total
// and .done count the files; `cancel` stops it ("The build was stopped.").
std::expected<std::vector<std::string>, std::string> compile_lifted(const CompileJob& job, BuildLog& log, BuildProgress& progress,
                                                                   const std::atomic<bool>& cancel);

// The newest `keep` bytes of cached objects stay in `cache`; the rest go.
void trim_cache(const std::filesystem::path& cache, std::uintmax_t keep);

}  // namespace qilin::launcher
