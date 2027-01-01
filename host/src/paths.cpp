// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <system_error>
#include <algorithm>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"

namespace qilin::host {

namespace {
#if defined(_WIN32)
std::filesystem::path extended_path(const std::filesystem::path& path) {
    if (path.native().starts_with(L"\\\\?\\")) return path;
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(path, ec);
    if (ec) return path;
    const auto name = normal_path(absolute).make_preferred().wstring();
    if (name.starts_with(L"\\\\?\\")) return name;
    if (name.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + name.substr(2);
    return L"\\\\?\\" + name;
}
#endif

// (The environment read as UTF-16 on Windows, qilin::env_path: a user name in any letters.)
std::filesystem::path user_data_base() {
#if defined(_WIN32)
    // (A launcher that starts the game with an environment of its own may leave LOCALAPPDATA out: the profile's own
    // AppData\Local is the same folder.)
    if (auto local = env_path("LOCALAPPDATA"); !local.empty()) return local;
    if (const auto profile = env_path("USERPROFILE"); !profile.empty()) return profile / "AppData" / "Local";
    return {};
#elif defined(QILIN_IOS)
    // The app's Documents, which the Files app shows (UIFileSharingEnabled): the player can copy saves in and out.
    if (const auto home = env_path("HOME"); !home.empty()) return home / "Documents";
#elif defined(__APPLE__)
    if (const auto home = env_path("HOME"); !home.empty()) return home / "Library" / "Application Support";
#else
    if (auto data = env_path("XDG_DATA_HOME"); data.is_absolute()) return data;
    if (const auto home = env_path("HOME"); !home.empty()) return home / ".local" / "share";
#endif
#if !defined(_WIN32)
    return {};
#endif
}

#if defined(_WIN32)
constexpr const char* kNoBase = "can't find a folder for saves: no LOCALAPPDATA or USERPROFILE in the environment (or set RIDGERACER7_SAVE_DIR)";
#elif defined(__APPLE__)
constexpr const char* kNoBase = "can't find a folder for saves: no HOME in the environment (or set RIDGERACER7_SAVE_DIR)";
#else
constexpr const char* kNoBase = "can't find a folder for saves: no XDG_DATA_HOME or HOME in the environment (or set RIDGERACER7_SAVE_DIR)";
#endif

}  // namespace

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::filesystem::path p;
        std::error_code ec;
        // RIDGERACER7_SAVE_DIR, or QILIN_SAVE_DIR, which the player kit's launcher takes for the same folder
        // (tools/player-kit/launcher/kit.hpp: its own state and build cache beside the saves) and passes to the
        // game. (As Punch-Out!!, Mario Kart: Double Dash!! and Billy Hatcher QilinRecomp's.)
        auto env = env_path("RIDGERACER7_SAVE_DIR");
        if (env.empty()) env = env_path("QILIN_SAVE_DIR");
        if (!env.empty()) {
            p = env;
        } else {
            const std::filesystem::path base = user_data_base();
            if (base.empty()) die("%s", kNoBase);
            p = base / "qilin" / "ridgeracer7";
        }
#if defined(_WIN32)
        std::filesystem::create_directories(extended_path(p), ec);
#else
        std::filesystem::create_directories(p, ec);
#endif
        if (ec) die("can't create %s: %s", utf8_path(p).c_str(), ec.message().c_str());
        // (Deep in other folders, the start's check could write here and no save could: its temporaries' names are longer.)
        return deep_folder(p);
    }();
    return folder;
}

namespace {
#if defined(_WIN32)
HANDLE g_lock = INVALID_HANDLE_VALUE;  // ridgeracer7.lock, opened unshared
#else
int g_lock = -1;  // ridgeracer7.lock, under flock
#endif
std::mutex g_lock_mutex;
}  // namespace

bool lock_user_folder(unsigned wait_ms) {
    const std::filesystem::path path = user_folder() / "ridgeracer7.lock";
#if defined(_WIN32)
    const auto opened_path = extended_path(path);
#endif
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        std::unique_lock lock(g_lock_mutex);
#if defined(_WIN32)
        // No sharing: a second open fails with a sharing violation while this handle lives.
        // Deleted when the handle closes (on unlock, or by Windows when the process ends, however it ends), so
        // no .lock is left in the folder after the game for a player to take as a sign it didn't close properly.
        const HANDLE h = CreateFileW(opened_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            g_lock = h;
            return true;
        }
        const DWORD error = GetLastError();
        // (Access denied is also the last copy's lock still being deleted, held a moment by a virus scanner or the indexer
        // as the game closed: tried again in the wait, not taken at once for a folder that can't be locked.)
        const bool retry = error == ERROR_ACCESS_DENIED && std::chrono::steady_clock::now() < until;
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && !retry) {
            std::fprintf(stderr, "ridgeracer7: %s can't be opened (error %lu): another copy of the game on this folder won't be noticed\n",
                         utf8_path(path).c_str(), static_cast<unsigned long>(error));
            return true;
        }
#else
        int fd;
        do { fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644); } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            std::fprintf(stderr, "ridgeracer7: %s can't be opened (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(errno));
            return true;
        }
        int result;
        do { result = flock(fd, LOCK_EX | LOCK_NB); } while (result != 0 && errno == EINTR);
        if (result == 0) {
            g_lock = fd;
            return true;
        }
        const int error = errno;
        close(fd);
        if (error != EWOULDBLOCK && error != EAGAIN) {
            std::fprintf(stderr, "ridgeracer7: %s can't be locked (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(error));
            return true;
        }
#endif
        lock.unlock();
        const auto now = std::chrono::steady_clock::now();
        if (now >= until) return false;
        std::this_thread::sleep_until(std::min(until, now + std::chrono::milliseconds(50)));
    }
}

void unlock_user_folder() {
    const std::lock_guard lock(g_lock_mutex);
#if defined(_WIN32)
    if (g_lock != INVALID_HANDLE_VALUE) CloseHandle(g_lock), g_lock = INVALID_HANDLE_VALUE;
#else
    if (g_lock >= 0) close(g_lock), g_lock = -1;
#endif
}

}  // namespace qilin::host
