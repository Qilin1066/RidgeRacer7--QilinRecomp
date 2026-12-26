// The Update button (update.hpp).
#include "update.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <functional>
#include <cstring>
#include <map>
#include <mutex>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "build.hpp"
#include "extras.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "tidy.hpp"

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

fs::path with_suffix(fs::path p, std::string_view suffix) {
    p += from_utf8(suffix);
    return p;
}

// Each download has a folder of its own beside the download's folder,
// <top>.qilin-update-<ticks>-<n>. A finished or failed update removes it. One
// left behind (the launcher was closed or killed during a download, or the
// folder couldn't be removed) is removed at the next start (clean_after_update),
// unless it holds a kept-file: then it holds the only copy of what a failed
// undo moved (stuck), or a disk image that may still be mounted (macOS), and
// it stays for the player.
constexpr std::string_view kStagingInfix = ".qilin-update-";
constexpr std::string_view kKeptFile = "KEPT.txt";
// What it says while the kit and the launcher change places. A later start finishes that update and
// removes the folder (over 1 GB), but only once the new kit is seen to be whole (kNewVersionFile):
// until then the previous one in it may be the only good one.
[[maybe_unused]] constexpr std::string_view kStoppedPartWay =
    "An update was stopped part-way: the previous kit is in previous-kit. "
    "Put previous-kit back as the kit folder beside the launcher, or unpack a new download.";
// Held (platform.hpp's FileLock) by the launcher whose download it is, for as long as it uses the
// folder: another launcher's cleanup of the same download (another user's, or one with another
// data folder, whose claim_folder doesn't see this one) leaves such a folder alone. Before, it
// removed a download in progress, or half of one on Windows, whose open files stay.
constexpr std::string_view kInUseFile = "in-use.lock";

bool decimal(std::string_view text) { return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos; }

// What staging_folder() puts after kStagingInfix: the clock's count (perhaps negative: its
// epoch is unspecified), '-', a serial. Only such a folder is this launcher's to remove: a
// player's own folder named "<download>.qilin-update-copy" was removed with everything in it.
bool staging_suffix(std::string_view text) {
    if (text.starts_with('-')) text.remove_prefix(1);
    const auto dash = text.find('-');
    return dash != std::string_view::npos && decimal(text.substr(0, dash)) && decimal(text.substr(dash + 1));
}

// A launcher an update moved aside ("Play <title>.exe.old", "Play <title>.exe.<count>.old") or
// left half-placed (".qilin-new"): not any file the player named "Play ... .old".
bool retired_launcher(std::string_view name) {
    if (!name.starts_with("Play ")) return false;
    if (name.ends_with(".qilin-new")) name.remove_suffix(std::string_view(".qilin-new").size());
    else if (name.ends_with(".old")) name.remove_suffix(std::string_view(".old").size());
    else return false;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos && decimal(name.substr(dot + 1))) name = name.substr(0, dot);
    const std::string_view suffix = executable_suffix();
    return name.size() > std::string_view("Play ").size() + suffix.size() && name.ends_with(suffix);
}

// A new launcher under a name of its own for the moment in which "Play <title>" is nobody's:
// "Play <title>.qilin-next.exe". It starts like any other, so a launcher ended in that moment
// leaves something to start; its start makes "Play <title>.exe" again (clean_after_update).
constexpr std::string_view kStandIn = ".qilin-next";
#if !defined(__APPLE__)
fs::path stand_in_for(const fs::path& launcher) {
    std::string name = show(launcher.filename());
    name.resize(name.size() - executable_suffix().size());
    return launcher.parent_path() / from_utf8(name + std::string(kStandIn) + std::string(executable_suffix()));
}
#endif
// The launcher a stand-in is for; empty for any other name.
fs::path launcher_of(const fs::path& stand_in) {
    std::string name = show(stand_in.filename());
    const std::string ending = std::string(kStandIn) + std::string(executable_suffix());
    if (!name.starts_with("Play ") || !name.ends_with(ending) || name.size() <= std::string_view("Play ").size() + ending.size()) return {};
    name.resize(name.size() - ending.size());
    return stand_in.parent_path() / from_utf8(name + std::string(executable_suffix()));
}

// Startup cleanup and a new install may coincide within the launcher. Never destroyed: the
// cleanup's detached thread may still be retrying (for up to ten seconds) when the launcher
// closes, and must not lock a mutex or read a set the program's exit has destroyed.
std::mutex& update_files = *new std::mutex;
// This launcher's own downloads in progress, which the cleanup leaves alone.
std::set<fs::path>& active_staging = *new std::set<fs::path>;
// Their in-use locks (with update_files).
std::map<fs::path, FileLock>& staging_locks = *new std::map<fs::path, FileLock>;

// Lets go of a download folder's in-use lock, before the folder is removed (an open lock file
// can't be on Windows). `swapping`: the install's own hold of update_files, which it has from the
// swap on and not before. Taken a second time by the same thread it never came back: every
// update by launchers 40 to 42 put the new version in place and then stood still.
void release_staging_lock(const fs::path& staging, const std::unique_lock<std::mutex>& swapping) {
    std::unique_lock lock(update_files, std::defer_lock);
    if (!swapping.owns_lock()) lock.lock();
    staging_locks.erase(staging);
}

// Whether another launcher is using a download folder of this download now: its in-use lock is
// held. One without a lock file is an older launcher's, or one whose launcher was killed between
// making it and locking it (a moment): neither is in use.
bool staging_in_use(const fs::path& staging) {
    const fs::path lock_file = staging / from_utf8(kInUseFile);
    std::error_code ec;
    if (fs::symlink_status(long_path(lock_file), ec).type() != fs::file_type::regular) return false;
    return !FileLock::try_hold(lock_file).has_value();  // (held here only for the moment of the test)
}

#if defined(__APPLE__)
// Whether a staging folder holds a disk image's mount point (unpack's
// mounted-XXXXXX, or an older launcher's "mounted"): the image may still be
// attached there, so the folder isn't removed through it. Unreadable: taken as yes.
bool may_hold_mount(const fs::path& staging) {
    std::error_code ec;
    for (fs::directory_iterator it(long_path(staging), ec), end; !ec && it != end; it.increment(ec))
        if (show(it->path().filename()).starts_with("mounted")) return true;
    return ec && ec != std::errc::no_such_file_or_directory;
}
#endif

std::expected<fs::path, std::string> staging_folder(const Kit& kit) {
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = std::string(kStagingInfix) + std::to_string(now) + "-" + std::to_string(serial.fetch_add(1));
        const auto path = with_suffix(kit.top, name);
        const std::lock_guard lock(update_files);
        std::error_code ec;
        if (fs::create_directory(long_path(path), ec)) {
            auto held = FileLock::try_hold(path / from_utf8(kInUseFile));
            if (!held) {
                fs::remove_all(long_path(path), ec);
                return std::unexpected(std::string("can't mark the download folder as in use"));
            }
            staging_locks.insert_or_assign(path, std::move(*held));
            active_staging.insert(path);
            return path;
        }
        if (ec && ec != std::errc::file_exists) return std::unexpected(ec.message());
    }
    return std::unexpected("couldn't reserve a download directory");
}

// The end of a download's folder: removed (or, if that fails, left for the
// next start), and no longer this launcher's.
struct StagingRelease {
    const fs::path& path;
    ~StagingRelease() {
        const std::lock_guard lock(update_files);
        staging_locks.erase(path);
        active_staging.erase(path);
    }
};

// A download folder that must stay: why, for the player who finds it.
// Empty if the note was written; else what to tell the player: without the note the next start's
// cleanup removes the folder, which holds the only copy of what was moved out (and the note fails
// most often on a full drive, when such an update fails).
std::string keep_staging(const fs::path& staging, std::string_view why) {
    if (write_file(staging / from_utf8(kKeptFile), std::string(why) + "\n")) return {};
    return " Copy that folder somewhere else before starting the launcher again: it couldn't be marked as kept, and the "
           "launcher would remove it.";
}

struct ProgressStage {
    std::atomic<bool>& flag;
    explicit ProgressStage(std::atomic<bool>& active) : flag(active) { flag = true; }
    ~ProgressStage() { flag = false; }
};

#if !defined(__APPLE__)
// What the new version is, noted in the update's folder and on the drive before anything is moved:
// a line for the launcher it replaces, one for its own launcher (its SHA-256 and where it waits),
// then one for each file of its kit, with its size. (Not the SHA-256: reading the thousands of small
// files just unpacked, each looked at by the virus scanner first, takes minutes.)
constexpr std::string_view kNewVersionFile = "new-version.txt";
// From this size on, the kit's files are put on the drive before the swap. The small ones aren't,
// and a power cut can leave them there but empty, or of the right length with zeros from some point on.
constexpr std::uintmax_t kLargeFile = 1 << 20;

// Whether a file of the new kit is there as it was unpacked.
bool as_unpacked(const fs::path& file, std::uintmax_t size) {
    std::error_code ec;
    if (fs::file_size(long_path(file), ec) != size || ec) return false;
    if (size == 0 || size >= kLargeFile) return true;
    const auto text = read_file(file, kLargeFile);
    if (!text) return false;
    const std::size_t last = (text->size() - 1) / 4096 * 4096;  // (the drive's smallest piece)
    return text->find_first_not_of('\0', last) != std::string::npos;
}

struct NewVersion {
    std::string replaces;              // the name of the launcher it replaces
    fs::path launcher;                 // its own launcher, in the update's folder
    std::string launcher_hash;
    std::vector<std::pair<std::string, std::uintmax_t>> kit;  // a file's name in the kit, and its size
};

std::expected<void, std::string> note_new_version(const fs::path& staging, const fs::path& new_kit, const fs::path& new_launcher,
                                                  const fs::path& replaces, const std::atomic<bool>& cancel) {
    const auto launcher = sha256_file(new_launcher, &cancel);
    if (!launcher) return std::unexpected(launcher.error());
    std::string text = show(replaces.filename()) + "\n" + *launcher + " " + show(new_launcher.lexically_relative(staging)) + "\n";
    std::error_code ec;
    const fs::path root = long_path(new_kit);
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (cancel) return std::unexpected(std::string("stopped"));
        if (!it->is_regular_file(ec)) continue;
        const std::uintmax_t size = it->file_size(ec);
        if (ec) break;
        text += std::to_string(size) + " " + show(it->path().lexically_relative(root)) + "\n";
    }
    if (ec) return std::unexpected(ec.message());
    return write_file(staging / from_utf8(kNewVersionFile), text);
}

std::optional<NewVersion> read_new_version(const fs::path& staging) {
    const auto text = read_file(staging / from_utf8(kNewVersionFile), 64 << 20);
    if (!text) return std::nullopt;
    NewVersion out;
    std::size_t number = 0;
    for (std::string_view rest = *text; !rest.empty(); ++number) {
        const std::size_t end = rest.find('\n');
        if (end == std::string_view::npos) return std::nullopt;
        const std::string_view line = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        if (number == 0) {
            out.replaces = line;
            continue;
        }
        const std::size_t space = line.find(' ');
        if (space == std::string_view::npos || space + 1 == line.size()) return std::nullopt;
        if (number == 1) {
            out.launcher_hash = line.substr(0, space);
            out.launcher = staging / from_utf8(line.substr(space + 1));
        } else {
            std::uintmax_t size = 0;
            const auto [read_to, error] = std::from_chars(line.data(), line.data() + space, size);
            if (error != std::errc{} || read_to != line.data() + space) return std::nullopt;
            out.kit.emplace_back(line.substr(space + 1), size);
        }
    }
    // (Both launchers are names in the download's folder, nothing further off.)
    const std::string name = show(out.launcher.filename());
    if (out.kit.empty() || !portable_plain_name(name) || !name.starts_with("Play ") || out.replaces.empty() ||
        from_utf8(out.replaces).filename() != from_utf8(out.replaces))
        return std::nullopt;
    return out;
}

bool is_new_kit(const NewVersion& next, const fs::path& kit) {
    return std::ranges::all_of(next.kit, [&](const auto& file) { return as_unpacked(kit / from_utf8(file.first), file.second); });
}

// Whether a power cut left a small file of the kit here empty or ending in zeros, as is_new_kit sees it, but
// whichever version is here now: a later one's files have other sizes, and aren't damaged for that.
bool cut_short(const NewVersion& next, const fs::path& kit) {
    return std::ranges::any_of(next.kit, [&](const auto& file) {
        const fs::path here = kit / from_utf8(file.first);
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(long_path(here), ec);
        return !ec && file.second != 0 && (size == 0 || !as_unpacked(here, size));
    });
}
#endif

// Every file of the kit that the release's list names is there. (The list names the launcher and
// the licences too, which aren't the kit's.) Without a list nobody can say.
[[maybe_unused]] bool whole_kit(const fs::path& top, const fs::path& kit) {
    const auto list = read_file(kit / "files.txt", 64 << 20);
    if (!list) return false;
    bool named = false;
    for (std::string_view rest = *list; !rest.empty();) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        const std::string_view line = trim(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (!line.starts_with("kit/")) continue;
        named = true;
        std::error_code ec;
        if (!fs::is_regular_file(long_path(top / from_utf8(line)), ec)) return false;
    }
    return named;
}

// Moves `from` to `to`; on a failure, says so. A rename on Windows fails for
// a moment while a virus scanner or the search indexer holds a file in the
// folder just made or unpacked: each is tried again for about two seconds.
std::expected<void, std::string> move(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    for (const int wait_ms : {0, 50, 100, 200, 400, 600, 650}) {
        if (wait_ms) std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        fs::rename(long_path(from), long_path(to), ec);
        if (!ec) return {};
    }
    return std::unexpected(ec.message());
}

// A path that isn't a link (symlink_status, never following one): a download
// whose folders or launcher are links could point the swap anywhere.
bool plain_directory(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(long_path(p), ec).type() == fs::file_type::directory && !ec;
}
bool plain_file(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(long_path(p), ec).type() == fs::file_type::regular && !ec;
}

// What the update says about itself, kept in the data folder: the download,
// and whether its checksum was checked (GitHub publishes one for each asset).
void note_update(const Kit& kit, const Release& release, std::string_view what) {
    // The notes of one update kept together: each replaced the last, and a checksum that matched
    // was lost from the log when the unpacking after it failed.
    static std::string said, about;
    const std::string head = "version " + to_string(release.version) + "\n" + "download " + release.asset_name + "\n";
    if (about != head) about = head, said.clear();
    said += std::string(what) + "\n";
    (void)write_file(kit.user / "update.log", head + said);
}


#if !defined(__APPLE__)
// The new version's README, recomplauncher.json and licences, from its unpacked folder `root`.
// Optional: a failure leaves the old ones, or says where the old licences are.
// `between`: called when the old licences are aside and the new ones not there yet (the tests').
std::string bring_documents(const fs::path& top, const fs::path& root, const fs::path& staging, const std::function<void()>& between = {}) {
    std::error_code ec;
    // Replace the README through a temporary file
    // so an existing hard link keeps its other name and contents.
    // recomplauncher.json goes with them: it says what RecompLauncher asks for, and
    // newer releases ask for more (another game's disc), which an updated folder's
    // old copy never offered.
    for (const char* name : {"README.txt", "recomplauncher.json"}) {
        const fs::path doc = top / name;
        const auto doc_status = fs::symlink_status(long_path(doc), ec);
        if (plain_file(root / name) &&
            (doc_status.type() == fs::file_type::not_found || (!ec && fs::is_regular_file(doc_status)))) {
            if (const auto contents = read_file(root / name, 2 << 20); contents)
                (void)write_file(doc, *contents);
        }
    }
    if (!plain_directory(root / "LICENSES")) return {};
    const fs::path licences = top / "LICENSES";
    const auto licence_status = fs::symlink_status(long_path(licences), ec);
    const bool had_licences = !ec && fs::is_directory(licence_status);
    const fs::path previous = staging / "previous-licenses";
    if (licence_status.type() != fs::file_type::not_found && !(had_licences && move(licences, previous))) return {};
    if (between) between();
    if (move(root / "LICENSES", licences) || !had_licences) return {};
    if (const auto restored = move(previous, licences); !restored)
        return "Couldn't restore the licence files (" + restored.error() + "). They are kept at " + show(previous) + ".";
    return {};
}

// A name for a launcher moved aside, which the next start's clean-up knows: "<name>.old", or with a
// count where that is taken by one that can't go yet.
fs::path aside_name(const fs::path& launcher) {
    fs::path aside = with_suffix(launcher, ".old");
    std::error_code ec;
    fs::remove(long_path(aside), ec);
    if (fs::symlink_status(long_path(aside), ec).type() == fs::file_type::not_found) return aside;
    return with_suffix(launcher, "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".old");
}

// The rest of an update that ended with the new kit in place: the new launcher and the documents.
// `running`: the launcher that runs now, which may be the old one, and gets another name then.
// Whatever ends this in turn, there is a "Play ..." to start, and the next start goes on here.
std::expected<void, std::string> finish_update(const fs::path& top, const fs::path& staging, const NewVersion& next, fs::path& running) {
    const fs::path own = top / next.launcher.filename(), waiting = stand_in_for(own);
    const auto is_new = [&](const fs::path& p) {
        if (!plain_file(p)) return false;
        const auto hash = sha256_file(p);
        return hash && *hash == next.launcher_hash;
    };
    if (!is_new(own)) {
        // Beside the old one first, under the name that is only for this.
        if (!is_new(waiting)) {
            if (!is_new(next.launcher)) return std::unexpected("the new launcher isn't there");
            if (const auto moved = move(next.launcher, waiting); !moved) return moved;
        }
        fs::path from = waiting;
        if (waiting == running) {  // (it stays while it runs: a copy)
            from = with_suffix(own, ".qilin-new");
            std::error_code ec;
            fs::copy_file(long_path(waiting), long_path(from), fs::copy_options::overwrite_existing, ec);
            if (ec) return std::unexpected(ec.message());
        }
        std::error_code ec;
        if (fs::symlink_status(long_path(own), ec).type() != fs::file_type::not_found)
            if (const auto moved = move(own, aside_name(own)); !moved) return moved;
        if (const auto moved = move(from, own); !moved) return moved;
    }
    // The old one, where the new version has another title or the player had renamed it.
    if (const fs::path old = top / from_utf8(next.replaces); old != own && plain_file(old)) {
        if (const auto moved = move(old, next.replaces.starts_with("Play ") ? aside_name(old) : staging / "previous-launcher"); !moved) return moved;
        if (running == old) running = own;
    }
    if (std::string lost = bring_documents(top, next.launcher.parent_path(), staging); !lost.empty()) return std::unexpected(std::move(lost));
    return {};
}
#endif

// An asset can have the right GitHub name and still contain a different build.
std::expected<void, std::string> check_download_version(const fs::path& folder, const Release& release) {
    const auto text = read_file(folder / "VERSION", 1024);
    if (!text) return std::unexpected("The download has no readable kit/VERSION: " + text.error() + ".");
    const auto version = parse_version(trim(*text));  // as load_kits reads it (a tab or a space before it too)
    if (!version || *version != release.version)
        return std::unexpected("The download's kit version doesn't match release " + release.tag + ".");
    return {};
}

// " The disk is full..." after a step that failed with almost nothing left where it wrote, else "".
std::string full_note(const fs::path& staging) {
    std::error_code ec;
    const auto space = fs::space(long_path(staging), ec);
    if (ec || space.available >= (std::uintmax_t{64} << 20)) return {};
    return " The disk is full: free some space on it, then try again.";
}
#if defined(__APPLE__)
// The LSMinimumSystemVersion of an app's Info.plist (XML, as package-macos.sh writes it), or ""
// when it gives none this can read.
std::string minimum_macos(const fs::path& plist) {
    const auto text = read_file(plist, 1 << 20);
    if (!text) return {};
    constexpr std::string_view key = "<key>LSMinimumSystemVersion</key>";
    const auto at = text->find(key);
    if (at == std::string::npos) return {};
    const auto open = text->find_first_not_of(" \t\r\n", at + key.size());
    if (open == std::string::npos || text->compare(open, 8, "<string>") != 0) return {};
    const auto close = text->find("</string>", open + 8);
    return close == std::string::npos ? std::string() : text->substr(open + 8, close - open - 8);
}

// This Mac's macOS ("14.6.1"), or "" if it doesn't say.
std::string this_macos() {
    char text[64] = {};
    std::size_t size = sizeof text - 1;
    if (sysctlbyname("kern.osproductversion", text, &size, nullptr, 0) != 0) return {};
    return std::string(text, strnlen(text, sizeof text));
}

// Whether dotted version `a` is older than `b` (14.5 < 14.10 < 15); false if either isn't one.
bool older_version(std::string_view a, std::string_view b) {
    const auto parts = [](std::string_view text, std::uint32_t (&out)[3]) {
        for (std::uint32_t& part : out) {
            if (text.empty()) return true;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), part);
            if (error != std::errc{}) return false;
            text.remove_prefix(static_cast<std::size_t>(end - text.data()));
            if (!text.empty() && text.front() != '.') return false;
            if (!text.empty()) text.remove_prefix(1);
        }
        return text.empty();
    };
    std::uint32_t x[3] = {}, y[3] = {};
    if (!parts(a, x) || !parts(b, y)) return false;
    for (int i = 0; i < 3; ++i)
        if (x[i] != y[i]) return x[i] < y[i];
    return false;
}
#endif

// The newest release for this system, of those `accept` takes (empty: all).
std::expected<std::optional<Release>, std::string> newest_on_github(const Kit& kit, const std::atomic<bool>* cancel,
                                                                   const std::function<bool(const Version&)>& accept = {}) {
    if (kit.repo.empty()) return std::unexpected(std::string("This download doesn't say where its updates are published (game.txt has no repo)."));
    if (!github_repo(kit.repo))
        return std::unexpected("This download's game.txt says repo = " + kit.repo + ", which isn't a GitHub repository (owner/name).");
    constexpr size_t page_size = 100;
    // Bounded: an answer that ignores `page` (a proxy, a mirror) would repeat a
    // full page for ever, each a request of the 60 an hour GitHub allows. Ten
    // pages are a thousand releases.
    constexpr size_t max_pages = 10;
    const std::string url = "https://api.github.com/repos/" + kit.repo + "/releases?per_page=" + std::to_string(page_size);
    std::optional<Release> newest;
    for (size_t page = 1;; ++page) {
        if (page > max_pages)
            return std::unexpected("GitHub's list of releases didn't end after " + std::to_string(max_pages * page_size) +
                                   " releases. Try again later.");
        if (cancel && cancel->load()) return std::unexpected(std::string("The check was stopped."));
        const auto body = fetch_text(url + "&page=" + std::to_string(page),
                                     {"Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28"}, cancel);
        if (!body) return std::unexpected("Couldn't ask GitHub for updates: " + body.error() + ".");
        size_t release_count = 0;
        auto candidate = newest_release(*body, kit.release_tag_prefix, kit.release_asset_prefix, release_asset_suffix(), &release_count, accept);
        if (!candidate) return std::unexpected("GitHub's list of releases can't be read (" + candidate.error() + ").");
        if (*candidate && (!newest || (*candidate)->version > newest->version)) newest = std::move(**candidate);
        if (release_count < page_size) break;
    }
    return newest;
}

}  // namespace

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit, const std::atomic<bool>* cancel) {
    const auto found = newest_on_github(kit, cancel);
    if (!found) return std::unexpected(found.error());
    const std::optional<Release>& newest = *found;
    UpdateCheck out;
    if (!newest) {
        out.message = "There's no " + kit.download_title + " release for this system on GitHub yet.";
        return out;
    }
    const auto here = parse_version(kit.version);
    if (here && newest->version <= *here) {
        out.message = "This is the newest version (" + to_string(*here) + ").";
        return out;
    }
    out.newer = *newest;
    out.message = "Version " + to_string(newest->version) + " is out" + (here ? " (this is " + to_string(*here) + ")" : "") + ".";
    return out;
}

std::expected<Release, std::string> find_release(const Kit& kit, OtherRelease which, const std::atomic<bool>* cancel) {
    const auto here = parse_version(kit.version);
    // (An untagged build: which release came before it, nobody can say.)
    if (!here) return std::unexpected("This download's version (" + kit.version + ") isn't a release's.");
    const auto found = newest_on_github(kit, cancel, [&](const Version& v) { return which == OtherRelease::Same ? v == *here : v < *here; });
    if (!found) return std::unexpected(found.error());
    if (!*found)
        return std::unexpected(which == OtherRelease::Same ? "Version " + to_string(*here) + " isn't on GitHub for this system any more."
                                                           : "There is no version before " + to_string(*here) + " for this system on GitHub.");
    return **found;
}

std::expected<fs::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                    const std::atomic<bool>& cancel, const Downloader& fetch) {
    progress.received = 0;
    progress.total = 0;
    progress.waiting = false;
    progress.verifying = false;
    progress.unpacking = false;
    const StayAwake awake;
    progress.stopped = false;
    constexpr std::string_view stopped_message = "The update was stopped.";
    if (cancel) {
        progress.stopped = true;
        return std::unexpected(std::string(stopped_message));
    }
    // (The old kit goes with everything in it. Said before anything is fetched.)
    if (std::string disc = disc_in_kit(kit); !disc.empty()) return std::unexpected(std::move(disc));
    if (!portable_plain_name(release.asset_name)) return std::unexpected("The release has an invalid download name.");
    if (!(release.asset_size >= 0 && release.asset_size <= 9007199254740991.0) || std::floor(release.asset_size) != release.asset_size)
        return std::unexpected("The release has an invalid download size.");
#if !defined(__APPLE__)
    if (!portable_plain_name(kit.package)) return std::unexpected("This download has an invalid package name.");
#endif
    std::error_code ec;
    if (kit.top.empty() || kit.top.parent_path() == kit.top)
        return std::unexpected(std::string("This download needs its own folder in order to update."));
#if defined(__APPLE__)
    // (Beside the read-only copy macOS runs, or in the disk image, nothing can be made.)
    if (std::string place = app_place_note(kit); !place.empty()) return std::unexpected(std::move(place));
#endif
    // Said before the download, not after it (the same check is made again before the swap).
    if (!plain_directory(kit.top) || !plain_directory(kit.kit) || !plain_file(kit.launcher))
        return std::unexpected(std::string("The current installation is incomplete: download the game again."));
    const auto reserved = staging_folder(kit);
    if (!reserved) return std::unexpected("Can't make a folder beside this one for the download (" + reserved.error() +
                                        "). Move this folder to a place that can be written to, such as your home folder, then try again.");
    const auto& staging = *reserved;
    const StagingRelease release_staging{staging};
    // Held from the swap to the end (and let go of before release_staging takes it).
    std::unique_lock swapping(update_files, std::defer_lock);
    const auto give_up = [&](std::string message) {
#if defined(__APPLE__)
        if (may_hold_mount(staging)) {
            keep_staging(staging, "The update's disk image may still be mounted here. Eject it, then remove this folder.");
            return std::unexpected(std::move(message) + " The update files were kept at " + show(staging) +
                                   " because the disk image may still be mounted. The installed app was kept.");
        }
#endif
        release_staging_lock(staging, swapping);
        std::error_code ignored;
        remove_tree(staging, ignored);
        return std::unexpected(std::move(message) + " Nothing was changed.");
    };
    const auto stopped = [&] {
        progress.stopped = true;
        return give_up(std::string(stopped_message));
    };
    fs::create_directory(long_path(staging / "unpacked"), ec);
    if (ec) return give_up("Can't prepare the download folder (" + ec.message() + ").");

    // Download.
    progress.total = release.asset_size > 0 ? static_cast<std::uint64_t>(release.asset_size) : 0;
    // The download and at least as much again unpacked: less than that can't work.
    // (Unpacked it is about what this version's files are, more than twice the download.)
    const std::uint64_t need = progress.total + std::max<std::uint64_t>(progress.total, progress.total ? folder_size(kit.kit) : 0);
    if (const auto space = fs::space(long_path(staging), ec); !ec && space.available < need)
        return give_up("The update needs over " + show_bytes(need) + " free beside this folder, and there are " +
                       show_bytes(space.available) + ". Free some space, then try again.");
    const fs::path archive = staging / from_utf8(release.asset_name);
    if (const auto got = fetch(release.asset_url, archive, progress.received, cancel, &progress.waiting); !got) {
        if (cancel) return stopped();
        return give_up("The download failed: " + got.error() + "." + full_note(staging));
    }
    if (cancel) return stopped();
    const auto stored_size = fs::file_size(long_path(archive), ec);
    if (ec || stored_size == 0) return give_up("The download did not produce a readable, nonempty archive.");
    if (progress.total && stored_size != progress.total) return give_up("The download size differs from the published size.");
    // GitHub's own checksum of the file it was given: a download that differs is refused.
    if (!release.asset_sha256.empty()) {
        const ProgressStage verifying{progress.verifying};
        const auto sum = sha256_file(archive, &cancel);
        if (cancel) return stopped();
        if (!sum) return give_up("The download can't be read back (" + sum.error() + ").");
        if (*sum != release.asset_sha256) {
            note_update(kit, release, "sha256 " + *sum + " differs from GitHub's " + release.asset_sha256 + ": refused");
            return give_up("The download doesn't match the checksum GitHub published for it.");
        }
        note_update(kit, release, "sha256 " + *sum + " matches GitHub's");
    } else {
        note_update(kit, release, "GitHub published no checksum for it: not checked");
    }

    // Unpack.
    const ProgressStage unpacking{progress.unpacking};
    if (cancel) return stopped();
    const fs::path unpack_log = staging / "unpack.log";
    const auto unpacked = unpack(archive, staging / "unpacked", unpack_log, &cancel);
    if (cancel) return stopped();
    // (The programs and libraries. A small file a power cut spoils, the next compile names.)
    Settling settling;
    if (unpacked) settling = settle_on_disk(staging / "unpacked", 1 << 20, &cancel);
    if (settling.writing.valid()) {
        // Stopped while the drive still takes a large file: the folder goes once it has.
        release_staging_lock(staging, swapping);
        progress.stopped = true;
        std::thread([at = staging, last = settling.writing] {
            last.wait();
            std::error_code ignored;
            remove_tree(at, ignored);
        }).detach();
        return std::unexpected("The update was stopped. Nothing was changed.");
    }
    if (cancel) return stopped();
    if (!settling.failed.empty()) return give_up("Unpacking the download failed (" + settling.failed + ")." + full_note(staging));
    if (!unpacked) {
        const std::string detail = tail(unpack_log, 20);
        note_update(kit, release, "Unpacking failed: " + unpacked.error() + "\n" + detail);
        return give_up("Unpacking the download failed (" + unpacked.error() + ")." + full_note(staging));
    }

    // A move that fails while undoing one leaves a state the player must be
    // told about as it is: the download stays (it holds the only copy of what
    // was moved out of it), and nothing claims "Nothing was changed".
    const auto stuck = [&](std::string message, const std::vector<std::string>& undo_failures) {
        std::string state = std::move(message) + " Undoing it failed too (";
        for (std::size_t i = 0; i < undo_failures.size(); ++i) state += (i ? "; " : "") + undo_failures[i];
        state += "). The download is kept in " + show(staging) + ": put back what is missing beside this folder, or unpack a new download.";
        state += keep_staging(staging, state);
        return std::unexpected(state);
    };
    const auto undo = [&](std::vector<std::string>& failures, const fs::path& from, const fs::path& to) {
        if (const auto moved = move(from, to); !moved) failures.push_back(show(from.filename()) + " to " + show(to) + ": " + moved.error());
    };

#if defined(__APPLE__)
    // The whole app at once: the one .app the download holds (its name is its
    // title, which a new version may change), beside the one running.
    fs::path app;
    {
        int apps = 0;
        for (fs::directory_iterator it(staging / "unpacked", ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".app") app = it->path(), ++apps;
        if (ec || apps != 1 || !plain_directory(app)) return give_up("The download doesn't hold one app.");
    }
    // A new version for a newer macOS than this Mac's was put in place, and then didn't start:
    // the player was left with an app macOS refuses and no way back but the old download.
    if (const std::string needs = minimum_macos(app / "Contents" / "Info.plist"), has = this_macos();
        !needs.empty() && !has.empty() && older_version(has, needs))
        return give_up("The new version needs macOS " + needs + " or newer, and this Mac has macOS " + has + ".");
    const fs::path downloaded_kit = app / "Contents" / "Resources" / "kit";
    if (const auto ok = check_download_version(downloaded_kit, release); !ok) return give_up(ok.error());
    const auto about_text = read_file(downloaded_kit / "game.txt", 1 << 20);
    if (!about_text) return give_up("The download's app has no game.txt.");
    const auto about = parse_settings(*about_text);
    const auto value = [&](std::string_view key) {
        const auto it = about.find(key);
        return it == about.end() ? std::string() : it->second;
    };
    if (value("game") != kit.download) return give_up("The download is for another game.");
    const std::string title = value("title");
    if (title.empty() || show(app.filename()) != title + ".app" || !portable_plain_name(title + ".app"))
        return give_up("The download's app has an invalid name.");
    const std::string exe = "Play " + title;
    if (!plain_file(app / "Contents" / "MacOS" / from_utf8(exe))) return give_up("The download's app has no " + exe + ".");
    const fs::path target = kit.top.parent_path() / app.filename();
    swapping.lock();
    if (target != kit.top) {
        const auto status = fs::symlink_status(long_path(target), ec);
        if (status.type() != fs::file_type::not_found) {
            if (ec) return give_up("Can't check the new app's name (" + ec.message() + ").");
            if (!fs::is_directory(status) || !fs::equivalent(long_path(target), long_path(kit.top), ec))
                return give_up("The new app's name is already in use (" + show(target.filename()) + ").");
        }
    }
    if (cancel) return stopped();
    progress.committing = true;
    if (!plain_directory(kit.kit) || !plain_file(kit.launcher))
        return give_up("The current app is incomplete. Its previous version was kept.");
    // Named after the new app, so the new launcher's start-up (clean_after_update) removes it.
    const fs::path old_app = with_suffix(target, ".old");
    remove_tree(old_app, ec);
    if (ec) return give_up("An earlier update's " + show(old_app.filename()) + " can't be removed (" + ec.message() + ").");
    if (const auto moved = move(kit.top, old_app); !moved) return give_up("Can't move this app aside (" + moved.error() + ").");
    if (const auto moved = move(app, target); !moved) {
        std::vector<std::string> failures;
        undo(failures, old_app, kit.top);
        if (!failures.empty()) return stuck("Can't move the new app into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new app into place (" + moved.error() + ").");
    }
    release_staging_lock(staging, swapping);
    remove_tree(staging, ec);
    return target / "Contents" / "MacOS" / from_utf8(exe);  // the old app goes at the next start
#else
    fs::path root = staging / "unpacked" / from_utf8(kit.package);
    if (!plain_directory(root)) return give_up("The download doesn't hold the folder " + kit.package + ".");
    if (!plain_directory(root / "kit")) return give_up("The download has no kit folder.");
    if (const auto ok = check_download_version(root / "kit", release); !ok) return give_up(ok.error());
    const auto about_text = read_file(root / "kit" / "game.txt", 1 << 20);
    if (!about_text) return give_up("The download has no kit/game.txt.");
    const auto about = parse_settings(*about_text);
    const auto value = [&](std::string_view key) {
        const auto it = about.find(key);
        return it == about.end() ? std::string() : it->second;
    };
    if (value("game") != kit.download) return give_up("The download is for another game.");
    const std::string title = value("title");
    const std::string new_name = "Play " + title + std::string(executable_suffix());
    if (title.empty() || !portable_plain_name(new_name)) return give_up("The download has an invalid launcher name.");
    const fs::path new_launcher = root / from_utf8(new_name);
    if (!plain_file(new_launcher)) return give_up("The download has no " + new_name + ".");
    const fs::path target = kit.top / from_utf8(new_name);
    // Started by the name an update cut short gave it, with its own there again beside it: that is
    // the one to replace, and this one goes with it.
    const fs::path own = launcher_of(kit.launcher);
    const bool by_stand_in = !own.empty() && plain_file(own);
    const fs::path replaced = by_stand_in ? own : kit.launcher;
    if (const auto noted = note_new_version(staging, root / "kit", new_launcher, replaced, cancel); !noted) {
        if (cancel) return stopped();
        return give_up("Can't prepare the update (" + noted.error() + ")." + full_note(staging));
    }
    swapping.lock();
    const auto status = fs::symlink_status(long_path(target), ec);
    if (status.type() != fs::file_type::not_found) {
        if (ec) return give_up("Can't check the new launcher path (" + ec.message() + ").");
        if (!fs::is_regular_file(status) || !fs::equivalent(long_path(target), long_path(replaced), ec))
            return give_up("The new launcher name is already in use (" + new_name + ").");
    }
    if (cancel) return stopped();
    progress.committing = true;

    if (!plain_directory(kit.kit) || !plain_file(kit.launcher))
        return give_up("The current installation is incomplete. Its previous version was kept.");

    // Both versions of the kit stay on the same filesystem. Keep the old one
    // in this update's private directory until the launcher swap commits.
    const fs::path kit_old = staging / "previous-kit";
    // Marked as kept until the swap is done: a launcher ended between these moves (power
    // lost, Task Manager) left the only copy of the old kit here, and the next start
    // removed it as a stale download. (So without the mark nothing is moved.)
    if (const auto marked = write_file(staging / from_utf8(kKeptFile), std::string(kStoppedPartWay) + "\n"); !marked)
        return give_up("Can't prepare the update (" + marked.error() + ")." + full_note(staging));
    const auto step = [&] {
        if (progress.after_step) progress.after_step();
    };
    step();
    if (const auto moved = move(kit.kit, kit_old); !moved)
        return give_up("Can't move the kit folder aside (" + moved.error() + "; is a file in it open?).");
    step();
    if (const auto moved = move(root / "kit", kit.kit); !moved) {
        std::vector<std::string> failures;
        undo(failures, kit_old, kit.kit);
        if (!failures.empty()) return stuck("Can't move the new kit into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new kit into place (" + moved.error() + ").");
    }
    step();
    // One the player renamed goes into this update's folder: beside itself nothing would
    // know it for the launcher's later, and a "<name>.old" there may be the player's own.
    const bool own_name = show(replaced.filename()).starts_with("Play ");
    const fs::path launcher_old = own_name ? aside_name(replaced) : staging / "previous-launcher";
    // (The one that runs by the other name: its own is there to start.)
    const fs::path stand_in_old = by_stand_in ? aside_name(kit.launcher) : fs::path();
    const bool stand_in_aside = by_stand_in && move(kit.launcher, stand_in_old).has_value();
    // The new kit back into the download, the old one back in place: the second
    // can't run while the first failed (kit/ is still there), so it isn't tried.
    const auto restore_kit = [&](std::vector<std::string>& failures) {
        if (stand_in_aside) undo(failures, stand_in_old, kit.launcher);
        const std::size_t before = failures.size();
        undo(failures, kit.kit, root / "kit");
        if (failures.size() == before) undo(failures, kit_old, kit.kit);
    };
    // At every moment there is a "Play ..." to start, whenever this launcher is ended.
    const bool same_name = fs::symlink_status(long_path(target), ec).type() != fs::file_type::not_found;
    bool swapped = false;
    if (same_name && target == replaced && !progress.no_hard_links) {
        // A second name for the old one, then the new one takes its first in one step.
        fs::create_hard_link(long_path(replaced), long_path(launcher_old), ec);
        if (!ec) {
            step();
            swapped = rename_over_running(new_launcher, target).has_value();
            if (!swapped) fs::remove(long_path(launcher_old), ec);
        }
    }
    if (!swapped) {
        // (A drive without hard links, or another name: the new one is there before the old one goes,
        // under its own name if that is free.)
        const fs::path first = same_name ? stand_in_for(target) : target;
        const auto put_back = [&](const std::string& what, const std::string& why, bool old_is_aside) {
            std::vector<std::string> failures;
            if (old_is_aside) undo(failures, launcher_old, replaced);
            undo(failures, first, new_launcher);
            restore_kit(failures);
            if (!failures.empty()) return stuck(what + " (" + why + ").", failures);
            return give_up(what + " (" + why + ").");
        };
        if (const auto moved = move(new_launcher, first); !moved) {
            std::vector<std::string> failures;
            restore_kit(failures);
            if (!failures.empty()) return stuck("Can't move the new launcher into place (" + moved.error() + ").", failures);
            return give_up("Can't move the new launcher into place (" + moved.error() + ").");
        }
        step();
        if (const auto moved = move(replaced, launcher_old); !moved) return put_back("Can't move this launcher aside", moved.error(), false);
        step();
        if (first != target)
            if (const auto moved = move(first, target); !moved) return put_back("Can't move the new launcher into place", moved.error(), true);
    }
    step();

    if (const std::string lost = bring_documents(kit.top, root, staging, step); !lost.empty()) {
        note_update(kit, release, lost);
        if (const std::string unmarked =
                keep_staging(staging, "The previous licence files couldn't be put back: they are in previous-licenses.");
            !unmarked.empty())
            note_update(kit, release, show(staging) + ":" + unmarked);
        return target;
    }
    step();
    // All is done: nothing here is needed to put the installation back now.
    std::error_code unmark;
    fs::remove(long_path(staging / from_utf8(kKeptFile)), unmark);
    step();
    release_staging_lock(staging, swapping);
    std::error_code ignore;
    remove_tree(staging, ignore);
    return target;
#endif
}

bool restore_cut_off_update(const fs::path& launcher) {
#if defined(__APPLE__)
    (void)launcher;  // (the whole app is moved there: without it nothing runs that could put it back)
    return false;
#else
    const fs::path top = launcher.parent_path(), kit = top / "kit";
    std::error_code ec;
    const auto gone = [&] { return fs::symlink_status(long_path(kit), ec).type() == fs::file_type::not_found; };
    if (top.empty() || top.parent_path() == top || !gone()) return false;
    const std::string prefix = show(top.filename()) + std::string(kStagingInfix);
    // Another launcher may be in the middle of its update just now: the kit is there again in a moment,
    // and its folder isn't touched. (An older launcher doesn't mark its own: hence three seconds at least.)
    for (int tenths = 0;; ++tenths) {
        if (!gone()) return plain_directory(kit);
        std::vector<fs::path> kept;
        bool in_use = false;
        ec.clear();
        for (fs::directory_iterator it(long_path(top.parent_path()), ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path staging = top.parent_path() / it->path().filename();
            const std::string name = show(staging.filename());
            if (!name.starts_with(prefix) || !staging_suffix(std::string_view(name).substr(prefix.size()))) continue;
            if (staging_in_use(staging)) in_use = true;
            else if (plain_directory(staging / "previous-kit") && plain_file(staging / "previous-kit" / "game.txt")) kept.push_back(staging);
        }
        // (Two: which is this folder's, nobody can say.)
        if (!in_use && kept.size() != 1) return !gone() && plain_directory(kit);
        if (!in_use && tenths >= 30) {
            // Held for the move: a second launcher started now leaves the folder alone.
            const auto held = FileLock::try_hold(kept.front() / from_utf8(kInUseFile));
            if (held && gone() && move(kept.front() / "previous-kit", kit)) return true;
            return plain_directory(kit);
        }
        if (tenths >= 300) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#endif
}

void clean_after_update(const Kit& kit) {
    std::thread([top = kit.top, live_kit = kit.kit, live_launcher = kit.launcher, log = kit.user / "update-cleanup.log"]() mutable {
        std::map<fs::path, bool> whole;  // the updates cut short: whether the kit here is theirs, whole (read once)
        std::vector<std::string> failed;  // the last try's: said in update-cleanup.log if they stay
        for (int attempt = 0; attempt < 20; ++attempt) {
            bool left = false;
            failed.clear();
            {
                const std::lock_guard lock(update_files);
                if (!plain_directory(live_kit) || !plain_file(live_launcher)) return;
                std::error_code ec;
                bool unfinished = false;  // an update cut short that stays as it is: so does its launcher
                // Started by the name an update cut short left it: the launcher's own name again.
                if (const fs::path own = launcher_of(live_launcher);
                    !own.empty() && fs::symlink_status(long_path(own), ec).type() == fs::file_type::not_found) {
                    const fs::path half = with_suffix(own, ".qilin-new");  // (a copy cut short has the retired name)
                    std::error_code failure;
                    fs::copy_file(long_path(live_launcher), long_path(half), fs::copy_options::overwrite_existing, failure);
                    if (!failure) (void)publish_new_file(long_path(half), long_path(own));
                }
                ec.clear();
                const auto remove_folder = [&](const fs::path& p) {
                    if (!plain_directory(p)) return;
                    std::error_code rm;
                    remove_tree(p, rm);
                    if (rm) {
                        left = true;
                        failed.push_back(show(p) + ": " + rm.message());
                    }
                };
                // What updates by earlier launchers left when they couldn't remove it
                // themselves (the previous kit and licences beside the live ones, their
                // one download folder). This launcher never makes these names.
                remove_folder(top / "kit.old");
                remove_folder(top / "LICENSES.old");
                remove_folder(with_suffix(top, ".qilin-update"));
                // This launcher's download folders left by a launcher that was closed
                // during an update, or that couldn't remove them: not one kept on purpose
                // (kKeptFile), and not one of a download running now.
                if (top.has_parent_path() && top.parent_path() != top) {
                    const std::string prefix = show(top.filename()) + std::string(kStagingInfix);
                    std::vector<fs::path> stale;
                    for (fs::directory_iterator it(long_path(top.parent_path()), ec), end; !ec && it != end; it.increment(ec)) {
                        const fs::path sibling = top.parent_path() / it->path().filename();
                        const std::string sibling_name = show(sibling.filename());
                        if (!sibling_name.starts_with(prefix) || !staging_suffix(std::string_view(sibling_name).substr(prefix.size())) ||
                            active_staging.contains(sibling))
                            continue;
                        std::error_code kept_error;
                        if (fs::symlink_status(long_path(sibling / from_utf8(kKeptFile)), kept_error).type() != fs::file_type::not_found ||
                            (kept_error && kept_error != std::errc::no_such_file_or_directory)) {
#if defined(__APPLE__)
                            continue;
#else
                            // Kept for the player, but for one of an update cut short: that is finished here.
                            const auto why = read_file(sibling / from_utf8(kKeptFile), 4096);
                            if (!why || trim(*why) != kStoppedPartWay || !whole_kit(top, live_kit)) continue;
                            {
                                const auto held = FileLock::try_hold(sibling / from_utf8(kInUseFile));
                                if (!held) continue;  // another launcher's, under way
                                std::error_code none;
                                // (Without it the kit here is the old one: nothing was moved, or it was put back.)
                                if (fs::symlink_status(long_path(sibling / "previous-kit"), none).type() != fs::file_type::not_found) {
                                    const auto next = read_new_version(sibling);
                                    const auto [known, first] = whole.try_emplace(sibling, false);
                                    if (first) known->second = next && is_new_kit(*next, live_kit);
                                    if (!next || !known->second) {
                                        unfinished = true;
                                        continue;
                                    }
                                    if (const auto done = finish_update(top, sibling, *next, live_launcher); !done) {
                                        unfinished = left = true;
                                        failed.push_back(show(sibling) + ": " + done.error());
                                        continue;
                                    }
                                }
                            }
                            // (The mark goes first: a folder half removed is a stale one.)
                            std::error_code unmark;
                            fs::remove(long_path(sibling / from_utf8(kKeptFile)), unmark);
#endif
                        }
#if defined(__APPLE__)
                        if (may_hold_mount(sibling)) continue;
#endif
                        if (staging_in_use(sibling)) continue;  // another launcher's download, under way
                        stale.push_back(sibling);
                    }
                    ec.clear();
                    for (const fs::path& p : stale) remove_folder(p);
                }
#if defined(__APPLE__)
                const fs::path previous_app = with_suffix(top, ".old");
                if (fs::exists(long_path(previous_app), ec)) {
                    remove_tree(previous_app, ec);
                    if (ec) {
                        left = true;
                        failed.push_back(show(previous_app) + ": " + ec.message());
                    }
                }
#endif
                for (fs::directory_iterator it(long_path(top), ec), end; !ec && it != end; it.increment(ec)) {
                    const std::string name = show(it->path().filename());
                    // (".qilin-new": an earlier launcher's new launcher, from an update cut short.)
                    const fs::path whose = launcher_of(top / it->path().filename());
                    // (A stand-in only once the launcher it stands in for is there; never the one that runs.)
                    const bool stand_in = !unfinished && !whose.empty() && plain_file(whose) && it->path().filename() != live_launcher.filename();
                    if ((stand_in || retired_launcher(name)) && plain_file(top / it->path().filename())) {
                        std::error_code rm;
                        fs::remove(long_path(top / it->path().filename()), rm);
                        if (rm) {
                            left = true;
                            failed.push_back(show(it->path()) + ": " + rm.message());
                        }
                    }
                }
            }
            if (!left) {
                std::error_code rm;
                fs::remove(long_path(log), rm);  // an earlier start's, now done
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the old launcher is still closing
        }
        // Still there after ten seconds (a file in use): tried again next start, and said meanwhile.
        std::string text = "What an earlier update left that the launcher couldn't remove (it tries again at the next start):\n";
        for (const std::string& line : failed) text += line + "\n";
        (void)write_file(log, text);
    }).detach();
}

std::vector<fs::path> update_leftovers(const Kit& kit) {
    std::vector<fs::path> out;
    const fs::path& top = kit.top;
    if (!top.has_parent_path() || top.parent_path() == top) return out;
    const std::string prefix = show(top.filename()) + std::string(kStagingInfix);
    const std::lock_guard lock(update_files);
    std::error_code ec;
    for (fs::directory_iterator it(long_path(top.parent_path()), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path folder = top.parent_path() / it->path().filename();
        const std::string name = show(folder.filename());
        if (!name.starts_with(prefix) || !staging_suffix(std::string_view(name).substr(prefix.size())) || active_staging.contains(folder)) continue;
        // (One without the mark goes by itself.)
        if (plain_directory(folder) && plain_file(folder / from_utf8(kKeptFile)) && !staging_in_use(folder)) out.push_back(folder);
    }
    return out;
}

std::string remove_update_leftovers(const Kit& kit) {
    // (Without a list nothing is known to be missing, nor that nothing is.)
    if (std::error_code ec; !fs::is_regular_file(long_path(kit.kit / "files.txt"), ec) || !missing_files(kit).empty() || !plain_file(kit.launcher))
        return "files of this download are missing: repair it first";
    const std::vector<fs::path> folders = update_leftovers(kit);
#if !defined(__APPLE__)
    // (Nor while one here is damaged: the version before may be the only whole one.)
    for (const fs::path& folder : folders) {
        if (!plain_directory(folder / "previous-kit")) continue;
        const auto next = read_new_version(folder);
        if (next && cut_short(*next, kit.kit)) return "files of this download are damaged: repair it first";
    }
#endif
    std::string problem;
    for (const fs::path& folder : folders) {
        const std::lock_guard lock(update_files);
        if (staging_in_use(folder)) continue;  // (another launcher is finishing that update now)
        bool stays = false;  // (this folder; another's trouble is no reason to leave this one's mark behind)
        const auto say = [&](const std::string& why) {
            stays = true;
            if (problem.empty()) problem = show(folder) + ": " + why;
        };
#if defined(__APPLE__)
        if (may_hold_mount(folder)) {
            say("eject its disk image first");
            continue;
        }
#endif
        std::error_code ec;
        const fs::path licences = kit.top / "LICENSES", previous = folder / "previous-licenses";
        if (plain_directory(previous) && fs::symlink_status(long_path(licences), ec).type() == fs::file_type::not_found)
            if (const auto moved = move(previous, licences); !moved) {
                say(moved.error());
                continue;
            }
        // (The mark last: what couldn't go stays known, and isn't taken for a stale download.)
        ec.clear();
        for (fs::directory_iterator it(long_path(folder), ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().filename() == from_utf8(kKeptFile)) continue;
            std::error_code gone;
            remove_tree(it->path(), gone);
            if (gone) say(gone.message());
        }
        if (ec) say(ec.message());
        if (stays) continue;
        remove_tree(folder, ec);
        if (ec) say(ec.message());
    }
    return problem;
}

std::expected<void, std::string> start_detached(const fs::path& exe, std::string_view game) {
    Command c;
    c.exe = exe;
    if (!game.empty()) c.args = {"--game", std::string(game)};
#if defined(__APPLE__)
    // The executable is in <app>/Contents/MacOS, under the installed app's name.
    c.cwd = exe.parent_path().parent_path().parent_path();
#else
    c.cwd = exe.parent_path();
#endif
    c.build_tool = false;
    auto started = Process::start(c);
    if (!started) return std::unexpected(started.error());
    return {};
}

}  // namespace qilin::launcher
