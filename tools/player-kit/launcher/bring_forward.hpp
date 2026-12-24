// A second start brings the window that is already open forward, instead of a
// message about it: the launcher's and the game's (host/start_up.cpp includes
// this too, as it does profile_redaction.hpp). Header only; include it in a
// .cpp file that has windows.h anyway.
//
// Windows lets a program just started by the player pass the foreground on.
// Linux has no such thing for another program's window, so that program is
// asked, with SIGUSR1: raise_when_asked() makes it listen, and only a program
// that does is sent one (the signal would end any other). macOS brings an app
// already open forward by itself.
#pragma once

#include <filesystem>
#include <functional>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#elif defined(__APPLE__)
#include <csignal>
#endif

namespace qilin {

#if defined(_WIN32)
namespace forward_detail {
struct Search {
    const std::filesystem::path& exe;
    HWND found = nullptr;
};
inline BOOL CALLBACK look_at(HWND window, LPARAM search_address) {
    auto& search = *reinterpret_cast<Search*>(search_address);
    if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
    DWORD id = 0;
    GetWindowThreadProcessId(window, &id);
    if (!id || id == GetCurrentProcessId()) return TRUE;
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!process) return TRUE;
    std::wstring name(32768, L'\0');
    DWORD size = static_cast<DWORD>(name.size());
    const bool named = QueryFullProcessImageNameW(process, 0, name.data(), &size) != 0;
    CloseHandle(process);
    if (!named) return TRUE;
    name.resize(size);
    std::error_code ec;
    if (!std::filesystem::equivalent(name, search.exe, ec) || ec) return TRUE;
    search.found = window;
    return FALSE;
}
}  // namespace forward_detail
#endif

// The window of another running copy of the program at `exe`, restored if it
// is minimised and brought to the front. False if there is none, or (Linux
// under Wayland, where a window can't come forward by itself) it can't be told.
inline bool bring_forward([[maybe_unused]] const std::filesystem::path& exe) {
#if defined(_WIN32)
    forward_detail::Search search{exe};
    EnumWindows(forward_detail::look_at, reinterpret_cast<LPARAM>(&search));
    if (!search.found) return false;
    if (IsIconic(search.found)) ShowWindowAsync(search.found, SW_RESTORE);
    SetForegroundWindow(search.found);  // (refused: its taskbar button flashes)
    return true;
#elif defined(__linux__) && !defined(__ANDROID__)
    namespace fs = std::filesystem;
    bool asked = false;
    std::error_code ec;
    for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
        const pid_t id = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
        std::error_code same;
        // (Another user's program can't be read: not one of ours.)
        if (id <= 1 || id == getpid() || !fs::equivalent(it->path() / "exe", exe, same) || same) continue;
        std::ifstream status(it->path() / "status");
        for (std::string line; std::getline(status, line);) {
            if (!line.starts_with("SigCgt:")) continue;
            const unsigned long long caught = std::strtoull(line.c_str() + 7, nullptr, 16);
            if (caught >> (SIGUSR1 - 1) & 1) asked = kill(id, SIGUSR1) == 0 || asked;
        }
    }
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    return asked && !(wayland && *wayland);
#else
    return false;
#endif
}

// Linux: `raise` is called, on a thread of its own, each time another copy
// asks for this one's window. Nothing elsewhere. Call it once.
inline void raise_when_asked([[maybe_unused]] std::function<void()> raise) {
#if defined(__linux__) && !defined(__ANDROID__)
    static int ends[2] = {-1, -1};
    if (ends[0] >= 0 || pipe2(ends, O_CLOEXEC) != 0) return;
    std::thread([call = std::move(raise)] {
        for (char byte = 0;;) {
            const ssize_t got = read(ends[0], &byte, 1);
            if (got == 1) call();
            else if (got == 0 || errno != EINTR) return;
        }
    }).detach();
    struct sigaction action{};
    // (All a signal handler may do: the thread above does the rest.)
    action.sa_handler = [](int) {
        const int kept = errno;
        [[maybe_unused]] const ssize_t written = write(ends[1], "r", 1);
        errno = kept;
    };
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, nullptr);
#endif
}

// Linux and macOS: the terminal closed, or the ssh connection gone (SIGHUP),
// ends this program as SIGTERM does, which SDL makes a window's close of:
// the game's saves are settled and a build's compilers stopped. Left alone
// where the player had it ignored (nohup). Call it once.
inline void close_with_the_terminal() {
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__)
    struct sigaction now{};
    if (sigaction(SIGHUP, nullptr, &now) != 0 || (now.sa_flags & SA_SIGINFO) || now.sa_handler != SIG_DFL) return;
    struct sigaction action{};
    action.sa_handler = [](int) { raise(SIGTERM); };
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGHUP, &action, nullptr);
#endif
}

}  // namespace qilin
