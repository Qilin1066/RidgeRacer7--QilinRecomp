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

std::FILE* g_log = nullptr;
std::mutex g_mutex;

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

void write_line(const char* prefix, const char* format, std::va_list arguments) {
    const std::lock_guard lock(g_mutex);
    write_lines(prefix, format, arguments);
}

}  // namespace

void set_log_file(std::FILE* file) {
    const std::lock_guard lock(g_mutex);
    g_log = file;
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
    write_line("stopped: ", format, arguments);
    va_end(arguments);
    // At once: other threads may be running, and the objects they use must not be torn down under them.
    std::_Exit(70);
}

}  // namespace qilin::rt
