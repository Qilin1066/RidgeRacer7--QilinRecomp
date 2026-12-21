// Building the game from the player's data (build.hpp).
#include "build.hpp"

#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "disc_files.hpp"
#include "hash.hpp"
#include "input.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

#ifndef QILIN_LAUNCHER_VERSION
#define QILIN_LAUNCHER_VERSION "unknown"
#endif

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

// "kit/game.txt", or a game of several's "kit/games/<id>.txt": for messages.
std::string definition_name(const Kit& kit) { return kit.one_of_several() ? "kit/games/" + show(kit.definition.filename()) : "kit/game.txt"; }

constexpr const char* kSeeLog = " The details are in build.log (Show build.log opens it).";

// A game.txt command as a Command: the program first (a relative one is in
// the kit), run in work/.
std::expected<Command, std::string> kit_command(const Kit& kit, std::string_view text, const fs::path& input, const fs::path& out) {
    const auto words = expand_command(kit, text, input);
    if (!words) return std::unexpected(words.error());
    fs::path exe = from_utf8(words->front());
    if (exe.is_relative()) exe = kit.kit / exe;
    return tool(exe, {words->begin() + 1, words->end()}, kit.work, out);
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
constexpr auto kFollowDirectoryLinks = fs::directory_options::follow_directory_symlink;

std::expected<FileList, std::string> files_under(const fs::path& root, bool optional = false, const std::atomic<bool>* cancel = nullptr,
                                                fs::directory_options options = fs::directory_options::none) {
    if (cancel && *cancel) return std::unexpected(std::string("The build was stopped."));
    if (optional && root.empty()) return FileList{};
    const fs::path native = long_path(root);
    FileList out;
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(native, options, ec);
    if (optional && ec == std::errc::no_such_file_or_directory) return out;
    const bool follow = options == kFollowDirectoryLinks;
    std::vector<fs::path> ancestors;
    if (follow && !ec) ancestors.push_back(fs::canonical(native, ec));
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        if (cancel && *cancel) return std::unexpected(std::string("The build was stopped."));
        const auto status = it->status(ec);
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
        if (ec) break;
        if (follow && fs::is_directory(status)) {
            ancestors.resize(static_cast<std::size_t>(it.depth()) + 1);
            const auto resolved = fs::canonical(it->path(), ec);
            if (ec) break;
            if (std::ranges::find(ancestors, resolved) != ancestors.end())
                return std::unexpected("Can't list " + show(root) + ": directory link cycles back through " + show(it->path()) + ".");
            ancestors.push_back(resolved);
        }
        if (!fs::is_regular_file(status)) continue;
        auto name = generic_path_text(it->path().lexically_relative(native));
        if (!name) return std::unexpected("Can't list " + show(root) + ": a filename has no UTF-8 spelling.");
        out.emplace_back(std::move(*name), it->path());
    }
    if (ec) return std::unexpected("Can't list " + show(root) + ": " + ec.message() + ".");
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

FileDigests::FileDigests(fs::path file) : file_(std::move(file)) {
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

std::expected<std::string, std::string> FileDigests::digest(const fs::path& path, const std::atomic<bool>* cancel) {
    if (cancel && *cancel) return std::unexpected(std::string("The build was stopped."));
    std::error_code ec;
    const auto absolute = fs::absolute(path, ec);
    const auto before = ec ? std::nullopt : file_stamp(path);
    const std::string key = before ? show(absolute) + "|" + before->key : std::string();
    if (!key.empty() && key.find('\n') == std::string::npos) {
        if (const auto it = used_.find(key); it != used_.end()) return it->second;
        if (const auto it = known_.find(key); it != known_.end()) {
            used_.emplace(key, it->second);
            return it->second;
        }
    }
    auto digest = sha256_file(path, cancel);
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

std::expected<std::string, std::string> build_input_identity(const fs::path& input, const std::atomic<bool>* cancel, FileDigests* digests) {
    if (cancel && *cancel) return std::unexpected(std::string("The build was stopped."));
    if (input.empty()) return std::unexpected("No build input was specified.");
    if (!generic_path_text(input)) return std::unexpected("The build input has no UTF-8 spelling: " + show(input) + ".");
    std::error_code ec;
    const auto root = fs::weakly_canonical(long_path(input), ec);
    if (ec) return std::unexpected("Can't resolve " + show(input) + ": " + ec.message() + ".");
    const auto status = fs::status(long_path(root), ec);
    if (ec) return std::unexpected("Can't inspect " + show(input) + ": " + ec.message() + ".");
    Sha256 fingerprint;
    fingerprint.add(hash_text(show(root)));
    const auto add_digest = [&](std::string_view name, std::string_view digest) {
        fingerprint.add(hash_text(name));
        fingerprint.add(digest);
    };
    const auto add_file = [&](std::string_view name, const fs::path& path) -> std::expected<void, std::string> {
        const auto digest = digests ? digests->digest(path, cancel) : sha256_file(path, cancel);
        if (!digest) return std::unexpected(digest.error());
        add_digest(name, *digest);
        return {};
    };
    if (fs::is_regular_file(status)) {
        const auto extension = lower(show(input.extension()));
        if (extension == ".cue" || extension == ".gdi") {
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
                if (auto added = add_file(show(*resolved), *resolved); !added) return std::unexpected(added.error());
            }
        } else if (auto added = add_file({}, root); !added) {
            return std::unexpected(added.error());
        }
    } else if (fs::is_directory(status)) {
        // The game can load files through a directory link, so changes there invalidate the build too.
        const auto files = files_under(root, false, cancel, kFollowDirectoryLinks);
        if (!files) return std::unexpected(files.error());
        for (const auto& [name, path] : *files)
            if (auto added = add_file(name, path); !added) return std::unexpected(added.error());
    } else {
        return std::unexpected(show(input) + " is not a file or folder.");
    }
    if (cancel && *cancel) return std::unexpected(std::string("The build was stopped."));
    return fingerprint.hex();
}

namespace {

struct BuildStamp {
    std::string_view kit, input, executable;
};

BuildStamp parse_build_stamp(std::string_view text) {
    const auto line = [&] {
        const auto end = std::min(text.find('\n'), text.size());
        const auto value = trim(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        return value;
    };
    return {line(), line(), line()};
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
template <class Step>
bool settled(Step step, const std::atomic<bool>& cancel) {
#if defined(_WIN32)
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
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

std::uintmax_t size_under(const fs::path& root) {
    std::uintmax_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file_error;
        if (!it->is_regular_file(file_error)) continue;
        const auto size = it->file_size(file_error);
        if (!file_error) total += size;
    }
    return total;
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

BuildLog::BuildLog(const fs::path& path) : file_(long_path(path), std::ios::binary | std::ios::trunc) {}

void BuildLog::line(std::string_view text) {
    const std::lock_guard lock(mutex_);
    file_ << text << "\r\n";
    file_.flush();
}

void BuildLog::tool(const Command& command, const fs::path& output, std::string_view result) {
    const std::string text = "> " + describe_command(command);
    // At most its first 4 MiB (a compiler's first errors are what matter): a
    // tool that prints gigabytes would otherwise be read into memory whole.
    constexpr std::size_t kMost = std::size_t{4} << 20;
    std::string printed;
    std::uintmax_t more = 0;
    const fs::path native = output.empty() ? output : long_path(output);
    {
        std::ifstream in(native, std::ios::binary);
        if (in) {
            printed.resize(kMost);
            in.read(printed.data(), static_cast<std::streamsize>(kMost));
            printed.resize(static_cast<std::size_t>(in.gcount()));
            std::error_code size_ec;
            const std::uintmax_t size = fs::file_size(native, size_ec);
            if (!size_ec && size > printed.size()) more = size - printed.size();
        }
    }
    std::error_code ec;
    fs::remove(native, ec);
    const std::lock_guard lock(mutex_);
    file_ << text << "\r\n";
    if (!printed.empty()) {
        file_ << printed;
        if (printed.back() != '\n') file_ << "\r\n";
    }
    if (more) file_ << "(" << more << " more bytes of its output left out)\r\n";
    if (!result.empty()) file_ << "(" << result << ")\r\n";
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
    else std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / (1ull << 20));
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
    std::error_code ec;
    const fs::space_info space = fs::space(work, ec);
    const bool nearly_none = !ec && space.available < (std::uintmax_t{64} << 20);
    if (!log_says && !nearly_none) return {};
    return " The disk is full: " + disk_of(work) + " has " + (ec ? std::string("almost nothing") : show_bytes(space.available)) + " free. " +
           make_room_advice();
}

std::expected<std::string, std::string> build_identity(const Kit& kit) {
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
        auto files = files_under(kit.kit / directory, true, nullptr, kFollowDirectoryLinks);
        if (!files) return std::unexpected(files.error());
        for (auto& [rel, path] : *files) parts.emplace_back(std::string(directory) + "/" + rel, std::move(path));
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
            const auto h = sha256_file(path);
            if (!h) return std::unexpected("This download is incomplete: " + h.error() + ". Unpack it again.");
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

bool up_to_date(const Kit& kit, const std::string& identity, const fs::path& input) {
    const auto recorded = read_file(kit.work / "built-with.txt", 8192);
    if (!recorded) return false;
    const auto stamp = parse_build_stamp(*recorded);
    if (stamp.kit != identity || stamp.executable.size() != 64) return false;
    // At every start and every Play: remembered digests, not gigabytes read again.
    FileDigests digests(kit.user / "input-hashes.txt");
    const auto executable = digests.digest(kit.game_exe());
    bool current = executable && *executable == stamp.executable;
    if (current && !input.empty()) {
        const auto input_identity = build_input_identity(input, nullptr, &digests);
        current = input_identity && *input_identity == stamp.input;
    }
    digests.save();
    return current;
}

std::expected<std::vector<std::string>, std::string> compile_lifted(const CompileJob& job, BuildLog& log, BuildProgress& progress,
                                                                   const std::atomic<bool>& cancel) {
    const auto stopped = [] { return std::unexpected(std::string("The build was stopped.")); };
    if (cancel) return stopped();
    std::error_code ec;
    const fs::path& work = job.cwd;
    const fs::path gen = work / from_utf8(job.gen);
    const fs::path obj = work / from_utf8(job.obj);
    const auto compiler_tool = [&](const std::vector<std::string>& args, const fs::path& out) {
        Command c = tool(job.compiler, job.compiler_args, work, out);
        c.args.insert(c.args.end(), args.begin(), args.end());
        c.environment = job.environment;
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
    const auto generated = files_under(gen, false, &cancel);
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
    // flags, the compiler, the lifted headers and the kit's headers.
    std::string common = "object-cache-v4";
    const auto key_part = [&](std::string_view value) {
        common += std::to_string(value.size());
        common += ':';
        common += value;
    };
    key_part(job.target);
    key_part(show(job.compiler));
    const auto compiler_content = sha256_file(job.compiler, &cancel);
    if (cancel) return stopped();
    if (!compiler_content) return std::unexpected("Can't fingerprint the compiler: " + compiler_content.error() + "." + job.see_log);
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
        const auto code = run(version, &cancel);
        const auto text = read_file(version.out, 4 * 1024 * 1024);
        log.tool(version, version.out, code ? describe_exit(*code) : code.error());
        if (cancel) return stopped();
        if (!code || *code != 0 || !text)
            return std::unexpected("The compiler doesn't start (" + (code ? describe_exit(*code) : code.error()) + ")." + job.see_log);
        key_part(*text);
    }
    for (const auto& [rel, path] : *generated) {
        if (cancel) return stopped();
        const std::string ext = lower(show(path.extension()));
        if (ext == ".cpp") continue;  // source units are keyed individually
        const auto h = sha256_file(path, &cancel);
        if (cancel) return stopped();
        if (!h) return std::unexpected("The recompiler's dependency " + show(gen / from_utf8(rel)) + " can't be read (" + h.error() + ")." + job.see_log);
        key_part("gen/" + rel);
        key_part(*h);
    }
    const auto headers = files_under(job.include, true, &cancel, kFollowDirectoryLinks);
    if (!headers) return std::unexpected(headers.error() + job.see_log);
    for (const auto& [rel, path] : *headers) {
        if (cancel) return stopped();
        const auto h = sha256_file(path, &cancel);
        if (cancel) return stopped();
        if (!h) return std::unexpected("This download is incomplete: " + h.error() + ". Unpack it again.");
        key_part("include/" + rel);
        key_part(*h);
    }
    {
        // The toolchain by each file's path, size and modification time (stat only: the
        // toolchain is tens of thousands of files, too many to read for every build on a
        // Raspberry Pi). The compiler executable itself was hashed above.
        std::string listing;
        const auto add = [&](std::string_view rel, const fs::path& path) {
            std::error_code stat_error;  // (not `ec`: GCC's -Wshadow, an outer one)
            const auto size = fs::file_size(path, stat_error);
            const auto time = stat_error ? fs::file_time_type{} : fs::last_write_time(path, stat_error);
            listing += std::string(rel) + "|" + (stat_error ? std::string("?") : std::to_string(size) + "|" +
                                                     std::to_string(static_cast<long long>(time.time_since_epoch().count()))) + "\n";
        };
        add("compiler", job.compiler);
        if (!job.toolchain.empty()) {
            const auto tools = files_under(job.toolchain, false, &cancel, kFollowDirectoryLinks);
            if (!tools) return std::unexpected(tools.error() + job.see_log);
            for (const auto& [rel, path] : *tools) {
                if (cancel) return stopped();
                add(rel, path);
            }
        }
        key_part("toolchain");
        key_part(hash_text(listing));
    }
    const std::string common_key = hash_text(common);

    progress.total = static_cast<int>(sources.size());
    progress.stage = Stage::Compiling;
    // The cache is in the data folder, whose path the player doesn't choose:
    // past Windows' 260-character limit it still works (platform.hpp).
    const fs::path cache = long_path(job.cache);
    fs::create_directories(long_path(obj), ec);
    if (ec) return std::unexpected("Can't make the folder " + show(obj) + ": " + ec.message() + "." + job.see_log);
    // Without a cache folder the build still works (every file is compiled), but says why it is slow.
    fs::create_directories(cache, ec);
    if (ec) log.line("No object cache (" + show(job.cache) + ": " + ec.message() + "): every file is compiled.");
    std::vector<const Source*> misses;
    for (Source& s : sources) {
        if (cancel) return stopped();
        const auto digest = sha256_file(gen / from_utf8(s.name), &cancel);
        if (cancel) return stopped();
        if (!digest) return std::unexpected("The recompiler's output can't be read (" + digest.error() + ")." + job.see_log);
        const auto compiler_input = job.gen + "/" + s.name;
        s.key = hash_text(common_key + std::to_string(compiler_input.size()) + ":" + compiler_input + *digest);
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
        } else {
            misses.push_back(&s);
        }
    }

    // Compile the rest: one worker per core, each taking the next largest.
    if (!misses.empty()) {
        unsigned jobs = job.jobs ? job.jobs : std::max(1u, std::thread::hardware_concurrency());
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
        jobs = static_cast<unsigned>(std::min<std::size_t>(jobs, misses.size()));
        std::atomic<std::size_t> next{0};
        std::atomic<bool> broken{false};
        std::mutex error_mutex;
        std::string error;
        const auto worker = [&] {
            for (;;) {
                if (broken || cancel) return;
                const std::size_t i = next++;
                if (i >= misses.size()) return;
                const Source& s = *misses[i];
                const fs::path object = obj / from_utf8(s.stem + ".o");
                std::error_code rm;
                std::string disk_full;  // read from the compiler's output before the log takes it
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
                    const auto result = run(cc, &cancel);
                    if (!result || *result != 0) disk_full = disk_full_note(work, cc.out);
                    log.tool(cc, cc.out, result ? describe_exit(*result) : result.error());
                    return result;
                }();
                if (!code || *code != 0 || !nonempty_file(object)) {
                    if (cancel) return;
                    const std::lock_guard lock(error_mutex);
                    if (!broken.exchange(true)) {
                        const std::string reason = !code ? code.error() : *code != 0 ? describe_exit(*code) : "the compiler produced no object";
                        error = "Compiling " + s.name + " failed (" + reason + ")." + disk_full + job.see_log;
                    }
                    return;
                }
                // Into the cache: written beside, then renamed, so a half-written object is never taken.
                // A failure costs only a recompile next time, but is logged: a cache that never fills
                // otherwise just looks like slow builds.
                std::error_code keep;
                const fs::path cached = cache / from_utf8(s.key + ".o");
                fs::path temporary = cached;
                temporary += from_utf8("." + unique_suffix() + ".tmp");
                if (write_cached_object(object, temporary, s.key, cancel) && !cancel)
                    settled([&] {
                        keep.clear();
                        fs::rename(temporary, cached, keep);
                        return !keep;
                    }, cancel);
                else keep = std::make_error_code(std::errc::io_error);
                if (keep) {
                    if (!cancel) log.line("Not cached (" + keep.message() + "): " + s.name);
                    std::error_code cleanup;
                    fs::remove(temporary, cleanup);
                }
                ++progress.done;
            }
        };
        // std::thread, joined here: the Intel Macs' Apple Clang has no std::jthread.
        std::vector<std::thread> pool;
        pool.reserve(jobs);
        std::error_code worker_error;
        for (unsigned j = 0; j < jobs; ++j) {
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
        if (cancel) return std::unexpected(std::string("The build was stopped."));
        if (broken) return std::unexpected(error);
    }
    if (cancel) return std::unexpected(std::string("The build was stopped."));

    std::vector<std::string> objects;
    for (const Source& s : sources) objects.push_back(job.obj + "/" + s.stem + ".o");
    std::sort(objects.begin(), objects.end());
    return objects;
}

std::expected<Command, std::string> game_command(const Kit& kit, const fs::path& selection) {
    std::error_code input_error;
    const fs::path input = selection.empty() || selection.is_absolute() ? selection : fs::absolute(selection, input_error);
    if (input_error) return std::unexpected("Can't resolve " + show(selection) + ": " + input_error.message() + ".");
    auto words = expand_command(kit, "game " + kit.run_args, input);
    if (!words) return std::unexpected(definition_name(kit) + "'s run_args can't be used (" + words.error() + "). Unpack the download again.");
    Command c;
    c.exe = kit.game_exe();
    c.args.assign(words->begin() + 1, words->end());
    c.cwd = kit.top;
    c.out = kit.run_log();
    c.err = kit.run_errors();
    c.build_tool = false;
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
        fs::remove_all(long_path(scratch), ec);
        return skipped("couldn't make a scratch disk: " + why);
    }
    command->args.insert(command->args.begin(), {"--prepare-shaders", show(disk)});
    command->out = long_path(scratch / "prepare.log");
    command->err.clear();
    command->build_tool = true;
    for (const auto& variable : options.game_environment) command->environment.push_back(variable);
    log.line("Preparing shaders using an isolated scratch disk (up to 18 seconds).");
    const auto deadline = std::chrono::steady_clock::now() + 18s;
    bool ready = false;
    std::string result;
    auto process = Process::start(*command);
    if (process) {
        while (process->running() && !cancel && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(50ms);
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
    fs::remove_all(long_path(scratch), ec);  // only the folder claimed above, after the game exited
    if (ec) log.line("Couldn't remove shader preparation scratch files: " + ec.message());
    if (!ready) return skipped(result);
    log.line("Shader preparation finished.");
    return ShaderPreparation::Ready;
}

}  // namespace

std::expected<void, std::string> build_game(const Kit& kit, const fs::path& selection, BuildProgress& progress,
                                            const std::atomic<bool>& cancel, const BuildOptions& options) {
    progress.stage = Stage::Checking;
    progress.done = 0;
    progress.total = 0;
    progress.cached = 0;
    progress.shaders = ShaderPreparation::NotRequested;
    if (cancel) return std::unexpected(std::string("The build was stopped."));
    std::error_code ec;
    const fs::path input = selection.empty() ? selection : fs::absolute(selection, ec);
    if (ec) return std::unexpected("Can't resolve " + show(selection) + ": " + ec.message() + ".");
    const fs::path& work = kit.work;
    fs::create_directories(long_path(work / "logs"), ec);
    if (ec) return std::unexpected("Can't make the folder " + show(work) + ": " + ec.message() + ".");
    BuildLog log(kit.build_log());
    // Everything below is told through build.log: a build that can't write it would fail without a word.
    if (!log.ok()) return std::unexpected("Can't write " + show(kit.build_log()) + ". Is the drive full or read-only?");
    log.line(kit.title + " QilinRecomp " + kit.version + " (launcher " QILIN_LAUNCHER_VERSION ")");
    log.line(capitalised(kit.input_noun) + ": " + show(input));
    const auto failed = [&](std::string message) -> std::unexpected<std::string> {
        log.line("Stopped: " + message);
        return std::unexpected(std::move(message));
    };
    const auto stopped = [&] { return failed("The build was stopped."); };
    // The compiler, with what the kit puts before its arguments (zig's "c++").
    const auto compiler_tool = [&](const std::vector<std::string>& args, const fs::path& out) {
        Command c = tool(kit.compiler(), kit.compiler_args, work, out);
        c.args.insert(c.args.end(), args.begin(), args.end());
        return c;
    };

    if (options.check_input) {
        const InputCheck check = check_input(kit, input, &cancel);
        if (cancel) return stopped();
        if (!check.ok) return failed(check.message);
        log.line("Identified: " + check.message);
    }
    if (cancel) return stopped();
    const auto identity = build_identity(kit);
    if (!identity) return failed(identity.error());
    log.line("Kit: " + *identity);
    const auto input_identity = build_input_identity(input, &cancel);
    if (cancel) return stopped();
    if (!input_identity) return failed(input_identity.error());

    // Room for gen/, obj/ and the game (less what an earlier build left there).
    const fs::space_info space = fs::space(work, ec);
    if (!ec) {
        const std::uintmax_t have = size_under(work / "gen") + size_under(work / "obj");
        const std::uintmax_t want = options.need_bytes.value_or(kit.build_space_mb << 20);
        const std::uintmax_t need = want > have ? want - have : 0;
        if (space.available < need)
            return failed("Building the game needs about " + show_bytes(need) + " free on " + disk_of(work) + ", and it has " +
                          show_bytes(space.available) + " free. " + make_room_advice());
    }
    if (cancel) return stopped();

    // The recompiler's steps (game.txt's step.1 to step.9), in order, in
    // work/. (qilin lift leaves files whose text is unchanged alone, so their
    // objects come from the cache.)
    progress.stage = Stage::Recompiling;
    progress.total = static_cast<int>(kit.steps.size());
    for (std::size_t i = 0; i < kit.steps.size(); ++i) {
        const auto command = kit_command(kit, kit.steps[i], input, work / "logs" / ("step-" + std::to_string(i + 1) + ".log"));
        if (!command)
            return failed(definition_name(kit) + "'s step." + std::to_string(i + 1) + " can't be used (" + command.error() + "). Unpack the download again.");
        const auto code = run(*command, &cancel);
        const std::string disk_full = code && *code != 0 ? disk_full_note(work, command->out) : std::string();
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
    progress.done = 0;
    progress.total = 0;

    // The kit's flags (build-flags.txt), paths relative to work\ where the
    // kit is beside it (macOS: work/ is in the data folder, the kit in the
    // app, so its whole path; each flag is one argument, spaces and all).
    const auto flag_text = read_file(kit.flags_file());
    if (!flag_text) return failed("This download's kit/build-flags.txt can't be read (" + flag_text.error() + "). Unpack it again.");
    const auto vars = parse_settings(*flag_text);
    // (work/<game>/ for a game of several: ../../kit.)
    std::error_code same_ec;
    std::string kit_dir = show(kit.kit);
    if (fs::equivalent(kit.kit, work.parent_path() / "kit", same_ec)) kit_dir = "../kit";
    else if (fs::equivalent(kit.kit, work.parent_path().parent_path() / "kit", same_ec)) kit_dir = "../../kit";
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
    const fs::path linked = work / "obj" / from_utf8(kit.exe);  // moved to work/<exe> below
    fs::remove(long_path(linked), ec);
    if (ec) return failed("Can't remove the previous linker output " + show(linked) + ": " + ec.message() + ".");
    {
        Command link = compiler_tool(ldflags, work / "logs" / "link.log");
        link.args.push_back("-o");
        link.args.push_back("obj/" + kit.exe);
        link.args.insert(link.args.end(), objects->begin(), objects->end());
        if (!kit.runner_lib.empty()) link.args.push_back(kit_dir + "/" + kit.runner_lib);
        link.args.insert(link.args.end(), libs.begin(), libs.end());
        const auto code = run(link, &cancel);
        const std::string disk_full = !code || *code != 0 || !nonempty_file(linked) ? disk_full_note(work, link.out) : std::string();
        log.tool(link, link.out, code ? describe_exit(*code) : code.error());
        if (cancel) return stopped();
        if (!code || *code != 0 || !nonempty_file(linked)) {
            const std::string reason = !code ? code.error() : *code != 0 ? describe_exit(*code) : "the linker produced no executable";
            return failed("Linking the game failed (" + reason + ")." + disk_full + kSeeLog);
        }
    }

    const auto final_input_identity = build_input_identity(input, &cancel);
    if (cancel) return stopped();
    if (!final_input_identity) return failed(final_input_identity.error());
    if (*final_input_identity != *input_identity)
        return failed("The build input changed during the build. Choose it again and rebuild.");
    const auto executable_identity = sha256_file(linked, &cancel);
    if (cancel) return stopped();
    if (!executable_identity) return failed(executable_identity.error());

    // Stage beside the old one and swap: a failure leaves the old game working.
    const fs::path game = kit.game_exe();
    const bool had_game = fs::exists(long_path(game), ec);
    if (ec) return failed("Can't check " + show(game) + ": " + ec.message() + ".");
    fs::path staged = game;
    staged += ".new";
    fs::path previous = game;
    previous += ".previous";
    fs::remove(long_path(staged), ec);
    fs::rename(long_path(linked), long_path(staged), ec);
    if (ec) return failed("Can't move the game into " + show(work) + ": " + ec.message() + ".");
    if (cancel) {
        fs::remove(long_path(staged), ec);
        return stopped();
    }
    if (const auto replaced = swap_in(game, staged, previous); !replaced) {
        fs::remove(long_path(staged), ec);
        return failed("Can't replace " + kit.exe + " (" + replaced.error() + "). If the game is still running, close it and try again.");
    }
    const auto record = *identity + "\n" + *input_identity + "\n" + *executable_identity + "\n";
    if (const auto stamp = write_file(work / "built-with.txt", record); !stamp) {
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
    trim_cache(kit.cache(), options.cache_bytes.value_or(kit.cache_mb << 20));
    log.line("Built " + kit.exe + ": " + std::to_string(progress.cached.load()) + " of " + std::to_string(progress.total.load()) +
             " files from the cache.");
    if (kit.prepare_shaders && options.prepare_shaders) {
        progress.stage = Stage::PreparingShaders;
        progress.shaders = prepare_shaders(kit, input, options, cancel, log);
    }
    progress.stage = Stage::Done;
    return {};
}

}  // namespace qilin::launcher
