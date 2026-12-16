#include "qilin/rt/report.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <thread>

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
std::mutex g_mutex;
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
    // The lock, if it is let go within a fifth of a second; without it otherwise (see report.hpp).
    std::unique_lock lock(g_mutex, std::try_to_lock);
    for (int i = 0; i < 20 && !lock.owns_lock(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        (void)lock.try_lock();
    }
    std::va_list arguments;
    va_start(arguments, format);
    write_lines("", format, arguments);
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
    if (g_build[0] && length >= 0 && static_cast<std::size_t>(length) < sizeof text)
        std::snprintf(text + length, sizeof text - static_cast<std::size_t>(length), "\n\n%s", g_build);
#endif
    {
        const std::lock_guard lock(g_mutex);
        put_build(stderr);
        put_build(g_log);
        write_lines("stopped: ", format, arguments);
    }
    va_end(arguments);
#if defined(QILIN_IOS)
    if (g_fatal_hook) g_fatal_hook(text);
#endif
    // At once: other threads may be running, and the objects they use must not be torn down under them.
    std::_Exit(70);
}

}  // namespace qilin::rt
