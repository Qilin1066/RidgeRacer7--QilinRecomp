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
#include <sys/syscall.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <span>
#include <thread>

#include "kit.hpp"
#include "kit_text.hpp"
#include "process.hpp"
#include "hash.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

fs::path from_utf8(std::string_view utf8) { return fs::path(std::string(utf8)); }

std::string show(const fs::path& path) { return path.string(); }

fs::path long_path(const fs::path& path) { return path; }  // no such limit here
fs::path plain_path(const fs::path& path) { return path; }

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
    out.key = std::to_string(static_cast<unsigned long long>(st.st_dev)) + ":" + std::to_string(static_cast<unsigned long long>(st.st_ino)) +
              ":" + std::to_string(static_cast<long long>(st.st_size)) + ":" + std::to_string(static_cast<long long>(written.tv_sec)) + "." +
              std::to_string(static_cast<long>(written.tv_nsec)) + ":" + std::to_string(static_cast<long long>(changed.tv_sec)) + "." +
              std::to_string(static_cast<long>(changed.tv_nsec));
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
    const auto root = fs::canonical(kit.top, ec);
    if (ec) return false;
    const std::string key = root.string();
    const std::string name = "launcher-" + sha256_hex(std::span(reinterpret_cast<const uint8_t*>(key.data()), key.size())).substr(0, 16) + ".lock";
    // Kept open (and locked) until the launcher ends.
    const int fd = open((kit.user / name).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true;
    close(fd);
    return false;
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
    if (!features.empty())
        id += " " + sha256_hex(std::span(reinterpret_cast<const uint8_t*>(features.data()), features.size())).substr(0, 16);
#endif
    return id;
}

namespace {

// A program on PATH (or in the usual places), if any.
fs::path find_program(std::string_view name) {
    std::string path = environment("PATH");
    path += ":/usr/bin:/bin:/usr/local/bin";
    for (std::string_view rest = path; !rest.empty();) {
        const size_t end = std::min(rest.find(':'), rest.size());
        const std::string_view dir = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (dir.empty()) continue;
        const fs::path p = fs::path(std::string(dir)) / std::string(name);
        if (access(p.c_str(), X_OK) == 0) return p;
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
std::expected<void, std::string> transfer(const std::string& url, const std::vector<std::string>& headers, const fs::path& to,
                                          std::atomic<std::uint64_t>* received, const std::atomic<bool>* cancel) {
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
                  "--connect-timeout", "15", "--retry", "2",
                  // A connection that stalls (Wi-Fi gone, a half-open proxy) ends after a minute with no
                  // data, as wget's --timeout and WinHTTP's receive timeout do: curl itself waits forever.
                  "--speed-limit", "1", "--speed-time", "60", "--user-agent", "QilinRecomp-launcher", "--output", to.string()};
        for (const std::string& h : headers) c.args.insert(c.args.end(), {"--header", h});
    } else if (const fs::path wget = find_program("wget"); !wget.empty()) {
        // wget's --https-only holds only for recursive downloads: it follows a redirect to
        // http. With --server-response it writes each answer's headers (two spaces in), and
        // a Location that isn't https refuses the result below, as curl's --proto-redir does.
        by_wget = true;
        c.exe = wget;
        c.args = {"--no-verbose", "--server-response", "--timeout=30", "--tries=3", "--user-agent=QilinRecomp-launcher",
                  "--output-document=" + to.string()};
        for (const std::string& h : headers) c.args.push_back("--header=" + h);
    } else {
        return std::unexpected(std::string("this system has neither curl nor wget to download with (install curl)"));
    }
    c.args.push_back(url);
    auto p = Process::start(c);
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
                if (!where.starts_with("https://") && !where.starts_with("/")) insecure = true;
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
    if (status("403") || status("429")) {
        // GitHub's limit for addresses that ask too often; another server (Dolphin's) refusing is its own.
        const std::string_view host = std::string_view(url).substr(8, std::string_view(url).find_first_of("/:?#", 8) - 8);
        if (host == "github.com" || host.ends_with(".github.com") || host.ends_with(".githubusercontent.com"))
            return std::unexpected(std::string("GitHub is turning away too many requests just now: try again in an hour"));
        return std::unexpected(std::string("the server turned the request away (") + (status("403") ? "403" : "429") + "): try again later");
    }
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
    return std::unexpected(said.empty() ? describe_exit(code) : said);
}

}  // namespace

std::expected<std::string, std::string> fetch_text(const std::string& url, const std::vector<std::string>& headers) {
    const fs::path file = scratch_file("answer.txt");
    auto got = transfer(url, headers, file, nullptr, nullptr);
    auto text = got ? read_file(file, kMaxFetchedTextBytes) : std::expected<std::string, std::string>(std::unexpected(got.error()));
    std::error_code ec;
    fs::remove(file, ec);
    return text;
}

std::expected<void, std::string> download(const std::string& url, const fs::path& to, std::atomic<std::uint64_t>& received,
                                          const std::atomic<bool>& cancel) {
    return transfer(url, {}, to, &received, &cancel);
}

std::expected<void, std::string> unpack(const fs::path& archive, const fs::path& into, const fs::path& log,
                                        const std::atomic<bool>* cancel) {
    if (cancel && cancel->load()) return std::unexpected("stopped");
    const std::string name = archive.filename().string();
    std::error_code ec;
    fs::create_directories(into, ec);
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
    const auto code = run(tool(tar, {name.ends_with(".tar") ? "-xf" : "-xzf", archive.string(), "-C", into.string()}, into, log), cancel);
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

std::expected<void, std::string> pack_staged(const fs::path& archive, const fs::path& from) {
    const fs::path tar = find_program("tar");
    if (tar.empty()) return std::unexpected(std::string("This system has no tar."));
    const auto code = run(tool(tar, {archive.extension() == ".tar" ? "-cf" : "-czf",
                                     show(archive.lexically_relative(from)), "."}, from, {}));
    if (!code) return std::unexpected(code.error());
    if (*code != 0) return std::unexpected(describe_exit(*code));
    return {};
}

std::uint64_t available_memory() {
#if defined(__APPLE__)
    // macOS keeps free memory low on purpose (its cache gives it back): half
    // of what the Mac has is what a build can count on.
    uint64_t total = 0;
    size_t size = sizeof total;
    return sysctlbyname("hw.memsize", &total, &size, nullptr, 0) == 0 ? total / 2 : 0;
#else
    std::ifstream info("/proc/meminfo");
    for (std::string line; std::getline(info, line);)
        if (line.starts_with("MemAvailable:")) return std::strtoull(line.c_str() + 13, nullptr, 10) * 1024;  // kB
    return 0;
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
    auto started = Process::start(c);
    if (!started) return std::unexpected(started.error());
    // It hands the file over and ends: waited for on a thread of its own, so it
    // doesn't stay behind as a zombie until the launcher ends.
    std::thread([process = std::move(*started)]() mutable { (void)process.wait(); }).detach();
    return {};
}

}  // namespace qilin::launcher
