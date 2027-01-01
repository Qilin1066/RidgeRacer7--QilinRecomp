// Building the game from the player's data (build.hpp).
#include "build.hpp"

#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "desktop_text.hpp"
#include "disc_files.hpp"
#include "files_folder.hpp"
#include "hash.hpp"
#include "input.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "profile_redaction.hpp"

#ifndef QILIN_LAUNCHER_VERSION
#define QILIN_LAUNCHER_VERSION "unknown"
#endif

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

// "kit/game.txt", or a game of several's "kit/games/<id>.txt": for messages.
std::string definition_name(const Kit& kit) { return kit.one_of_several() ? "kit/games/" + show(kit.definition.filename()) : "kit/game.txt"; }

constexpr const char* kSeeLog = " The details are in build.log (Show build.log opens it).";
// A file just made that another program has open: a virus scanner reads each new program first.
constexpr const char* kHeld =
#if defined(_WIN32)
    " Another program is holding it, most often an antivirus that is still reading it: wait a moment, then try again. What was compiled is kept.";
#else
    "";
#endif
constexpr const char* kTaken = " An antivirus has probably taken it: in its settings, leave this folder alone, then try again.";

// A game.txt command as a Command: the program first (a relative one is in
// the kit), run in work/.
std::expected<Command, std::string> kit_command(const Kit& kit, std::string_view text, const fs::path& input, const fs::path& out) {
    const auto words = expand_command(kit, text, input);
    if (!words) return std::unexpected(words.error());
    fs::path exe = from_utf8(words->front());
    if (exe.is_relative()) exe = kit.kit / exe;
    return for_build(tool(exe, {words->begin() + 1, words->end()}, kit.work, out));
}

std::string hash_text(std::string_view text) {
    return sha256_hex(text);
}

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// Every regular file under root, by portable relative name, sorted.
using FileList = std::vector<std::pair<std::string, fs::path>>;
std::expected<FileList, std::string> files_under(const fs::path& root, bool optional = false, bool recursive = true) {
    if (optional && root.empty()) return FileList{};
    const fs::path native = long_path(root);
    FileList out;
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(native, ec);
    if (optional && ec == std::errc::no_such_file_or_directory) return out;
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (!recursive) it.disable_recursion_pending();
        const auto status = it->status(ec);
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
        if (ec) break;
        if (!fs::is_regular_file(status)) continue;
        out.emplace_back(generic_name(it->path().lexically_relative(native)), it->path());
    }
    if (ec) return std::unexpected("Can't list " + show(root) + ": " + ec.message() + ".");
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

FileDigests::FileDigests(fs::path file, bool reuse) : file_(std::move(file)), reuse_(reuse) {
    const auto text = read_file(file_, 16 * 1024 * 1024);
    if (!text) return;
    for (std::string_view rest = *text; !rest.empty();) {
        const size_t end = std::min(rest.find('\n'), rest.size());
        const std::string_view line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        const size_t tab = line.find('\t');
        if (tab == 64 && tab + 1 < line.size() && std::ranges::all_of(line.substr(0, tab), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }))
            known_.emplace(line.substr(tab + 1), line.substr(0, tab));
    }
}

std::expected<std::string, std::string> FileDigests::digest(const fs::path& path, const std::atomic<bool>* cancel, std::atomic<std::uint64_t>* read) {
    std::error_code ec;
    const auto known = [&](const std::string& digest) {
        if (const auto size = read ? fs::file_size(long_path(path), ec) : 0; read && !ec) *read += size;
        return digest;
    };
    const auto absolute = fs::absolute(path, ec);
    const auto before = ec ? std::nullopt : file_stamp(path);
    const std::string key = before ? show(absolute) + "|" + before->key : std::string();
    // Where there is no stamp (a cloud folder's file, some network drives): for as long as this object lasts,
    // a build, its size and write time. The next start reads it again whatever they say, so what
    // hid behind them only means another build then.
    const auto size = before || ec ? 0 : fs::file_size(long_path(path), ec);
    const auto written = before || ec ? fs::file_time_type{} : fs::last_write_time(long_path(path), ec);
    std::string plain;
    if (!before && !ec) plain = show(absolute) + "|" + std::to_string(size) + "|" + file_timestamp(written.time_since_epoch());
    if (const auto it = this_run_.find(plain); it != this_run_.end()) return known(it->second);
    if (!key.empty() && key.find('\n') == std::string::npos) {
        if (const auto it = used_.find(key); it != used_.end()) return known(it->second);
        if (const auto it = known_.find(key); reuse_ && it != known_.end()) {
            used_.emplace(key, it->second);
            return known(it->second);
        }
    }
    auto digest = sha256_file(path, cancel, read);
    if (digest && !plain.empty() && written + std::chrono::seconds(4) < fs::file_time_type::clock::now()) {
        std::error_code gone;
        if (fs::file_size(long_path(path), gone) == size && !gone && fs::last_write_time(long_path(path), gone) == written && !gone)
            this_run_.emplace(plain, *digest);
    }
    if (!digest || key.empty() || key.find('\n') != std::string::npos) return digest;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto after = file_stamp(path);
    if (before && after && after->key == before->key && before->newest + 2 < now) used_.emplace(key, *digest);
    return digest;
}

void FileDigests::save() const {
    // What was used, and of the rest what still names a file not used now
    // (a check that stopped early keeps what it didn't get to).
    const auto path_of = [](std::string_view key) { return key.substr(0, key.rfind('|')); };
    std::set<std::string_view> used_paths;
    for (const auto& entry : used_) used_paths.insert(path_of(entry.first));
    auto keep = used_;
    for (const auto& [key, digest] : known_) {
        std::error_code ec;
        if (!used_paths.contains(path_of(key)) && fs::is_regular_file(long_path(from_utf8(path_of(key))), ec)) keep.emplace(key, digest);
    }
    if (keep == known_) return;
    std::string text;
    for (const auto& [key, digest] : keep) text += digest + "\t" + key + "\n";
    std::error_code ec;
    fs::create_directories(long_path(file_.parent_path()), ec);
    (void)write_file(file_, text);
}

namespace {

bool is_sheet(const fs::path& input) {
    const auto extension = lower(show(input.extension()));
    return extension == ".cue" || extension == ".gdi";
}

// `by_place`: a .cue or .gdi as the launchers before 47 knew it, by its own full path and its tracks'.
// Whether `name` ("PS3_GAME/USRDIR/EBOOT.elf") is one of game.txt's input_program: by its last part, in any case.
bool of_the_program(std::string_view name, std::span<const std::string> program) {
    const std::string last = lower(std::string(name.substr(name.rfind('/') + 1)));
    return std::ranges::any_of(program, [&](const std::string& one) { return lower(one) == last; });
}

// `program`: input_program's names; a folder with none of them counts whole.
std::expected<std::string, std::string> input_identity_of(const fs::path& input, const std::atomic<bool>* cancel, FileDigests* digests,
                                                          std::atomic<std::uint64_t>* read, std::string_view parent_set, bool by_place,
                                                          std::span<const std::string> program) {
    if (input.empty()) return std::unexpected("No build input was specified.");
    std::error_code ec;
    // (An input is known by what is in it, not by where it is: moved, nothing is made again.)
    auto root = fs::weakly_canonical(long_path(input), ec);
    // (A drive that can't say a file's final path, as some RAM disks and network drives: its path as it was given.)
    if (std::error_code there; ec && fs::exists(long_path(input), there)) root = long_path(fs::absolute(input, ec).lexically_normal());
    if (ec) return std::unexpected("Can't resolve " + show(input) + ": " + ec.message() + ".");
    const auto status = fs::status(long_path(root), ec);
    if (ec) return std::unexpected("Can't inspect " + show(input) + ": " + ec.message() + ".");
    Sha256 fingerprint;
    const auto add_digest = [&](std::string_view name, std::string_view digest) {
        fingerprint.add(hash_text(name));
        fingerprint.add(digest);
    };
    const auto add_file = [&](std::string_view name, const fs::path& path) -> std::expected<void, std::string> {
        const auto digest = digests ? digests->digest(path, cancel, read) : sha256_file(path, cancel, read);
        if (!digest) return std::unexpected(digest.error());
        add_digest(name, *digest);
        return {};
    };
    if (fs::is_regular_file(status)) {
        if (is_sheet(input)) {
            if (by_place) fingerprint.add(hash_text(show(root)));
            const auto descriptor = read_file(root, 1 << 20);
            if (!descriptor) return std::unexpected("Can't read " + show(input) + ": " + descriptor.error() + ".");
            const auto files = disc_files(show(input.filename()), *descriptor, DiscFileMode::local_paths);
            if (!files) return std::unexpected("Can't list tracks in " + show(input) + ": " + files.error() + ".");
            add_digest({}, hash_text(*descriptor));
            // The disc reader resolves tracks beside the selected descriptor,
            // including when that descriptor is itself a symbolic link.
            const auto directory = fs::absolute(input, ec).parent_path();
            if (ec) return std::unexpected("Can't resolve " + show(input) + ": " + ec.message() + ".");
            for (std::size_t i = 1; i < files->size(); ++i) {
                const auto resolved = resolve_disc_track_reference(long_path(directory), (*files)[i]);
                if (!resolved) return std::unexpected(resolved.error());
                // (By the sheet's own name for it. Before: its full path, and every game built from a sheet on a
                // USB drive that got another letter was compiled again.)
                if (auto added = add_file(by_place ? show(plain_path(*resolved)) : (*files)[i], *resolved); !added) return std::unexpected(added.error());
            }
        } else if (auto added = add_file({}, root); !added) {
            return std::unexpected(added.error());
        }
    } else if (fs::is_directory(status)) {
        const auto files = files_under(root);
        if (!files) return std::unexpected(files.error());
        // (Not a browser's own files: Finder opening the folder after a build had it built again, and
        // one written during a build failed it as "the build input changed".)
        const bool only_program = std::ranges::any_of(*files, [&](const auto& file) { return of_the_program(file.first, program); });
        if (only_program) fingerprint.add(hash_text("input_program"));  // (never the same as a whole folder's)
        for (const auto& [name, path] : *files)
            if (browser_clutter(path) || (only_program && !of_the_program(name, program))) continue;
            else if (auto added = add_file(name, path); !added) return std::unexpected(added.error());
        if (const fs::path parent = input_parent_folder(parent_set, plain_path(input)); !parent.empty()) {
            const auto shared = files_under(parent, false, false);
            if (!shared) return std::unexpected(shared.error());
            for (const auto& [name, path] : *shared)
                if (browser_clutter(path)) continue;
                else if (auto added = add_file("../" + std::string(parent_set) + "/" + name, path); !added) return std::unexpected(added.error());
        }
    } else {
        return std::unexpected(show(input) + " is not a file or folder.");
    }
    return fingerprint.hex();
}

// Whether `recorded`, built-with.txt's, is what `input` is now.
bool is_recorded_input(std::string_view recorded, const fs::path& input, const std::atomic<bool>* cancel, FileDigests& digests,
                       std::string_view parent_set, std::span<const std::string> program, std::atomic<std::uint64_t>* read = nullptr) {
    const auto now = input_identity_of(input, cancel, &digests, read, parent_set, false, program);
    if (!now) return false;
    if (*now == recorded) return true;
    if (!is_sheet(input)) return false;
    const auto earlier = input_identity_of(input, cancel, &digests, nullptr, parent_set, true, program);  // (its digests are there already)
    return earlier && *earlier == recorded;
}

// How much of a folder input_identity_of reads (the parent set's aside: kilobytes), for the bar; 0 for a file.
std::uint64_t input_bytes(const fs::path& input, std::span<const std::string> program) {
    std::error_code ec;
    if (!fs::is_directory(long_path(input), ec)) return 0;
    if (!program.empty())
        if (const auto files = files_under(input)) {
            std::uint64_t bytes = 0;
            bool any = false;
            for (const auto& [name, path] : *files)
                if (of_the_program(name, program)) {
                    any = true;
                    if (const auto size = fs::file_size(path, ec); !ec) bytes += size;
                }
            if (any) return bytes;
        }
    return folder_size(input);
}

}  // namespace

std::expected<std::string, std::string> build_input_identity(const fs::path& input, const std::atomic<bool>* cancel, FileDigests* digests,
                                                             std::atomic<std::uint64_t>* read, std::string_view parent_set) {
    return input_identity_of(input, cancel, digests, read, parent_set, false, {});
}

std::expected<std::string, std::string> build_input_identity(const fs::path& input, const std::atomic<bool>* cancel, FileDigests* digests,
                                                             std::atomic<std::uint64_t>* read, std::string_view parent_set,
                                                             std::span<const std::string> program) {
    return input_identity_of(input, cancel, digests, read, parent_set, false, program);
}

std::string unreadable_kit_file(const fs::path& path, std::string_view why) {
    std::error_code ec;
    if (fs::status(long_path(path), ec).type() == fs::file_type::not_found) return "This download is incomplete: " + std::string(why) + ". Unpack it again.";
#if defined(_WIN32)
    const bool held = !read_refused(path);
#else
    const bool held = false;  // (nothing keeps a file to itself there)
#endif
    if (!held)
        return "Can't read " + show(path) + ", though it is there: this account may not read it, or its drive has a fault. Unpack the download again, "
               "into a folder of your own.";
    return "Can't read " + show(path) + ", though it is there: another program is probably holding it, most often an antivirus that is still reading it. "
           "Wait a moment, then try again.";
}

std::string_view launcher_version() { return QILIN_LAUNCHER_VERSION; }

namespace {

struct BuildStamp {
    std::string_view kit, input, executable;
    bool by_program = false;  // `input` is of a kit with input_program
};
constexpr std::string_view kByProgram = "input_program";

BuildStamp parse_build_stamp(std::string_view text) {
    const auto line = [&] {
        const auto end = std::min(text.find('\n'), text.size());
        const auto value = trim(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        return value;
    };
    return {line(), line(), line(), line() == kByProgram};
}

bool nonempty_file(const fs::path& path) {
    const auto native = long_path(path);
    std::error_code ec;
    if (!fs::is_regular_file(native, ec)) return false;
    const auto size = fs::file_size(native, ec);
    return !ec && size > 0;
}

// On Windows a file just written can be held open for a moment by another
// program (an antivirus or the search indexer reading it, a backup tool),
// and while it is, removing or replacing it fails. Such a step is tried
// again for up to two seconds; a file held for longer still fails. Elsewhere
// an open file doesn't stop either, so one try is all there is.
// (`patience`: longer for the finished game, a large new program that a scanner reads whole.)
constexpr std::chrono::seconds kGamePatience{10};
template <class Step>
bool settled(Step step, const std::atomic<bool>& cancel, [[maybe_unused]] std::chrono::seconds patience = std::chrono::seconds(2)) {
#if defined(_WIN32)
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + patience;
    for (auto pause = 10ms;; pause = std::min(pause * 2, std::chrono::milliseconds(200))) {
        if (step()) return true;
        if (cancel || std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(pause);
    }
#else
    (void)cancel;
    return step();
#endif
}

bool word_character(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

// A file the compiler may be told to read, and what it names to be read itself.
struct Includable {
    std::string label{};  // "include/qilin/rt/cpu.hpp"
    fs::path path{};
    bool library = false;              // the toolchain's: its contents are in every key already
    bool beyond = false;               // in no folder of the kit's, the recompiler's or the toolchain's
    std::string digest{};              // once it is needed
    std::vector<std::size_t> reads{};  // the files it may include (with `read`)
    bool read = false, told = true;    // not told: its text doesn't say what it includes
    std::vector<std::size_t> mentions{};  // the files whose names stand in its text, in any way (with `searched`)
    bool searched = false;
};

// Flags that name files to read, or change what an #include means: then every file counts.
bool reads_more_than_includes(std::string_view flag) {
    return std::ranges::any_of(std::array<std::string_view, 10>{"-include", "--include", "-imacros", "--imacros", "-fmodule", "-fplugin", "-X", "-Wp,", "-ivfsoverlay", "@"},
                               [&](std::string_view start) { return flag.starts_with(start) && !flag.starts_with("--include-directory"); });
}

// Flags that name a folder to look for headers in, in the next argument or joined to it.
constexpr std::string_view kIncludeFolderFlags[] = {"-internal-externc-isystem", "-stdlib++-isystem", "--include-directory", "-internal-isystem",
                                                    "-isystem-after", "-cxx-isystem", "-idirafter", "-isystem", "-iquote", "-I"};

// The arguments as the compiler takes them: a response file's (@file) in its place, and those handed on (-Xclang, -Wp,).
std::vector<std::string> whole_arguments(const std::vector<std::string>& given, const fs::path& cwd, int deep = 0) {
    std::vector<std::string> out;
    for (const std::string& arg : given) {
        if (arg == "-Xclang" || arg == "-Xpreprocessor") continue;
        if (arg.starts_with("-Wp,")) {
            for (std::size_t at = 4; at <= arg.size();) {
                const std::size_t end = std::min(arg.find(',', at), arg.size());
                out.push_back(arg.substr(at, end - at));
                at = end + 1;
            }
            continue;
        }
        out.push_back(arg);
        if (!arg.starts_with('@') || deep > 4) continue;
        std::vector<std::string> words;
        std::string word;
        for (const char c : read_file(cwd / from_utf8(arg.substr(1))).value_or("") + "\n")
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                if (!word.empty()) words.push_back(std::exchange(word, {}));
            } else if (c != '"' && c != '\'') {
                word += c;
            }
        for (std::string& more : whole_arguments(words, cwd, deep + 1)) out.push_back(std::move(more));
    }
    return out;
}

// Every piece of a text that could be a file's name: in quotes, in angle brackets, or a path with "..". For a text
// that doesn't say what it includes (by a macro): the macro's value stands somewhere as one of these.
std::set<std::string> path_like(std::string_view text) {
    std::set<std::string> out;
    const auto add = [&](std::string_view piece) {
        if (piece.empty() || piece.size() > 1024) return;
        std::string path(piece);
        std::ranges::replace(path, '\\', '/');
        while (path.ends_with('/')) path.pop_back();
        if (!path.empty()) out.insert(std::move(path));
    };
    for (std::size_t at = text.find_first_of("\"<"); at != std::string_view::npos; at = text.find_first_of("\"<", at + 1)) {
        const std::size_t end = text.find_first_of(text[at] == '"' ? std::string_view("\"\n") : std::string_view(">\n ,(;"), at + 1);
        if (end != std::string_view::npos && (text[end] == '"' || text[end] == '>')) add(text.substr(at + 1, end - at - 1));
    }
    constexpr std::string_view edges = " \t\r\n\v\f\"'<>(),;";
    for (std::size_t at = text.find(".."); at != std::string_view::npos; at = text.find("..", at + 2)) {
        const std::size_t start = text.find_last_of(edges, at), end = text.find_first_of(edges, at);
        add(text.substr(start == std::string_view::npos ? 0 : start + 1, (end == std::string_view::npos ? text.size() : end) - (start == std::string_view::npos ? 0 : start + 1)));
    }
    return out;
}

// The parts of a C++ text that are comments, or strings (with `strings`).
std::vector<std::pair<std::size_t, std::size_t>> set_aside(std::string_view text, bool strings) {
    std::vector<std::pair<std::size_t, std::size_t>> out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const auto ends = [&](std::string_view mark) { const auto end = text.find(mark, at); return end == std::string_view::npos ? text.size() : end + mark.size(); };
        if (text.substr(at).starts_with("//")) {
            out.emplace_back(start, at = ends("\n"));
        } else if (text.substr(at).starts_with("/*")) {
            at += 2;
            out.emplace_back(start, at = ends("*/"));
        } else if (text[at] == '"' && at > 0 && text[at - 1] == 'R') {
            const std::size_t open = text.find('(', at);
            if (open == std::string_view::npos) return out;
            at = ends(")" + std::string(text.substr(start + 1, open - start - 1)) + "\"");
            if (strings) out.emplace_back(start, at);
        } else if (text[at] == '"' || (text[at] == '\'' && (at == 0 || !word_character(text[at - 1])))) {
            const char quote = text[at++];
            while (at < text.size() && text[at] != quote && text[at] != '\n') at += text[at] == '\\' ? 2 : 1;
            at = std::min(at + 1, text.size());
            if (strings) out.emplace_back(start, at);
        } else {
            ++at;
        }
    }
    return out;
}

// What the compiler says of itself, without where the toolchain lies ("InstalledDir: D:/Games/.../toolchain/bin"): a
// download moved, renamed or unpacked beside the last one had everything compiled again. A file it reads from
// elsewhere (a configuration file of the player's) stays named.
std::string without_place(std::string text, const fs::path& toolchain) {
    std::error_code ec;
    std::string place = generic_name(fs::absolute(toolchain, ec).lexically_normal());
    std::ranges::replace(text, '\\', '/');
#if defined(_WIN32)
    text = lower(std::move(text)), place = lower(std::move(place));
#endif
    if (!ec && !place.empty())
        for (std::size_t at = text.find(place); at != std::string::npos; at = text.find(place, at)) text.replace(at, place.size(), "{toolchain}");
    return text;
}

// The toolchain's files by what is in them. They were known by their write times, and the same download unpacked by
// another program (the Explorer, then this launcher's update) has others: the whole game was compiled again. Read
// whole once for each toolchain, on every processor: `memory` remembers the answer for as long as no file's stamp
// (or, on a drive without them, size and write time) is another.
std::expected<std::string, std::string> toolchain_identity(const fs::path& toolchain, const fs::path& memory, const std::atomic<bool>& cancel) {
    auto tools = files_under(toolchain);
    if (!tools) return std::unexpected(tools.error());
    std::erase_if(*tools, [](const auto& file) { return browser_clutter(file.second); });
    const auto on_every_processor = [&](const auto& one) {
        std::atomic<std::size_t> next{0};
        const auto work = [&] {
            for (std::size_t i; !cancel && (i = next++) < tools->size();) one(i);
        };
        std::vector<std::thread> pool;
        try {
            for (unsigned n = std::min(usable_processors(), 16u); pool.size() + 1 < n;) pool.emplace_back(work);
        } catch (const std::system_error&) {  // (then those there are)
        }
        work();
        for (std::thread& t : pool) t.join();
    };
    std::int64_t newest = 0;
    const auto list = [&] {
        std::vector<std::optional<FileStamp>> stamps(tools->size());
        on_every_processor([&](std::size_t i) { stamps[i] = file_stamp((*tools)[i].second); });
        std::string listing;
        for (std::size_t i = 0; i < stamps.size(); ++i) {
            if (!stamps[i]) return std::string();  // (not known by its stamp: read at each build)
            newest = std::max(newest, stamps[i]->newest);
            listing += (*tools)[i].first + "|" + stamps[i]->key + "\n";
        }
        return hash_text(listing);
    };
    const std::string before = list();
    const auto remembered = read_file(memory, 4096);
    if (remembered && !before.empty() && remembered->size() == 130 && remembered->starts_with(before + " ") && remembered->back() == '\n')
        return remembered->substr(65, 64);
    std::vector<std::expected<std::string, std::string>> digests(tools->size());
    on_every_processor([&](std::size_t i) { digests[i] = sha256_file((*tools)[i].second, &cancel); });
    if (cancel) return std::unexpected(std::string("The build was stopped."));
    std::string contents;
    for (std::size_t i = 0; i < digests.size(); ++i) {
        if (!digests[i]) return std::unexpected(unreadable_kit_file((*tools)[i].second, digests[i].error()));
        contents += (*tools)[i].first + "|" + *digests[i] + "\n";
    }
    const std::string identity = hash_text(contents);
    // (As FileDigests: not one changed while it was read, or within the change time's resolution before.)
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (!before.empty() && list() == before && newest + 2 < now) {
        std::error_code ec;
        fs::create_directories(long_path(memory.parent_path()), ec);
        (void)write_file(memory, before + " " + identity + "\n");
    }
    return identity;
}

// The cache stores the digest and object together so a writer publishes both
// in one rename. The digest also covers the key to detect misplaced records.
std::string unique_suffix();

bool stream_object(std::istream& input, std::ostream& output, Sha256& checksum, const std::atomic<bool>& cancel) {
    std::array<char, 65536> buffer;
    bool nonempty = false;
    for (;;) {
        if (cancel) return false;
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (input.bad() || (input.fail() && !input.eof())) return false;
        if (count > 0) {
            nonempty = true;
            checksum.add(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
            if (!output.write(buffer.data(), count)) return false;
        }
        if (input.eof()) return nonempty;
    }
}

bool restore_cached_object(const fs::path& cached, const fs::path& object, std::string_view key,
                           const std::atomic<bool>& cancel) {
    if (!nonempty_file(cached)) return false;
    std::ifstream input(cached, std::ios::binary);
    std::array<char, 64> expected;
    if (!input.read(expected.data(), static_cast<std::streamsize>(expected.size()))) return false;
    const auto destination = long_path(object);
    auto staged = destination;
    staged += from_utf8("." + unique_suffix() + ".tmp");
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    Sha256 checksum;
    checksum.add(key);
    const bool verified = stream_object(input, output, checksum, cancel) &&
                          checksum.hex() == std::string_view(expected.data(), expected.size());
    output.close();
    if (verified && !output.fail() && !cancel && settled([&] { return rename_over(staged, destination).has_value(); }, cancel))
        return true;
    std::error_code ignored;
    fs::remove(staged, ignored);
    return false;
}

bool write_cached_object(const fs::path& object, const fs::path& staged, std::string_view key,
                         const std::atomic<bool>& cancel) {
    std::ifstream input(long_path(object), std::ios::binary);
    if (!input) return false;
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    if (!output.seekp(64)) return false;
    Sha256 checksum;
    checksum.add(key);
    if (!stream_object(input, output, checksum, cancel)) return false;
    // (A read that failed part-way ends like the file's end: half an object isn't cached with a good digest.)
    std::error_code ec;
    if (const auto size = fs::file_size(long_path(object), ec); ec || output.tellp() != static_cast<std::streamoff>(size) + 64) return false;
    output.seekp(0);
    output << checksum.hex();
    output.close();
    return !output.fail();
}

unsigned memory_job_limit(unsigned jobs, std::uint64_t available, std::uint64_t estimate_mb) {
    constexpr auto maximum_mb = UINT64_MAX >> 20;
    const auto each = std::clamp<std::uint64_t>(estimate_mb, 1, maximum_mb) << 20;
    return static_cast<unsigned>(std::clamp<std::uint64_t>(available / each, 1, jobs));
}

// How many compilers may run at once, now that `finished` of them (the
// largest files' first) have shown what they need: game.txt's figure is a
// guess for the worst, and on a computer with little memory it left most of
// the cores idle. Never fewer than that guess gave (`fit`); a quarter more
// than the most seen is kept for each, and the first full set must be done.
unsigned measured_job_limit(unsigned jobs, unsigned fit, std::size_t finished, std::uint64_t available, std::uint64_t peak) {
    if (finished < fit || !peak || !available) return fit;
    const std::uint64_t each = std::max<std::uint64_t>(peak + peak / 4, std::uint64_t{64} << 20);
    return static_cast<unsigned>(std::clamp<std::uint64_t>(available / each, fit, jobs));
}

// "1 min 20 s" since `start` (awake_ms), for the log.
std::string took(std::int64_t start) {
    const std::int64_t seconds = (awake_ms() - start + 500) / 1000;
    return (seconds >= 60 ? std::to_string(seconds / 60) + " min " : std::string()) + std::to_string(seconds % 60) + " s";
}

// This process and thread: two launchers may share one object cache (two
// download folders of one game, with the per-user data folder), and thread
// ids are only unique within a process.
std::string unique_suffix() {
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    return std::to_string(pid) + "-" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

}  // namespace

std::optional<double> BuildProgress::time_left() const {
    if (stage != Stage::Compiling || !compile_started) return std::nullopt;
    return compile_time_left(compiled_bytes, compile_bytes, static_cast<double>(compiler_ms) / 1000.0, compilers,
                             static_cast<double>(awake_ms() - compile_started) / 1000.0);
}

std::uintmax_t folder_size(const fs::path& root) {
    std::uintmax_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(long_path(root), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file_error;
        if (!it->is_regular_file(file_error)) continue;
        const auto size = it->file_size(file_error);
        if (!file_error) total += size;
    }
    return total;
}

namespace {
// The home folder's path left out, the account's name with it: "Show
// build.log" opens the file itself, and players attach it as it is.
std::string for_the_log(std::string text) {
    static const ProfileRedaction privacy;
    privacy.redact(text);
    return text;
}
}  // namespace

std::string error_lines(std::string_view printed, std::size_t most) {
    std::vector<std::string_view> lines;
    std::optional<std::size_t> first;
    while (!printed.empty()) {
        const std::size_t end = std::min(printed.find('\n'), printed.size());
        std::string_view line = printed.substr(0, end);
        printed.remove_prefix(std::min(end + 1, printed.size()));
        while (line.ends_with('\r') || line.ends_with(' ')) line.remove_suffix(1);
        if (line.empty()) continue;
        if (!first && lower(std::string(line)).contains("error")) first = lines.size();
        lines.push_back(line);
    }
    std::size_t at = first.value_or(lines.size() > most ? lines.size() - most : 0);
    std::string out;
    for (std::size_t n = 0; at < lines.size() && n < most; ++at, ++n) {
        std::size_t keep = std::min<std::size_t>(lines[at].size(), 400);
        while (keep < lines[at].size() && keep > 0 && (static_cast<unsigned char>(lines[at][keep]) & 0xC0) == 0x80) --keep;  // (a whole letter)
        out += (out.empty() ? "" : "\n") + std::string(lines[at].substr(0, keep));
    }
    return out;
}

namespace {
// The same of a tool's own log file, before BuildLog::tool takes it away: its first 4 MiB, without the home folder's path.
std::string cause_in(const fs::path& output) {
    std::ifstream in(long_path(output), std::ios::binary);
    std::string text(in ? std::size_t{4} << 20 : 0, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    return for_the_log(error_lines(text));
}
}  // namespace

std::string failure_report(const Kit& kit, const std::string& error, const BuildProgress& progress) {
    std::string text;
    if (!progress.cause.empty()) text = progress.cause + "\n";
    text += error;
    if (!progress.cause.empty()) text += " It said: " + progress.cause.substr(0, progress.cause.find('\n'));
    std::error_code ec;
    if (fs::exists(long_path(kit.build_log()), ec)) text += " (build.log: " + show(kit.build_log()) + ")";
    return text;
}

void BuildLog::line(std::string_view text) {
    const std::string shown = for_the_log(std::string(text));
    const std::lock_guard lock(mutex_);
    file_ << shown << "\r\n";
    file_.flush();
}

void BuildLog::tool(const Command& command, const fs::path& output, std::string_view result) {
    const std::string text = for_the_log("> " + describe_command(command));
    // At most its first 4 MiB (a compiler's first errors are what matter): a
    // tool that prints gigabytes would otherwise be read into memory whole.
    constexpr std::size_t kMost = std::size_t{4} << 20;
    std::string printed;
    std::uintmax_t more = 0;
    // (Through long_path, as the tool wrote it: a compiler's errors past 260 characters were
    // left out of build.log, and its compile-N.log was never removed.)
    const fs::path output_path = long_path(output);
    {
        std::ifstream in(output_path, std::ios::binary);
        if (in) {
            printed.resize(kMost);
            in.read(printed.data(), static_cast<std::streamsize>(kMost));
            printed.resize(static_cast<std::size_t>(in.gcount()));
            std::error_code size_ec;
            const std::uintmax_t size = fs::file_size(output_path, size_ec);
            if (!size_ec && size > printed.size()) more = size - printed.size();
        }
    }
    std::error_code ec;
    fs::remove(output_path, ec);
    printed = for_the_log(std::move(printed));
    const std::string ended = for_the_log(std::string(result));
    const std::lock_guard lock(mutex_);
    file_ << text << "\r\n";
    if (!printed.empty()) {
        file_ << printed;
        if (printed.back() != '\n') file_ << "\r\n";
    }
    if (more) file_ << "(" << more << " more bytes of its output left out)\r\n";
    if (!ended.empty()) file_ << "(" << ended << ")\r\n";
    file_.flush();
}

// The newest `keep` bytes of cached objects stay; the rest (and any
// half-written leftovers) go.
void trim_cache(const fs::path& cache_folder, std::uintmax_t keep) {
    const fs::path cache = long_path(cache_folder);
    struct Entry {
        fs::path path;
        fs::file_time_type time;
        std::uintmax_t size;
    };
    std::vector<Entry> entries;
    std::error_code ec;
    for (fs::directory_iterator it(cache, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) continue;
        const fs::path& p = it->path();
        if (p.extension() != ".o") {
            // The compiler cache's temporary names are "<key>.o.<pid>-<thread>.tmp".
            if (p.extension() != ".tmp" || p.stem().stem().extension() != ".o") continue;
            std::error_code age;
            const auto modified = it->last_write_time(age);
            if (!age && modified < fs::file_time_type::clock::now() - std::chrono::hours(24)) fs::remove(p, age);
            continue;
        }
        std::error_code metadata_error;
        const auto modified = it->last_write_time(metadata_error);
        if (metadata_error) continue;
        const auto bytes = it->file_size(metadata_error);
        if (!metadata_error) entries.push_back({p, modified, bytes});
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.time != b.time ? a.time > b.time : a.path < b.path;
    });
    for (const Entry& e : entries) {
        if (e.size == 0 || e.size > keep) fs::remove(e.path, ec);
        else keep -= e.size;
    }
}

std::string show_bytes(std::uintmax_t bytes) {
    char text[32];
    if (bytes >= (1ull << 30)) std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(bytes) / (1ull << 30));
    else if (bytes >= (1ull << 20)) std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / (1ull << 20));
    else std::snprintf(text, sizeof text, "%.0f KB", std::ceil(static_cast<double>(bytes) / 1024));  // (a little isn't "0 MB")
    return text;
}

// "drive C:" or "the disk holding <folder>", and what to do there, for messages about room.
std::string disk_of(const fs::path& work) {
#if defined(_WIN32)
    return "drive " + show(work.root_name().empty() ? work.root_path() : work.root_name());
#else
    return "the disk holding " + show(work);
#endif
}
std::string cache_note(const Kit& kit, const BuildProgress& progress) {
    if (progress.uncached == 0) return {};
    // (The cache is often on another drive than the download: the data folder's, which nobody is told is full.)
    return "Its compiled files couldn't all be kept in " + show(kit.cache()) + " (" + disk_of(kit.cache()) + " has " + show_bytes(room_at(kit.cache())) +
           " free), so the next update builds slowly again.";
}
const char* make_room_advice() {
#if defined(_WIN32)
    return "Free some space there (or move this folder to another drive), then try again.";
#else
    return "Free some space there, then try again.";
#endif
}

// When a step failed because the disk filled up (its log says so, or almost nothing is left
// where it writes): " The disk is full: ..." to add to the failure, else "". The space is
// checked once at the start, but other programs, or a bigger build than expected, can use it up.
std::string disk_full_note(const fs::path& work, const fs::path& tool_log) {
    std::string said = tail(tool_log, 40);
    for (char& c : said) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool log_says = said.find("no space left on device") != std::string::npos || said.find("not enough space on the disk") != std::string::npos ||
                          said.find("disk quota exceeded") != std::string::npos || said.find("enospc") != std::string::npos;
    const std::uintmax_t left = room_at(work);
    const bool nearly_none = left < (std::uintmax_t{64} << 20);
    if (!log_says && !nearly_none) return {};
    // The tool's temporary files can be on another drive than the build's, and that be the full one:
    // the player was told to make room on a drive with fifty gigabytes free.
    if (!nearly_none) {
        std::error_code none;
        const fs::path temporary = fs::temp_directory_path(none);
        if (const std::uintmax_t there = none ? UINTMAX_MAX : room_at(temporary); there < (std::uintmax_t{64} << 20))
            return " The disk is full: " + disk_of(temporary) + " has " + show_bytes(there) + " free. Free some space there, then try again.";
    }
    return " The disk is full: " + disk_of(work) + " has " + (left == UINTMAX_MAX ? std::string("almost nothing") : show_bytes(left)) + " free. " +
           make_room_advice();
}

// Whether a compiler that failed ran out of memory: its log says so (Clang's
// and GCC's words, or their report of the system killing a part of them), or
// how it ended does (SIGKILL; Windows: no quota or commit left).
constexpr const char* kNoMemory = " This computer ran out of memory: close other programs, then try again.";
bool out_of_memory(const fs::path& tool_log, unsigned long code) {
#if defined(_WIN32)
    if (code == 0xC0000017ul || code == 0xC000012Dul) return true;
#else
    if (code == 128 + 9) return true;
#endif
    std::string said = tail(tool_log, 40);
    for (char& c : said) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return std::ranges::any_of(std::array{"out of memory", "outofmemory", "bad_alloc", "cannot allocate memory", "not enough memory",
                                          "paging file is too small", "execute command: killed", "killed signal terminated"},
                               [&](const char* words) { return said.contains(words); });
}

// Whether what stopped a tool was a file in another program's hands (a virus scanner's, an indexer's):
// for a moment, mostly, so the same is worth one more try.
bool held_elsewhere(const fs::path& tool_log) {
    const std::string said = lower(tail(tool_log, 40));
    return std::ranges::any_of(std::array{"permission denied", "access is denied", "being used by another process"},
                               [&](const char* words) { return said.contains(words); });
}

// Whether a program ended by a crash, not by its own word.
bool crashed(unsigned long code) {
#if defined(_WIN32)
    return code >= 0xC0000000ul;
#else
    return code > 128 && code != 128 + 9 && code != 128 + 15;
#endif
}

// The disc can't be read (any more) while the game is built from it: why, and what to do.
std::string unreadable_input(const Kit& kit, std::string_view why) {
    while (why.ends_with('.')) why.remove_suffix(1);
    return "Can't read the whole " + kit.input_noun + " (" + std::string(why) + "). If its drive was taken out, connect it again and try again; else choose your " +
           kit.input_noun + " again.";
}

// The download itself is out of reach (it is on a stick that was pulled, a network drive that went):
// said as that, where each step would call it by what it missed first ("The compiler doesn't start").
std::string kit_gone_note(const Kit& kit) {
    std::error_code ec;
    if (fs::exists(long_path(kit.kit), ec)) return {};
    return "This download's folder can't be reached any more (" + show(kit.kit) + "). If it is on a drive that was taken out, connect it again, then try "
           "again: what was compiled is kept.";
}

std::expected<std::string, std::string> build_identity(const Kit& kit, const std::atomic<bool>* cancel) {
    // What the link reads (the library, the flags), what decides the lifted
    // code (qilin.exe), the compiler and headers, game.txt and this launcher.
    std::vector<std::pair<std::string, fs::path>> parts = {
        {"qilin.exe", kit.qilin()},
        {"game.txt", kit.kit / "game.txt"},
        {"build-flags.txt", kit.flags_file()},
        {"compiler", kit.compiler()},
        {"launcher", kit.launcher},
    };
    // A game of several: its own kit/games/<id>.txt too.
    if (kit.one_of_several()) parts.emplace_back("games/" + show(kit.definition.filename()), kit.definition);
    // A game's own runner archive (runner_lib): named apart, so a change to
    // another game's archive in lib/ still counts as the kit's.
    if (!kit.runner_lib.empty()) parts.emplace_back("runner_lib", kit.kit / from_utf8(kit.runner_lib));
    for (const char* directory : {"lib", "include"}) {
        auto files = files_under(kit.kit / directory, true);
        if (!files) return std::unexpected(files.error());
        for (auto& [rel, path] : *files)
            if (!browser_clutter(path)) parts.emplace_back(std::string(directory) + "/" + rel, std::move(path));  // (Finder's or Explorer's own: nothing the build reads)
    }
    // The kit's other tools the steps run (game.txt's {tool:NAME}, or a
    // program named by its path in the kit): a new one means a new build.
    for (std::size_t i = 0; i < kit.steps.size(); ++i) {
        const std::string& text = kit.steps[i];
        std::vector<fs::path> programs;
        for (std::size_t at = text.find("{tool:"); at != std::string::npos; at = text.find("{tool:", at + 1))
            if (const std::size_t close = text.find('}', at); close != std::string::npos) programs.push_back(kit.kit_tool(text.substr(at + 6, close - at - 6)));
        if (const auto words = expand_command(kit, text, "input")) {
            fs::path exe = from_utf8(words->front());
            if (exe.is_relative()) exe = kit.kit / exe;
            const std::string rel = show(exe.lexically_relative(kit.kit));
            std::error_code ec;
            if (!rel.empty() && !rel.starts_with("..") && fs::is_regular_file(long_path(exe), ec)) programs.push_back(exe);
        }
        for (const fs::path& p : programs)
            if (p != kit.qilin() && std::none_of(parts.begin(), parts.end(), [&](const auto& part) { return part.second == p; }))
                parts.emplace_back("step." + std::to_string(i + 1) + ":" + show(p.filename()), p);
    }

    // The files' hashes, remembered by path, size and time: hashing the
    // compiler and the library (a few hundred MB) at every start takes
    // seconds on a Raspberry Pi. A file whose size or time changed is read again.
    const fs::path remembered = kit.user / "file-hashes.txt";
    std::map<std::string, std::string, std::less<>> known;  // "path|size|time" -> hash
    if (const auto text = read_file(remembered, 4 * 1024 * 1024)) {
        for (std::string_view rest = *text; !rest.empty();) {
            const size_t end = std::min(rest.find('\n'), rest.size());
            const std::string_view line = rest.substr(0, end);
            rest.remove_prefix(std::min(end + 1, rest.size()));
            const size_t tab = line.find('\t');
            if (tab == 64 && std::ranges::all_of(line.substr(0, tab), [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                })) known.emplace(line.substr(tab + 1), line.substr(0, tab));
        }
    }
    std::string fresh;
    bool changed = false;
    std::string lines;
    for (const auto& [name, path] : parts) {
        std::error_code ec;
        const auto native = long_path(path);
        const auto size = fs::file_size(native, ec);
        const auto time = ec ? fs::file_time_type{} : fs::last_write_time(native, ec);
        if (ec) return std::unexpected("Can't inspect " + show(path) + ": " + ec.message());
        const auto absolute = fs::absolute(path, ec);
        if (ec) return std::unexpected("Can't resolve " + show(path) + ": " + ec.message());
        const std::string key = show(absolute) + "|" + std::to_string(size) + "|" + std::to_string(static_cast<long long>(time.time_since_epoch().count()));
        std::string hash;
        if (const auto it = known.find(key); it != known.end()) {
            hash = it->second;
        } else {
            const auto h = sha256_file(path, cancel);
            if (!h && cancel && *cancel) return h;
            if (!h) return std::unexpected(unreadable_kit_file(path, h.error()));
            hash = *h;
            changed = true;
        }
        fresh += hash + "\t" + key + "\n";
        lines += name + ":" + hash + "\n";
    }
    if (changed) (void)write_file(remembered, fresh);  // only what's here now: old folders' entries go
    return kit.version + " | " + cpu_identity() + " | " + hash_text(lines);
}

std::optional<std::string> built_with(const Kit& kit) {
    const auto text = read_file(kit.work / "built-with.txt", 8192);
    if (!text) return std::nullopt;
    const auto stamp = parse_build_stamp(*text);
    return std::string(stamp.kit);
}

bool up_to_date(const Kit& kit, const std::string& identity, const fs::path& input, const std::atomic<bool>* cancel, ReadingProgress* reading) {
    const auto recorded = read_file(kit.work / "built-with.txt", 8192);
    if (!recorded) return false;
    const auto stamp = parse_build_stamp(*recorded);
    if (stamp.kit != identity || stamp.executable.size() != 64) return false;
    // At every start and every Play: remembered digests, not gigabytes read again.
    FileDigests digests(kit.user / "input-hashes.txt");
    const auto executable = digests.digest(kit.game_exe(), cancel);
    bool current = executable && *executable == stamp.executable;
    if (current && !input.empty()) {
        if (reading) reading->total = input_bytes(input, kit.input_program);
        current = is_recorded_input(stamp.input, input, cancel, digests, kit.input_parent, kit.input_program, reading ? &reading->done : nullptr);
    }
    digests.save();
    return current;
}

bool built_from(const Kit& kit, const fs::path& input) {
    const auto recorded = read_file(kit.work / "built-with.txt", 8192);
    if (!recorded || input.empty()) return false;
    const auto stamp = parse_build_stamp(*recorded);
    if (stamp.input.size() != 64 || stamp.executable.size() != 64) return false;
    FileDigests digests(kit.user / "input-hashes.txt");
    const auto executable = digests.digest(kit.game_exe());
    bool same = executable && *executable == stamp.executable;
    if (same) {
        same = is_recorded_input(stamp.input, input, nullptr, digests, kit.input_parent, kit.input_program);
        // (Built before the kit said which files count: by the whole folder, whose digests are remembered.)
        if (!same && !kit.input_program.empty() && !stamp.by_program) same = is_recorded_input(stamp.input, input, nullptr, digests, kit.input_parent, {});
    }
    digests.save();
    return same;
}

std::optional<std::set<std::string>> included_names(std::string_view text, bool library) {
    // (A lone carriage return ends a line for some compilers, and a zero byte is a blank for them.)
    if (text.contains('\0')) return std::nullopt;
    for (std::size_t at = text.find('\r'); at != std::string_view::npos; at = text.find('\r', at + 1))
        if (at + 1 == text.size() || text[at + 1] != '\n') return std::nullopt;
    // Lines joined by a backslash first: a name or the word itself may be split over them.
    std::string joined;
    for (std::size_t at = text.find('\\'), from = 0;; at = text.find('\\', at + 1)) {
        if (at == std::string_view::npos) {
            if (from) text = joined.append(text.substr(from));
            break;
        }
        std::size_t end = at + 1;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r' || text[end] == '\v' || text[end] == '\f')) ++end;
        if (end >= text.size() || text[end] != '\n') continue;
        joined.append(text.substr(from, at - from));
        from = end + 1;
    }
    if (!library && (text.contains("?\?/") || text.contains("?\?="))) return std::nullopt;  // (trigraphs: a backslash, a #)
    // A place that doesn't say what it reads. The toolchain's own headers speak of includes in their comments and
    // errors, and every source reads those: there, such words are none.
    std::optional<std::vector<std::pair<std::size_t, std::size_t>>> comments, strings;
    const auto only_words = [&](std::size_t at, bool in_strings) {
        if (!library) return false;
        auto& parts = in_strings ? strings : comments;
        if (!parts) parts = set_aside(text, in_strings);
        const auto after = std::ranges::upper_bound(*parts, at, {}, &std::pair<std::size_t, std::size_t>::first);
        return after != parts->begin() && std::prev(after)->second > at;
    };
    std::set<std::string> names;
    // What stands before a place, blanks aside.
    const auto before = [&](std::size_t at) {
        while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t' || text[at - 1] == '\v' || text[at - 1] == '\f')) --at;
        return text.substr(0, at);
    };
    // #, %: or a comment's end before a word: it may be a directive. (A dot: the assembler's.)
    const auto directive = [&](std::size_t at) {
        const auto b = before(at);
        return b.ends_with('#') || b.ends_with("%:") || b.ends_with("*/") || b.ends_with('.');
    };
    // What a pragma makes of a name (another file's, a module's), a precompiled header, and Clang's own __include_macros.
    for (const std::string_view word : {"include_alias", "pch_preprocess", "include_macros", "module"})
        for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1))
            if ((word != "module" || before(at).ends_with("clang")) && !only_words(at, false)) return std::nullopt;
    for (std::size_t at = text.find("include"); at != std::string_view::npos; at = text.find("include", at + 1)) {
        // #include_next, __has_include and __has_include_next: of a file's name, one of that name is read, or looked for.
        const bool asks = text.substr(0, at).ends_with("__has_");
        const std::size_t start = asks ? at - 6 : at;
        std::size_t end = at + 7;
        if (text.substr(end).starts_with("_next")) end += 5;
        if ((start > 0 && word_character(text[start - 1])) || (end < text.size() && word_character(text[end]))) {
            if (asks && !only_words(at, true)) return std::nullopt;
            continue;  // another word
        }
        const auto blanks = [&] { while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end; };
        blanks();
        if (asks) {
            // (`#ifdef __has_include`, `defined(__has_include)`, `#define __has_include(x) 0`: nothing is looked for.)
            auto b = before(start);
            if (b.ends_with('(')) b = before(b.size() - 1);
            if (b.ends_with("ifdef") || b.ends_with("ifndef") || b.ends_with("defined") || b.ends_with("define") || b.ends_with("undef")) continue;
            if (end < text.size() && text[end] == '(') ++end, blanks();
        }
        const char open = end < text.size() ? text[end] : '\n';
        if (open != '"' && open != '<') {
            if ((asks || directive(at)) && !only_words(at, asks)) return std::nullopt;  // by a macro, or past a comment
            continue;
        }
        const std::size_t close = text.find(open == '"' ? '"' : '>', end + 1);
        if (close == std::string_view::npos || text.substr(end, close - end).contains('\n')) {
            if (only_words(at, true)) continue;
            return std::nullopt;
        }
        std::string name(text.substr(end + 1, close - end - 1));
        std::ranges::replace(name, '\\', '/');
        const std::string_view last = std::string_view(name).substr(name.rfind('/') + 1);
        // (Windows opens cpu.hpp by CPU~1.HPP and by "cpu.hpp." too, and folds other letters than A to Z.)
        if (last.empty() || last.ends_with('.') || last.ends_with(' ') || std::ranges::any_of(last, [](char c) { return c == '~' || static_cast<unsigned char>(c) >= 0x80; })) {
            if (only_words(at, true)) continue;
            return std::nullopt;
        }
        names.insert(std::move(name));
    }
    // What else reads a file: #embed, #import, a module or header unit, the assembler's .incbin.
    for (const std::string_view word : {"embed", "import", "incbin"})
        for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1)) {
            std::size_t end = at + word.size();
            if (text.substr(0, at).ends_with("__has_")) {
                if (only_words(at, true)) continue;
                return std::nullopt;
            }
            if ((at > 0 && word_character(text[at - 1])) || (end < text.size() && word_character(text[end]))) continue;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) ++end;
            if ((directive(at) || (end < text.size() && (text[end] == '"' || text[end] == '<'))) && !only_words(at, false)) return std::nullopt;
        }
    return names;
}

std::expected<std::vector<std::string>, std::string> compile_lifted(const CompileJob& job, BuildLog& log, BuildProgress& progress,
                                                                   const std::atomic<bool>& cancel) {
    const auto stopped = [] { return std::unexpected(std::string("The build was stopped.")); };
    if (cancel) return stopped();
    std::error_code ec;
    const fs::path& work = job.cwd;
    const fs::path gen = work / from_utf8(job.gen);
    const fs::path obj = work / from_utf8(job.obj);
    // zig keeps every object it makes once more in a cache of its own, in the home folder, which it never
    // empties: each compile has one here instead, gone with it. (Linking uses the usual one, which holds
    // zig's C++ library, made once for all games.)
    const bool own_zig_cache = lower(show(job.compiler.stem())) == "zig";
    const auto compiler_tool = [&](const std::vector<std::string>& args, const fs::path& out) {
        Command c = for_build(tool(job.compiler, job.compiler_args, work, out));
        c.args.insert(c.args.end(), args.begin(), args.end());
        c.environment.insert(c.environment.end(), job.environment.begin(), job.environment.end());
        return c;
    };
    fs::create_directories(long_path(job.logs), ec);
    if (ec) return std::unexpected("Can't create " + show(job.logs) + ": " + ec.message() + "." + job.see_log);

    // Every .cpp under gen, subfolders too (gen/dsp/x.cpp): by its path
    // relative to gen ('/' separators), its object at the same path under obj,
    // so two files of one name in different folders can't collide.
    struct Source {
        std::string name, stem;  // "dsp/x.cpp", "dsp/x"
        std::uintmax_t size = 0;
        std::string key;
        std::size_t index = 0;   // its compiler's own log: logs/compile-<index>.log
    };
    std::vector<Source> sources;
    const auto generated = files_under(gen);
    if (!generated) return std::unexpected(generated.error() + job.see_log);
    for (const auto& [rel, path] : *generated) {
        if (lower(show(path.extension())) != ".cpp") continue;
        std::error_code size_ec;
        const auto size = fs::file_size(path, size_ec);
        if (size_ec) return std::unexpected("Can't read " + show(path) + ": " + size_ec.message() + "." + job.see_log);
        sources.push_back({rel, rel.substr(0, rel.size() - 4), size, {}, sources.size()});
    }
    if (sources.empty()) return std::unexpected("The recompiler wrote no C++ files." + job.see_log);
    if (sources.size() > std::numeric_limits<int>::max()) return std::unexpected("Too many generated C++ files." + job.see_log);
    // The largest first, so the longest compiles don't start last.
    std::sort(sources.begin(), sources.end(), [](const Source& a, const Source& b) {
        return a.size != b.size ? a.size > b.size : a.name < b.name;
    });

    // The cache key: each source's text and everything else that decides its
    // object: the target (this computer's CPU, or another system's), the
    // flags, the compiler, and those of the lifted headers and the kit's that
    // it includes, by whatever way (below).
    std::string common;
    const auto add_part = [](std::string& key, std::string_view value) {
        key += std::to_string(value.size());
        key += ':';
        key += value;
    };
    const auto key_part = [&](std::string_view value) { add_part(common, value); };
    std::string before_toolchain;  // what an earlier launcher's key began with (restore_earlier)
    key_part(job.target);
    // (A compiler in the toolchain by its place there: its contents are hashed
    // below, and the whole path made every object miss once the download's
    // folder was moved or renamed, or a new download unpacked beside it.)
    const fs::path in_toolchain = job.toolchain.empty() ? fs::path() : job.compiler.lexically_relative(job.toolchain);
    key_part(in_toolchain.empty() || *in_toolchain.begin() == ".." ? show(job.compiler) : "toolchain/" + show(in_toolchain));
    const auto compiler_content = sha256_file(job.compiler, &cancel);
    if (cancel) return stopped();
    if (!compiler_content) return std::unexpected(unreadable_kit_file(job.compiler, compiler_content.error()) + job.see_log);
    key_part(*compiler_content);
    key_part(std::to_string(job.compiler_args.size()));
    for (const auto& arg : job.compiler_args) key_part(arg);
    key_part(std::to_string(job.cxxflags.size()));
    for (const auto& flag : job.cxxflags) key_part(flag);
    key_part(std::to_string(job.environment.size()));
    for (const auto& [name, value] : job.environment) {
        key_part(name);
        key_part(value);
    }
    {
        const Command version = compiler_tool({"--version"}, job.logs / "compiler-version.txt");
        const auto code = run(version);
        const auto text = read_file(version.out, 4 * 1024 * 1024);
        if (!code || *code != 0) progress.cause = cause_in(version.out);
        log.tool(version, version.out, code ? describe_exit(*code) : code.error());
        if (!code || *code != 0 || !text)
            return std::unexpected("The compiler doesn't start (" + (code ? describe_exit(*code) : code.error()) + ")." + job.see_log);
        before_toolchain = common;
        add_part(before_toolchain, *text);
        key_part(job.toolchain.empty() ? *text : without_place(*text, job.toolchain));
    }
    std::string tools_identity = *compiler_content;
    if (job.toolchain.empty()) {
        // (Outside the kit, such as Apple's: its file's size and time too, beside its contents above.)
        std::error_code stat_error;  // (not `ec`: GCC's -Wshadow, an outer one)
        const auto size = fs::file_size(job.compiler, stat_error);
        const auto time = stat_error ? fs::file_time_type{} : fs::last_write_time(job.compiler, stat_error);
        key_part(stat_error ? std::string("?") : std::to_string(size) + "|" + std::to_string(static_cast<long long>(time.time_since_epoch().count())));
    } else {
        const auto tools = toolchain_identity(job.toolchain, job.cache / "toolchain.txt", cancel);
        if (cancel) return stopped();
        if (!tools) return std::unexpected(tools.error() + job.see_log);
        key_part("toolchain");
        key_part(*tools);
        tools_identity = *tools;
    }
    const std::string common_key = hash_text("object-cache-v7" + common);

    // What a source may read: everything beside it in gen, the kit's headers, and what lies beyond both ("../x.hpp",
    // another -I folder). A source's key holds the contents of those it includes, and of those they include, found by
    // their names alone (two of one name in different folders both count, so which one the compiler takes doesn't
    // matter). The toolchain's headers are gone through too: one of them may include, or ask for, a name the kit has,
    // and the kit's folders come first. Where a text doesn't say what it includes, or a flag reads more, all of gen
    // and the kit's headers count, and every file beyond them that any of their texts names. So a header that only the
    // sound processors' programs read has no other file compiled again. A toolchain outside the kit (Apple's) isn't
    // gone through: everything counts.
    std::deque<Includable> includables;
    std::multimap<std::string, std::size_t> by_name;
    const auto includable = [&](std::string label, const fs::path& path, bool library) {
        std::string name = lower(show(path.filename()));
        for (const char* compiled : {".gch", ".pch"})  // (x.hpp.gch: taken for x.hpp)
            if (name.ends_with(compiled)) name.resize(name.size() - 4);
        by_name.emplace(std::move(name), includables.size());
        includables.push_back({.label = std::move(label), .path = path, .library = library});
    };
    for (const auto& [rel, path] : *generated)
        if (!browser_clutter(path)) includable("gen/" + rel, path, false);
    const auto headers = files_under(job.include, true);
    if (!headers) return std::unexpected(headers.error() + job.see_log);
    for (const auto& [rel, path] : *headers)
        if (!browser_clutter(path)) includable("include/" + rel, path, false);
    const std::size_t own = includables.size();
    if (!job.toolchain.empty()) {
        const auto tools = files_under(job.toolchain);
        if (!tools) return std::unexpected(tools.error() + job.see_log);
        for (const auto& [rel, path] : *tools) includable("toolchain/" + rel, path, true);
    }
    const auto plain = [&](const fs::path& path) {
        std::error_code absolute;
        return fs::absolute(path, absolute).lexically_normal();
    };
    const auto place = [&](const fs::path& path) {
        std::string text = generic_name(path) + "/";
#if defined(_WIN32)
        text = lower(std::move(text));
#endif
        return text;
    };
    std::vector<std::string> known_places{place(plain(gen)), place(plain(job.include))};
    if (!job.toolchain.empty()) known_places.push_back(place(plain(job.toolchain)));
    const auto known = [&](const fs::path& path) {
        return std::ranges::any_of(known_places, [text = place(path)](const std::string& folder) { return text.starts_with(folder); });
    };
    // A file beyond them, if there is one of this name. (Looked for at each build: one that appears later counts then.)
    std::map<fs::path, std::optional<std::size_t>> beyond;
    const auto look_beyond = [&](const fs::path& folder, const std::string& name, std::vector<std::size_t>& found) {
        const fs::path path = (name.empty() ? folder : folder / from_utf8(name)).lexically_normal();
        const auto [it, fresh] = beyond.try_emplace(path);
        std::error_code none;
        if (fresh && !known(path) && fs::is_regular_file(long_path(path), none)) {
            it->second = includables.size();
            const fs::path rel = path.lexically_relative(plain(work));
            includables.push_back({.label = "beyond/" + generic_name(rel.empty() ? path : rel), .path = path, .beyond = true});
        }
        if (it->second) found.push_back(*it->second);
    };
    std::vector<std::string> arguments = whole_arguments(job.compiler_args, work);
    for (std::string& arg : whole_arguments(job.cxxflags, work)) arguments.push_back(std::move(arg));
    bool all_count = job.toolchain.empty() || std::ranges::any_of(job.cxxflags, reads_more_than_includes) ||
                     std::ranges::any_of(job.compiler_args, reads_more_than_includes) || std::ranges::any_of(arguments, reads_more_than_includes);
    std::vector<fs::path> folders{plain(gen), plain(job.include)}, folders_beyond;  // where the compiler looks for headers
    std::vector<std::size_t> by_flags;  // the files the flags name
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string& arg = arguments[i];
        const auto flag = std::ranges::find_if(kIncludeFolderFlags, [&](std::string_view f) { return arg.starts_with(f); });
        if (flag != std::end(kIncludeFolderFlags)) {
            std::string value = arg.substr(flag->size());
            if (value.empty() && i + 1 < arguments.size()) value = arguments[++i];
            if (value.starts_with('=')) value.erase(0, 1);
            const fs::path folder = plain(work / from_utf8(value));
            const std::size_t before = by_flags.size();
            look_beyond(folder, "", by_flags);
            if (by_flags.size() != before) all_count = true;  // (a header map: a file that says what each name means)
            folders.push_back(folder);
            if (!known(folder)) folders_beyond.push_back(folder);
            continue;
        }
        look_beyond(plain(work), arg, by_flags);
        for (const std::string_view start : {"@", "-include", "--include", "-imacros", "--imacros", "--include=", "--imacros="})
            if (arg.starts_with(start) && arg.size() > start.size()) look_beyond(plain(work), arg.substr(start.size()), by_flags);
        if (const std::size_t equal = arg.find('='); equal != std::string::npos && equal + 1 < arg.size()) look_beyond(plain(work), arg.substr(equal + 1), by_flags);
    }
    if (all_count)
        for (const std::string& arg : arguments)
            for (const fs::path& folder : folders) look_beyond(folder, arg, by_flags);
    const auto text_of = [&](const fs::path& path) -> std::expected<std::string, std::string> {
        auto text = read_file(path);
        if (!text) return std::unexpected(unreadable_kit_file(path, text.error()) + job.see_log);
        return std::move(*text);
    };
    // What a file's text says it includes: by name, and beyond the known folders.
    const auto read_names = [&](Includable& file) -> std::expected<void, std::string> {
        if (file.read) return {};
        const auto text = text_of(file.path);
        if (!text) return std::unexpected(text.error());
        file.read = true;
        const auto names = included_names(*text, file.library);
        file.told = names.has_value();
        if (!names) return {};
        for (const std::string& name : *names) {
            for (auto [it, end] = by_name.equal_range(lower(name.substr(name.rfind('/') + 1))); it != end; ++it) file.reads.push_back(it->second);
            const bool out = name.contains("..") || name.starts_with('/') || name.contains(':');
            if (file.beyond || out) look_beyond(plain(file.path.parent_path()), name, file.reads);
            for (const fs::path& folder : out ? folders : folders_beyond) look_beyond(folder, name, file.reads);
        }
        return {};
    };
    // ...and every file it mentions at all.
    const auto read_mentions = [&](Includable& file) -> std::expected<void, std::string> {
        if (file.searched) return {};
        const auto text = text_of(file.path);
        if (!text) return std::unexpected(text.error());
        file.searched = true;
        for (const std::string& name : path_like(*text)) {
            if (name.starts_with("//")) continue;  // (a comment's; and Windows would look for a computer of that name)
            for (auto [it, end] = by_name.equal_range(lower(name.substr(name.rfind('/') + 1))); it != end; ++it)
                if (!includables[it->second].library) file.mentions.push_back(it->second);
            look_beyond(plain(file.path.parent_path()), name, file.mentions);
            look_beyond(plain(work), name, file.mentions);
            for (const fs::path& folder : folders) look_beyond(folder, name, file.mentions);
        }
        return {};
    };
    struct ReadToo {
        std::string text;      // for the key
        bool earlier = true;   // launchers before 49 knew them all: none beyond the known folders, no other .cpp
    };
    const auto included = [&](const fs::path& path) -> std::expected<ReadToo, std::string> {
        std::set<std::size_t> wanted;
        std::vector<std::size_t> left;
        const auto take = [&](const std::vector<std::size_t>& files) {
            for (const std::size_t i : files)
                if (wanted.insert(i).second) left.push_back(i);
        };
        bool every = all_count;
        Includable source{.label = {}, .path = path};
        if (const auto read = read_names(source); !read) return std::unexpected(read.error());
        every = every || !source.told;
        take(by_flags);
        take(source.reads);
        for (std::size_t i; !left.empty();) {
            i = left.back();
            left.pop_back();
            Includable& file = includables[i];
            if (const auto read = read_names(file); !read) return std::unexpected(read.error());
            every = every || !file.told;
            take(file.reads);
        }
        if (every) {
            if (const auto read = read_mentions(source); !read) return std::unexpected(read.error());
            left.assign(wanted.begin(), wanted.end());
            take(source.mentions);
            for (std::size_t i = 0; i < own; ++i)
                if (lower(show(includables[i].path.extension())) != ".cpp" && wanted.insert(i).second) left.push_back(i);
            for (std::size_t i; !left.empty();) {
                i = left.back();
                left.pop_back();
                Includable& file = includables[i];
                if (file.library) continue;
                if (const auto read = read_names(file); !read) return std::unexpected(read.error());
                if (const auto read = read_mentions(file); !read) return std::unexpected(read.error());
                take(file.reads);
                take(file.mentions);
            }
        }
        ReadToo out{every ? "every\n" : "these\n"};
        for (const std::size_t i : wanted) {
            const Includable& file = includables[i];
            if (file.beyond || (!file.library && lower(show(file.path.extension())) == ".cpp")) out.earlier = false;
        }
        if (every)
            for (std::size_t i = 0; i < own; ++i) wanted.insert(i);
        std::set<std::string> lines;  // (by their labels: in what order they were found says nothing)
        for (const std::size_t i : wanted) {
            Includable& file = includables[i];
            if (file.library) continue;
            if (file.digest.empty()) {
                const auto digest = sha256_file(file.path, &cancel);
                if (!digest) return std::unexpected(unreadable_kit_file(file.path, digest.error()) + job.see_log);
                file.digest = *digest;
            }
            lines.insert(std::to_string(file.label.size()) + ":" + file.label + file.digest);
        }
        for (const std::string& line : lines) out.text += line;
        return out;
    };

    progress.total = static_cast<int>(sources.size());
    progress.stage = Stage::Compiling;
    // The cache is in the data folder, or in the player's (files_folder.hpp):
    // past Windows' 260-character limit it still works (platform.hpp).
    const fs::path cache = long_path(job.cache);
    fs::create_directories(long_path(obj), ec);
    if (ec) return std::unexpected("Can't make the folder " + show(obj) + ": " + ec.message() + "." + job.see_log);
    // Without a cache folder the build still works (every file is compiled), but says why it is slow.
    fs::create_directories(long_path(cache), ec);
    progress.uncached = 0;
    if (ec) log.line("No object cache (" + show(job.cache) + ": " + ec.message() + "): every file is compiled.");
    // An object the launchers before 49 kept, under the key they gave it (every header's contents, and the toolchain's
    // files by their sizes and times): as good, and the update that brings this launcher needn't compile it again. Only
    // until the first build of this launcher's is whole, and with the toolchain that one began with: a file of the
    // toolchain changed since, its size and time kept, is another to this launcher and wasn't to them.
    const fs::path earlier_mark = job.cache / "earlier.txt";
    const std::string taking = "taking " + tools_identity + "\n", taken = "done\n";
    std::optional<std::string> earlier_key;
    const auto restore_earlier = [&](const std::string& source_part, const fs::path& object) {
        if (!earlier_key) {
            earlier_key.emplace();
#if defined(_WIN32)
            // (They let a developer's header folders through to the compiler, and didn't know what it read there.)
            if (std::ranges::any_of(kCompilerVariables, [](std::string_view name) { return !environment(std::string(name).c_str()).empty(); })) return false;
#endif
            if (std::error_code unsure; fs::exists(earlier_mark, unsure) || unsure) {
                if (read_file(earlier_mark, 256) != taking) return false;
            } else if (!write_file(earlier_mark, taking)) {
                return false;
            }
            bool any = false;
            for (fs::directory_iterator it(cache, ec), end; !ec && !any && it != end; it.increment(ec)) any = it->path().extension() == ".o";
            const auto tools = any && !job.toolchain.empty() ? files_under(job.toolchain) : std::expected<FileList, std::string>();
            if (!any || !tools) return false;
            std::string key = "object-cache-v5" + before_toolchain;
            for (const auto& list : {&*generated, &*headers})
                for (const auto& [rel, path] : *list) {
                    if (browser_clutter(path) || (list == &*generated && lower(show(path.extension())) == ".cpp")) continue;
                    const auto digest = sha256_file(path, &cancel);
                    if (!digest) return false;
                    add_part(key, (list == &*generated ? "gen/" : "include/") + rel);
                    add_part(key, *digest);
                }
            std::string listing;
            const auto add = [&](std::string_view rel, const fs::path& path) {
                std::error_code stat_error;
                const auto size = fs::file_size(path, stat_error);
                const auto time = stat_error ? fs::file_time_type{} : fs::last_write_time(path, stat_error);
                listing += std::string(rel) + "|" + (stat_error ? std::string("?") : std::to_string(size) + "|" +
                                                         std::to_string(static_cast<long long>(time.time_since_epoch().count()))) + "\n";
            };
            add("compiler", job.compiler);
            for (const auto& [rel, path] : *tools) add(rel, path);
            add_part(key, "toolchain");
            add_part(key, hash_text(listing));
            earlier_key = hash_text(key);
        }
        if (earlier_key->empty()) return false;
        const std::string key = hash_text(*earlier_key + source_part);
        return restore_cached_object(cache / from_utf8(key + ".o"), object, key, cancel);
    };
    // Into the cache: written beside, then renamed, so a half-written object is never taken.
    const auto keep_object = [&](const fs::path& object, const std::string& key) {
        std::error_code keep;
        const fs::path cached = cache / from_utf8(key + ".o");
        fs::path temporary = cached;
        temporary += from_utf8("." + unique_suffix() + ".tmp");
        if (write_cached_object(object, temporary, key, cancel) && !cancel)
            settled([&] {
                keep.clear();
                fs::rename(temporary, cached, keep);
                return !keep;
            }, cancel);
        else keep = std::make_error_code(std::errc::io_error);
        if (keep) {
            std::error_code cleanup;
            fs::remove(temporary, cleanup);
        }
        return keep;
    };
    std::vector<const Source*> misses;
    for (Source& s : sources) {
        if (cancel) return stopped();
        const auto digest = sha256_file(gen / from_utf8(s.name), &cancel);
        if (cancel) return stopped();
        if (!digest) return std::unexpected("The recompiler's output can't be read (" + digest.error() + ")." + job.see_log);
        const auto compiler_input = job.gen + "/" + s.name;
        const auto read_too = included(gen / from_utf8(s.name));
        if (cancel) return stopped();
        if (!read_too) return std::unexpected(read_too.error());
        const std::string source_part = std::to_string(compiler_input.size()) + ":" + compiler_input + *digest;
        s.key = hash_text(common_key + source_part + read_too->text);
        const fs::path cached = cache / from_utf8(s.key + ".o");
        const fs::path object = obj / from_utf8(s.stem + ".o");
        std::error_code copy;
        fs::create_directories(long_path(object.parent_path()), copy);
        if (copy) return std::unexpected("Can't create " + show(object.parent_path()) + ": " + copy.message() + "." + job.see_log);
        if (job.use_cache && restore_cached_object(cached, object, s.key, cancel)) {
            fs::last_write_time(cached, fs::file_time_type::clock::now(), copy);  // the newest stay when the cache is trimmed
            log.line("From the cache: " + s.name);
            ++progress.cached;
            ++progress.done;
        } else if (job.use_cache && !cancel && read_too->earlier && restore_earlier(source_part, object)) {
            (void)keep_object(object, s.key);
            log.line("From an earlier launcher's cache: " + s.name);
            ++progress.cached;
            ++progress.done;
        } else {
            misses.push_back(&s);
        }
    }

    // Compile the rest: one worker per core, each taking the next largest.
    if (!misses.empty()) {
        // One per processor this launcher may use (a container's, or a taskset's), not per one the
        // computer has: past them, more compilers at once only take turns, each holding its memory.
        unsigned jobs = job.jobs ? job.jobs : usable_processors();
        // No more at once than memory allows: game.txt's compile_memory_mb a
        // compiler at its peak (with 1.2 GB, a Raspberry Pi with 2 GB
        // compiles one file at a time).
        if (!job.jobs) {
            if (const std::uint64_t room = available_memory(); room > 0) {
                const auto fit = memory_job_limit(jobs, room, job.memory_mb);
                if (fit < jobs) {
                    log.line("Compiling " + std::to_string(fit) + " at a time, not " + std::to_string(jobs) + ": " + show_bytes(room) +
                             " of memory free.");
                    jobs = fit;
                }
            }
        }
        const unsigned cores = static_cast<unsigned>(
            std::min<std::size_t>(job.jobs ? jobs : usable_processors(), misses.size()));
        jobs = static_cast<unsigned>(std::min<std::size_t>(jobs, misses.size()));
        // `jobs` run at first; when the first of them have shown that they need
        // less memory than game.txt allows for, up to `cores` (measured_job_limit).
        const unsigned fit = jobs;
        const std::uint64_t room = job.jobs ? 0 : available_memory();
        std::mutex turn_mutex;
        std::condition_variable turn;
        unsigned limit = fit, running = 0;    // (with turn_mutex)
        std::size_t finished = 0;             // (with turn_mutex)
        std::uint64_t most_memory = 0;        // (with turn_mutex)
        const std::int64_t started = awake_ms();
        std::uint64_t bytes = 0;
        for (const Source* s : misses) bytes += s->size;
        progress.compile_bytes = bytes;
        progress.compiled_bytes = 0;
        progress.compiler_ms = 0;
        progress.compilers = jobs;
        progress.compile_started = started;
        std::atomic<std::size_t> next{0};
        std::atomic<bool> broken{false};
        std::mutex error_mutex;
        std::string error;
        // Files whose compiler ran out of memory beside the others: compiled
        // again after them, one at a time, with the memory to itself.
        std::vector<const Source*> starved;
        std::atomic<bool> alone{cores == 1};
        const auto worker = [&] {
            for (;;) {
                if (broken || cancel) return;
                {
                    std::unique_lock lock(turn_mutex);
                    turn.wait(lock, [&] { return running < limit || broken || cancel || next >= misses.size(); });
                    if (broken || cancel) return;
                    ++running;
                }
                // Its turn passes on however this file ends.
                struct Turn {
                    std::mutex& mutex;
                    std::condition_variable& changed;
                    unsigned& running;
                    ~Turn() {
                        {
                            const std::lock_guard lock(mutex);
                            --running;
                        }
                        changed.notify_all();
                    }
                } const my_turn{turn_mutex, turn, running};
                const std::size_t i = next++;
                if (i >= misses.size()) return;
                const Source& s = *misses[i];
                bool no_memory = false, odd_end = false;
                std::uint64_t peak = 0;
                const std::int64_t compile_start = awake_ms();
                const fs::path object = obj / from_utf8(s.stem + ".o");
                std::error_code rm;
                std::string disk_full, said;  // read from the compiler's output before the log takes it
                settled([&] {
                    rm.clear();
                    fs::remove(long_path(object), rm);
                    return !rm;
                }, cancel);
                const auto code = [&]() -> std::expected<unsigned long, std::string> {
                    if (rm) return std::unexpected("can't remove the previous object: " + rm.message());
                    Command cc = compiler_tool(job.cxxflags, job.logs / ("compile-" + std::to_string(s.index) + ".log"));
                    cc.low_priority = true;
                    cc.args.insert(cc.args.end(), {"-c", job.gen + "/" + s.name, "-o", job.obj + "/" + s.stem + ".o"});
                    // (Absolute: work may be named by a relative path, and the compiler runs in it.)
                    std::error_code full;
                    const fs::path zig_cache = own_zig_cache ? fs::absolute(obj, full) / ("zig-" + std::to_string(s.index)) : fs::path();
                    if (own_zig_cache)
                        for (const char* name : {"ZIG_GLOBAL_CACHE_DIR", "ZIG_LOCAL_CACHE_DIR"}) cc.environment.emplace_back(name, show(zig_cache));
                    // Ended by Stop or another file's failure, even one started just after it.
                    const auto result = run_until(cc, [&] { return cancel.load() || broken.load(); }, &peak);
                    if (!result || *result != 0) disk_full = disk_full_note(work, cc.out), said = cause_in(cc.out);
                    no_memory = result && *result != 0 && disk_full.empty() && out_of_memory(cc.out, *result);
                    odd_end = disk_full.empty() && !no_memory && (!result || crashed(*result) || (*result != 0 && held_elsewhere(cc.out)));
                    log.tool(cc, cc.out, result ? describe_exit(*result) : result.error());
                    if (own_zig_cache) remove_tree(zig_cache, full);
                    return result;
                }();
                if (!code || *code != 0 || !nonempty_file(object)) {
                    if (cancel || broken) return;  // (stopped with the rest: not this file's own failure)
                    const std::lock_guard lock(error_mutex);
                    // (A compiler that crashed, couldn't start or couldn't open a file, once, too: an antivirus looking at it, a
                    // computer short of something.)
                    if ((no_memory || odd_end) && !alone && starved.size() < 8) {
                        // (And no more at once than the first guess allowed.)
                        if (no_memory) {
                            const std::lock_guard turns(turn_mutex);
                            limit = std::min(limit, fit);
                            progress.compilers = limit;
                            most_memory = UINT64_MAX / 2;
                        }
                        log.line((no_memory ? "Out of memory: " : "The compiler didn't run to its end: ") + s.name + " is compiled again on its own after the others.");
                        starved.push_back(&s);
                        continue;
                    }
                    if (!broken.exchange(true)) {
                        const std::string reason = !code ? code.error() : *code != 0 ? describe_exit(*code) : "the compiler produced no object";
                        error = "Compiling " + s.name + " failed (" + reason + ")." + disk_full +
                                (no_memory ? kNoMemory : "") + job.see_log;
                        progress.cause = said;
                        // The others' compiles in flight (the largest files, sorted first) ran on to
                        // the end before the failure was shown, minutes later: stopped now.
                        stop_build_tools();
                    }
                    return;
                }
                {
                    const std::lock_guard turns(turn_mutex);
                    ++finished;
                    most_memory = std::max(most_memory, peak);
                    if (!job.jobs && !alone) {
                        const unsigned now = measured_job_limit(cores, limit, finished, room, most_memory);
                        if (now > limit) {
                            log.line("Compiling " + std::to_string(now) + " at a time: the largest compiler needed " + show_bytes(most_memory) + ".");
                            limit = now;
                            progress.compilers = now;
                        }
                    }
                }
                progress.compiler_ms += static_cast<std::uint64_t>(std::max<std::int64_t>(0, awake_ms() - compile_start));
                progress.compiled_bytes += s.size;
                // A failure costs only a recompile next time, but is logged: a cache that never fills
                // otherwise just looks like slow builds.
                if (const std::error_code keep = keep_object(object, s.key); keep && !cancel)
                    log.line("Not cached (" + keep.message() + "): " + s.name), ++progress.uncached;
                ++progress.done;
            }
        };
        // std::thread, joined here: the Intel Macs' Apple Clang has no std::jthread.
        std::vector<std::thread> pool;
        const unsigned threads = alone ? 1 : cores;
        pool.reserve(threads);
        std::error_code worker_error;
        for (unsigned j = 0; j < threads; ++j) {
            try {
                pool.emplace_back(worker);
            } catch (const std::system_error& e) {
                worker_error = e.code();
                break;
            }
        }
        if (pool.empty()) worker();
        for (std::thread& t : pool) t.join();
        if (worker_error)
            log.line("Could not start all compiler workers (" + worker_error.message() + "). Used " +
                     std::to_string(std::max<std::size_t>(1, pool.size())) + " instead.");
        if (!starved.empty() && !broken && !cancel) {
            misses = std::exchange(starved, {});
            next = 0;
            alone = true;
            limit = 1;
            progress.compilers = 1;
            worker();
        }
        if (!cancel && !broken)
            log.line("Compiled " + std::to_string(finished) + (finished == 1 ? " file in " : " files in ") + took(started) + ", up to " + std::to_string(limit) + " at a time" +
                     (most_memory && most_memory < UINT64_MAX / 2 ? "; the largest compiler used " + show_bytes(most_memory) : std::string()) + ".");
        if (cancel) return std::unexpected(std::string("The build was stopped."));
        if (broken) return std::unexpected(error);
    }
    if (cancel) return std::unexpected(std::string("The build was stopped."));
    if (read_file(earlier_mark, 256) != taken) (void)write_file(earlier_mark, taken);

    std::vector<std::string> objects;
    for (const Source& s : sources) objects.push_back(job.obj + "/" + s.stem + ".o");
    std::sort(objects.begin(), objects.end());
    return objects;
}

std::expected<Command, std::string> game_command(const Kit& kit, const fs::path& input) {
    auto words = expand_command(kit, "game " + kit.run_args, input);
    if (!words) return std::unexpected(definition_name(kit) + "'s run_args can't be used (" + words.error() + "). Unpack the download again.");
    Command c;
    c.exe = kit.game_exe();
    c.args.assign(words->begin() + 1, words->end());
    c.cwd = kit.top;
    c.out = kit.run_log();
    c.err = kit.run_errors();
    c.build_tool = false;
    // restarts = 1: the game knows the launcher started it: it leaves showing a stop to the
    // launcher's own screen (no second message box over it), and asks it, by exit status 5, to
    // start it again for a restart (the HOME Menu's Reset, OSRestart) instead of starting itself.
    if (kit.restarts) c.environment.emplace_back("QILIN_LAUNCHED", "1");
    // Propagate the game's resolved directory, including the per-game name
    // added by a multi-game launcher after reading a parent override.
    bool save_override = !environment("QILIN_SAVE_DIR").empty();
#if defined(_WIN32)
    save_override = save_override || kit.data_beside;
#endif
    if (save_override) {
        std::error_code ec;
        const auto directory = fs::absolute(kit.user, ec);
        if (ec) return std::unexpected("Can't resolve " + show(kit.user) + ": " + ec.message());
        c.environment.emplace_back("QILIN_SAVE_DIR", show(directory));
    }
    // The game's own variable (kit.save_env), which it reads first, names the same folder, whole.
    if (!kit.save_env.empty() && !environment(kit.save_env.c_str()).empty()) {
        std::error_code ec;
        const auto directory = fs::absolute(kit.user, ec);
        if (ec) return std::unexpected("Can't resolve " + show(kit.user) + ": " + ec.message());
        c.environment.emplace_back(kit.save_env, show(directory));
    }
    return c;
}

namespace {

// prepare_shaders = 1: the new game, given `--prepare-shaders <empty
// folder>` before its arguments, warms its shader cache and exits 0. It is
// best effort: bounded to 18 seconds, its scratch folder (claimed here,
// never one an earlier run left) removed afterwards, and a failure only
// logged, so the new build stays playable either way.
ShaderPreparation prepare_shaders(const Kit& kit, const fs::path& input, const BuildOptions& options, const std::atomic<bool>& cancel,
                                  BuildLog& log) {
    using namespace std::chrono_literals;
    const auto skipped = [&](const std::string& why) {
        log.line("Shader preparation skipped: " + why);
        return ShaderPreparation::Skipped;
    };
    if (cancel) return skipped("cancelled");
    auto command = game_command(kit, input);
    if (!command) return skipped(command.error());
    fs::path scratch;
    std::error_code ec;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const auto candidate = kit.work / ("shader-prep-" + unique_suffix() + "-" + std::to_string(attempt));
        if (fs::create_directory(long_path(candidate), ec)) {
            scratch = candidate;
            break;
        }
        if (ec) return skipped("couldn't make a scratch disk: " + ec.message());
    }
    if (scratch.empty()) return skipped("couldn't reserve a scratch disk");
    const auto disk = scratch / "disk";
    if (!fs::create_directory(long_path(disk), ec)) {
        const std::string why = ec ? ec.message() : "directory already exists";
        remove_tree(scratch, ec);
        return skipped("couldn't make a scratch disk: " + why);
    }
    command->args.insert(command->args.begin(), {"--prepare-shaders", show(disk)});
    command->out = long_path(scratch / "prepare.log");
    command->err.clear();
    command->build_tool = true;
    for (const auto& variable : options.game_environment) command->environment.push_back(variable);
    log.line("Preparing shaders using an isolated scratch disk (up to 18 seconds).");
    const std::int64_t deadline = awake_ms() + 18'000;  // (a computer that slept meanwhile: its time asleep isn't the game's)
    bool ready = false;
    std::string result;
    auto process = Process::start(*command);
    if (process) {
        while (process->running() && !cancel && awake_ms() < deadline) std::this_thread::sleep_for(50ms);
        if (process->running()) {
            process->terminate();
            result = cancel ? "cancelled" : "timed out";
        }
        const unsigned long code = process->wait();
        if (result.empty()) {
            ready = code == 0 && !cancel;
            result = cancel ? "cancelled" : describe_exit(code);
        }
    } else {
        result = process.error();
    }
    log.tool(*command, command->out, result);
    remove_tree(scratch, ec);  // only the folder claimed above, after the game exited
    if (ec) log.line("Couldn't remove shader preparation scratch files: " + ec.message());
    if (!ready) return skipped(result);
    log.line("Shader preparation finished.");
    return ShaderPreparation::Ready;
}

}  // namespace

std::expected<void, std::string> build_game(const Kit& kit, const fs::path& input, BuildProgress& progress,
                                            const std::atomic<bool>& cancel, const BuildOptions& options) {
    progress.stage = Stage::Checking;
    progress.done = 0;
    progress.total = 0;
    progress.cached = 0;
    progress.check_bytes = 0;
    progress.check_total = 0;
    progress.compile_bytes = 0;
    progress.compiled_bytes = 0;
    progress.compiler_ms = 0;
    progress.compile_started = 0;
    progress.seconds = 0;
    progress.shaders = ShaderPreparation::NotRequested;
    progress.cause.clear();
    const StayAwake awake;
    if (cancel) return std::unexpected(std::string("The build was stopped."));
    std::error_code ec;
    const fs::path& work = kit.work;
    if (std::string gone = kit_gone_note(kit); !gone.empty()) return std::unexpected(std::move(gone));
    fs::create_directories(long_path(work / "logs"), ec);
    if (ec) return std::unexpected("Can't make the folder " + show(work) + ": " + ec.message() + ".");
    BuildLog log(kit.build_log());
    // Everything below is told through build.log: a build that can't write it would fail without a word.
    if (!log.ok()) return std::unexpected("Can't write " + show(kit.build_log()) + ". Is the drive full or read-only?");
    log.line(kit.title + " QilinRecomp " + kit.version + " (launcher " QILIN_LAUNCHER_VERSION ")");
    log.line(capitalised(kit.input_noun) + ": " + show(input));
    {
        // What a report of a slow or failed build needs to know about the computer.
        const fs::space_info disk = fs::space(long_path(work), ec);
        log.line("This computer: " + std::to_string(std::max(1u, std::thread::hardware_concurrency())) + " cores (" + host_architecture() + "), " +
                 show_bytes(available_memory()) + " of memory free, " + (ec ? std::string("?") : show_bytes(disk.available)) + " free on the disk.");
        log.line("System: " + system_description() + ".");
    }
    const std::int64_t build_start = awake_ms();
    const auto failed = [&](std::string message) -> std::unexpected<std::string> {
        if (std::string gone = cancel ? std::string() : kit_gone_note(kit); !gone.empty()) message = std::move(gone);
        log.line("Stopped: " + message);
        return std::unexpected(std::move(message));
    };
    const auto stopped = [&] { return failed("The build was stopped."); };
    // (Its cache is in the folder the player chose, whose drive may be out: made anew it would be on another one.)
    if (const std::string note = files_folder_note(kit); !note.empty()) return failed(note);
    for (const fs::path& p : {kit.kit, work})
        if (const std::string note = programs_off_note(p); !note.empty()) return failed(note);
    // The compiler, with what the kit puts before its arguments (zig's "c++").
    const auto compiler_tool = [&](const std::vector<std::string>& args, const fs::path& out) {
        Command c = for_build(tool(kit.compiler(), kit.compiler_args, work, out));
        c.args.insert(c.args.end(), args.begin(), args.end());
        return c;
    };
    for (const auto& [name, value] : compiler_tool({}, {}).environment)
        log.line("The compiler can't keep its own files in the home folder: " + name + " is " + value + ".");
#if !defined(_WIN32)
    // What the kit's programs are started without (process.hpp), for whoever reads a failed build's log.
    for (const std::string_view name : kCompilerVariables)
        if (const std::string value = environment(std::string(name).c_str()); !value.empty())
            log.line("Left out for the compiler: " + std::string(name) + " (" + for_the_log(value) + ").");
    std::string appimage = environment(kLeftAppImage);
    if (appimage.empty()) appimage = foreign_appimage_folder();
    if (!appimage.empty()) log.line("Started by a program in an AppImage (" + for_the_log(appimage) + "): its programs and libraries are left out.");
#if defined(__linux__)
    if (std::error_code sandbox; fs::exists("/.flatpak-info", sandbox)) log.line("Started in a Flatpak's sandbox: the libraries and drivers are that Flatpak's.");
#endif
#endif

    if (options.check_input) {
        const InputCheck check = check_input(kit, input);
        if (!check.ok) return failed(check.message);
        log.line("Identified: " + check.message);
    }
    if (cancel) return stopped();
    const auto identity = build_identity(kit);
    if (!identity) return failed(identity.error());
    log.line("Kit: " + *identity);
    FileDigests digests(kit.user / "input-hashes.txt", false);
    progress.check_total = input_bytes(input, kit.input_program);
    const auto input_identity = build_input_identity(input, &cancel, &digests, &progress.check_bytes, kit.input_parent, kit.input_program);
    if (cancel) return stopped();
    if (!input_identity) return failed(unreadable_input(kit, input_identity.error()));

    // Room for gen/, obj/ and the game (less what an earlier build left there).
    if (const std::uintmax_t left = room_at(work); left != UINTMAX_MAX) {
        const std::uintmax_t have = folder_size(work / "gen") + folder_size(work / "obj");
        const std::uintmax_t want = options.need_bytes.value_or(kit.build_space_mb << 20);
        const std::uintmax_t need = want > have ? want - have : 0;
        if (left < need)
            return failed("Building the game needs about " + show_bytes(need) + " free on " + disk_of(work) + ", and it has " +
                          show_bytes(left) + " free. " + make_room_advice());
    }
    if (cancel) return stopped();

    // The recompiler's steps (game.txt's step.1 to step.9), in order, in
    // work/. (qilin lift leaves files whose text is unchanged alone, so their
    // objects come from the cache.)
    progress.stage = Stage::Recompiling;
    progress.total = static_cast<int>(kit.steps.size());
    log.line("Checked in " + took(build_start) + ".");
    const std::int64_t lift_start = awake_ms();
    for (std::size_t i = 0; i < kit.steps.size(); ++i) {
        const auto command = kit_command(kit, kit.steps[i], input, work / "logs" / ("step-" + std::to_string(i + 1) + ".log"));
        if (!command)
            return failed(definition_name(kit) + "'s step." + std::to_string(i + 1) + " can't be used (" + command.error() + "). Unpack the download again.");
        const auto code = run(*command, &cancel);
        const std::string disk_full = code && *code != 0 ? disk_full_note(work, command->out) : std::string();
        if (code && *code != 0) progress.cause = cause_in(command->out);
        log.tool(*command, command->out, code ? describe_exit(*code) : code.error());
        if (cancel) return stopped();
        const std::string which = kit.steps.size() == 1 ? std::string()
                                                         : " at step " + std::to_string(i + 1) + " of " + std::to_string(kit.steps.size()) + " (" +
                                                               show(command->exe.filename()) + ")";
        if (!code) return failed("The recompiler didn't start" + which + ": " + code.error() + ".");
        if (*code != 0) {
            const std::string what = kit.steps.size() == 1 && !kit.boot.empty() ? "Recompiling " + kit.the_input() + "'s " + kit.boot
                                                                                : "Recompiling " + kit.the_input();
            return failed(what + " failed" + which + " (" + describe_exit(*code) + ")." + disk_full + kSeeLog);
        }
        progress.done = static_cast<int>(i + 1);
    }
    // runner_lib: the lift says which game it lifted, which must be this one.
    if (!kit.runner_lib.empty()) {
        const auto marker = read_file(work / "gen" / "lift-game.txt", 4096);
        if (!marker || trim(*marker) != kit.game) return failed("The recompiler didn't complete a lift for " + kit.title + "." + kSeeLog);
    }
    log.line("Recompiled in " + took(lift_start) + ".");
    progress.done = 0;
    progress.total = 0;

    // The kit's flags (build-flags.txt), paths relative to work\ where the
    // kit is beside it (macOS: work/ is in the data folder, the kit in the
    // app, so its whole path; each flag is one argument, spaces and all).
    const auto flag_text = read_file(kit.flags_file());
    if (!flag_text) return failed(unreadable_kit_file(kit.flags_file(), flag_text.error()));
    const auto vars = parse_settings(*flag_text);
    // (work/<game>/ for a game of several: ../../kit.)
    std::error_code same_ec;
    std::string kit_dir = show(kit.kit);
    // As the compiler, started in work, finds it: not beside the link where work is one to another drive.
    if (fs::equivalent(kit.kit, work / ".." / "kit", same_ec)) kit_dir = "../kit";
    else if (fs::equivalent(kit.kit, work / ".." / ".." / "kit", same_ec)) kit_dir = "../../kit";
    // A universal kit (macOS's) adds each processor's own after the shared
    // ones: `ldflags.arm64` after `ldflags` (host_architecture()).
    const std::string arch = host_architecture();
    const auto flags_of = [&](std::string_view name) {
        std::vector<std::string> out;
        for (const std::string& key : {std::string(name), std::string(name) + "." + arch})
            if (const auto it = vars.find(key); it != vars.end())
                for (std::string& f : split_flags(it->second, kit_dir, kit.game)) out.push_back(std::move(f));
        return out;
    };
    std::vector<std::string> cxxflags = flags_of("cxxflags");
    // For this computer's processor: build-flags.txt's `native` where the
    // kit says (-mcpu=native on ARM; `native.arm64` in a universal kit),
    // else the option's -march=native.
    auto native = vars.find("native." + arch);
    if (native == vars.end()) native = vars.find("native");
    if (native != vars.end() && options.native == BuildOptions{}.native) {
        for (std::string& f : split_flags(native->second, kit_dir, kit.game)) cxxflags.push_back(std::move(f));
    } else if (!options.native.empty()) {
        cxxflags.push_back(options.native);
    }
    cxxflags.push_back("-Igen");
    const std::vector<std::string> ldflags = flags_of("ldflags");
    const std::vector<std::string> libs = flags_of("libs");

    CompileJob job;
    job.cwd = work;
    job.logs = work / "logs";
    job.cache = kit.cache();
    job.compiler = kit.compiler();
    job.compiler_args = kit.compiler_args;
    job.cxxflags = cxxflags;
    job.target = "cpu\n" + cpu_identity() + "\n";
    if (!kit.runner_lib.empty()) job.target += "game\n" + kit.game + "\n";
    job.include = kit.kit / "include";
    // A compiler in the kit: the kit's folder it is in (toolchain/), all of it.
    if (const fs::path rel = job.compiler.lexically_relative(kit.kit); !rel.empty() && !rel.is_absolute() && *rel.begin() != ".." &&
                                                                         std::distance(rel.begin(), rel.end()) > 1)
        job.toolchain = kit.kit / *rel.begin();
    job.use_cache = options.use_cache;
    job.jobs = options.jobs;
    job.memory_mb = kit.compile_memory_mb;
    job.see_log = kSeeLog;
    const auto objects = compile_lifted(job, log, progress, cancel);
    if (!objects) return failed(objects.error());
    if (cancel) return stopped();

    // Link.
    progress.stage = Stage::Linking;
    const std::int64_t link_start = awake_ms();
    const fs::path linked = work / "obj" / from_utf8(kit.exe);  // moved to work/<exe> below
    // A build stopped while a slow drive took its game: that file is let go first.
    static std::shared_future<void> still_writing;  // (one build at a time)
    while (still_writing.valid() && still_writing.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
        if (cancel) return stopped();
    settled([&] {
        ec.clear();
        fs::remove(long_path(linked), ec);
        return !ec;
    }, cancel);
    if (ec) return failed("Can't remove the previous linker output " + show(linked) + ": " + ec.message() + ".");
    {
        Command link = compiler_tool(ldflags, work / "logs" / "link.log");
        link.args.push_back("-o");
        link.args.push_back("obj/" + kit.exe);
        link.args.insert(link.args.end(), objects->begin(), objects->end());
        if (!kit.runner_lib.empty()) link.args.push_back(kit_dir + "/" + kit.runner_lib);
        link.args.insert(link.args.end(), libs.begin(), libs.end());
        std::expected<unsigned long, std::string> code;
        std::string disk_full;
        bool memory_out = false;
        // For one more try below, and gone after it whatever comes of that: hundreds of megabytes.
        struct OwnCache {
            fs::path folder;
            void clear() const {
                std::error_code gone;
                remove_tree(folder, gone);
            }
            ~OwnCache() { clear(); }
        } const own_cache{fs::absolute(work, ec) / "zig-cache-once"};
        own_cache.clear();  // (a launcher killed at it)
        const bool zig = lower(show(link.exe.stem())) == "zig";
        for (bool first = true;; first = false) {
            code = run(link, &cancel);
            disk_full = !code || *code != 0 || !nonempty_file(linked) ? disk_full_note(work, link.out) : std::string();
            progress.cause = code && *code != 0 ? cause_in(link.out) : std::string();
            memory_out = code && *code != 0 && out_of_memory(link.out, *code);  // (log.tool takes the output away)
            // As a compile that crashed, didn't start or couldn't open a file: once more, before a build of half an hour is called failed.
            const bool broke_off = !code || crashed(*code) || (*code != 0 && held_elsewhere(link.out));
            // zig's cache in the home folder is every zig's there: one left damaged (a power cut) failed every build.
            // Not where the linker had the game's files and found fault with them: no cache mends that.
            const std::string said = code && *code != 0 ? tail(link.out, 200) : std::string();
            const bool other_cache = zig && code && *code != 0 && !broke_off && !said.contains("undefined symbol") && !said.contains("duplicate symbol");
            const bool again = first && disk_full.empty() && !memory_out && (broke_off || other_cache);
            log.tool(link, link.out, code ? describe_exit(*code) : code.error());
            if (cancel) return stopped();
            if (!again) break;
            if (other_cache) {
                log.line("Linking failed: once more, with a cache of its own for the compiler.");
                for (const char* name : {"ZIG_GLOBAL_CACHE_DIR", "ZIG_LOCAL_CACHE_DIR"}) link.environment.emplace_back(name, show(own_cache.folder));
                continue;
            }
            log.line("The linker didn't run to its end: once more.");
            for (int tenths = 0; tenths < 10 && !cancel; ++tenths) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!code || *code != 0 || !nonempty_file(linked)) {
            if (code && *code == 0 && disk_full.empty()) return failed("The game was put together, but its program is gone again." + std::string(kTaken) + kSeeLog);
            const std::string reason = !code ? code.error() : *code != 0 ? describe_exit(*code) : "the linker produced no executable";
            return failed("Linking the game failed (" + reason + ")." + disk_full +
                          (disk_full.empty() && memory_out ? kNoMemory : "") + kSeeLog);
        }
        log.line("Linked in " + took(link_start) + ".");
    }

    // (what hasn't changed since it was read above, by its stamp, isn't read again)
    const auto final_input_identity = build_input_identity(input, &cancel, &digests, nullptr, kit.input_parent, kit.input_program);
    if (cancel) return stopped();
    if (!final_input_identity) return failed(unreadable_input(kit, final_input_identity.error()));
    if (*final_input_identity != *input_identity)
        return failed("The build input changed during the build. Choose it again and rebuild.");
    std::expected<std::string, std::string> executable_identity;
    settled([&] {
        executable_identity = sha256_file(linked, &cancel);
        return executable_identity || !nonempty_file(linked);  // (gone: no waiting brings it back)
    }, cancel, kGamePatience);
    if (cancel) return stopped();
    if (!executable_identity) {
        if (!nonempty_file(linked)) return failed("The game was put together, but its program is gone again." + std::string(kTaken) + kSeeLog);
        return failed("The new game can't be read back (" + executable_identity.error() + ")." + kHeld);
    }

    // Stage beside the old one and swap: a failure leaves the old game working.
    const Settling settling = settle_on_disk(linked, 0, &cancel);  // (before built-with.txt vouches for it)
    still_writing = settling.writing;
    if (cancel) return stopped();
    if (!settling.failed.empty()) return failed("Can't write " + show(linked) + ". Is the drive full or read-only?");
    const fs::path game = kit.game_exe();
    const bool had_game = fs::exists(long_path(game), ec);
    if (ec) return failed("Can't check " + show(game) + ": " + ec.message() + ".");
    fs::path staged = game;
    staged += ".new";
    fs::path previous = game;
    previous += ".previous";
    // Each step tried again for a moment (settled): a virus scanner reads the
    // new program as soon as it is there.
    settled([&] {
        fs::remove(long_path(staged), ec);
        fs::rename(long_path(linked), long_path(staged), ec);
        return !ec;
    }, cancel, kGamePatience);
    if (ec) return failed("Can't move the game into " + show(work) + ": " + ec.message() + "." + kHeld);
    if (cancel) {
        fs::remove(long_path(staged), ec);
        return stopped();
    }
    std::expected<void, std::string> replaced;
    settled([&] {
        replaced = swap_in(game, staged, previous);
        return replaced.has_value();
    }, cancel, kGamePatience);
    if (!replaced) {
        fs::remove(long_path(staged), ec);
        // (No game was there before: none can be running.)
        if (!had_game) return failed("Can't move the game into " + show(work) + ": " + replaced.error() + "." + kHeld);
        return failed("Can't replace " + kit.exe + " (" + replaced.error() + "). If the game is still running, close it and try again.");
    }
    const auto record = *identity + "\n" + *input_identity + "\n" + *executable_identity + "\n" + (kit.input_program.empty() ? std::string() : std::string(kByProgram) + "\n");
    std::expected<void, std::string> stamp;
    settled([&] {
        stamp = write_file(work / "built-with.txt", record);
        return stamp.has_value();
    }, cancel);
    if (!stamp) {
        if (had_game) {
            const auto restored = rename_over(long_path(previous), long_path(game));
            if (!restored)
                return failed(stamp.error() + " Can't restore the previous game from " + show(previous) + ": " + restored.error() + ".");
        } else {
            fs::remove(long_path(game), ec);
            if (ec) return failed(stamp.error() + " Can't remove the incomplete installation: " + ec.message() + ".");
        }
        return failed(stamp.error());
    }
    digests.save();  // the next start needn't read the disc again
    trim_cache(kit.cache(), options.cache_bytes.value_or(kit.cache_mb << 20));
    // The objects are in the cache, which the next build takes them from: a second copy of them all only takes room.
    remove_tree(work / "obj", ec);
#if !defined(__APPLE__)  // ("Play on iPad" compiles the Mac build's)
    // Nor is the C++ read again: the next build has the recompiler write it anew. (But for a recompiler
    // that keeps a record of what it wrote, --stamp, and does nothing while all of that is there.)
    if (std::ranges::none_of(kit.steps, [](const std::string& step) { return step.contains("--stamp"); })) remove_tree(work / "gen", ec);
#endif
    log.line("Built " + kit.exe + " in " + took(build_start) + ": " + std::to_string(progress.cached.load()) + " of " +
             std::to_string(progress.total.load()) + " files from the cache.");
    progress.seconds = std::max<std::int64_t>((awake_ms() - build_start + 500) / 1000, 1);
    // What a whole build takes here, for the next one (not one the cache did most of).
    if (progress.cached * 10 <= progress.total)
        (void)write_file(kit.user / "launcher-build-time.txt", std::to_string(progress.seconds.load()) + "\n");
    if (kit.prepare_shaders && options.prepare_shaders) {
        progress.stage = Stage::PreparingShaders;
        progress.shaders = prepare_shaders(kit, input, options, cancel, log);
    }
    progress.stage = Stage::Done;
    return {};
}

}  // namespace qilin::launcher
