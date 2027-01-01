// The system's request to end (quit_request.hpp): counted, and Windows' sign-out, whose messages are sent to this program's
// own hidden window only. Nothing is shown.
#include "qilin/host/quit_request.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#endif

namespace host = qilin::host;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "quit_request_test: %s\n", what);
    ++failures;
}

#if defined(_WIN32)
using Clock = std::chrono::steady_clock;
long long ms_since(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}
#endif

// Windows signing out: its messages, sent to this program's own hidden window and to nothing else.
void session_end() {
    using std::chrono::milliseconds;
#if defined(_WIN32)
    const auto window_there = [] {
        for (int k = 0; k < 400 && !host::session_window(); ++k) Sleep(5);
        return static_cast<HWND>(host::session_window());
    };
    // Refused: the class's name is taken.
    WNDCLASSW taken{};
    taken.lpfnWndProc = DefWindowProcW;
    taken.hInstance = GetModuleHandleW(nullptr);
    taken.lpszClassName = L"QilinSessionEnd";
    check(RegisterClassW(&taken) != 0, "(the window's class is taken)");
    host::watch_session_end();
    host::quit_done();
    check(!host::session_window() && !host::quit_requested(), "a window that can't be made: the program goes on");
    UnregisterClassW(taken.lpszClassName, taken.hInstance);

    host::watch_session_end(milliseconds(300));
    HWND window = window_there();
    DWORD process = 0;
    const DWORD thread = window ? GetWindowThreadProcessId(window, &process) : 0;
    check(window && process == GetCurrentProcessId() && thread != GetCurrentThreadId(), "the hidden window is there, on a thread of its own");
    if (!window || process != GetCurrentProcessId()) return;
    check(!IsWindowVisible(window) && GetAncestor(window, GA_PARENT) == GetDesktopWindow(), "not shown, and top-level");
    check(SendMessageW(window, WM_QUERYENDSESSION, 0, 0) == TRUE && !host::quit_requested(), "asked whether the session may end: yes, and the game goes on");
    SendMessageW(window, WM_ENDSESSION, FALSE, 0);
    SendMessageW(window, WM_CLOSE, 0, 0);
    check(!host::quit_requested() && IsWindow(window), "a cancelled sign-out leaves the game running");
    // Locked, another user's session in front, a remote connection ended: told once each; coming back is nothing.
    check(!host::take_session_left(), "nobody has left");
    for (const WPARAM back : {WTS_SESSION_UNLOCK, WTS_CONSOLE_CONNECT, WTS_REMOTE_CONNECT, WTS_SESSION_LOGON})
        SendMessageW(window, WM_WTSSESSION_CHANGE, back, 0);
    check(!host::take_session_left(), "coming back to the computer isn't leaving it");
    for (const WPARAM gone : {WTS_SESSION_LOCK, WTS_CONSOLE_DISCONNECT, WTS_REMOTE_DISCONNECT}) {
        SendMessageW(window, WM_WTSSESSION_CHANGE, gone, 0);
        check(host::take_session_left() && !host::take_session_left(), "the computer left alone is told, once");
    }
    check(!host::quit_requested(), "and ends nothing");
    auto start = Clock::now();
    SendMessageW(window, WM_ENDSESSION, TRUE, 0);
    const long long waited = ms_since(start);
    bool soon = false;
    check(host::quit_requested(&soon) && soon, "the session ends: the ordinary quit is asked for");
    check(waited >= 290 && waited < 2000, "a program that doesn't answer is waited for no longer than the limit");
    host::quit_done();
    check(!IsWindow(window) && !host::session_window(), "the window goes at the end");

    host::watch_session_end(milliseconds(20000));
    window = window_there();
    if (!window) return check(false, "a second window");
    start = Clock::now();
    std::atomic<long long> let_go{-1};
    std::thread system([&] {
        SendMessageW(window, WM_ENDSESSION, TRUE, 0);
        let_go = ms_since(start);
    });
    std::this_thread::sleep_for(milliseconds(300));
    check(let_go < 0, "the system is held while the game saves");
    const auto done = Clock::now();
    host::quit_done();
    check(ms_since(done) < 900, "the end doesn't wait for the window that waits for it");
    system.join();
    check(let_go >= 290 && let_go < 5000, "and let go once the saves are on the disk");
    host::quit_done();  // (twice: nothing)
#else
    host::watch_session_end(milliseconds(1));
    host::quit_done();
    check(!host::session_window() && !host::quit_requested(), "no such window outside Windows");
#endif
}

void quitting() {
    bool soon = true;
    check(!host::quit_requested(&soon) && !soon, "nobody has asked the program to end");
    host::take_quit_requests(false);
#if defined(_WIN32)
    host::request_quit();
#else
    raise(SIGTERM);
    raise(SIGPIPE);  // (ignored)
#endif
    check(host::quit_requested(&soon) && !soon, "the system's request is counted, and the program goes on");
    host::request_quit(true);
    check(host::quit_requested(&soon) && soon, "one that ends it soon");
}

}  // namespace

int main(int argc, char**) {
    // (Requests are counted for the program's whole life: a run each. Any argument: the session's end.)
    if (argc > 1) session_end();
    else quitting();
    if (failures) return 1;
    std::puts("quit_request_test: ok");
    return 0;
}
