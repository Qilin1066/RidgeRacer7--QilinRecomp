// The file system (sys_fs: cellFsOpen and the rest).
//
// A game names files by the console's mount points. Each is a folder of
// the host's here:
//
//   /dev_bdvd   the disc: the player's copy (the folder holding PS3_GAME); read only
//   /app_home   where the program was started from: the disc's PS3_GAME/USRDIR; read only
//   /dev_hdd0   the hard disk: a folder of the port's own
//   /dev_flash  the system software, if the player gave one; read only
//
// A path is kept inside its mount point: `..` can't climb out of it. A name
// is looked up as the game spells it; on a host whose file names ignore
// case that is laxer than a console, never stricter. On one whose names
// don't, a file of the disc's or downloaded content that isn't there under
// the game's spelling is looked for in any other (a copy with its names in
// small letters passes the start's check, and then no file of it opened).
//
// A disc file whose drive goes away (a USB or network drive, a cable) is
// waited for, and opened again once it is back: read_disc.
//
// The structures are the SDK's, with the layout the game's own code reads:
// a file's size is at byte 36 of CellFsStat (which is packed: 52 bytes), and
// a directory entry is its type, its name's length and its name.
//
// Downloadable content (title.hpp) is EDAT files, which a console decrypts as
// the game reads them: the game checks one with sceNpDrmIsAvailable (np.cpp)
// and opens it with an argument of 8 bytes holding 2 (read off its three
// openers, 0x1afdc, 0xfc90c and 0x3854d8). Here such an open reads the copy
// RPCS3 decrypted, X.edat.unedat, and a folder lists that copy as X.edat.
#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <memory>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "disturb.hpp"
#include "file_time.hpp"
#include "held_save.hpp"
#include "qilin/host/cache_file.hpp"
#include "kernel.hpp"
#include "left_out.hpp"
#include "load_hold.hpp"
#include "machine.hpp"
#include "read_ahead.hpp"
#include "save_screens.hpp"
#include "title.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "stop_state.hpp"

namespace rr7 {

namespace {

using qilin::rt::fatal;
namespace stdfs = std::filesystem;

// The file system's errors (the SDK's CELL_FS_E...).
constexpr uint64_t kEisdir = 0x80010012u, kEnospc = 0x80010023u, kErofs = 0x80010026u, kEacces = 0x80010029u,
                   kEbadf = 0x8001002Au, kEio = 0x8001002Bu, kEmfile = 0x8001002Cu, kEnotdir = 0x8001002Eu,
                   kEnametoolong = 0x80010034u, kEnotmounted = 0x8001003Au;
constexpr size_t kPathLimit = 1056;  // the most of a path read from the game (a longer one is too long)
// cellFsOpen's flags.
constexpr uint32_t kAccessMode = 3, kWriteOnly = 1, kReadWrite = 2, kCreate = 0100, kExclusive = 0200, kTruncate = 01000, kAppend = 02000;
constexpr uint32_t kKnownFlags = kAccessMode | kCreate | kExclusive | kTruncate | kAppend;
// A file's mode.
constexpr uint32_t kDirectory = 0040000, kRegular = 0100000;
// cellFsOpen's argument for an EDAT file, as the game gives it: 8 bytes holding 2.
constexpr uint64_t kContentArgument = 2, kContentArgumentSize = 8;

// A disc file in parts (RR7.DAT.66600, .66601, ..., as a PS3 leaves it on a FAT32 drive), read as the one it was.
struct Part {
    std::FILE* file = nullptr;
    int64_t begin = 0, end = 0;  // the bytes of the whole it holds
};
struct Handle {
    std::FILE* file = nullptr;  // an open file (the first of `parts`, if it has any), or
    std::vector<Part> parts;
    bool directory = false;     // an open directory:
    std::vector<stdfs::directory_entry> entries;
    std::vector<std::string> names;  // as the game is shown them (title.hpp's content_listing), one for each entry
    size_t next = 0;
    stdfs::path path;
    std::string short_name;  // its name alone (stop_state.hpp's reads)
    bool readable = true, writable = false, read_only = true;
    bool disc = false;     // one of the disc's own: its drive may go away and come back
    std::vector<std::pair<int64_t, int64_t>> looks;  // of the disc's: its size and time as it was opened (each part's)
    bool steady = true;    // no one writes to it while it is open (the disc's, and an archive in the game's data folder)
    bool written = false;  // written to since it was opened
    // A file only read from: read by position, straight from the host (read_direct), its place kept here and nothing
    // of the C stream's used but its open file. A seek costs no call of the host's, and a read isn't split at the stream's
    // 4 KB buffer (each 64 KB took two reads of the disk, and began a buffer that the next seek threw away).
    bool direct = false;
    int64_t at = 0;
    int64_t last_end = -1;  // where the last read ended (one that begins there is likely followed by the next)
    // Of a file that is `steady`, the last 4 KB read for a short read: the next short ones come from it.
    std::unique_ptr<uint8_t[]> recent;
    int64_t recent_at = 0;
    size_t recent_size = 0;
    std::shared_ptr<ReadAhead::File> ahead;  // a disc file's second opening, for what is read ahead of the game (read_on)
    bool ahead_tried = false;
    int64_t size = 0;       // with it: the file's
    bool archive = false;   // RR7.DAT: the game's own queue says what comes next
    bool reserved = false;  // given to an open still making its file (outside the table's lock), not yet open
};
// A development aid: with RR7_FILES in the environment, every file opened and every read is logged.
const bool g_trace = std::getenv("RR7_FILES") != nullptr;
// The locks. A descriptor's own (g_file_locks) is held through its call's host I/O, so that calls on one file run one
// after another (a seek and the read after it, a close waiting for a read under way) and another file's never wait for
// it: a 2 MB load of RR7.DAT held a film's 64 KB read behind it for 1.5 s on a busy disk, with one lock over every
// file. The table's (g_table) is held only to find, take or give a descriptor, never across host I/O. A descriptor's
// lock is always taken before the table's. A descriptor in use is changed only with its own lock held (close, closedir),
// so its Handle can be read with that lock alone once the table has said it is open.
constexpr size_t kDescriptors = 256;
// What the locks cost (fs_report, at a timed run's end): how often and how long a call waited for another thread's, and
// the longest wait with what was ahead of it.
struct LockStats {
    std::atomic<uint64_t> reads{0}, read_bytes{0}, read_ns{0}, disk_ns{0}, publish_ns{0}, waits{0}, wait_ns{0}, worst_ns{0};
    std::mutex worst_mutex;  // (the worst wait's details: taken only after a wait)
    uint32_t worst_thread = 0, worst_ahead_thread = 0;
    uint64_t worst_bytes = 0, worst_ahead_bytes = 0;
    const char* worst_call = "";
    const char* worst_ahead_call = "";
    const char* worst_lock = "";
} g_lock_stats;
struct TimedMutex {
    std::mutex mutex;
    // (Under `mutex`.) The last call to let it go: what a wait was behind.
    uint32_t last_thread = 0;
    uint64_t last_bytes = 0;
    const char* last_call = "";
};
TimedMutex g_table;
std::array<TimedMutex, kDescriptors> g_file_locks;
// A lock taken, the wait timed; `bytes` is the call's own (a read's or write's), said if another thread's call made it wait.
class FileLock {
public:
    FileLock(TimedMutex& m, const char* call, uint64_t bytes) : m_(m), lock_(m.mutex, std::defer_lock), call_(call), bytes_(bytes) {
        if (lock_.try_lock()) return;
        const auto asked = std::chrono::steady_clock::now();
        lock_.lock();
        const auto waited = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - asked).count());
        const char* const which = &m == &g_table ? "the descriptors' table" : "the file's own lock";
        LockStats& s = g_lock_stats;
        ++s.waits, s.wait_ns += waited;
        {
            const std::lock_guard worst(s.worst_mutex);
            if (waited > s.worst_ns.load()) {
                s.worst_ns = waited, s.worst_thread = current_thread(), s.worst_bytes = bytes, s.worst_call = call, s.worst_lock = which;
                s.worst_ahead_thread = m.last_thread, s.worst_ahead_bytes = m.last_bytes, s.worst_ahead_call = m.last_call;
            }
        }
        if (g_trace && waited >= 1'000'000)
            qilin::rt::log("(files) thread %08x's %s of %llu bytes waited %.1f ms for %s (behind thread %08x's %s of %llu bytes)", current_thread(), call,
                           static_cast<unsigned long long>(bytes), static_cast<double>(waited) / 1e6, which, m.last_thread, m.last_call,
                           static_cast<unsigned long long>(m.last_bytes));
    }
    ~FileLock() { m_.last_thread = current_thread(), m_.last_bytes = bytes_, m_.last_call = call_; }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    TimedMutex& m_;
    std::unique_lock<std::mutex> lock_;
    const char* call_;
    uint64_t bytes_;
};
std::set<std::string> g_unreadable;  // the read-only mounts' paths the game failed to open, each logged once (g_table)
std::vector<Handle> g_handles(kDescriptors);  // by descriptor; 0 to 2 are never given (the console's own)

// The game's way of waiting for a disc file that is missing, unreadable or not the size its program expects: it opens the
// file again and again, for ever, behind a black window (0x15480 and 0x153ec in the USA program, thousands of times a
// second; GitHub issue 2). Each file is counted by itself: a read of that file that brings something ends its count, and
// ten seconds in which it was opened 10,000 times and never so read stop the run, saying which file and why. (Ten seconds:
// a file another program holds for a moment is still waited for.) One count for all files, before, was ended by any read
// of another file (a film's or the music's, on the game's other threads) and by opens of two files in turn: such a wait
// then went on for ever with nothing said.
// So do opens that fail slowly (a share's each take seconds: never 10,000 of them) for ten seconds, and reads that do: the same
// place of a file again and again, or any of it with none that succeeds between.
class DiscRetries {
public:
    using Time = std::chrono::steady_clock::time_point;
    void opened(const std::string& path, const stdfs::path& host, const std::string& why_not, Time started) {
        using namespace std::chrono_literals;
        const auto now = std::chrono::steady_clock::now();
        const std::lock_guard lock(mutex_);
        counting_.store(true, std::memory_order_relaxed);
        // (A file not asked for in a second is not being waited for: forgotten, so that the list stays short.)
        std::erase_if(files_, [&](const auto& item) { return started - item.second.last > 1s; });
        Asked& asked = files_[host];
        if (asked.count == 0) asked.first = started, asked.failing = {};
        asked.last = now;
        ++asked.count;
        if (!why_not.empty()) asked.failing += now - started;
        if (now - asked.first < 10s) return;
        const bool slow = !why_not.empty() && asked.failing * 2 >= now - asked.first;
        if (slow && asked.count < kSlowTries) return;
        if (!slow && asked.count < kTries) {
            // (Slower than the game's wait: a look now and then, such as once a picture. A new ten seconds.)
            asked.count = 0;
            return;
        }
        std::error_code error;
        const auto size = stdfs::file_size(host, error);
        const std::string name = qilin::utf8_path(host);
        qilin::rt::log("the game opened %s %llu times in %.0f s without reading it (as it does for a disc file it won't take)", path.c_str(),
                       static_cast<unsigned long long>(asked.count), std::chrono::duration<double>(now - asked.first).count());
        if (!why_not.empty())
            fatal("the game can't start: %s can't be opened (%s). Check that the file is there and can be read, and that no other program holds it; "
                  "or copy PS3_GAME from your disc again.", name.c_str(), why_not.c_str());
        if (!asked.read_error.empty())
            unreadable(host, asked.read_error);
        fatal("the game won't take %s, which is %llu bytes: its program expects another size. The copy is incomplete, changed, or from another release "
              "than EBOOT.elf. Copy PS3_GAME from your disc again, whole.", name.c_str(), static_cast<unsigned long long>(error ? 0 : size));
    }
    // A read of `got` bytes from `at`; or one that failed at `at`, begun at `started`.
    void read(const stdfs::path& host, int64_t at, size_t got, const std::string& error, Time started) {
        using namespace std::chrono_literals;
        if (error.empty() && !got) return;
        if (error.empty() && !counting_.load(std::memory_order_relaxed)) return;  // (nothing opened since the last read)
        const std::lock_guard lock(mutex_);
        const auto it = files_.find(host);
        if (error.empty()) {
            if (it != files_.end()) files_.erase(it);
            if (const auto bad = failing_.find(host); bad != failing_.end()) {
                bad->second.run = 0;
                if (bad->second.at >= at && bad->second.at < at + static_cast<int64_t>(got)) failing_.erase(bad);
            }
            if (files_.empty() && failing_.empty()) counting_.store(false, std::memory_order_relaxed);
            return;
        }
        if (it != files_.end()) it->second.read_error = error;
        if (logged_.insert(host).second) qilin::rt::log("reading %s failed: %s", qilin::utf8_path(host).c_str(), error.c_str());
        counting_.store(true, std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        Failing& bad = failing_[host];
        if (started - bad.last > kForgotten) bad = Failing{};
        if (bad.run++ == 0) bad.run_since = now;
        if (bad.at != at) bad.at = at, bad.here = 0;
        if (bad.here++ == 0) bad.here_since = now;
        bad.last = now;
        if ((bad.run >= kSlowTries && now - bad.run_since >= 10s) || (bad.here >= kSlowTries && now - bad.here_since >= 10s)) unreadable(host, error);
    }
    // Whether a read at `at` has failed lately for good, or any of the file with none that succeeded since: not waited for again.
    bool failing(const stdfs::path& host, int64_t at) {
        const std::lock_guard lock(mutex_);
        const auto bad = failing_.find(host);
        return bad != failing_.end() && std::chrono::steady_clock::now() - bad->second.last <= kForgotten && (bad->second.run > 0 || bad->second.at == at);
    }
    // (Its drive was away: what failed before says nothing now.)
    void forget(const stdfs::path& host) {
        const std::lock_guard lock(mutex_);
        failing_.erase(host);
    }

private:
    // Far more than a look for an optional file once a picture comes to in ten seconds (600 at 60, 2,400 at 240).
    static constexpr uint64_t kTries = 10000;
    static constexpr uint64_t kSlowTries = 3;  // fewest of those that fail for ten seconds
    static constexpr std::chrono::seconds kForgotten{5};
    [[noreturn]] static void unreadable(const stdfs::path& host, const std::string& error) {
        fatal("%s can't be read (%s): the drive or the copy is damaged, or the drive was removed. Copy PS3_GAME from your disc again.",
              qilin::utf8_path(host).c_str(), error.c_str());
    }
    struct Failing {
        int64_t at = -1;                       // where the last read failed
        uint64_t here = 0, run = 0;            // reads that failed there; that failed with none that succeeded between
        Time here_since, run_since, last;
    };
    struct Asked {
        uint64_t count = 0;  // opens in the ten seconds from `first`
        Time first, last;
        std::chrono::steady_clock::duration failing{};  // in opens that failed
        std::string read_error;
    };
    std::mutex mutex_;
    std::atomic<bool> counting_{false};  // (an open is counted: a read that brings something has it to end)
    std::map<stdfs::path, Asked> files_;  // the disc files being opened again and again, by their host path
    std::map<stdfs::path, Failing> failing_;
    std::set<stdfs::path> logged_;
} g_disc_retries;

struct Resolved {
    stdfs::path host;
    bool read_only = true;
    bool disc = false;   // on the disc
    stdfs::path root;    // the mount point's folder
    uint64_t error = 0;  // if the path isn't under a mount point
    bool requires_directory = false;
};

// Windows: a name the system takes for another (it drops a trailing dot or space, so "/dev_hdd0/x." opened "x") or
// for a device (CON, NUL, COM1...: "/dev_hdd0/nul" opened the null device), never the file the game named.
bool host_alias([[maybe_unused]] std::string_view name) {
#if defined(_WIN32)
    if (name.back() == '.' || name.back() == ' ') return true;
    std::string base(name.substr(0, name.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char& ch : base) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" || base == "CONIN$" || base == "CONOUT$") return true;
    return base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '1' && base[3] <= '9';
#else
    return false;
#endif
}

Resolved resolve(const std::string& path) {
    // A path guest_path cut at its limit (no end found): the system's "name too long", not the file the cut name happens to be.
    if (path.size() >= kPathLimit) {
        Resolved too_long;
        too_long.error = kEnametoolong;
        return too_long;
    }
    Resolved out;
    // The path's parts; `.` is nothing and `..` goes up, but not past the mount point.
    const std::string_view names = path;
    std::array<std::string_view, 8> parts;
    size_t count = 0;
    std::vector<std::string_view> extra;
    for (size_t at = 0; at < path.size();) {
        const size_t end = std::min(path.find('/', at), path.size());
        const std::string_view part = names.substr(at, end - at);
        at = end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (!extra.empty()) extra.pop_back();
            else if (count > 1) --count;
            continue;
        }
        if (count < parts.size()) parts[count++] = part;
        else extra.push_back(part);
    }
    if (path.empty() || path[0] != '/' || count == 0) {
        out.error = kEnoent;
        return out;
    }
    const auto& data = game();
    if (parts[0] == "dev_bdvd") {
        if (!data.usrdir.empty()) out.host = data.usrdir.parent_path().parent_path();
    } else if (parts[0] == "app_home") {
        out.host = data.usrdir;
    } else if (parts[0] == "dev_hdd0") {
        out.host = data.hdd;
    } else if (parts[0] == "dev_flash") {
        out.host = data.flash;
    } else {
        qilin::rt::log("the game names %s, which is under no mount point this runtime has", path.c_str());
    }
    if (out.host.empty()) {
        out.error = kEnotmounted;
        return out;
    }
    out.root = out.host;
    out.disc = parts[0] == "dev_bdvd" || parts[0] == "app_home";
    for (size_t i = 1; i < count + extra.size(); ++i) {
        const auto component = i < count ? parts[i] : extra[i - count];
        // A part that is a path of the host's in itself (a drive, a backslash) is no name a console's file could have.
        if (component.find_first_of("\\:") != std::string_view::npos || host_alias(component)) {
            out.error = kEnoent;
            return out;
        }
        try {
            out.host /= stdfs::path(std::u8string(component.begin(), component.end()));  // UTF-8 on the console
        } catch (const std::runtime_error&) {  // (libc++ throws no more than this for text it can't convert)
            out.error = kEinval;
            return out;
        }
    }
    out.read_only = parts[0] != "dev_hdd0";
    out.requires_directory = names.ends_with('/') || names.ends_with("/.");
    return out;
}

std::optional<std::string> guest_path(uint32_t address) {
    if (!address) return std::nullopt;
    const size_t length = static_cast<size_t>(std::min<uint64_t>(kPathLimit, (uint64_t{1} << 32) - address));
    const char* const p = reinterpret_cast<const char*>(guest_memory() + address);
    const size_t used = strnlen(p, length);
    if (used == length && length < kPathLimit) return std::nullopt;
    return std::string(p, used);
}

std::FILE* open_host(const stdfs::path& path, const char* mode) {
#if defined(_WIN32)
    wchar_t wide[8] = {};
    for (size_t i = 0; mode[i] && i < 7; ++i) wide[i] = static_cast<wchar_t>(mode[i]);
    return _wfopen(path.c_str(), wide);
#else
    return std::fopen(path.c_str(), mode);
#endif
}
bool seek_host(std::FILE* file, int64_t offset, int whence) {
#if defined(_WIN32)
    return _fseeki64(file, offset, whence) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), whence) == 0;
#endif
}
int64_t tell_host(std::FILE* file) {
#if defined(_WIN32)
    return _ftelli64(file);
#else
    return static_cast<int64_t>(ftello(file));
#endif
}

// The name there is on the disk for a path under `where.root` that isn't there as the game spells it: the same but for the case
// of its letters, or nothing. (Windows finds it by itself. One not found isn't looked for again: the game may ask without end.)
std::mutex g_no_spelling_mutex;
std::set<stdfs::path> g_no_spelling;
std::optional<stdfs::path> other_spelling([[maybe_unused]] const Resolved& where) {
#ifndef _WIN32
    const auto same = [](std::string_view a, std::string_view b) {
        const auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; };
        return std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
    };
    {
        const std::lock_guard lock(g_no_spelling_mutex);
        if (g_no_spelling.contains(where.host)) return std::nullopt;
    }
    stdfs::path at = where.root;
    for (const stdfs::path& name : where.host.lexically_relative(where.root)) {
        std::error_code error;
        if (stdfs::exists(at / name, error)) {
            at /= name;
            continue;
        }
        std::optional<stdfs::path> found;
        for (stdfs::directory_iterator it(at, error), end; !error && it != end; it.increment(error))
            if (same(it->path().filename().native(), name.native()) && (!found || it->path() < *found)) found = it->path();
        if (!found) {
            const std::lock_guard lock(g_no_spelling_mutex);
            g_no_spelling.insert(where.host);
            return std::nullopt;
        }
        at = std::move(*found);
    }
    if (at != where.host) return at;
#endif
    return std::nullopt;
}

// Whether the disc's folder is there. Without it nothing of the disc can be opened or read: its drive has gone (asleep, a cable,
// the network), which the game took for files it would never get, and stopped with the race in it.
bool disc_there() {
    std::error_code error;
    return stdfs::is_directory(game().usrdir, error);
}
// What the player is told while a call waits for the disc's drive, every fifteen seconds (the game's threads may all wait).
void tell_of_disc(const char* text) {
    static std::mutex telling;
    static std::chrono::steady_clock::time_point told{};
    static std::string said;
    const std::lock_guard lock(telling);
    const auto now = std::chrono::steady_clock::now();
    if (said == text && now - told <= std::chrono::seconds(15)) return;
    told = now, said = text;
    add_player_note(text);
}
// Counted in fs_waits_for_disc while it lives.
struct WaitsForDisc {
    WaitsForDisc() { ++fs_waits_for_disc; }
    ~WaitsForDisc() { --fs_waits_for_disc; }
    WaitsForDisc(const WaitsForDisc&) = delete;
    WaitsForDisc& operator=(const WaitsForDisc&) = delete;
};
// Until the disc's folder is back, the player told meanwhile. The calling thread holds no core token.
void wait_for_disc() {
    using namespace std::chrono_literals;
    const WaitsForDisc waiting;
    const auto from = std::chrono::steady_clock::now();
    qilin::rt::log("the disc's folder %s isn't there (its drive gone?): waiting for it", qilin::utf8_path(game().usrdir).c_str());
    while (!disc_there()) {
        tell_of_disc("The drive with the game's files isn't there. Connect it again: the game goes on from here once it is back.");
        std::this_thread::sleep_for(100ms);
    }
    {
        const std::lock_guard lock(g_no_spelling_mutex);
        g_no_spelling.clear();
    }
    qilin::rt::log("the disc's folder is back after %.1f s", std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count());
}

uint64_t file_error(int error) {
    switch (error) {
    case EACCES: return kEacces;
    case EPERM: return kEperm;
    case ENOENT: return kEnoent;
    case EEXIST: return kEexist;
    case EINVAL: return kEinval;
    case EISDIR: return kEisdir;
    case ENOTDIR: return kEnotdir;
    case ENOSPC: return kEnospc;
    case EROFS: return kErofs;
    case EMFILE: return kEmfile;
    case ENAMETOOLONG: return kEnametoolong;
    default: return kEio;
    }
}

uint64_t path_status_error(const std::error_code& error) {
    if (!error || error == std::errc::no_such_file_or_directory) return kEnoent;
    if (error == std::errc::permission_denied) return kEacces;
    if (error == std::errc::not_a_directory) return kEnotdir;
    return kEio;
}

std::FILE* open_regular(const stdfs::path& path, uint32_t flags) {
    const uint32_t access = flags & kAccessMode;
    int native = access == kReadWrite ? O_RDWR : access == kWriteOnly ? O_WRONLY : O_RDONLY;
    if (flags & kCreate) native |= O_CREAT;
    if ((flags & (kCreate | kExclusive)) == (kCreate | kExclusive)) native |= O_EXCL;
    if (flags & kTruncate) native |= O_TRUNC;
    if (flags & kAppend) native |= O_APPEND;
    const char* mode = access == kReadWrite ? "r+b" : access == kWriteOnly ? "wb" : "rb";
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), native | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    if (fd < 0) return nullptr;
    if (auto* file = _fdopen(fd, mode)) return file;
    const int error = errno;
    _close(fd);
#else
    const int fd = open(path.c_str(), native | O_CLOEXEC, 0666);
    if (fd < 0) return nullptr;
    if (auto* file = fdopen(fd, mode)) return file;
    const int error = errno;
    close(fd);
#endif
    errno = error;
    return nullptr;
}

// An open file's size and last change (seconds since 1970, 0 if before) in one call of the host's; false, errno set, if
// it won't say.
bool status_host(std::FILE* file, int64_t& size, int64_t& seconds) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION information;
    if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), &information)) {
        errno = EIO;
        return false;
    }
    size = static_cast<int64_t>(uint64_t{information.nFileSizeHigh} << 32 | information.nFileSizeLow);
    const uint64_t ticks = uint64_t{information.ftLastWriteTime.dwHighDateTime} << 32 | information.ftLastWriteTime.dwLowDateTime;
    seconds = static_cast<int64_t>(ticks / 10'000'000u) - 11'644'473'600;  // (100 ns each, from 1601)
#else
    struct stat status{};
    if (fstat(fileno(file), &status) != 0) return false;
    size = static_cast<int64_t>(status.st_size);
    seconds = static_cast<int64_t>(status.st_mtime);
#endif
    seconds = std::max<int64_t>(seconds, 0);
    return true;
}

// Up to `bytes` of the file from `at`, whatever the stream's place is: how many (fewer only at the file's end), or -1
// and errno.
int64_t read_at(std::FILE* file, uint8_t* to, size_t bytes, int64_t at) {
    size_t got = 0;
    while (got < bytes) {
#ifdef _WIN32
        const uint64_t place = static_cast<uint64_t>(at) + got;
        OVERLAPPED from{};
        from.Offset = static_cast<DWORD>(place), from.OffsetHigh = static_cast<DWORD>(place >> 32);
        DWORD read = 0;
        if (!ReadFile(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), to + got, static_cast<DWORD>(std::min<size_t>(bytes - got, 1u << 30)), &read, &from)) {
            const DWORD error = GetLastError();
            if (error == ERROR_HANDLE_EOF) break;
            errno = error == ERROR_ACCESS_DENIED || error == ERROR_LOCK_VIOLATION || error == ERROR_SHARING_VIOLATION ? EACCES : EIO;
            return -1;
        }
#else
        const ssize_t read = pread(fileno(file), to + got, bytes - got, static_cast<off_t>(at + static_cast<int64_t>(got)));
        if (read < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
#endif
        if (read == 0) break;
        got += static_cast<size_t>(read);
    }
    return static_cast<int64_t>(got);
}

// A disc file's parts, opened (title.hpp's split_parts): none if it isn't split, or one can't be opened (errno).
std::vector<Part> open_parts(const stdfs::path& path) {
    std::vector<Part> parts;
    int64_t at = 0;
    const auto give_up = [&] {
        const int failed = errno;
        for (const Part& part : parts) std::fclose(part.file);
        errno = failed;
        return std::vector<Part>{};
    };
    std::string name;
    try {
        name = qilin::utf8_path(path.filename());
    } catch (const std::system_error&) {
        return {};
    }
    for (const stdfs::path& file : qilin::split_parts(path.parent_path(), name)) {
        int64_t size = 0, seconds = 0;
        std::FILE* const part = open_regular(file, 0);
        if (!part) return give_up();
        parts.push_back({part, at, at});
        if (!status_host(part, size, seconds)) return give_up();
        parts.back().end = at += size;
    }
    return parts;
}
// read_at and status_host of a handle's whole file, in parts or not.
int64_t read_whole(const Handle& h, uint8_t* to, size_t bytes, int64_t at) {
    if (h.parts.empty()) return read_at(h.file, to, bytes, at);
    size_t got = 0;
    for (const Part& part : h.parts) {
        const int64_t from = at + static_cast<int64_t>(got);
        if (from >= part.end || got == bytes) continue;
        const size_t here = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(bytes - got), part.end - from));
        const int64_t read = read_at(part.file, to + got, here, from - part.begin);
        if (read < 0) return -1;
        got += static_cast<size_t>(read);
        if (read < static_cast<int64_t>(here)) break;
    }
    return static_cast<int64_t>(got);
}
bool status_whole(const Handle& h, int64_t& size, int64_t& seconds) {
    if (!status_host(h.file, size, seconds)) return false;
    if (!h.parts.empty()) size = h.parts.back().end;
    return true;
}
// The size and the time of a file, of each of its parts if it has any.
std::vector<std::pair<int64_t, int64_t>> looks_of(std::FILE* file, const std::vector<Part>& parts) {
    std::vector<std::pair<int64_t, int64_t>> looks;
    const auto add = [&](std::FILE* one) {
        int64_t size = -1, seconds = 0;
        if (status_host(one, size, seconds)) looks.emplace_back(size, seconds);
    };
    if (parts.empty()) add(file);
    for (const Part& part : parts) add(part.file);
    return looks;
}
// (A FAT32 drive keeps its times to two seconds and by the local clock, which may have gone to summer time meanwhile.)
bool same_looks(const std::vector<std::pair<int64_t, int64_t>>& a, const std::vector<std::pair<int64_t, int64_t>>& b) {
    return std::ranges::equal(a, b, [](const auto& x, const auto& y) {
        const int64_t apart = std::max(x.second, y.second) - std::min(x.second, y.second);
        return x.first == y.first && (apart <= 2 || (apart >= 3598 && apart <= 3602));
    });
}
int close_whole(std::FILE* file, const std::vector<Part>& parts) {
    if (parts.empty()) return std::fclose(file);
    int result = 0;
    for (const Part& part : parts) result |= std::fclose(part.file);
    return result;
}
// ---- Reading ahead (read_ahead.hpp) ----
//
// Of the disc's files only: they don't change under the game. RR7_READ_AHEAD=0 leaves it out (a development aid: what it
// gains).
const bool g_read_ahead = [] {
    const char* const asked = std::getenv("RR7_READ_AHEAD");
    return !asked || std::strcmp(asked, "0") != 0;
}();
// (Never destroyed: the process ends with its threads running.)
ReadAhead& read_ahead() {
    static ReadAhead* const it = new ReadAhead;
    return *it;
}
int64_t g_ahead_window = 16 << 20;  // how far ahead of the game its archive is read (prepare_read_ahead)
// The game's queue of packs.
std::mutex g_archive_queue_mutex;
ArchiveQueue g_archive_queue;
PackOrder g_pack_order;  // (read before the game runs, only looked at after)
std::atomic<uint64_t> g_queue_said{0};  // reads whose followers the queue named

// A read of `bytes` from `from` begins (`to`: where it goes), or has ended at `from` (`to` 0, `bytes` as long as it was):
// what comes after its first piece is read ahead. In the archive that is the rest of the pack and the packs the game has
// asked for already. Elsewhere, and where the queue says nothing, it is the rest of a long read, and as much again when
// reads follow one another (a film, the music) or when one was as long as the loader ever makes them (there is more of
// that pack).
void read_on(Handle& h, uint32_t to, int64_t from, uint64_t bytes, bool follows) {
    if (!g_read_ahead || !h.direct || !h.steady || !h.parts.empty()) return;
    constexpr int64_t kPiece = ReadAhead::kBlock, kLongest = 2 << 20;
    constexpr uint64_t kWorthIt = 16 * 1024;  // (short reads aren't worth a second opening)
    const int64_t length = static_cast<int64_t>(std::min<uint64_t>(bytes, uint64_t{1} << 32));
    const bool more = length >= kLongest || (follows && bytes >= kWorthIt);
    if (!h.archive && !more && !(to && length > kPiece)) return;
    if (!h.ahead) {
        if (h.ahead_tried) return;
        h.ahead_tried = true;
        int64_t seconds = 0;
        if (!status_host(h.file, h.size, seconds)) return;
        h.ahead = ReadAhead::File::again(h.file);
        if (!h.ahead) return;
        ++fs_read_ahead_files;
    }
    const int64_t begin = to ? from + std::min(length, kPiece) : from;
    thread_local std::vector<FileRange> ranges;
    ranges.clear();
    int64_t window = g_ahead_window;
    bool named = false;
    if (h.archive) {
        const std::lock_guard one(g_archive_queue_mutex);
        named = g_archive_queue.upcoming(guest_memory(), to, from, h.size, ranges);
    }
    if (named) {
        g_queue_said.fetch_add(1, std::memory_order_relaxed);
        if (!ranges.empty() && ranges.front().at < begin && ranges.front().end >= begin) ranges.front().at = begin;
        g_pack_order.with(to ? from : std::max<int64_t>(from - 1, 0), ranges);
    } else {
        int64_t end = to ? from + length : from;
        // (To a block's edge, so that short reads one after another don't each ask for a little more.)
        if (more) end = (end + std::clamp(length, kPiece, kLongest) + kPiece - 1) / kPiece * kPiece;
        end = std::min(end, h.size);
        if (begin < end) ranges.push_back({begin, end});
        window = std::min(window, std::max<int64_t>(end - begin, 0));
    }
    read_ahead().want(h.ahead, ranges, window);
}

// The next `bytes` of a file read by position (Handle::direct), its place moved on: how many. Fewer at the file's end, or with
// `failed` (errno's number, else 0) where a read failed: what came before it is read, and the place is there.
size_t read_direct(Handle& h, uint8_t* to, size_t bytes, int& failed) {
    failed = 0;
    constexpr size_t kRecent = 4096;
    if (bytes >= kRecent || !h.steady) {  // (the disc's files don't change under the game; the hard disk's may)
        const int64_t got = read_whole(h, to, bytes, h.at);
        if (got < 0) failed = errno ? errno : EIO;
        if (got <= 0) return 0;
        h.at += got;
        return static_cast<size_t>(got);
    }
    size_t got = 0;
    while (got < bytes) {
        if (h.at < h.recent_at || h.at >= h.recent_at + static_cast<int64_t>(h.recent_size)) {
            if (!h.recent) h.recent = std::make_unique_for_overwrite<uint8_t[]>(kRecent);
            h.recent_size = 0;
            const int64_t read = read_whole(h, h.recent.get(), kRecent, h.at);
            if (read < 0) {
                failed = errno ? errno : EIO;
                break;
            }
            if (read == 0) break;
            h.recent_at = h.at, h.recent_size = static_cast<size_t>(read);
        }
        const size_t from = static_cast<size_t>(h.at - h.recent_at), n = std::min(bytes - got, h.recent_size - from);
        std::memcpy(to + got, h.recent.get() + from, n);
        got += n, h.at += static_cast<int64_t>(n);
    }
    return got;
}

// A disc file opened again by its name: after its drive was away, the opening there was stays dead. (The descriptor's own lock held.)
// One of its name that isn't the same (another drive with a copy of its own, or one still being made) isn't taken: the game would go
// on in the middle of it.
enum class Again { opened, not_there, another };
Again open_again(Handle& h) {
    std::vector<Part> parts;
    std::FILE* file = nullptr;
    if (h.parts.empty()) file = open_regular(h.path, 0);
    else if (parts = open_parts(h.path); !parts.empty()) file = parts.front().file;
    if (!file) return Again::not_there;
    const auto looks = looks_of(file, parts);
    const bool said = looks.size() == std::max<size_t>(parts.size(), 1);
    if (!said || (!h.looks.empty() && !same_looks(looks, h.looks))) {
        close_whole(file, parts);
        return said ? Again::another : Again::not_there;
    }
    if (h.ahead) read_ahead().forget(h.ahead);
    h.ahead.reset(), h.ahead_tried = false;
    {
        const FileLock table(g_table, "open again", 0);
        std::swap(h.file, file), std::swap(h.parts, parts);
    }
    close_whole(file, parts);
    return Again::opened;
}
// read_direct, for a disc file whose drive may be away: waited for, and the read made again. One that fails with the drive there
// (a scanner has a part of it locked, a bad place on the disk) is tried for a second and a half more, then fails as it did, and from
// then on at once until it has been read (DiscRetries::failing): a damaged copy took that long for each of the game's endless tries,
// and never came to its message.
size_t read_disc(Handle& h, uint8_t* to, size_t bytes, int& failed) {
    size_t got = read_direct(h, to, bytes, failed);
    std::optional<WaitsForDisc> waiting;  // (from the drive's going to the read's end, another drive in its place meanwhile)
    for (int tries = 0; failed && h.disc; ++tries) {
        if (!disc_there()) {
            if (!waiting) waiting.emplace();
            wait_for_disc();
            g_disc_retries.forget(h.path);
            tries = 0;
        } else if (tries > 3 || g_disc_retries.failing(h.path, h.at)) {
            break;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(250 * tries));
        }
        const Again again = open_again(h);
        if (again == Again::opened) {
            got += read_direct(h, to + got, bytes - got, failed);
        } else if (again == Again::another) {
            if (!waiting) waiting.emplace();
            tell_of_disc("The game's files there aren't the ones it was started with. Connect the drive it was started from: the game goes on from here then.");
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            tries = -1;
        }
    }
    return got;
}

// The `bytes` the game's pointer at `address` points to, inside the guest's 4 GiB (a pointer near its end was written past
// it, where EFAULT is the answer).
bool fits(uint32_t address, uint64_t bytes) { return address && bytes <= (uint64_t{1} << 32) - address; }

// A free descriptor, reserved; 0 if none. g_table held.
uint32_t reserve_descriptor() {
    for (uint32_t fd = 3; fd < g_handles.size(); ++fd)
        if (Handle& h = g_handles[fd]; !h.file && !h.directory && !h.reserved) {
            h = Handle{};
            h.reserved = true;
            return fd;
        }
    return 0;
}
// A descriptor's lock, for a call on it; nullptr for a number never given (EBADF).
TimedMutex* file_lock(uint64_t fd) { return fd >= 3 && fd < kDescriptors ? &g_file_locks[fd] : nullptr; }
// An open file's or directory's handle, its descriptor's lock held (so that it stays open); nullptr if it isn't one.
Handle* handle(uint64_t fd, bool directory) {
    if (fd < 3 || fd >= g_handles.size()) return nullptr;
    const FileLock table(g_table, "look-up", 0);
    Handle& h = g_handles[fd];
    if (directory ? !h.directory : !h.file) return nullptr;
    return &h;
}

// CellFsStat: mode, uid, gid (words), then access, modification and change times and the size and block size (8 bytes each), packed.
// A file's last change in seconds since 1970, as the console's stat gives its times: the same at every look
// (file_time.hpp). 0 if it can't be read.
int64_t unix_seconds(const stdfs::path& path) {
    std::error_code error;
    const stdfs::file_time_type when = stdfs::last_write_time(path, error);
    if (error) return 0;
    const int64_t seconds = std::chrono::floor<std::chrono::seconds>(qilin::unix_time(when)).count();
    return seconds > 0 ? seconds : 0;
}

void store_stat(uint32_t out, bool directory, uint64_t size, bool read_only, int64_t seconds) {
    const RendererGuestWrite write(out, 52);
    std::memset(guest_memory() + out, 0, 52);
    store32(out, (directory ? kDirectory : kRegular) | (read_only ? (directory ? 0555u : 0444u) : (directory ? 0777u : 0666u)));
    // Access, modification and change times: the file's last change for all three (they were 0, 1970).
    for (const uint32_t at : {out + 12, out + 20, out + 28}) store64(at, static_cast<uint64_t>(seconds));
    store32(out + 36, static_cast<uint32_t>(size >> 32));
    store32(out + 40, static_cast<uint32_t>(size));
    store32(out + 44, 0);
    store32(out + 48, 4096);
}

// Downloadable content, opened to read: one another program holds (a virus scanner, just after it was unlocked) is waited for, two
// seconds at most, or that race went without its music. errno set if it can't be.
std::FILE* open_content_host(const stdfs::path& path) {
    std::FILE* file = nullptr;
    int failed = 0;
    bool held = false;
    (void)qilin::saves::open_waiting(path, false, &held, [&] {
        file = open_host(path, "rb");
        failed = errno;
        return file != nullptr;
    });
    errno = failed;
    return file;
}

// An EDAT file's open: its decrypted copy, read only.
void open_content(Cpu& c, const std::string& path, uint32_t out) {
    const ScopedBlocking blocking;  // (the core token, while the host looks for the file and opens it)
    const ContentFile content = find_content(path);
    if (content.error) {
        c.r[3] = content.error;
        return;
    }
    uint32_t fd = 0;
    {
        const FileLock table(g_table, "open", 0);
        fd = reserve_descriptor();
    }
    if (!fd) {
        c.r[3] = kEmfile;
        return;
    }
    std::FILE* file = open_content_host(content.plain);
    if (!file) {
        const int failed = errno;  // (before anything else can change it)
        note_left_out("%s can't be opened (%s): check that the file can be read, and that no other program has it locked", qilin::utf8_path(content.plain).c_str(),
                      std::strerror(failed));
        const FileLock table(g_table, "open", 0);
        g_handles[fd] = Handle{};
        c.r[3] = file_error(failed);
        return;
    }
    {
        const FileLock table(g_table, "open", 0);
        Handle& h = g_handles[fd];
        h = Handle{};
        h.file = file;
        h.path = content.plain;
        h.short_name = qilin::utf8_path(h.path.filename());
        h.direct = true;
    }
    store32(out, fd);
    if (g_trace) qilin::rt::log("(files) open %s (content: %s) -> %u", path.c_str(), qilin::utf8_path(content.plain).c_str(), fd);
    c.r[3] = kOk;
}

// cellFsOpen(path, flags, int* descriptor, argument, its size)
void cellFsOpen(Cpu& c) {
    if (!fits(static_cast<uint32_t>(c.r[5]), 4)) { c.r[3] = kEfault; return; }
    const auto guest_name = guest_path(static_cast<uint32_t>(c.r[3]));
    if (!guest_name) { c.r[3] = kEfault; return; }
    const std::string& path = *guest_name;
    const uint32_t flags = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]), argument = static_cast<uint32_t>(c.r[6]);
    const uint64_t argument_size = c.r[7];
    if (flags & ~kKnownFlags) { c.r[3] = kEinval; return; }
    if (argument_size || argument) {
        // (An EDAT's is all that is known, 8 bytes holding 2, and only for reading: any other is refused, as a wrong one is.)
        if (argument_size != kContentArgumentSize || !argument || !fits(argument, 8) || load64(argument) != kContentArgument || flags != 0) {
            note_left_out("cellFsOpen(%s, flags %#o) with an argument of %llu bytes at %08x, which this runtime doesn't know", path.c_str(), flags,
                          static_cast<unsigned long long>(argument_size), argument);
            c.r[3] = kEinval;
            return;
        }
        open_content(c, path, out);
        return;
    }
    Resolved where = resolve(path);
    if (where.error) {
        c.r[3] = where.error;
        return;
    }
    const uint32_t access = flags & kAccessMode;
    const bool writing = access == kWriteOnly || access == kReadWrite;
    if (access == 3 || (!writing && (flags & (kTruncate | kAppend)))) {
        c.r[3] = kEinval;
        return;
    }
    if (where.read_only && (writing || (flags & (kCreate | kTruncate)))) {
        c.r[3] = kErofs;
        return;
    }
    const ScopedBlocking blocking;
    disturb::at(disturb::Place::open);
    // A file only read from is opened at once, and what else the name may be is looked at after: nearly every open the game
    // makes, and the look before each cost as much as the open.
    const bool only_reads = !writing && !(flags & (kCreate | kExclusive)) && !where.requires_directory;
    std::error_code error;
    if (!only_reads) {
        const auto status = stdfs::status(where.host, error);
        if (stdfs::is_directory(status)) {
            c.r[3] = kEisdir;
            return;
        }
        if (where.requires_directory) {
            c.r[3] = !error && stdfs::exists(status) ? kEnotdir : path_status_error(error);
            return;
        }
    }
    // Reserve a descriptor before any creation/truncation: a failed open
    // must not change the file when the descriptor table is full. (The host's open, which can take a while on a busy
    // disk, is made with the descriptor reserved and the table free for other threads' calls.)
    uint32_t fd = 0;
    {
        const FileLock table(g_table, "open", 0);
        fd = reserve_descriptor();
    }
    if (!fd) {
        c.r[3] = only_reads && stdfs::is_directory(where.host, error) ? kEisdir : kEmfile;
        return;
    }
    std::FILE* file = nullptr;
    std::vector<Part> split;
    int failed = 0;
    auto started = std::chrono::steady_clock::now();
    for (;;) {
        file = open_regular(where.host, flags);
        failed = errno;
        if (file || !only_reads || !where.disc) break;
        if (!disc_there()) {
            wait_for_disc();
            started = std::chrono::steady_clock::now();
            continue;
        }
        if (failed != ENOENT) break;
        if (const auto spelled = other_spelling(where)) {
            where.host = *spelled;
            continue;
        }
        // (In parts, the file itself is there in no spelling, but its folder may be in another.)
        Resolved folder = where;
        folder.host = where.host.parent_path();
        if (!stdfs::exists(folder.host, error))
            if (const auto spelled = other_spelling(folder)) where.host = *spelled / where.host.filename();
        if (split = open_parts(where.host); !split.empty()) file = split.front().file;
        break;
    }
    if (only_reads) {
        bool folder = false;
        if (!file) folder = stdfs::is_directory(where.host, error);
#ifndef _WIN32  // (where a folder opens for reading; Windows' library refuses one)
        struct stat status{};
        if (file && split.empty() && fstat(fileno(file), &status) == 0) folder = S_ISDIR(status.st_mode);
#endif
        if (folder) {
            if (file) std::fclose(file);
            const FileLock table(g_table, "open", 0);
            g_handles[fd] = Handle{};
            c.r[3] = kEisdir;
            return;
        }
    }
    if (where.read_only) g_disc_retries.opened(path, where.host, file ? std::string() : std::string(std::strerror(failed)), started);
    auto looks = file && where.disc ? looks_of(file, split) : std::vector<std::pair<int64_t, int64_t>>{};
    const FileLock table(g_table, "open", 0);
    // (Another descriptor writes to it: its bytes may still change.)
    const bool being_written = std::ranges::any_of(g_handles, [&](const Handle& other) { return other.file && other.writable && other.path == where.host; });
    Handle& h = g_handles[fd];
    h = Handle{};
    if (!file) {
        // The disc's files are always there on a console: one missing or unreadable here (an incomplete copy, a file a
        // cloud drive hasn't downloaded) leaves the game asking for it again and again behind a black window, with nothing
        // else in the log (GitHub issue 2). Said once a file.
        if (where.read_only && g_unreadable.insert(path).second)
            qilin::rt::log("the game can't open %s (%s): %s", path.c_str(), qilin::utf8_path(where.host).c_str(), std::strerror(failed));
        c.r[3] = file_error(failed);
        return;
    }
    h.file = file;
    h.parts = std::move(split);
    h.path = where.host;
    h.disc = where.disc;
    h.looks = std::move(looks);
    h.readable = access != kWriteOnly;
    h.writable = writing;
    h.read_only = where.read_only;
    h.direct = !writing;
    h.short_name = qilin::utf8_path(h.path.filename());
    // (The game looks for it in its data folder first, then on the disc: read ahead from either.)
    h.archive = !writing && !being_written && path.ends_with("/RR7.DAT");
    h.steady = where.read_only || h.archive;
    store32(out, fd);
    if (g_trace) qilin::rt::log("(files) open %s -> %u", path.c_str(), fd);
    c.r[3] = kOk;
}

// cellFsClose(descriptor)
void cellFsClose(Cpu& c) {
    const ScopedBlocking blocking;
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "close", 0);  // (after a read or write under way on it)
    std::FILE* file = nullptr;
    std::vector<Part> parts;
    bool written = false;
    {
        const FileLock table(g_table, "close", 0);
        Handle& h = g_handles[c.r[3]];
        if (!h.file) {
            c.r[3] = kEbadf;
            return;
        }
        file = h.file, parts = std::move(h.parts), written = h.written;
        if (h.ahead) read_ahead().forget(h.ahead);
        h = Handle{};
    }
    // (Before the game goes by it: an install of 5 GB was closed with much of it in the system's memory only, and a power cut soon
    // after left a file as long as it should be with holes in it, which the game then took at every start.)
    int failed = 0;
    if (written) {
        if (std::fflush(file) != 0) failed = errno ? errno : EIO;
        else if (const int error = qilin::host::cache_file::sync_file(file); error && !qilin::host::cache_file::has_no_sync(error)) failed = error;
        ++fs_files_synced;
    }
    if (close_whole(file, parts) != 0 && !failed) failed = errno ? errno : EIO;
    c.r[3] = failed ? file_error(failed) : kOk;
}

// cellFsRead(descriptor, buffer, bytes, uint64_t* read)
void cellFsRead(Cpu& c) {
    const uint32_t buffer = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[6]);
    const uint64_t bytes = c.r[5];
    if (out && !fits(out, 8)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;  // (the core token, while the host reads: before the lock, so taken back after it)
    const disturb::After disturbed(disturb::Place::read);
    const load_hold::Hold held(bytes);
    // Keep the handle alive through the read, as write and seek do (the descriptor's own lock: a close waits for it).
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "read", bytes);
    Handle* h = handle(c.r[3], false);
    if (!h || !h->readable) {
        c.r[3] = kEbadf;
        return;
    }
    std::FILE* const file = h->file;  // (used only if it isn't `direct`: read_disc may open another)
    if ((bytes && !buffer) || bytes > (uint64_t{1} << 32) - buffer || bytes > SIZE_MAX) {
        c.r[3] = kEfault;
        return;
    }
    const int64_t from = h->direct ? h->at : g_trace ? tell_host(file) : 0;
    const auto reading = std::chrono::steady_clock::now();
    // Read from disk without holding the renderer's lock. Fence earlier draws and hold the lock only
    // while publishing the bytes that were actually read into guest memory.
    // A large read goes by 256 KB: a quarter of the host's calls, of the renderer's locks and of its fences that 64 KB took.
    constexpr size_t kShort = 16 * 1024, kLong = 256 * 1024;
    std::array<uint8_t, kShort> on_stack;
    thread_local std::unique_ptr<uint8_t[]> for_long;  // (kept: the game reads its archive from one thread)
    if (bytes > kShort && !for_long) for_long = std::make_unique_for_overwrite<uint8_t[]>(kLong);
    uint8_t* const staging = bytes > kShort ? for_long.get() : on_stack.data();
    const size_t most = bytes > kShort ? kLong : kShort;
    const bool follows = h->direct && h->last_end == from;
    if (bytes) read_on(*h, buffer, from, bytes, follows);
    size_t got = 0;
    uint64_t result = kOk;
    do {
        const size_t wanted = std::min(most, static_cast<size_t>(bytes) - got);
        const auto disk_from = std::chrono::steady_clock::now();
        int direct_error = 0;
        const size_t read = h->direct ? read_disc(*h, staging, wanted, direct_error) : std::fread(staging, 1, wanted, file);
        if (h->read_only) disturb::disk_read(disk_from, read, got || follows);
        const auto disk_to = std::chrono::steady_clock::now();
        g_lock_stats.disk_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(disk_to - disk_from).count());
        if (direct_error || (!h->direct && std::ferror(file))) {
            const int failed = direct_error ? direct_error : errno;
            result = file_error(failed);
            if (!h->direct) std::clearerr(file);
            if (h->read_only) g_disc_retries.read(h->path, h->at, 0, std::strerror(failed), disk_from);
        }
        if (read) {
            const uint32_t address = buffer + static_cast<uint32_t>(got);
            const RendererGuestWrite write(address, read);
            std::memcpy(guest_memory() + address, staging, read);
            got += read;
            g_lock_stats.publish_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - disk_to).count());
        }
        if (read < wanted || result != kOk) break;
    } while (got < bytes);
    if (h->read_only && got && result == kOk) g_disc_retries.read(h->path, from, got, {}, {});
    if (got && h->direct) stop_state::reads.add(h->short_name, static_cast<uint64_t>(from), got);
    if (h->direct && got && got == bytes) {
        h->last_end = h->at;
        read_on(*h, 0, h->at, bytes, follows);
    }
    ++g_lock_stats.reads, g_lock_stats.read_bytes += got;
    g_lock_stats.read_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - reading).count());
    if (g_trace) {
        // (With the read's time and the time since this thread's last read ended: what a read ahead could overlap.)
        thread_local std::chrono::steady_clock::time_point last_end{};
        const auto end = std::chrono::steady_clock::now();
        const double took = std::chrono::duration<double, std::milli>(end - reading).count();
        const double gap = last_end.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(reading - last_end).count() : -1.0;
        last_end = end;
        qilin::rt::log("(files) thread %08x read %u: %llu bytes at %lld to %08x, got %zu, %.2f ms, %.2f ms after its last", current_thread(), static_cast<uint32_t>(c.r[3]),
                       static_cast<unsigned long long>(bytes), static_cast<long long>(from), buffer, got, took, gap);
    }
    if (out) store64(out, got);
    c.r[3] = result;
}

// cellFsWrite(descriptor, buffer, bytes, uint64_t* written)
void cellFsWrite(Cpu& c) {
    const uint32_t buffer = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[6]);
    const uint64_t bytes = c.r[5];
    if (out && !fits(out, 8)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;  // (the core token, while the host writes)
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "write", bytes);
    Handle* h = handle(c.r[3], false);
    if (!h || !h->writable) {
        c.r[3] = kEbadf;
        return;
    }
    if ((bytes && !buffer) || bytes > (uint64_t{1} << 32) - buffer || bytes > SIZE_MAX) {
        c.r[3] = kEfault;
        return;
    }
    renderer_guest_access(buffer, bytes);
    // A descriptor open for reading too may have read last: C's streams need a seek between a read and a write (each
    // write is flushed, which covers the other way). Without one, Windows' C library writes nothing (a read of two bytes
    // of a read-write file and a write of two after it left the file as it was) and the game was told of an I/O error.
    if (h->readable && !seek_host(h->file, 0, SEEK_CUR)) {
        c.r[3] = file_error(errno);
        return;
    }
    h->written = true;
    const size_t put = std::fwrite(guest_memory() + buffer, 1, static_cast<size_t>(bytes), h->file);
    const bool complete = put == bytes && std::fflush(h->file) == 0;
    const auto result = complete ? kOk : file_error(errno);
    if (!complete) std::clearerr(h->file);
    if (out) store64(out, put);
    c.r[3] = result;
}

// cellFsLseek(descriptor, offset, whence, uint64_t* position)
void cellFsLseek(Cpu& c) {
    const int64_t offset = static_cast<int64_t>(c.r[4]);
    const uint32_t whence = static_cast<uint32_t>(c.r[5]), out = static_cast<uint32_t>(c.r[6]);
    if (out && !fits(out, 8)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "seek", 0);
    Handle* h = handle(c.r[3], false);
    if (!h) {
        c.r[3] = kEbadf;
        return;
    }
    if (h->direct) {
        int64_t base = whence == 1 ? h->at : 0, seconds = 0;
        if (whence > 2 || (whence == 2 && !status_whole(*h, base, seconds)) || (offset > 0 && base > INT64_MAX - offset) || base + offset < 0) {
            c.r[3] = kEinval;
            return;
        }
        h->at = base + offset;
        if (out) store64(out, static_cast<uint64_t>(h->at));
        c.r[3] = kOk;
        return;
    }
    if (whence > 2 || !seek_host(h->file, offset, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END)) {
        c.r[3] = kEinval;
        return;
    }
    const auto position = tell_host(h->file);
    if (position < 0) { c.r[3] = file_error(errno); return; }
    if (out) store64(out, static_cast<uint64_t>(position));
    c.r[3] = kOk;
}

// cellFsFstat(descriptor, CellFsStat* status)
void cellFsFstat(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[4]);
    if (!fits(out, 52)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "fstat", 0);
    Handle* h = handle(c.r[3], false);
    if (!h) h = handle(c.r[3], true);
    if (!h) {
        c.r[3] = kEbadf;
        return;
    }
    if (h->writable && h->file && std::fflush(h->file) != 0) { c.r[3] = file_error(errno); return; }
    int64_t size = 4096, seconds = 0;
    if (h->directory) seconds = unix_seconds(h->path);
    else if (!status_whole(*h, size, seconds)) { c.r[3] = file_error(errno); return; }
    store_stat(out, h->directory, static_cast<uint64_t>(size), h->read_only, seconds);
    c.r[3] = kOk;
}

// cellFsOpendir(path, int* descriptor)
void cellFsOpendir(Cpu& c) {
    if (!fits(static_cast<uint32_t>(c.r[4]), 4)) { c.r[3] = kEfault; return; }
    const auto guest_name = guest_path(static_cast<uint32_t>(c.r[3]));
    if (!guest_name) { c.r[3] = kEfault; return; }
    const std::string& path = *guest_name;
    const uint32_t out = static_cast<uint32_t>(c.r[4]);
    const ScopedBlocking blocking;
    Resolved where = resolve(path);
    if (where.error) {
        c.r[3] = where.error;
        return;
    }
    std::error_code error;
    auto status = stdfs::status(where.host, error);
    if (!stdfs::exists(status))
        if (const auto spelled = other_spelling(where)) where.host = *spelled, status = stdfs::status(where.host, error);
    if (error || !stdfs::exists(status)) {
        c.r[3] = path_status_error(error);
        return;
    }
    if (!stdfs::is_directory(status)) {
        c.r[3] = kEnotdir;
        return;
    }
    Handle h;
    h.directory = true;
    h.path = where.host;
    h.read_only = where.read_only;
    std::vector<stdfs::directory_entry> found;
    std::vector<std::string> names;
    for (stdfs::directory_iterator it(where.host, error), end; !error && it != end; it.increment(error)) {
        std::u8string name8;
        try {
            name8 = it->path().filename().u8string();
        } catch (const std::runtime_error&) {
            continue;  // A host filename without a UTF-8 spelling cannot be returned to the guest.
        }
        // (Longer than a console's names can be: an error where its turn came, and the game listed nothing after it.)
        if (name8.size() > 255) continue;
        found.push_back(*it);
        names.emplace_back(name8.begin(), name8.end());
    }
    if (error) { c.r[3] = error == std::errc::permission_denied ? kEacces : kEio; return; }
    // In the names' order: a host's own order is no console's, and this one is at least the same everywhere. A
    // decrypted copy of downloadable content is listed by its EDAT's name.
    std::string content;  // the downloadable content listed (title.hpp), for the log: what the game's DLC menus can offer
    size_t contents = 0, encrypted = 0;
    // A console's directory lists "." and ".." first, as directories (type 1), as every lv2 file system does; the
    // host's iterator leaves them out.
    for (const char* dot : {".", ".."}) {
        h.entries.emplace_back(where.host);
        h.names.emplace_back(dot);
    }
    const auto listing = qilin::content_listing(names);
    const bool has_content = std::ranges::any_of(listing, [](const qilin::ListedName& l) { return qilin::content_kind(l.shown) != qilin::ContentKind::other; });
    for (const qilin::ListedName& listed : listing) {
        // (The game's lister takes 128 names, and everything there was to download is 125 and the two dots: a desktop.ini and a
        // Thumbs.db pushed the last sticker out, a Mac's "._" twins, which come first, most of it.)
        if (has_content && qilin::is_system_litter(listed.shown)) continue;
        // Content that is still encrypted is left out: listed, the game offers it, and choosing it could only stop the game.
        if (qilin::content_kind(listed.shown) != qilin::ContentKind::other && !qilin::content_readable(where.host / qilin::native_path(listed.shown))) {
            ++encrypted;
            continue;
        }
        h.entries.push_back(found[listed.index]);
        h.names.push_back(listed.shown);
        if (qilin::is_edat_name(listed.shown) && ++contents <= 8) content += (contents > 1 ? ", " : "") + listed.shown;
    }
    if (contents)
        qilin::rt::log("the game lists %s: %zu downloadable content file(s): %s%s", path.c_str(), contents, content.c_str(), contents > 8 ? ", ..." : "");
    if (encrypted)
        qilin::rt::log("%zu file(s) of downloadable content in %s are still encrypted, and left out of what the game is shown: run `qilin dlc <your RPCS3 folder>`",
                       encrypted, path.c_str());
    const FileLock table(g_table, "opendir", 0);
    const uint32_t fd = reserve_descriptor();
    if (!fd) {
        c.r[3] = kEmfile;
        return;
    }
    g_handles[fd] = std::move(h);
    store32(out, fd);
    c.r[3] = kOk;
}

// cellFsReaddir(descriptor, CellFsDirent* entry, uint64_t* read): the next entry (its type: 1 a directory, 2 a file; its
// name's length; its name), and 258, the entry's size; or 0 read at the end.
void cellFsReaddir(Cpu& c) {
    const uint32_t entry = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]);
    // (The entry's 258 bytes inside the guest's 4 GiB, as every other call's pointers are checked.)
    if (!fits(entry, 258) || !fits(out, 8)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "readdir", 0);
    Handle* h = handle(c.r[3], true);
    if (!h) {
        c.r[3] = kEbadf;
        return;
    }
    if (h->next == h->entries.size()) {
        const RendererGuestWrite write(out, 8);
        store64(out, 0);
        c.r[3] = kOk;
        return;
    }
    const stdfs::directory_entry& e = h->entries[h->next];
    const std::string& name = h->names[h->next++];
    if (name.size() > 255) { c.r[3] = kEnametoolong; return; }
    std::error_code error;
    const uint8_t type = e.is_directory(error) ? 1 : 2;
    {
        const RendererGuestWrite write(entry, 258);
        std::memset(guest_memory() + entry, 0, 258);
        guest_memory()[entry] = type;
        guest_memory()[entry + 1] = static_cast<uint8_t>(name.size());
        std::memcpy(guest_memory() + entry + 2, name.data(), name.size());
    }
    const RendererGuestWrite write(out, 8);
    store64(out, 258);
    c.r[3] = kOk;
}

// cellFsClosedir(descriptor)
void cellFsClosedir(Cpu& c) {
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "closedir", 0);
    const FileLock table(g_table, "closedir", 0);
    Handle& h = g_handles[c.r[3]];
    if (!h.directory) {
        c.r[3] = kEbadf;
        return;
    }
    h = Handle{};
    c.r[3] = kOk;
}

// cellFsUnlink(path)
void cellFsUnlink(Cpu& c) {
    const auto guest_name = guest_path(static_cast<uint32_t>(c.r[3]));
    if (!guest_name) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;  // (the core token, while the host looks and removes)
    const Resolved where = resolve(*guest_name);
    if (where.error) {
        c.r[3] = where.error;
        return;
    }
    if (where.read_only) {
        c.r[3] = kErofs;
        return;
    }
    std::error_code error;
    const auto status = stdfs::symlink_status(where.host, error);
    if (error || !stdfs::exists(status)) {
        c.r[3] = path_status_error(error);
        return;
    }
    if (stdfs::is_directory(status)) {
        c.r[3] = kEisdir;
        return;
    }
    if (where.requires_directory) {
        c.r[3] = kEnotdir;
        return;
    }
    if (stdfs::remove(where.host, error)) c.r[3] = kOk;
    else if (!error || error == std::errc::no_such_file_or_directory) c.r[3] = kEnoent;
    else c.r[3] = error == std::errc::permission_denied ? kEacces : kEio;
}

constexpr NativeImport kImports[] = {
    {"sys_fs", "cellFsOpen", cellFsOpen},       {"sys_fs", "cellFsClose", cellFsClose},     {"sys_fs", "cellFsRead", cellFsRead},
    {"sys_fs", "cellFsWrite", cellFsWrite},     {"sys_fs", "cellFsLseek", cellFsLseek},     {"sys_fs", "cellFsFstat", cellFsFstat},
    {"sys_fs", "cellFsOpendir", cellFsOpendir}, {"sys_fs", "cellFsReaddir", cellFsReaddir}, {"sys_fs", "cellFsClosedir", cellFsClosedir},
    {"sys_fs", "cellFsUnlink", cellFsUnlink},
};

}  // namespace

std::span<const NativeImport> fs_imports() { return kImports; }

void fs_report() {
    LockStats& s = g_lock_stats;
    const auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    const std::lock_guard worst(s.worst_mutex);
    qilin::rt::log("files: %llu reads (%llu MB, %.0f ms reading: %.0f ms from the disk, %.0f ms into guest memory); a file call waited %llu times for "
                   "another thread's (%.0f ms in all), at worst %.1f ms (thread %08x's %s of %llu bytes, for %s, behind thread %08x's %s of %llu bytes)",
                   static_cast<unsigned long long>(s.reads.load()), static_cast<unsigned long long>(s.read_bytes.load() >> 20), ms(s.read_ns.load()),
                   ms(s.disk_ns.load()), ms(s.publish_ns.load()), static_cast<unsigned long long>(s.waits.load()), ms(s.wait_ns.load()), ms(s.worst_ns.load()),
                   s.worst_thread, s.worst_call, static_cast<unsigned long long>(s.worst_bytes), s.worst_lock, s.worst_ahead_thread, s.worst_ahead_call,
                   static_cast<unsigned long long>(s.worst_ahead_bytes));
    qilin::rt::log("files: %llu MB read ahead of the game%s; its own queue of packs said what came next at %llu of its looks%s",
                   static_cast<unsigned long long>(g_read_ahead ? read_ahead().bytes() >> 20 : 0), g_read_ahead ? "" : " (RR7_READ_AHEAD=0)",
                   static_cast<unsigned long long>(g_queue_said.load()), g_archive_queue.found() ? "" : " (the queue wasn't found in its memory)");
}

void prepare_read_ahead(std::span<const PackOrder::Memory> program, std::vector<std::pair<uint32_t, uint32_t>> writable, std::FILE* archive, bool small) {
    if (!g_read_ahead) return;
    if (small) g_ahead_window = 4 << 20;
    g_archive_queue.look_in(std::move(writable));
    int64_t size = 0, seconds = 0;
    if (!archive || !status_host(archive, size, seconds) || !g_pack_order.read(program, size)) return;
    std::vector<FileRange> soon{g_pack_order.front()};
    if (!small) std::ranges::copy(g_pack_order.always(), std::back_inserter(soon));
    read_ahead().want(ReadAhead::File::again(archive), soon, small ? 12 << 20 : 128 << 20, true);
}

// (Content that can't be read, still encrypted or locked by another program, is to the game what content without a licence is
// on a console: not available. It goes on without it, and the log says why. It ended the game.)
ContentFile find_content(const std::string& path) {
    const ScopedBlocking blocking;  // (np.cpp's callers too: the core token isn't held while the host looks)
    Resolved where = resolve(path);
    if (where.error) return {{}, where.error};
    std::error_code error;
    if (!stdfs::exists(where.host, error))
        if (const auto spelled = other_spelling(where)) where.host = *spelled;
    stdfs::path decrypted = where.host;
    decrypted += std::string(qilin::kDecryptedSuffix);
    if (!stdfs::exists(decrypted, error)) {
        Resolved copy = where;
        copy.host = decrypted;
        if (const auto spelled = other_spelling(copy)) decrypted = *spelled;
    }
    if (stdfs::is_regular_file(decrypted, error)) {
        uint8_t head[4] = {};
        if (std::FILE* file = open_content_host(decrypted)) {
            const size_t got = std::fread(head, 1, sizeof head, file);
            std::fclose(file);
            if (got == 0) {
                note_left_out("%s is empty: RPCS3 was stopped as it decrypted it. Delete it and unlock the content again", qilin::utf8_path(decrypted).c_str());
                return {{}, kEacces};
            }
            if (got == sizeof head && qilin::is_encrypted_edat(head)) {
                note_left_out("%s is still encrypted: RPCS3 didn't decrypt it (its licence, the .rap, may be missing). %s", qilin::utf8_path(decrypted).c_str(),
                              qilin::how_to_decrypt_content(where.host).c_str());
                return {{}, kEacces};
            }
        }
        return {decrypted, 0};
    }
    if (!stdfs::exists(where.host, error)) return {{}, kEnoent};
    if (stdfs::is_directory(where.host, error)) return {{}, kEisdir};
    // Only the file itself: decrypted already under its own name (no EDAT header), or not yet.
    uint8_t head[4] = {};
    std::FILE* file = open_content_host(where.host);
    if (!file) {
        const int failed = errno;  // (before anything else can change it)
        note_left_out("%s can't be opened (%s): check that the file can be read, and that no other program has it locked",
                      qilin::utf8_path(where.host).c_str(), std::strerror(failed));
        return {{}, file_error(failed)};
    }
    const size_t got = std::fread(head, 1, sizeof head, file);
    std::fclose(file);
    if (got == sizeof head && qilin::is_encrypted_edat(head)) {
        note_left_out("%s", qilin::how_to_decrypt_content(where.host).c_str());
        return {{}, kEacces};
    }
    return {where.host, 0};
}

}  // namespace rr7

