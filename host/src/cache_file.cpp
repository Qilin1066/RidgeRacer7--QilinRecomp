#include "qilin/host/cache_file.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace qilin::host::cache_file {

bool has_no_sync(int error) { return error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP; }

namespace {
std::atomic<int (*)(std::FILE*)> g_sync{nullptr};
#if !defined(_WIN32)
bool sync_descriptor(int fd) {
    // macOS and iOS: their fsync only hands the data to the drive, whose own cache a power cut still empties; F_FULLFSYNC has
    // the drive write it out. A file system that doesn't take it (some network and FAT ones) gets the fsync.
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    int full;
    do {
        full = fcntl(fd, F_FULLFSYNC);
    } while (full == -1 && errno == EINTR);
    if (full == 0) return true;
#endif
    int result;
    do {
        result = fsync(fd);
    } while (result == -1 && errno == EINTR);
    return result == 0;
}
#endif

bool valid_path(const std::filesystem::path& path) {
    return !path.empty() && path.native().find(std::filesystem::path::value_type{}) == std::filesystem::path::string_type::npos;
}

}  // namespace

int sync_file(std::FILE* file) {
    if (const auto other = g_sync.load()) return other(file);
#ifdef _WIN32
    if (_commit(_fileno(file)) == 0) return 0;
    // ERROR_INVALID_FUNCTION, ERROR_NOT_SUPPORTED, ERROR_CALL_NOT_IMPLEMENTED: errno has the same number for these as for others.
    const unsigned long why = _doserrno;
    return why == 1 || why == 50 || why == 120 ? ENOTSUP : why == ERROR_DISK_FULL ? ENOSPC : EIO;  // (errno says EBADF for any)
#else
    return sync_descriptor(fileno(file)) ? 0 : errno ? errno : EIO;
#endif
}

namespace {

constexpr std::string_view kTemporary = ".qilin.tmp.cache.";

// "<kTemporary><digits>.<digits>", as replace() names them.
bool is_temporary(const std::filesystem::path& path) {
    const std::filesystem::path::string_type name = path.filename().native();
    size_t at = 0;
    for (const char c : kTemporary)
        if (at >= name.size() || name[at++] != static_cast<std::filesystem::path::value_type>(c)) return false;
    const auto digits = [&] {
        const size_t from = at;
        while (at < name.size() && name[at] >= '0' && name[at] <= '9') ++at;
        return at > from;
    };
    return digits() && at < name.size() && name[at++] == '.' && digits() && at == name.size();
}

// Whether the process of that number runs still (or another has its number now).
bool process_running(unsigned long id) {
#ifdef _WIN32
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool runs = !GetExitCodeProcess(process, &code) || code == STILL_ACTIVE;
    CloseHandle(process);
    return runs;
#else
    return kill(static_cast<pid_t>(id), 0) == 0 || errno == EPERM;
#endif
}

// The process that wrote a cache's temporary as the versions before 14 December 2026 named it,
// "pipelines<...>.tmp.<process>.<number>", or 0: another file. (Compared as the system has the name:
// u8string() throws at half a UTF-16 pair, which Windows allows in one.)
unsigned long old_temporary(const std::filesystem::path& path) {
    const std::filesystem::path file = path.filename(), begins("pipelines"), mark(".tmp.");
    const auto& name = file.native();
    const size_t at = name.find(mark.native());
    if (!name.starts_with(begins.native()) || at == name.npos) return 0;
    size_t k = at + mark.native().size();
    unsigned long process = 0;
    const size_t first = k;
    for (; k < name.size() && name[k] >= '0' && name[k] <= '9'; ++k) {
        if (k - first == 9) return 0;  // (no process's number)
        process = process * 10 + static_cast<unsigned long>(name[k] - '0');
    }
    if (k == name.size() || name[k] != '.' || ++k == name.size()) return 0;
    for (; k < name.size(); ++k)
        if (name[k] < '0' || name[k] > '9') return 0;
    return process;
}

// Those of programs that ended while they wrote one: nothing has taken them away since the name changed
// (249 MB of them were found in one data folder). Once a day old, and that program not running.
void remove_old_temporaries(const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(folder.empty() ? fs::path(".") : folder, ec), end; !ec && it != end; it.increment(ec)) {
        const unsigned long process = old_temporary(it->path());
        std::error_code each;
        if (!process || !fs::is_regular_file(it->symlink_status(each)) || each) continue;
        const auto written = fs::last_write_time(it->path(), each);
        if (!each && now - written > std::chrono::hours(24) && !process_running(process)) fs::remove(it->path(), each);
    }
}

// The temporaries of programs that ended while writing (a crash, a closed console): nothing else
// would ever remove them, and a cache's is some 80 MB. Only those older than an hour: a younger
// one may be another running game's.
// Looked for once an hour in a folder, not before every write: a save writes its files one after another, and each
// listed its folder whole.
bool look_again(const std::filesystem::path& folder) {
    // (Neither is ever destroyed: the file worker, which never is, can be writing as the program's statics are let go of.)
    static std::mutex& mutex = *new std::mutex;
    static auto& looked = *new std::map<std::filesystem::path, std::chrono::steady_clock::time_point>;
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(mutex);
    if (const auto it = looked.find(folder); it != looked.end() && now - it->second < std::chrono::hours(1)) return false;
    if (looked.size() >= 64) looked.clear();  // (folders made for one save each)
    looked[folder] = now;
    return true;
}
void remove_abandoned(const std::filesystem::path& folder) {
    if (!look_again(folder)) return;
    remove_old_temporaries(folder);
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (std::filesystem::directory_iterator it(folder.empty() ? std::filesystem::path(".") : folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code each;
        if (!is_temporary(it->path()) || !std::filesystem::is_regular_file(it->symlink_status(each)) || each) continue;
        const auto written = std::filesystem::last_write_time(it->path(), each);
        if (!each && now - written > std::chrono::hours(1)) std::filesystem::remove(it->path(), each);
    }
}

// Road Rage's checked replacement: a unique sibling temporary, synced and
// closed before replacing the last complete cache. No game data belongs here.
template <typename Write>
bool replace(const std::filesystem::path& path, Write write_contents) {
    if (!valid_path(path)) return false;
    std::error_code ec;
    auto destination = std::filesystem::absolute(path, ec);
    if (ec) return false;
    // A symbolic link (a settings file kept in a synced folder through one): its target is replaced, the temporary
    // beside it, where renaming over the link replaced the link itself with a plain file.
    for (int hops = 0; hops < 16; ++hops) {
        std::error_code link_ec;
        if (!std::filesystem::is_symlink(std::filesystem::symlink_status(destination, link_ec)) || link_ec) break;
        const std::filesystem::path target = std::filesystem::read_symlink(destination, link_ec);
        if (link_ec) break;
        destination = target.is_absolute() ? target : destination.parent_path() / target;
    }
    remove_abandoned(destination.parent_path());
    static std::atomic<unsigned> serial{0};
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    std::filesystem::path temporary;
    std::FILE* file = nullptr;
    for (unsigned attempt = 0; attempt < 32 && !file; ++attempt) {
        temporary = destination.parent_path() / (std::string(kTemporary) + std::to_string(pid) + "." + std::to_string(serial.fetch_add(1)));
#ifdef _WIN32
        file = _wfopen(temporary.c_str(), L"wbx");
#else
        file = std::fopen(temporary.c_str(), "wbx");
#endif
        if (!file && errno != EEXIST) break;
    }
    if (!file) return false;
#if !defined(_WIN32)
    // The file's own permissions kept (a private 0600 file stayed private), not the umask's for a new one.
    if (struct stat old{}; stat(destination.c_str(), &old) == 0 && S_ISREG(old.st_mode)) (void)fchmod(fileno(file), old.st_mode & 07777);
#endif
    bool ok;
    try {
        ok = write_contents(file) && std::fflush(file) == 0;
    } catch (...) {
        std::fclose(file);
        std::filesystem::remove(temporary, ec);
        throw;
    }
    if (ok) {
        const int error = sync_file(file);
        ok = error == 0 || has_no_sync(error);
    }
    if (std::fclose(file) != 0) ok = false;
    if (ok) {
#ifdef _WIN32
        // A replacement fails for a moment with ACCESS_DENIED or SHARING_VIOLATION while the file it
        // replaces is held: by another writer's rename to the same name (two at once fail this way on
        // some volumes every time), a virus scanner or the search indexer reading the new file. Tried
        // again for up to a second, not for a folder in its place. (One such moment failed the write.)
        DWORD cleared = 0;  // the attributes of a read-only file made writable: put back if it can't be replaced after all
        for (int tries = 0;; ++tries) {
            ok = MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
            if (ok || tries == 100) break;
            const DWORD error = GetLastError();
            const DWORD attributes = GetFileAttributesW(destination.c_str());
            // A read-only file (copied from a disc or a read-only share) is never replaced however long it is
            // waited for: made writable and tried again at once, where each save stalled a second and failed.
            if (error == ERROR_ACCESS_DENIED && !cleared && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) &&
                !(attributes & FILE_ATTRIBUTE_DIRECTORY) && SetFileAttributesW(destination.c_str(), attributes & ~DWORD{FILE_ATTRIBUTE_READONLY})) {
                cleared = attributes;
                continue;
            }
            if ((error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
                (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)))
                break;
            Sleep(10);
        }
        if (!ok && cleared) (void)SetFileAttributesW(destination.c_str(), cleared);
#else
        std::filesystem::rename(temporary, destination, ec);
        ok = !ec;
        if (ok) {
            const int directory = open(destination.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);  // (not inherited by a program started meanwhile)
            if (directory >= 0) { (void)sync_descriptor(directory); close(directory); }
        }
#endif
    }
    if (!ok) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    }
    return ok;
}

bool put(std::FILE* file, std::string_view bytes) {
    return bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
}
}  // namespace

void set_sync(int (*sync)(std::FILE*)) { g_sync = sync; }

bool write(const std::filesystem::path& path, std::string_view bytes) {
    return replace(path, [&](std::FILE* file) { return put(file, bytes); });
}

bool write_stream(const std::filesystem::path& path, const std::function<bool(std::FILE*)>& emit) {
    return emit && replace(path, emit);
}

// Keep a key journal whole on failure, so the producer can retry every byte
// without appending a duplicate prefix or a second header after a short write.
// The renderer's saver serializes journal updates.
bool append(const std::filesystem::path& path, std::string_view bytes) {
    if (!valid_path(path)) return false;
    if (bytes.empty()) return true;
    std::error_code ec;
    const auto destination = std::filesystem::absolute(path, ec);
    if (ec) return false;
    const bool exists = std::filesystem::exists(destination, ec);
    if (ec) return false;
    if (!exists) return write(destination, bytes);
    if (!std::filesystem::is_regular_file(destination, ec) || ec) return false;
    return replace(destination, [&](std::FILE* file) {
        std::ifstream input(destination, std::ios::binary);
        if (!input) return false;
        std::array<char, 65536> block;
        for (;;) {
            input.read(block.data(), static_cast<std::streamsize>(block.size()));
            if (input.bad() || (input.fail() && !input.eof()) ||
                !put(file, {block.data(), static_cast<size_t>(input.gcount())})) return false;
            if (input.eof()) break;
        }
        // Close the original before replacing it on Windows.
        input.clear();
        input.close();
        return !input.fail() && put(file, bytes);
    });
}

}  // namespace qilin::host::cache_file
