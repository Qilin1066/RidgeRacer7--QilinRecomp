// What the launcher needs from Linux and macOS (platform.hpp, and kit.hpp's
// own_path, show, claim_folder and cpu_identity). HTTPS goes through the
// system's curl (or wget): every desktop Linux and every Mac has one, so no
// TLS library is bundled.
#include "platform.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#include <sys/syscall.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <time.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "bring_forward.hpp"
#include "desktop_text.hpp"
#include "download_tries.hpp"
#include "kit.hpp"
#include "kit_text.hpp"
#include "process.hpp"
#include "hash.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

fs::path from_utf8(std::string_view utf8) { return fs::path(std::string(utf8)); }

std::string show(const fs::path& path) { return path.string(); }

fs::path long_path(const fs::path& path) { return path; }  // no such limit here
fs::path path_for_tools(const fs::path& path, std::size_t) { return path; }
void remove_tree(const fs::path& path, std::error_code& ec) { fs::remove_all(path, ec); }  // (a link is only a link here)
fs::path plain_path(const fs::path& path) { return path; }
fs::path spelled_out(const fs::path& path, std::error_code& ec) { return fs::absolute(path, ec).lexically_normal(); }
std::string generic_name(const fs::path& path) { return path.generic_string(); }

bool read_refused(const fs::path& path) { return access(path.c_str(), R_OK) != 0 && (errno == EACCES || errno == EPERM); }

namespace {
// FAT, FAT32, exFAT: the change time is only the write time again.
bool on_fat(const fs::path& path) {
    struct statfs s{};
    if (::statfs(path.c_str(), &s) != 0) return false;
#if defined(__APPLE__)
    const std::string_view system(s.f_fstypename);
    return system == "msdos" || system == "exfat";
#else
    const auto type = static_cast<unsigned long>(s.f_type) & 0xFFFFFFFFul;
    return type == 0x4D44ul || type == 0x2011BAB0ul;
#endif
}
}  // namespace

std::optional<FileStamp> file_stamp(const fs::path& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
#if defined(__APPLE__)
    const struct timespec& written = st.st_mtimespec;
    const struct timespec& changed = st.st_ctimespec;
#else
    const struct timespec& written = st.st_mtim;
    const struct timespec& changed = st.st_ctim;
#endif
    FileStamp out;
    out.key = std::to_string(static_cast<long long>(st.st_size)) + ":" + std::to_string(static_cast<long long>(written.tv_sec)) + "." +
              std::to_string(static_cast<long>(written.tv_nsec));
    if (on_fat(path) || environment("QILIN_NO_CHANGE_TIME") == "1") {
        const auto samples = file_samples(path);
        if (!samples) return std::nullopt;
        out.key += ":" + *samples;
        out.newest = static_cast<std::int64_t>(written.tv_sec) + 2;
        return out;
    }
    out.key += ":" + std::to_string(static_cast<long long>(changed.tv_sec)) + "." + std::to_string(static_cast<long>(changed.tv_nsec));
    out.newest = std::max<std::int64_t>(written.tv_sec, changed.tv_sec);
    return out;
}

std::string environment(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

fs::path user_data_base() {
    const std::string home = environment("HOME");
#if defined(__APPLE__)
    return home.empty() ? fs::path() : fs::path(home) / "Library" / "Application Support";
#else
    // A relative XDG_DATA_HOME is invalid and ignored (XDG Base Directory spec), as the game's
    // own data folder (host/src/paths.cpp, settings.cpp) does: the saves stay put.
    if (const std::string xdg = environment("XDG_DATA_HOME"); !xdg.empty() && xdg.front() == '/') return xdg;
    return home.empty() ? fs::path() : fs::path(home) / ".local" / "share";
#endif
}

int system_text_percent() { return 100; }
bool smart_app_control_on() { return false; }
#if defined(__APPLE__)
bool system_high_contrast() { return false; }
#endif  // (Linux's is below: a program has to be asked)

fs::path system_fonts_folder() { return {}; }

fs::path own_path() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
    buffer.resize(std::strlen(buffer.c_str()));
    std::error_code ec;
    const fs::path real = fs::canonical(buffer, ec);
    return ec ? fs::path(buffer) : real;
#else
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path() : p;
#endif
}

std::expected<void, std::string> rename_over(const fs::path& from, const fs::path& to) {
    if (std::rename(from.c_str(), to.c_str()) == 0) return {};
    return std::unexpected(std::string(std::strerror(errno)));
}

std::expected<void, std::string> rename_over_running(const fs::path& from, const fs::path& to) { return rename_over(from, to); }

std::expected<bool, std::string> publish_new_file(const fs::path& from, const fs::path& to) {
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned rename_noreplace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), rename_noreplace) == 0) return true;
    if (errno == EEXIST) return false;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return std::unexpected(system_message(errno));
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return true;
    if (errno == EEXIST) return false;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) return std::unexpected(system_message(errno));
#endif
    if (link(from.c_str(), to.c_str()) == 0) return true;  // caller removes the private staging directory
    if (errno == EEXIST) return false;
    return std::unexpected(system_message(errno));
}

std::expected<void, std::string> swap_in(const fs::path& target, const fs::path& staged, const fs::path& previous) {
    std::error_code ec;
    const bool had = fs::exists(target, ec);
    if (ec) return std::unexpected(ec.message());
    if (had) {
        // Keep the installed executable in place until the new one can replace
        // it in a single rename. SD cards may not support hard links.
        fs::path backup = previous;
        backup += ".tmp." + std::to_string(getpid());
        // (One left by an earlier run whose pid this one has again: it failed every swap after.)
        fs::remove(backup, ec);
        fs::create_hard_link(target, backup, ec);
        if (ec) {
            if (ec == std::errc::file_exists) return std::unexpected(ec.message());
            fs::copy_file(target, backup, ec);
            if (ec) {
                const auto why = ec.message();
                if (ec != std::errc::file_exists) fs::remove(backup, ec);
                return std::unexpected(why);
            }
        }
        if (auto kept = rename_over(backup, previous); !kept) {
            fs::remove(backup, ec);
            return kept;
        }
        // POSIX rename can succeed without removing the source when both names
        // already refer to the same inode, for example after an interrupted update.
        fs::remove(backup, ec);
    }
    return rename_over(staged, target);
}

std::string release_asset_suffix() {
#if defined(__APPLE__)
    return "macos.dmg";  // one for Apple silicon and Intel Macs
#elif defined(__aarch64__)
    return "linux-arm64.tar.gz";
#else
    return "linux-x86_64.tar.gz";
#endif
}

std::string_view executable_suffix() { return ""; }

std::string host_architecture() {
#if defined(__APPLE__)
    // The Mac's, not this process's (which may be Intel code under Rosetta).
    int arm64 = 0;
    size_t size = sizeof arm64;
    if (sysctlbyname("hw.optional.arm64", &arm64, &size, nullptr, 0) == 0 && arm64) return "arm64";
    return "x86_64";
#else
    struct utsname u{};
    const std::string machine = uname(&u) == 0 ? std::string(u.machine) : std::string();
    return machine == "aarch64" || machine == "arm64" ? "arm64" : machine;
#endif
}

bool claim_folder(const Kit& kit) {
    std::error_code ec;
    auto root = fs::canonical(kit.top, ec);
    if (ec) root = kit.top.lexically_normal();
    const std::string key = root.string();
    const std::string name = "launcher-" + sha256_hex(std::span(reinterpret_cast<const uint8_t*>(key.data()), key.size())).substr(0, 16) + ".lock";
    // Kept open (and locked) until the launcher ends.
    const std::string lock = (kit.user / name).string();
    int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) fd = open(lock.c_str(), O_RDONLY | O_CLOEXEC);  // (root's, from a start with sudo: read is enough for a lock)
    // Only a lock held means a launcher open: a data folder on a drive that knows no locks (some network
    // drives), or one with no room for the file, had every start end with "already open".
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) == 0) return true;
    const bool held = errno == EWOULDBLOCK;
    close(fd);
    return !held;
}

bool on_network(const fs::path& path) {
#if defined(__APPLE__)
    struct statfs s{};
    return ::statfs(path.c_str(), &s) == 0 && !(s.f_flags & MNT_LOCAL);
#else
    struct statfs s{};
    if (::statfs(path.c_str(), &s) != 0) return false;
    // NFS, SMB, CIFS, SMB2, Ceph, AFS and 9P. (Not FUSE: a USB stick's NTFS is one too.)
    switch (static_cast<unsigned long>(s.f_type) & 0xFFFFFFFFul) {
        case 0x6969ul: case 0x517Bul: case 0xFF534D42ul: case 0xFE534D42ul: case 0x00C36400ul: case 0x5346414Ful: case 0x01021997ul: return true;
        default: return false;
    }
#endif
}

std::string programs_off_note(const fs::path& folder) {
    std::error_code ec;
    fs::path at = fs::absolute(folder, ec);
    while (!fs::exists(at, ec) && at.has_relative_path()) at = at.parent_path();
#if defined(__APPLE__)
    struct statfs s{};
    const bool off = ::statfs(at.c_str(), &s) == 0 && (s.f_flags & MNT_NOEXEC);
#else
    struct statvfs s{};
    const bool off = ::statvfs(at.c_str(), &s) == 0 && (s.f_flag & ST_NOEXEC);
#endif
    if (!off) return {};
    return "No program can be started from the folder " + show(folder) +
           ": its drive is mounted with that turned off (noexec). Move it to another drive, your home folder for example, or mount the drive without noexec, then try again.";
}

std::string foreign_appimage_folder() {
#if defined(__linux__)
    std::string appdir = environment("APPDIR");
    if (appdir.empty()) appdir = appimage_mount_in(environment("LD_LIBRARY_PATH"));
    if (appdir.empty() || appdir.front() != '/') return {};
    // (This launcher in it, as if it were packed as one: its own folders are its own.)
    if (in_folder(own_path().string(), appdir)) return {};
    return appdir;
#else
    return {};
#endif
}

bool same_drive(const fs::path& a, const fs::path& b) {
    struct stat first{}, second{};
    return ::stat(a.c_str(), &first) == 0 && ::stat(b.c_str(), &second) == 0 && first.st_dev == second.st_dev;
}

std::int64_t awake_ms() {
#if defined(__APPLE__)
    return static_cast<std::int64_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1'000'000);  // (its steady clock counts the sleep)
#else
    // (Linux's steady clock stands still while the computer sleeps.)
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

#if defined(__APPLE__)
// caffeinate, macOS's own: it ends with this process (-w) if nothing ends it before.
StayAwake::StayAwake() {
    Command c;
    c.exe = "/usr/bin/caffeinate";
    c.args = {"-i", "-w", std::to_string(getpid())};
    c.build_tool = false;
    static_assert(sizeof(Process*) <= sizeof before_);
    if (auto started = Process::start(c)) before_ = reinterpret_cast<std::uintptr_t>(new Process(std::move(*started)));
}
StayAwake::~StayAwake() {
    if (!before_) return;
    Process* const process = reinterpret_cast<Process*>(static_cast<std::uintptr_t>(before_));
    process->terminate();
    process->wait();
    delete process;
}
#else
StayAwake::StayAwake() = default;
StayAwake::~StayAwake() = default;
#endif

bool bring_window_forward(const fs::path& exe) { return bring_forward(exe); }

std::optional<FileLock> FileLock::try_hold(const fs::path& path) {
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return std::nullopt;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return std::nullopt;
    }
    return FileLock(fd);
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
    if (this != &other) {
        if (handle_ >= 0) close(static_cast<int>(handle_));
        handle_ = std::exchange(other.handle_, -1);
    }
    return *this;
}

FileLock::~FileLock() {
    if (handle_ >= 0) close(static_cast<int>(handle_));  // (the lock goes with it)
}

std::string cpu_identity() {
    // The model and the instruction set extensions: -march=native follows them.
    struct utsname u{};
    std::string id = uname(&u) == 0 ? std::string(u.machine) : std::string("unknown");
#if defined(__APPLE__)
    char brand[256] = {};
    size_t size = sizeof brand - 1;
    if (sysctlbyname("machdep.cpu.brand_string", brand, &size, nullptr, 0) == 0) id += std::string(" ") + brand;
#else
    std::ifstream info("/proc/cpuinfo");
    std::string features;
    for (std::string line; std::getline(info, line);) {
        const auto value = [&] { return std::string(trim(std::string_view(line).substr(line.find(':') + 1))); };
        if (line.find(':') == std::string::npos) {
            if (!features.empty()) break;  // the first processor's block is enough
            continue;
        }
        if (line.starts_with("model name") || line.starts_with("CPU part") || line.starts_with("CPU implementer")) id += " " + value();
        if (line.starts_with("flags") || line.starts_with("Features")) features = value();
    }
    // (Only what a compiler writes instructions for: compiled_features says why.)
    features = compiled_features(features);
    if (!features.empty())
        id += " " + sha256_hex(std::span(reinterpret_cast<const uint8_t*>(features.data()), features.size())).substr(0, 16);
#endif
    return id;
}

// For a program of the system's own (curl, tar, xdg-open), started from Steam: Steam's older libraries,
// which its games get first, make some of them fail ("version `OPENSSL_3' not found"), and its overlay
// adds lines about itself to what they print. The libraries as they were before Steam, then.
Command for_system(Command c) {
#if defined(__linux__)
    if (steam_libraries(environment("LD_LIBRARY_PATH"))) c.environment.emplace_back("LD_LIBRARY_PATH", environment("SYSTEM_LD_LIBRARY_PATH"));
    if (environment("LD_PRELOAD").find("gameoverlayrenderer") != std::string::npos) c.environment.emplace_back("LD_PRELOAD", "");
#endif
    return c;
}

namespace {

// A program on PATH (or in the usual places), if any.
fs::path find_program(std::string_view name) {
    std::string path = environment("PATH");
    path += ":/usr/bin:/bin:/usr/local/bin";
    const std::string appimage = foreign_appimage_folder();
    for (std::string_view rest = path; !rest.empty();) {
        const size_t end = std::min(rest.find(':'), rest.size());
        const std::string_view dir = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        // Only absolute folders: an empty or relative entry ("." among them) means the current
        // folder, whatever it is, where a "curl" or "tar" isn't the system's. And only a file: a
        // folder named "tar" passes access(X_OK) too, and then can't be started.
        if (dir.empty() || dir.front() != '/') continue;
        // A snap's curl can't write into the shared temporary folder or a hidden one: it ends well, and the
        // download isn't there. Its wget and tar are shut in the same way.
        if (dir.starts_with("/snap/") || dir.starts_with("/var/lib/snapd/")) continue;
        // Nor one of a frontend's AppImage (Quiver's): its programs need the libraries in it.
        if (in_folder(dir, appimage)) continue;
        const fs::path p = fs::path(std::string(dir)) / std::string(name);
        struct stat st{};
        if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(p.c_str(), X_OK) == 0) return p;
    }
    return {};
}

// A folder of this process's own (mkdtemp: a new name, mode 0700), removed
// when the launcher ends. Files named after the process id in the shared
// temporary folder could be made first by another user of the computer, and
// curl writes into a file that is already there (the releases list, which
// names what to download, among them).
struct ScratchFolder {
    fs::path path;
    ScratchFolder() {
        std::error_code ec;
        std::string pattern = (fs::temp_directory_path(ec) / "qilin-launcher-XXXXXX").string();
        if (!ec && mkdtemp(pattern.data())) path = pattern;
    }
    ~ScratchFolder() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
};

// Empty when no private folder can be made: transfer() then refuses to run.
fs::path scratch_file(std::string_view what) {
    static ScratchFolder folder;
    static std::atomic<unsigned> n{0};
    if (folder.path.empty()) return {};
    return folder.path / (std::to_string(n++) + "-" + std::string(what));
}

// curl (or wget) fetching `url` to `to`; `received` follows the file's size.
// `resume`: go on from what `to` already holds. `lost`: set where the connection failed
// (another try may get further), not the server's or the drive's no. `waiting`: cleared once more has come.
std::expected<void, std::string> transfer(const std::string& url, const std::vector<std::string>& headers, const fs::path& to,
                                          std::atomic<std::uint64_t>* received, const std::atomic<bool>* cancel, bool resume = false,
                                          bool* lost = nullptr, std::atomic<bool>* waiting = nullptr) {
    if (cancel && cancel->load()) return std::unexpected("stopped");
    if (!url.starts_with("https://")) return std::unexpected("not an https address: " + url);
    const fs::path errors = scratch_file("errors.txt");
    if (errors.empty() || to.empty()) return std::unexpected(std::string("can't make a private temporary folder to download into"));
    bool by_wget = false;
    Command c;
    c.build_tool = false;
    c.out = errors;
    if (const fs::path curl = find_program("curl"); !curl.empty()) {
        c.exe = curl;
        c.args = {"--fail", "--silent", "--show-error", "--location", "--proto", "=https", "--proto-redir", "=https",
                  "--connect-timeout", "15",
                  // (A download's tries are download()'s: curl's own first cut off what this one has brought.)
                  "--retry", received ? "0" : "2",
                  // A connection that stalls (Wi-Fi gone, a half-open proxy) ends after a minute with no
                  // data, as wget's --timeout and WinHTTP's receive timeout do: curl itself waits forever.
                  "--speed-limit", "1", "--speed-time", "60", "--user-agent", "QilinRecomp-launcher", "--output", to.string()};
        for (const std::string& h : headers) c.args.insert(c.args.end(), {"--header", h});
        if (resume) c.args.insert(c.args.end(), {"--continue-at", "-"});
    } else if (const fs::path wget = find_program("wget"); !wget.empty()) {
        // wget's --https-only holds only for recursive downloads: it follows a redirect to
        // http. With --server-response it writes each answer's headers (two spaces in), and
        // a Location that isn't https refuses the result below, as curl's --proto-redir does.
        by_wget = true;
        c.exe = wget;
        c.args = {"--no-verbose", "--server-response", "--timeout=30", "--tries=3", "--user-agent=QilinRecomp-launcher",
                  "--output-document=" + to.string()};
        for (const std::string& h : headers) c.args.push_back("--header=" + h);
        if (resume) c.args.emplace_back("--continue");
    } else {
        return std::unexpected(std::string("this system has neither curl nor wget to download with (install curl)"));
    }
    c.args.push_back(url);
    std::error_code there;
    const auto before = resume ? fs::file_size(to, there) : 0;
    auto p = Process::start(for_system(c));
    if (!p) return std::unexpected(p.error());
    while (p->running()) {
        if (cancel && *cancel) {
            p->terminate();
            p->wait();
            std::error_code ec;
            fs::remove(errors, ec);
            return std::unexpected(std::string("stopped"));
        }
        if (received) {
            std::error_code ec;
            const auto size = fs::file_size(to, ec);
            if (!ec) *received = size;
            if (!ec && waiting && size > before) *waiting = false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const unsigned long code = p->wait();
    std::string said = std::string(trim(read_file(errors).value_or("")));
    std::error_code ec;
    fs::remove(errors, ec);
    if (by_wget) {
        // The headers out of what is said; any redirect that left https refuses the download.
        std::string kept;
        bool insecure = false;
        for (std::string_view rest = said; !rest.empty();) {
            const size_t end = std::min(rest.find('\n'), rest.size());
            const std::string_view line = rest.substr(0, end);
            rest.remove_prefix(std::min(end + 1, rest.size()));
            if (!line.starts_with("  ")) {
                kept += std::string(line) + "\n";
                continue;
            }
            const std::string_view header = trim(line);
            if (header.size() > 9 && std::equal(header.begin(), header.begin() + 9, "location:", [](char a, char b) {
                    return (a >= 'A' && a <= 'Z' ? char(a - 'A' + 'a') : a) == b;
                })) {
                const std::string_view where = trim(header.substr(9));
                // Insecure only for another scheme: a relative Location ("download/x", "../x")
                // stays on the https site it came from, and was refused.
                const size_t colon = where.find(':'), slash = where.find('/');
                const bool has_scheme = colon != std::string_view::npos && (slash == std::string_view::npos || colon < slash);
                if (has_scheme && !where.starts_with("https://")) insecure = true;
            }
        }
        said = std::string(trim(kept));
        if (insecure) {
            fs::remove(to, ec);
            return std::unexpected(std::string("the server sent the download to an address that isn't https: refused"));
        }
    }
    if (code == 0) {
        if (received) {
            const auto size = fs::file_size(to, ec);  // (uintmax_t)-1 on an error: never a count
            if (ec) return std::unexpected("the download can't be found after it finished (" + ec.message() + ")");
            *received = size;
        }
        return {};
    }
    // The HTTP status as curl (--fail: "returned error: 403") and wget ("ERROR 403: Forbidden")
    // say it: any other number in the text (a port, milliseconds, bytes left) said "too many
    // requests" for a dropped connection.
    const auto status = [&](std::string_view number) {
        return said.find("error: " + std::string(number)) != std::string::npos || said.find("ERROR " + std::string(number)) != std::string::npos;
    };
    if (lost) {
        const bool trouble = said.find("error: 5") != std::string::npos || said.find("ERROR 5") != std::string::npos;
        if (by_wget) *lost = code == 4 || (code == 8 && trouble);  // (4: a network failure; 8: the server's answer)
        // curl's numbers for no name, no connection, a part, a timeout, a failed handshake, nothing or a broken line; 22: the server's answer.
        else *lost = code == 22 ? trouble
                                : std::ranges::any_of(std::array<unsigned long, 11>{5, 6, 7, 16, 18, 28, 33, 35, 52, 55, 56},
                                                      [&](unsigned long one) { return one == code; });
        if (!by_wget && code == 33) fs::remove(to, ec);  // (a server that can't go on in the middle: from its start)
    }
    if (code == (by_wget ? 3ul : 23ul)) return std::unexpected(std::string("can't write the download (is the drive full?)"));
    // The number itself, for the answers Windows words too (no such file, a server failing).
    int answered = 0;
    for (const std::string_view lead : {std::string_view("error: "), std::string_view("ERROR ")}) {
        for (std::size_t at = said.find(lead); at != std::string::npos && !answered; at = said.find(lead, at + 1)) {
            const std::size_t digits = at + lead.size();
            if (digits + 3 > said.size() || (digits + 3 < said.size() && said[digits + 3] >= '0' && said[digits + 3] <= '9')) continue;
            int number = 0;
            for (std::size_t k = digits; k < digits + 3 && number >= 0; ++k)
                number = said[k] >= '0' && said[k] <= '9' ? number * 10 + (said[k] - '0') : -1;
            if (number >= 100) answered = number;
        }
    }
    if (status("403") || status("429")) {
        // GitHub's limit for addresses that ask too often; another server (Dolphin's) refusing is its own.
        const std::string_view host = std::string_view(url).substr(8, std::string_view(url).find_first_of("/:?#", 8) - 8);
        if (host == "github.com" || host.ends_with(".github.com") || host.ends_with(".githubusercontent.com"))
            return std::unexpected(std::string("GitHub is turning away too many requests just now: try again in an hour"));
        return std::unexpected(std::string("the server turned the request away (") + (status("403") ? "403" : "429") + "): try again later");
    }
    if (answered == 404) return std::unexpected(std::string("the server has no such page or file (404)"));
    if (answered >= 500 && answered < 600) return std::unexpected("the server is having trouble (" + std::to_string(answered) + "): try again later");
    std::string lower_said = said;
    for (char& ch : lower_said)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    // curl's "Could not resolve host", "Failed to connect", "Connection timed out"; wget's "unable to resolve",
    // "failed: Connection refused". Not every word "connect": curl's "SSL_connect" and "Connection reset by
    // peer" are a secure connection or a server failing, not this computer being offline.
    for (const char* offline : {"could not resolve", "couldn't resolve", "unable to resolve", "failed to connect", "connection timed out",
                                "connection refused", "network is unreachable", "temporary failure in name resolution"})
        if (lower_said.find(offline) != std::string::npos)
            return std::unexpected(std::string("can't reach the server (is this computer online?)"));
    // curl's 35 and 60, wget's 5: a handshake or a certificate refused.
    if (by_wget ? code == 5 : code == 35 || code == 60) return std::unexpected(std::string(kSecureFailure));
    return std::unexpected(said.empty() ? describe_exit(code) : said);
}

// Starts a program that hands something over and ends: waited for on a thread
// of its own, so it doesn't stay behind as a zombie until the launcher ends.
std::expected<void, std::string> start_and_leave(const Command& c) {
    auto started = Process::start(for_system(c));
    if (!started) return std::unexpected(started.error());
    std::thread([process = std::move(*started)]() mutable { (void)process.wait(); }).detach();
    return {};
}

}  // namespace

bool has_companion(const Kit&) { return false; }
std::expected<void, std::string> open_companion(const Kit&) { return std::unexpected(std::string("it is for Windows only")); }

std::expected<std::string, std::string> fetch_text(const std::string& url, const std::vector<std::string>& headers, const std::atomic<bool>* cancel) {
    const fs::path file = scratch_file("answer.txt");
    auto got = transfer(url, headers, file, nullptr, cancel);
    auto text = got ? read_file(file, kMaxFetchedTextBytes) : std::expected<std::string, std::string>(std::unexpected(got.error()));
    std::error_code ec;
    fs::remove(file, ec);
    return text;
}

std::expected<void, std::string> download(const std::string& url, const fs::path& to, std::atomic<std::uint64_t>& received,
                                          const std::atomic<bool>& cancel, std::atomic<bool>* waiting) {
    const auto size = [&]() -> std::uint64_t {
        std::error_code ec;
        const auto bytes = fs::file_size(to, ec);
        return ec ? 0 : bytes;
    };
    DownloadTries tries;
    for (bool resume = false;; resume = size() > 0) {
        bool lost = false;
        auto got = transfer(url, {}, to, &received, &cancel, resume, &lost, waiting);
        if (got || cancel || !lost) return got;
        // A connection broken on the way: the rest is asked for.
        const auto wait = tries.again(size(), awake_ms());
        if (!wait) return got;
        if (waiting) *waiting = true;
        for (std::int64_t passed = 0; passed < *wait && !cancel; passed += 100) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

std::expected<void, std::string> unpack(const fs::path& archive, const fs::path& into, const fs::path& log,
                                        const std::atomic<bool>* cancel) {
    if (cancel && cancel->load()) return std::unexpected("stopped");
    const std::string name = archive.filename().string();
    std::error_code ec;
    fs::create_directories(into, ec);
    // Said as it is: before, tar's -C then failed and the player read only "exited with 2".
    if (ec) return std::unexpected("can't make the folder " + show(into) + " to unpack into (" + ec.message() + ")");
    if (name.ends_with(".dmg")) {
#if defined(__APPLE__)
        // Mounted read-only and out of sight, its contents copied, unmounted. Its
        // mount point is made for it alone (mkdtemp), mounted-XXXXXX beside
        // `into`: never a folder already there, or a volume an earlier try left
        // mounted (update.cpp keeps a staging folder holding one).
        std::string pattern = (into.parent_path() / "mounted-XXXXXX").string();
        if (!mkdtemp(pattern.data())) return std::unexpected("can't make a mount point for the disk image (" + std::string(std::strerror(errno)) + ")");
        const fs::path mount = pattern;
        auto attached = run(tool("/usr/bin/hdiutil", {"attach", "-nobrowse", "-readonly", "-noautoopen", "-mountpoint", mount.string(), archive.string()},
                                 into, log));
        if (!attached || *attached != 0) {
            // A partially successful attach may still occupy the mount point.
            // Remove it only if it is an empty, unmounted directory.
            fs::remove(mount, ec);
            return std::unexpected("the disk image can't be opened (" + (attached ? describe_exit(*attached) : attached.error()) + ")");
        }
        std::expected<void, std::string> result;
        int apps = 0;
        for (fs::directory_iterator it(mount, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != ".app") continue;
            ++apps;
            Command copy = tool("/usr/bin/ditto", {it->path().string(), (into / it->path().filename()).string()}, into, log);
            copy.append = true;
            const auto copied = run(copy, cancel);
            if (!copied || *copied != 0) {
                result = std::unexpected(copied ? std::string("copying from the disk image failed") : copied.error());
                break;
            }
        }
        if (ec) result = std::unexpected("the disk image can't be read (" + ec.message() + ")");
        else if (result && apps == 0) result = std::unexpected(std::string("the disk image holds no app"));
        // Not a build tool: a Stop (stop_build_tools) must not cut the detach short.
        Command detach = tool("/usr/bin/hdiutil", {"detach", mount.string(), "-force"}, into, log);
        detach.append = true;
        detach.build_tool = false;
        const auto detached = run(detach);
        if (!detached || *detached != 0)
            return std::unexpected("the disk image can't be detached (" + (detached ? describe_exit(*detached) : detached.error()) + ")");
        fs::remove(mount, ec);
        if (ec) return std::unexpected("the disk image mount folder can't be removed (" + ec.message() + ")");
        if (cancel && cancel->load()) return std::unexpected("stopped");
        return result;
#else
        return std::unexpected(std::string("a .dmg is a macOS download"));
#endif
    }
    const fs::path tar = find_program("tar");
    if (tar.empty()) return std::unexpected(std::string("this system has no tar to unpack it"));
    std::vector<std::string> args{name.ends_with(".tar") ? "-xf" : "-xzf", archive.string(), "-C", into.string()};
    // Run as root (sudo, a container, a kiosk set-up), tar gives every file the owner and group
    // the archive records (the packaging machine's account, or the player's for a capture): an
    // account that isn't the one running the launcher. The unpacking account owns them, as for
    // everyone else (GNU tar and bsdtar both take this).
    if (::geteuid() == 0) args.insert(args.begin(), "--no-same-owner");
    const auto code = run(for_system(tool(tar, args, into, log)), cancel);
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

std::expected<void, std::string> pack_staged(const fs::path& archive, const fs::path& from) {
    const fs::path tar = find_program("tar");
    if (tar.empty()) return std::unexpected(std::string("This system has no tar."));
    // The account's name stays out of it: a crash report is sent to others.
    const auto code = run(for_system(tool(tar, {"--numeric-owner", archive.extension() == ".tar" ? "-cf" : "-czf",
                                                show(archive.lexically_relative(from)), "."}, from, {})));
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

#if defined(__linux__)
namespace {

// The first line of a cgroup file, trimmed ("" where there is none: no limit kept there).
std::string cgroup_value(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return std::string(trim(line));
}

// A number from a cgroup file's text; nothing for "max", "-1" or anything that isn't one.
std::optional<std::uint64_t> cgroup_number(std::string_view text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string_view::npos) return std::nullopt;
    errno = 0;
    const unsigned long long value = std::strtoull(std::string(text).c_str(), nullptr, 10);
    if (errno == ERANGE) return std::nullopt;
    return static_cast<std::uint64_t>(value);
}

// The value of `key` in a cgroup's memory.stat ("inactive_file 123").
std::uint64_t cgroup_stat(const fs::path& file, std::string_view key) {
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);)
        if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == ' ')
            return cgroup_number(trim(std::string_view(line).substr(key.size() + 1))).value_or(0);
    return 0;
}

// The folders of the cgroup this process is in and of every cgroup above it, its own first:
// each one's limit holds (a container's, a systemd slice's, a Flatpak's). cgroup v1's for
// `controller` ("memory", "cpu") where that controller is mounted apart (a hybrid system
// keeps it there), else v2's unified one. `v2` says which.
std::vector<fs::path> cgroup_folders(std::string_view controller, bool& v2) {
    std::ifstream in("/proc/self/cgroup");
    std::string unified, own;
    for (std::string line; std::getline(in, line);) {
        const std::size_t first = line.find(':');
        const std::size_t second = first == std::string::npos ? std::string::npos : line.find(':', first + 1);
        if (second == std::string::npos) continue;
        const std::string_view controllers = std::string_view(line).substr(first + 1, second - first - 1);
        if (line.compare(0, first, "0") == 0 && controllers.empty()) {
            unified = line.substr(second + 1);
            continue;
        }
        for (std::string_view rest = controllers; !rest.empty();) {
            const std::size_t comma = std::min(rest.find(','), rest.size());
            if (rest.substr(0, comma) == controller) own = line.substr(second + 1);
            rest.remove_prefix(std::min(comma + 1, rest.size()));
        }
    }
    v2 = own.empty();
    const std::string& relative = v2 ? unified : own;
    if (relative.empty() || relative.front() != '/') return {};
    const fs::path root = v2 ? fs::path("/sys/fs/cgroup") : fs::path("/sys/fs/cgroup") / std::string(controller);
    std::vector<fs::path> out;
    const fs::path below = fs::path(relative).relative_path();
    for (fs::path at = below.empty() ? root : (root / below).lexically_normal();; at = at.parent_path()) {
        if (at.native().size() < root.native().size()) break;
        out.push_back(at);
        if (at == root || !at.has_relative_path()) break;
    }
    return out;
}

// What the cgroups' memory limits leave for new programs (UINT64_MAX: no limit). The page
// cache they count (inactive_file) is given back when a program needs it, so it isn't in use.
std::uint64_t cgroup_memory_room() {
    bool v2 = true;
    std::uint64_t room = UINT64_MAX;
    for (const fs::path& folder : cgroup_folders("memory", v2)) {
        const auto limit = cgroup_number(cgroup_value(folder / (v2 ? "memory.max" : "memory.limit_in_bytes")));
        const auto used = cgroup_number(cgroup_value(folder / (v2 ? "memory.current" : "memory.usage_in_bytes")));
        // (cgroup v1 writes "no limit" as a number near 2^63.)
        if (!limit || !used || *limit >= (std::uint64_t{1} << 62)) continue;
        const std::uint64_t cache = cgroup_stat(folder / "memory.stat", v2 ? "inactive_file" : "total_inactive_file");
        const std::uint64_t working = *used > cache ? *used - cache : 0;
        room = std::min(room, *limit > working ? *limit - working : 0);
    }
    return room;
}

// The processors the cgroups' CPU quota allows (0: no quota).
unsigned cgroup_processors() {
    bool v2 = true;
    unsigned most = 0;
    for (const fs::path& folder : cgroup_folders("cpu", v2)) {
        std::optional<std::uint64_t> quota, period;
        if (v2) {
            const std::string text = cgroup_value(folder / "cpu.max");  // "200000 100000", or "max 100000"
            const std::size_t space = text.find(' ');
            if (space == std::string::npos) continue;
            quota = cgroup_number(std::string_view(text).substr(0, space));
            period = cgroup_number(trim(std::string_view(text).substr(space + 1)));
        } else {
            quota = cgroup_number(cgroup_value(folder / "cpu.cfs_quota_us"));  // -1: none
            period = cgroup_number(cgroup_value(folder / "cpu.cfs_period_us"));
        }
        if (!quota || !period || *quota == 0 || *period == 0) continue;
        const std::uint64_t count = std::max<std::uint64_t>(1, (*quota + *period - 1) / *period);
        const unsigned here = static_cast<unsigned>(std::min<std::uint64_t>(count, UINT_MAX));
        most = most == 0 ? here : std::min(most, here);
    }
    return most;
}

}  // namespace
#endif

std::uint64_t available_memory() {
#if defined(__APPLE__)
    // macOS keeps free memory low on purpose (its cache gives it back): half
    // of what the Mac has is what a build can count on.
    uint64_t total = 0;
    size_t size = sizeof total;
    return sysctlbyname("hw.memsize", &total, &size, nullptr, 0) == 0 ? total / 2 : 0;
#else
    std::uint64_t available = 0;
    std::ifstream info("/proc/meminfo");
    for (std::string line; std::getline(info, line);)
        if (line.starts_with("MemAvailable:")) {
            available = std::strtoull(line.c_str() + 13, nullptr, 10) * 1024;  // kB
            break;
        }
    // In a container or a systemd slice the computer's free memory isn't what this process may
    // use: past its cgroup's limit the kernel ends a compiler, and the build fails as a crash.
    const std::uint64_t room = cgroup_memory_room();
    if (room == UINT64_MAX) return available;
    if (available == 0) return std::max<std::uint64_t>(room, 1);
    return std::max<std::uint64_t>(std::min(available, room), 1);
#endif
}

unsigned usable_processors() {
    unsigned count = std::max(1u, std::thread::hardware_concurrency());
#if defined(__linux__)
    // The CPUs this process may run on (taskset, a container's cpuset) and its cgroup's quota
    // (docker --cpus): past them, more compilers at once only take turns, each holding its memory.
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof allowed, &allowed) == 0)
        if (const int n = CPU_COUNT(&allowed); n > 0) count = std::min(count, static_cast<unsigned>(n));
    if (const unsigned quota = cgroup_processors(); quota > 0) count = std::min(count, quota);
#endif
    return std::max(1u, count);
}

std::string system_description() {
    struct utsname u{};
    const bool named = uname(&u) == 0;
#if defined(__APPLE__)
    char version[64] = {};
    size_t size = sizeof version - 1;
    std::string out = "macOS";
    if (sysctlbyname("kern.osproductversion", version, &size, nullptr, 0) == 0 && version[0]) out += std::string(" ") + version;
    else if (named) out += std::string(" (Darwin ") + u.release + ")";
    return out + " " + host_architecture();
#else
    std::string out = named ? std::string(u.sysname) + " " + u.release + " " + u.machine : std::string("Linux");
    // The distribution, as it names itself (in a Flatpak or Steam's container both: the computer's, and the container's).
    const auto text_of = [](const char* file) {
        std::ifstream release(file);
        return std::string(std::istreambuf_iterator<char>(release), {});
    };
    if (const std::string name = distribution_name(text_of("/etc/os-release"), text_of("/run/host/os-release")); !name.empty()) out += " (" + name + ")";
    return out;
#endif
}

std::expected<void, std::string> open_with_system(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return std::unexpected("there is no " + show(path) + " yet");
    Command c;
    c.build_tool = false;
#if defined(__APPLE__)
    c.exe = "/usr/bin/open";
#else
    c.exe = find_program("xdg-open");
    if (c.exe.empty()) return std::unexpected("this desktop has no xdg-open to open " + show(path) + " with (it is in " + show(path.parent_path()) + ")");
#endif
    c.args = {path.string()};
    return start_and_leave(c);
}

#if defined(__linux__)
bool system_high_contrast() {
    // GNOME's setting and that of the desktops made from it. Asked once: it is a program to run.
    static const bool on = [] {
        const std::string desktop = environment("XDG_CURRENT_DESKTOP");
        if (std::ranges::none_of(std::array<std::string_view, 4>{"GNOME", "Unity", "Cinnamon", "Budgie"},
                                 [&](std::string_view name) { return desktop.find(name) != std::string::npos; }))
            return false;
        const fs::path gsettings = find_program("gsettings"), said = scratch_file("contrast.txt");
        if (gsettings.empty() || said.empty()) return false;
        Command c = tool(gsettings, {"get", "org.gnome.desktop.a11y.interface", "high-contrast"}, {}, said);
        c.build_tool = false;
        const auto code = run(for_system(c));
        return code && *code == 0 && trim(read_file(said).value_or("")) == "true";
    }();
    return on;
}

fs::path system_interface_font() {
    const fs::path match = find_program("fc-match"), said = scratch_file("font.txt");
    if (match.empty() || said.empty()) return {};
    Command c = tool(match, {"--format=%{file}", "sans-serif:lang=en"}, {}, said);
    c.build_tool = false;
    if (const auto code = run(for_system(c)); !code || *code != 0) return {};
    const fs::path font{std::string(trim(read_file(said).value_or("")))};
    std::error_code ec;
    // (What Dear ImGui's reader takes; a Type 1 or bitmap font isn't.)
    const std::string kind = font.extension().string();
    return (kind == ".ttf" || kind == ".ttc") && fs::is_regular_file(font, ec) ? font : fs::path();
}

bool steam_adds_games() { return !find_program("steamos-add-to-steam").empty(); }

std::expected<void, std::string> add_to_steam(const fs::path& entry) {
    Command c;
    c.build_tool = false;
    c.exe = find_program("steamos-add-to-steam");
    if (c.exe.empty()) return std::unexpected(std::string("this system has no steamos-add-to-steam"));
    c.args = {entry.string()};
    return start_and_leave(c);
}
#endif

}  // namespace qilin::launcher
