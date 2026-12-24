#include "qilin/rt/report.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace qilin::rt {

namespace {

// (Only these: CMake stops a 32-bit build, and the rest are not targets.)
#if defined(_WIN32)
constexpr const char* kSystem = "Windows";
#elif defined(QILIN_IOS)
constexpr const char* kSystem = "iOS";
#elif defined(__APPLE__)
constexpr const char* kSystem = "macOS";
#elif defined(__ANDROID__)
constexpr const char* kSystem = "Android";
#elif defined(__linux__)
constexpr const char* kSystem = "Linux";
#else
#error "report.cpp: a system with no name for the build's line"
#endif
#if defined(__x86_64__) || defined(_M_X64)
constexpr const char* kProcessor = "x86-64";
#elif defined(__aarch64__) || defined(_M_ARM64)
constexpr const char* kProcessor = "ARM64";
#else
#error "report.cpp: a processor with no name for the build's line"
#endif

std::FILE* g_log = nullptr;
std::recursive_mutex g_mutex;
char g_build[192] = "";
#if defined(QILIN_IOS)
void (*g_fatal_hook)(const char*) = nullptr;
#endif

void write_lines(const char* prefix, const char* format, std::va_list arguments) {
    for (std::FILE* out : {stderr, g_log}) {
        if (!out) continue;
        std::va_list copy;
        va_copy(copy, arguments);
        std::fputs(prefix, out);
        std::vfprintf(out, format, copy);
        std::fputc('\n', out);
        std::fflush(out);
        va_end(copy);
    }
}

// The build's line (set_build), if there is one, to `out`.
void put_build(std::FILE* out) {
    if (!out || !g_build[0]) return;
    std::fputs(g_build, out);
    std::fputc('\n', out);
    std::fflush(out);
}

void write_line(const char* prefix, const char* format, std::va_list arguments) {
    const std::lock_guard lock(g_mutex);
    write_lines(prefix, format, arguments);
}

std::unique_lock<std::recursive_mutex> try_log_lock() {
    // A logger blocked in stdio can hold both this lock and a stream's own lock.
    std::unique_lock lock(g_mutex, std::try_to_lock);
    for (int i = 0; i < 20 && !lock.owns_lock(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        (void)lock.try_lock();
    }
    return lock;
}

void write_crash_stderr(const char* prefix, const char* format, std::va_list arguments) {
    char message[2048];
    const size_t prefix_size = std::strlen(prefix);
    std::memcpy(message, prefix, prefix_size);
    const size_t available = sizeof message - prefix_size - 1;
    const int formatted = std::vsnprintf(message + prefix_size, available + 1, format, arguments);
    if (formatted < 0) return;
    const size_t count = prefix_size + (static_cast<size_t>(formatted) < available ? static_cast<size_t>(formatted) : available);
    message[count] = '\n';
#if defined(_WIN32)
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, static_cast<DWORD>(count + 1), &written, nullptr);
#else
    [[maybe_unused]] const auto written = ::write(STDERR_FILENO, message, count + 1);
#endif
}

}  // namespace

#if defined(QILIN_IOS)
void set_fatal_hook(void (*show)(const char* message)) { g_fatal_hook = show; }
#endif

void set_build(const char* title, const char* version) {
    {
        const std::lock_guard lock(g_mutex);
        std::snprintf(g_build, sizeof g_build, "%s QilinRecomp %s (%s %s)", title, version, kSystem, kProcessor);
    }
    log("%s", g_build);
}

const char* build_line() { return g_build; }

void set_log_file(std::FILE* file) {
    const std::lock_guard lock(g_mutex);
    g_log = file;
    put_build(g_log);
}

void log(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    write_line("", format, arguments);
    va_end(arguments);
}

void crash_line(const char* format, ...) {
    // One brief wait gives a regular writer time to finish. Repeating it for every frame delays the crash exit.
    static thread_local bool first_line = true;
    const bool wait = first_line;
    first_line = false;
    const auto lock = wait ? try_log_lock() : std::unique_lock(g_mutex, std::try_to_lock);
    std::va_list arguments;
    va_start(arguments, format);
    if (lock.owns_lock()) write_lines("", format, arguments);
    else write_crash_stderr("", format, arguments);
    va_end(arguments);
}

void fatal(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
#if defined(QILIN_IOS)
    char text[1024];
    std::va_list copy;
    va_copy(copy, arguments);
    const int length = std::vsnprintf(text, sizeof text, format, copy);
    va_end(copy);
    if (length < 0) text[0] = '\0';
#endif
    // The lock stays held until the exit: let go here, a second thread stopping at the same moment took it and
    // wrote a second "stopped:" block (and build lines) after the first. It now waits until the process ends.
    const auto lock = try_log_lock();
    if (lock.owns_lock()) {
#if defined(QILIN_IOS)
        if (g_build[0] && length >= 0 && static_cast<std::size_t>(length) < sizeof text)
            std::snprintf(text + length, sizeof text - static_cast<std::size_t>(length), "\n\n%s", g_build);
#endif
        put_build(stderr);
        put_build(g_log);
        write_lines("stopped: ", format, arguments);
    } else {
        write_crash_stderr("stopped: ", format, arguments);
    }
    va_end(arguments);
#if defined(QILIN_IOS)
    if (g_fatal_hook) g_fatal_hook(text);
#endif
    // At once: other threads may be running, and the objects they use must not be torn down under them.
    std::_Exit(70);
}

}  // namespace qilin::rt
