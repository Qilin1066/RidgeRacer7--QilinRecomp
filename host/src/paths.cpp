// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <system_error>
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
// (The environment read as UTF-16 on Windows, qilin::env_path: a user name in any letters.)
std::filesystem::path user_data_base() {
#if defined(_WIN32)
    return env_path("LOCALAPPDATA");
#elif defined(QILIN_IOS)
    // The app's Documents, which the Files app shows (UIFileSharingEnabled): the player can copy saves in and out.
    if (const auto home = env_path("HOME"); !home.empty()) return home / "Documents";
#elif defined(__APPLE__)
    if (const auto home = env_path("HOME"); !home.empty()) return home / "Library" / "Application Support";
#else
    if (auto data = env_path("XDG_DATA_HOME"); !data.empty()) return data;
    if (const auto home = env_path("HOME"); !home.empty()) return home / ".local" / "share";
#endif
#if !defined(_WIN32)
    return {};
#endif
}

}  // namespace

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::filesystem::path p;
        std::error_code ec;
        if (const auto env = env_path("RIDGERACER7_SAVE_DIR"); !env.empty()) {
            p = env;
        } else {
            const std::filesystem::path base = user_data_base();
            if (base.empty()) die("can't find a folder for saves: no LOCALAPPDATA, HOME or XDG_DATA_HOME");
            p = base / "qilin" / "ridgeracer7";
        }
        std::filesystem::create_directories(p, ec);
        if (ec) die("can't create %s: %s", utf8_path(p).c_str(), ec.message().c_str());
        return p;
    }();
    return folder;
}

namespace {
#if defined(_WIN32)
HANDLE g_lock = INVALID_HANDLE_VALUE;  // ridgeracer7.lock, opened unshared
#else
int g_lock = -1;  // ridgeracer7.lock, under flock
#endif
}  // namespace

bool lock_user_folder(unsigned wait_ms) {
    const std::filesystem::path path = user_folder() / "ridgeracer7.lock";
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
#if defined(_WIN32)
        // No sharing: a second open fails with a sharing violation while this handle lives.
        const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            g_lock = h;
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) {
            std::fprintf(stderr, "ridgeracer7: %s can't be opened (error %lu): another copy of the game on this folder won't be noticed\n",
                         utf8_path(path).c_str(), static_cast<unsigned long>(error));
            return true;
        }
#else
        const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) {
            std::fprintf(stderr, "ridgeracer7: %s can't be opened (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(errno));
            return true;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            g_lock = fd;
            return true;
        }
        const int error = errno;
        close(fd);
        if (error != EWOULDBLOCK) {
            std::fprintf(stderr, "ridgeracer7: %s can't be locked (%s): another copy of the game on this folder won't be noticed\n",
                         path.c_str(), std::strerror(error));
            return true;
        }
#endif
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void unlock_user_folder() {
#if defined(_WIN32)
    if (g_lock != INVALID_HANDLE_VALUE) CloseHandle(g_lock), g_lock = INVALID_HANDLE_VALUE;
#else
    if (g_lock >= 0) close(g_lock), g_lock = -1;
#endif
}

}  // namespace qilin::host
