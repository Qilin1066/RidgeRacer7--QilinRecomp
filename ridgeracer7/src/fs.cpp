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
// case that is laxer than a console, never stricter.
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
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "kernel.hpp"
#include "machine.hpp"
#include "title.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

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

struct Handle {
    std::FILE* file = nullptr;  // an open file, or
    bool directory = false;     // an open directory:
    std::vector<stdfs::directory_entry> entries;
    std::vector<std::string> names;  // as the game is shown them (title.hpp's content_listing), one for each entry
    size_t next = 0;
    stdfs::path path;
    bool readable = true, writable = false, read_only = true;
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
class DiscRetries {
public:
    void opened(const std::string& path, const stdfs::path& host, const std::string& why_not) {
        using namespace std::chrono_literals;
        const auto now = std::chrono::steady_clock::now();
        const std::lock_guard lock(mutex_);
        // (A file not asked for in a second is not being waited for: forgotten, so that the list stays short.)
        std::erase_if(files_, [&](const auto& item) { return now - item.second.last > 1s; });
        Asked& asked = files_[host];
        if (asked.count == 0) asked.first = now;
        asked.last = now;
        ++asked.count;
        if (now - asked.first < 10s) return;
        if (asked.count < kTries) {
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
            fatal("%s can't be read (%s): the drive or the copy is damaged, or the drive was removed. Copy PS3_GAME from your disc again.", name.c_str(),
                  asked.read_error.c_str());
        fatal("the game won't take %s, which is %llu bytes: its program expects another size. The copy is incomplete, changed, or from another release "
              "than EBOOT.elf. Copy PS3_GAME from your disc again, whole.", name.c_str(), static_cast<unsigned long long>(error ? 0 : size));
    }
    void read(const stdfs::path& host, size_t got, const std::string& error) {
        if (error.empty() && !got) return;
        const std::lock_guard lock(mutex_);
        const auto it = files_.find(host);
        if (error.empty()) {
            if (it != files_.end()) files_.erase(it);
            return;
        }
        if (it != files_.end()) it->second.read_error = error;
        if (logged_.insert(host).second) qilin::rt::log("reading %s failed: %s", qilin::utf8_path(host).c_str(), error.c_str());
    }

private:
    // Far more than a look for an optional file once a picture comes to in ten seconds (600 at 60, 2,400 at 240).
    static constexpr uint64_t kTries = 10000;
    struct Asked {
        uint64_t count = 0;  // opens in the ten seconds from `first`
        std::chrono::steady_clock::time_point first, last;
        std::string read_error;
    };
    std::mutex mutex_;
    std::map<stdfs::path, Asked> files_;  // the disc files being opened again and again, by their host path
    std::set<stdfs::path> logged_;
} g_disc_retries;

struct Resolved {
    stdfs::path host;
    bool read_only = true;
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
    for (size_t i = 1; i < count + extra.size(); ++i) {
        const auto component = i < count ? parts[i] : extra[i - count];
        // A part that is a path of the host's in itself (a drive, a backslash) is no name a console's file could have.
        if (component.find_first_of("\\:") != std::string_view::npos || host_alias(component)) {
            out.error = kEnoent;
            return out;
        }
        try {
            out.host /= stdfs::path(std::u8string(component.begin(), component.end()));  // UTF-8 on the console
        } catch (const std::system_error&) {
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

int64_t length_host(std::FILE* file) {
#ifdef _WIN32
    return _filelengthi64(_fileno(file));
#else
    struct stat status{};
    return fstat(fileno(file), &status) == 0 ? static_cast<int64_t>(status.st_size) : -1;
#endif
}

// A free descriptor, or 0.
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
// A file's last change in seconds since 1970, as the console's stat gives its times: the host's file clock (not the
// calendar's on every host) taken across through the two clocks' readings now. 0 if it can't be read.
int64_t unix_seconds(const stdfs::path& path) {
    std::error_code error;
    const stdfs::file_time_type when = stdfs::last_write_time(path, error);
    if (error) return 0;
    const auto calendar = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(when - stdfs::file_time_type::clock::now());
    const int64_t seconds = std::chrono::duration_cast<std::chrono::seconds>(calendar.time_since_epoch()).count();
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

// An EDAT file's open: its decrypted copy, read only.
void open_content(Cpu& c, const std::string& path, uint32_t out) {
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
    std::FILE* file = open_host(content.plain, "rb");
    if (!file) {
        const int failed = errno;  // (before anything else can change it)
        fatal("cellFsOpen(%s): the host won't open %s (%s): check that the file can be read, and that no other program has it locked",
              path.c_str(), qilin::utf8_path(content.plain).c_str(), std::strerror(failed));
    }
    {
        const FileLock table(g_table, "open", 0);
        Handle& h = g_handles[fd];
        h = Handle{};
        h.file = file;
        h.path = content.plain;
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
        if (argument_size != kContentArgumentSize || !argument || load64(argument) != kContentArgument)
            fatal("cellFsOpen(%s): an argument of %llu bytes at %08x, which this runtime doesn't know (only an EDAT's, 8 bytes holding 2)",
                  path.c_str(), static_cast<unsigned long long>(argument_size), argument);
        if (flags != 0) fatal("cellFsOpen(%s): an EDAT opened with flags %#o (only reading is known)", path.c_str(), flags);
        open_content(c, path, out);
        return;
    }
    const Resolved where = resolve(path);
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
    std::error_code error;
    const auto status = stdfs::status(where.host, error);
    if (stdfs::is_directory(status)) {
        c.r[3] = kEisdir;
        return;
    }
    if (where.requires_directory) {
        c.r[3] = !error && stdfs::exists(status) ? kEnotdir : path_status_error(error);
        return;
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
        c.r[3] = kEmfile;
        return;
    }
    std::FILE* file = open_regular(where.host, flags);
    const int failed = errno;
    if (where.read_only) g_disc_retries.opened(path, where.host, file ? std::string() : std::string(std::strerror(failed)));
    const FileLock table(g_table, "open", 0);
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
    h.path = where.host;
    h.readable = access != kWriteOnly;
    h.writable = writing;
    h.read_only = where.read_only;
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
    {
        const FileLock table(g_table, "close", 0);
        Handle& h = g_handles[c.r[3]];
        if (!h.file) {
            c.r[3] = kEbadf;
            return;
        }
        file = h.file;
        h = Handle{};
    }
    c.r[3] = std::fclose(file) ? file_error(errno) : kOk;
}

// cellFsRead(descriptor, buffer, bytes, uint64_t* read)
void cellFsRead(Cpu& c) {
    const uint32_t buffer = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[6]);
    const uint64_t bytes = c.r[5];
    if (out && !fits(out, 8)) { c.r[3] = kEfault; return; }
    const ScopedBlocking blocking;  // (the core token, while the host reads: before the lock, so taken back after it)
    // Keep the handle alive through the read, as write and seek do (the descriptor's own lock: a close waits for it).
    TimedMutex* const own = file_lock(c.r[3]);
    if (!own) { c.r[3] = kEbadf; return; }
    const FileLock lock(*own, "read", bytes);
    Handle* h = handle(c.r[3], false);
    if (!h || !h->readable) {
        c.r[3] = kEbadf;
        return;
    }
    std::FILE* const file = h->file;
    if ((bytes && !buffer) || bytes > (uint64_t{1} << 32) - buffer || bytes > SIZE_MAX) {
        c.r[3] = kEfault;
        return;
    }
    const int64_t from = g_trace ? tell_host(file) : 0;
    const auto reading = std::chrono::steady_clock::now();
    // Read from disk without holding the renderer's lock. Fence earlier draws and hold the lock only
    // while publishing the bytes that were actually read into guest memory.
    std::array<uint8_t, 64 * 1024> staging;
    size_t got = 0;
    uint64_t result = kOk;
    do {
        const size_t wanted = std::min(staging.size(), static_cast<size_t>(bytes) - got);
        const auto disk_from = std::chrono::steady_clock::now();
        const size_t read = std::fread(staging.data(), 1, wanted, file);
        const auto disk_to = std::chrono::steady_clock::now();
        g_lock_stats.disk_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(disk_to - disk_from).count());
        if (std::ferror(file)) {
            const int failed = errno;
            result = file_error(failed);
            std::clearerr(file);
            if (h->read_only) g_disc_retries.read(h->path, 0, std::strerror(failed));
        }
        if (read) {
            const uint32_t address = buffer + static_cast<uint32_t>(got);
            const RendererGuestWrite write(address, read);
            std::memcpy(guest_memory() + address, staging.data(), read);
            got += read;
            g_lock_stats.publish_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - disk_to).count());
        }
        if (read < wanted || result != kOk) break;
    } while (got < bytes);
    if (h->read_only && got && result == kOk) g_disc_retries.read(h->path, got, {});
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
    const auto size = h->directory ? int64_t{4096} : length_host(h->file);
    if (size < 0) { c.r[3] = file_error(errno); return; }
    store_stat(out, h->directory, static_cast<uint64_t>(size), h->read_only, unix_seconds(h->path));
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
    const Resolved where = resolve(path);
    if (where.error) {
        c.r[3] = where.error;
        return;
    }
    std::error_code error;
    const auto status = stdfs::status(where.host, error);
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
        } catch (const std::system_error&) {
            continue;  // A host filename without a UTF-8 spelling cannot be returned to the guest.
        }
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
    for (const qilin::ListedName& listed : qilin::content_listing(names)) {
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
}

ContentFile find_content(const std::string& path) {
    const Resolved where = resolve(path);
    if (where.error) return {{}, where.error};
    std::error_code error;
    stdfs::path decrypted = where.host;
    decrypted += std::string(qilin::kDecryptedSuffix);
    if (stdfs::is_regular_file(decrypted, error)) {
        uint8_t head[4] = {};
        if (std::FILE* file = open_host(decrypted, "rb")) {
            const size_t got = std::fread(head, 1, sizeof head, file);
            std::fclose(file);
            if (got == sizeof head && qilin::is_encrypted_edat(head))
                fatal("%s is still encrypted: RPCS3 didn't decrypt it (its licence, the .rap, may be missing). %s", qilin::utf8_path(decrypted).c_str(),
                      qilin::how_to_decrypt_content(where.host).c_str());
        }
        return {decrypted, 0};
    }
    if (!stdfs::exists(where.host, error)) return {{}, kEnoent};
    if (stdfs::is_directory(where.host, error)) return {{}, kEisdir};
    // Only the file itself: decrypted already under its own name (no EDAT header), or not yet.
    uint8_t head[4] = {};
    std::FILE* file = open_host(where.host, "rb");
    if (!file) {
        const int failed = errno;  // (before anything else can change it)
        fatal("the host won't open %s (%s): check that the file can be read, and that no other program has it locked",
              qilin::utf8_path(where.host).c_str(), std::strerror(failed));
    }
    const size_t got = std::fread(head, 1, sizeof head, file);
    std::fclose(file);
    if (got == sizeof head && qilin::is_encrypted_edat(head)) fatal("%s", qilin::how_to_decrypt_content(where.host).c_str());
    return {where.host, 0};
}

}  // namespace rr7

