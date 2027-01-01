// The system asking the program to end (quit_request.hpp).
#include "qilin/host/quit_request.hpp"

#include <atomic>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wtsapi32.h>
#elif !defined(QILIN_IOS)
#include <signal.h>
#include <unistd.h>
#endif

namespace qilin::host {

namespace {
std::atomic<int> g_asked{0};  // (lock-free: a signal handler adds to it)
std::atomic<bool> g_soon{false};
std::atomic<bool> g_left{false};  // (take_session_left)

#if defined(_WIN32)
BOOL WINAPI on_console_event(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        if (g_asked.fetch_add(1) >= 2) return FALSE;  // a third: the loop isn't answering, the system's own way
        return TRUE;
    }
    request_quit(true);
    // Windows ends the process as soon as this returns: the loop is waited for, within the 5 s the
    // system gives (it doesn't return from ending the program).
    Sleep(4800);
    return TRUE;
}

// ---- The session's end (watch_session_end) ----
constexpr wchar_t kSessionClass[] = L"QilinSessionEnd";
std::atomic<HWND> g_session_window{nullptr};
std::atomic<HANDLE> g_session_thread{nullptr};
std::atomic<HANDLE> g_let_go{nullptr};  // an event: quit_done was called (made once, never closed)
std::atomic<DWORD> g_session_limit{0};

LRESULT CALLBACK session_message(HWND window, UINT message, WPARAM w, LPARAM l) {
    switch (message) {
    case WM_QUERYENDSESSION: return TRUE;  // (another program may still refuse: nothing is done yet)
    case WM_ENDSESSION:
        if (w) {
            request_quit(true);
            // The system may end the process as soon as this returns. The program's loop does the
            // quitting; this thread holds nothing it could want.
            WaitForSingleObject(g_let_go.load(), g_session_limit.load());
        }
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (w == WTS_SESSION_LOCK || w == WTS_CONSOLE_DISCONNECT || w == WTS_REMOTE_DISCONNECT) g_left = true;
        return 0;
    case WM_CLOSE: return 0;  // (the program's own window gets one too, and answers it)
    default: return DefWindowProcW(window, message, w, l);
    }
}

void no_session_window(const char* what, DWORD error) {
    std::fprintf(stderr, "signing out of Windows won't be noticed: %s (error %lu)\n", what, static_cast<unsigned long>(error));
}

// The window hears of this session's locks and disconnections, or no longer. (Found by name: one library less to link.)
void hear_of_session(HWND window, bool on) {
    static const HMODULE library = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) return;
    const auto named = [](const char* name) { return reinterpret_cast<void*>(GetProcAddress(library, name)); };
    if (on) {
        if (const auto hear = reinterpret_cast<BOOL(WINAPI*)(HWND, DWORD)>(named("WTSRegisterSessionNotification"))) hear(window, NOTIFY_FOR_THIS_SESSION);
    } else if (const auto stop = reinterpret_cast<BOOL(WINAPI*)(HWND)>(named("WTSUnRegisterSessionNotification"))) {
        stop(window);
    }
}

DWORD WINAPI session_thread(void*) {
    const HINSTANCE program = GetModuleHandleW(nullptr);
    WNDCLASSW kind{};
    kind.lpfnWndProc = session_message;
    kind.hInstance = program;
    kind.lpszClassName = kSessionClass;
    if (!RegisterClassW(&kind)) return no_session_window("no window class", GetLastError()), 0;
    // A top-level window (a message-only one doesn't get these messages), never shown: no place in the
    // taskbar, no focus.
    const HWND window = CreateWindowExW(0, kSessionClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, program, nullptr);
    if (!window) {
        no_session_window("no window", GetLastError());
        UnregisterClassW(kSessionClass, program);
        return 0;
    }
    hear_of_session(window, true);
    g_session_window = window;
    const HANDLE let_go = g_let_go.load();
    while (MsgWaitForMultipleObjectsEx(1, &let_go, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    g_session_window = nullptr;
    hear_of_session(window, false);
    DestroyWindow(window);
    UnregisterClassW(kSessionClass, program);
    return 0;
}
#elif !defined(QILIN_IOS) && !defined(__ANDROID__)
void on_quit_signal(int) {
    if (g_asked.fetch_add(1) >= 2) _exit(130);  // a third: the loop isn't answering
}
void take_signal(int number) {
    struct sigaction action {};
    action.sa_handler = on_quit_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;  // (a read or write under way goes on)
    struct sigaction before {};
    // (nohup's, or a shell's for a program in the background: left ignored)
    if (sigaction(number, nullptr, &before) == 0 && before.sa_handler == SIG_IGN) return;
    sigaction(number, &action, nullptr);
}
#endif
}  // namespace

void take_quit_requests(bool window) {
#if defined(_WIN32)
    (void)window;
    SetConsoleCtrlHandler(on_console_event, TRUE);
#elif !defined(QILIN_IOS)
    signal(SIGPIPE, SIG_IGN);
#if !defined(__ANDROID__)
    if (!window) take_signal(SIGINT), take_signal(SIGTERM);
    take_signal(SIGHUP);  // (the terminal it was started from closing)
#else
    (void)window;
#endif
#else
    (void)window;
#endif
}

#if defined(_WIN32)
void watch_session_end(std::chrono::milliseconds limit) {
    if (g_session_thread.load()) return;
    if (!g_let_go.load()) g_let_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_let_go.load()) return no_session_window("no event", GetLastError());
    ResetEvent(g_let_go.load());
    g_session_limit = static_cast<DWORD>(limit.count());
    g_session_thread = CreateThread(nullptr, 0, session_thread, nullptr, 0, nullptr);
    if (!g_session_thread.load()) no_session_window("no thread", GetLastError());
}

void quit_done() {
    const HANDLE thread = g_session_thread.exchange(nullptr);
    if (!thread) return;
    SetEvent(g_let_go.load());
    if (GetThreadId(thread) != GetCurrentThreadId() && WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0) CloseHandle(thread);
    else g_session_thread = thread;  // (still there: not a second one beside it)
}

void* session_window() { return g_session_window.load(); }
#else
void watch_session_end(std::chrono::milliseconds) {}
void quit_done() {}
void* session_window() { return nullptr; }
#endif

bool take_session_left() { return g_left.exchange(false); }

bool quit_requested(bool* soon) {
    if (soon) *soon = g_soon.load(std::memory_order_acquire);
    return g_asked.load(std::memory_order_acquire) != 0;
}

void request_quit(bool soon) {
    if (soon) g_soon.store(true, std::memory_order_release);
    g_asked.fetch_add(1, std::memory_order_acq_rel);
}

}  // namespace qilin::host
