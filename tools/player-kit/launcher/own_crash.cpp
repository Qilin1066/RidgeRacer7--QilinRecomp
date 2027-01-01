// See own_crash.hpp. What runs in a crash takes no memory and no lock where it can be done without.
#include "own_crash.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <system_error>

#include "hash.hpp"
#include "kit.hpp"
#include "platform.hpp"
#include "profile_redaction.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define QILIN_BACKTRACE
#endif
#endif

namespace qilin::launcher {
namespace {

namespace fs = std::filesystem;

constexpr const char* kNew = "launcher-crash-new.txt";
constexpr const char* kSaid = "launcher-crash-said.txt";
constexpr const char* kAborted = "the program or a library in it gave up (abort)\n";

fs::path::value_type g_file[2048];  // where the report goes, "" for nowhere
char g_about[512];
std::atomic<bool> g_on{false};  // off once a report is begun, too: one is enough

#if defined(_WIN32)
HANDLE g_report = INVALID_HANDLE_VALUE;
void put(std::string_view text) {
    DWORD written = 0;
    if (g_report != INVALID_HANDLE_VALUE) WriteFile(g_report, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}
void put_place(const void* at) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    const char* name = path;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(at), &module) &&
        module && GetModuleFileNameA(module, path, MAX_PATH) < MAX_PATH)
        for (const char* p = path; *p; ++p)
            if (*p == '\\' || *p == '/') name = p + 1;
    char line[MAX_PATH + 40];
    std::snprintf(line, sizeof line, "  %s+0x%llX\n", name,
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(at) - reinterpret_cast<std::uintptr_t>(module)));
    put(line);
}
#else
int g_report = -1;
void put(std::string_view text) {
    if (g_report < 0) return;
    [[maybe_unused]] const ssize_t written = write(g_report, text.data(), text.size());
}
#endif

bool begin() {
    if (!g_on.exchange(false)) return false;
#if defined(_WIN32)
    g_report = CreateFileW(g_file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
    g_report = open(g_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
    put(g_about);
    return true;
}

// The calls that led here, innermost first (the handler's own among them), and the end.
void finish() {
    put("called from:\n");
#if defined(_WIN32)
    void* calls[40];
    const USHORT count = RtlCaptureStackBackTrace(0, 40, calls, nullptr);
    for (USHORT i = 0; i < count; ++i) put_place(calls[i]);
    if (g_report != INVALID_HANDLE_VALUE) CloseHandle(g_report);
    g_report = INVALID_HANDLE_VALUE;
#else
#if defined(QILIN_BACKTRACE)
    void* calls[40];
    if (g_report >= 0) backtrace_symbols_fd(calls, backtrace(calls, 40), g_report);
#endif
    if (g_report >= 0) close(g_report);
    g_report = -1;
#endif
}

[[noreturn]] void terminated() {
    if (begin()) {
        std::string what = "an exception nobody caught";
        if (const std::exception_ptr e = std::current_exception()) {
            try {
                std::rethrow_exception(e);
            } catch (const std::exception& x) {
                what += std::string(": ") + x.what();
            } catch (...) {
            }
        }
        ProfileRedaction().redact(what);
        put(what + "\n");
        finish();
    }
    std::abort();
}

#if defined(_WIN32)
LPTOP_LEVEL_EXCEPTION_FILTER g_before = nullptr;

LONG WINAPI crashed(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    // (A C++ exception, Microsoft's or GCC's: the C runtime's filter makes it std::terminate.)
    if (code != 0xE06D7363 && (code & 0x20FFFFFF) != 0x20474343 && begin()) {
        char line[64];
        std::snprintf(line, sizeof line, "exception %08lX at\n", static_cast<unsigned long>(code));
        put(line);
        put_place(e->ExceptionRecord->ExceptionAddress);
        if (code != EXCEPTION_STACK_OVERFLOW) finish();  // (no room for it then)
    }
    return g_before ? g_before(e) : EXCEPTION_CONTINUE_SEARCH;
}

void aborted(int) {
#if defined(_MSC_VER)
    // (Microsoft's runtime keeps std::set_terminate's handler for each thread by itself.)
    if (std::current_exception()) terminated();
#endif
    if (begin()) put(kAborted), finish();
}
#else
void crashed(int sig) {
    if (!begin()) return;  // (the signal's own way is back: the fault comes again and ends the program)
    char line[] = "signal 00\n";
    line[7] = static_cast<char>('0' + sig / 10 % 10), line[8] = static_cast<char>('0' + sig % 10);
    put(sig == SIGABRT ? kAborted : line);
    finish();
}
#endif

}  // namespace

void keep_own_crashes(const fs::path& folder, std::string_view about) {
    const auto file = long_path(folder / kNew).native();
    if (file.size() >= std::size(g_file)) return;
    std::ranges::copy(file, g_file);
    g_file[file.size()] = 0;
    const std::size_t n = std::min(about.size(), sizeof g_about - 2);
    std::memcpy(g_about, about.data(), n);
    g_about[n] = '\n', g_about[n + 1] = 0;
    g_on = true;
    std::set_terminate(terminated);
#if defined(_WIN32)
    std::signal(SIGABRT, aborted);
    if (const auto before = SetUnhandledExceptionFilter(crashed); before != crashed) g_before = before;
#else
#if defined(QILIN_BACKTRACE)
    void* first[1];
    backtrace(first, 1);  // (its library is loaded now: not in a crash)
#endif
    struct sigaction action {};
    action.sa_handler = crashed;
    action.sa_flags = static_cast<int>(SA_RESETHAND);
    sigemptyset(&action.sa_mask);
    for (const int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(sig, &action, nullptr);
#endif
}

void own_crashes_over() { g_on = false; }

fs::path own_crash_waiting(const fs::path& folder) {
    std::error_code ec;
    return fs::is_regular_file(long_path(folder / kNew), ec) ? folder / kNew : fs::path();
}

fs::path own_crash_to_say(const fs::path& folder) {
    const fs::path report = own_crash_waiting(folder);
    if (report.empty()) return {};
    std::error_code ec;
    // (Which one, by its time and text: the next crash writes over it.)
    const auto written = fs::last_write_time(long_path(report), ec);
    const auto text = read_file(report, 64 * 1024);
    if (ec || !text) return report;
    const std::string which = file_timestamp(written.time_since_epoch()) + " " + sha256_hex(*text) + "\n";
    if (const auto said = read_file(folder / kSaid, 4096); said && *said == which) return {};
    (void)write_file(folder / kSaid, which);
    return report;
}

bool take_own_crash(const fs::path& folder) {
    std::error_code ec;
    if (!fs::is_regular_file(long_path(folder / kNew), ec)) return false;
    fs::remove(long_path(folder / kSaid), ec);
    fs::rename(long_path(folder / kNew), long_path(folder / kOwnCrashReport), ec);
    return !ec;  // (one that can't be moved would be told of at every start)
}

}  // namespace qilin::launcher
