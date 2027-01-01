#include "qilin/rt/report.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <deque>
#include <mutex>
#include <new>
#include <string>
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
// (Never destroyed, like the queue below: the log's thread goes on as the program's statics are let go of, and macOS's
// standard library ends a program that locks a mutex let go of.)
std::recursive_mutex& log_mutex() {
    static std::recursive_mutex* mutex = new std::recursive_mutex;
    return *mutex;
}
char g_build[192] = "";
char g_log_name[1024] = "";
#if defined(QILIN_IOS)
void (*g_fatal_hook)(const char*) = nullptr;
#endif
std::atomic<void (*)()> g_before_fatal{nullptr}, g_after_fatal{nullptr};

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

// ---- log() lines written by a thread of their own ----
// A line's write (and its flush, to the console and the log file) can take seconds when the disk is busy: Windows holds a
// writer back when too much is waiting to be written, and the console's own pipe can fill. Written by the thread that
// said it, the RSX's thread stalled about 3 s at each 600th flip's "flip <n>" line, and the sound's thread woke 3 s late
// after one of its "sound:" lines, with another program writing to the same disk. So log() hands the line over and goes
// on; a thread of the log's own writes them, in order. Whatever ends the process waits for them first: flush_log (the
// game's exit), the atexit handler, and fatal and crash_line, which write the waiting lines before their own.
struct Queue {
    std::mutex mutex;
    std::condition_variable added, emptied;
    std::deque<std::string> lines;
    bool writing = false;  // (a batch taken off `lines`, being written)
    // What the writes cost (log_write_report): the slowest, and how many took over 100 ms.
    std::atomic<uint64_t> written{0}, slow{0}, worst_ns{0};
};
constexpr size_t kMostWaiting = 8192;  // past this many lines waiting, a caller waits for room (a flood can't grow without end)
Queue& queue() {
    static Queue* q = new Queue;  // (never destroyed: the writer runs until the process ends)
    return *q;
}
// The waiting lines written, the log's mutex held (fatal's and crash_line's, before their own).
void write_waiting_locked() {
    Queue& q = queue();
    std::deque<std::string> lines;
    {
        const std::lock_guard lock(q.mutex);
        lines.swap(q.lines);
    }
    for (std::FILE* out : {stderr, g_log}) {
        if (!out) continue;
        for (const std::string& line : lines) std::fputs(line.c_str(), out);
        std::fflush(out);
    }
}
void writer() {
    Queue& q = queue();
    std::deque<std::string> batch;
    for (;;) {
        {
            std::unique_lock lock(q.mutex);
            q.writing = false;
            if (q.lines.empty()) q.emptied.notify_all();
            q.added.wait(lock, [&] { return !q.lines.empty(); });
        }
        const auto started = std::chrono::steady_clock::now();
        {
            // (The lines are taken only with the log's mutex held: taken before it, a fatal that got it in between found the
            // queue empty and ended the process, and the lines said just before the stop were in no log.)
            const std::lock_guard lock(log_mutex());
            {
                const std::lock_guard taking(q.mutex);
                batch.swap(q.lines);
                q.writing = true;
                q.emptied.notify_all();  // (room again, for a caller waiting on a full queue)
            }
            for (std::FILE* out : {stderr, g_log}) {
                if (!out) continue;
                for (const std::string& line : batch) std::fputs(line.c_str(), out);
                std::fflush(out);
            }
        }
        const auto took = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        q.written += batch.size();
        if (took > 100'000'000) ++q.slow;
        if (took > q.worst_ns.load()) q.worst_ns = took;
        batch.clear();
    }
}
void flush_at_exit() { flush_log(); }
const std::chrono::steady_clock::time_point g_started = std::chrono::steady_clock::now();
// The time since the start, before a line of the log's: what a player tells by the clock ("it stuttered after ten minutes")
// can be found in it. Not before the lines that are looked for as they are (the build's, a stop's, the end's), nor before
// those that go with the one above them (they begin with a space).
std::string time_before(const char* text) {
    for (const char* plain : {" ", "stopped: ", "the process ended with code "})
        if (std::strncmp(text, plain, std::strlen(plain)) == 0) return {};
    if (!*text || (g_build[0] && std::strcmp(text, g_build) == 0)) return {};
    char time[32];
    std::snprintf(time, sizeof time, "[%8.3f] ", std::chrono::duration<double>(std::chrono::steady_clock::now() - g_started).count());
    return time;
}
void write_line(const char* prefix, const char* format, std::va_list arguments) {
    char text[1024];
    std::va_list copy;
    va_copy(copy, arguments);
    const int length = std::vsnprintf(text, sizeof text, format, copy);
    va_end(copy);
    if (length < 0) text[0] = '\0';
    std::string line = time_before(text) + prefix;
    if (length >= 0 && static_cast<size_t>(length) < sizeof text) {
        line += text;
    } else if (length >= 0) {
        const size_t at = line.size();
        line.resize(at + static_cast<size_t>(length) + 1);
        std::vsnprintf(line.data() + at, static_cast<size_t>(length) + 1, format, arguments);
        line.resize(at + static_cast<size_t>(length));
    }
    line += '\n';
    static std::once_flag started;
    static bool direct = false;  // (the system gave no thread: the lines are written here)
    std::call_once(started, [] {
        try {
            std::thread(writer).detach();
        } catch (const std::exception&) {
            direct = true;
        }
        std::atexit(flush_at_exit);
    });
    if (direct) {
        const std::lock_guard lock(log_mutex());
        for (std::FILE* out : {stderr, g_log})
            if (out) std::fputs(line.c_str(), out), std::fflush(out);
        return;
    }
    Queue& q = queue();
    std::unique_lock lock(q.mutex);
    if (q.lines.size() >= kMostWaiting) q.emptied.wait(lock, [&] { return q.lines.size() < kMostWaiting; });
    q.lines.push_back(std::move(line));
    q.added.notify_one();
}

std::unique_lock<std::recursive_mutex> try_log_lock(int tries) {
    // A logger blocked in stdio can hold both this lock and a stream's own lock.
    std::unique_lock lock(log_mutex(), std::try_to_lock);
    for (int i = 0; i < tries && !lock.owns_lock(); ++i) {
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
        const std::lock_guard lock(log_mutex());
        std::snprintf(g_build, sizeof g_build, "%s QilinRecomp %s (%s %s)", title, version, kSystem, kProcessor);
    }
    log("%s", g_build);
}

const char* build_line() { return g_build; }

void set_log_file(std::FILE* file, const char* name) {
    flush_log();  // (the lines said before it go to the console alone, as before)
    const std::lock_guard lock(log_mutex());
    g_log = file;
    std::snprintf(g_log_name, sizeof g_log_name, "%s", file && name ? name : "");
    put_build(g_log);
}

void log(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    write_line("", format, arguments);
    va_end(arguments);
}

void flush_log() {
    Queue& q = queue();
    std::unique_lock lock(q.mutex);
    q.emptied.wait_for(lock, std::chrono::seconds(10), [&] { return q.lines.empty() && !q.writing; });
}

void log_write_report() {
    const Queue& q = queue();
    log("the log: %llu lines written by its own thread; the slowest write took %.1f ms, %llu over 100 ms (each would have held the thread that said it)",
        static_cast<unsigned long long>(q.written.load()), static_cast<double>(q.worst_ns.load()) / 1e6, static_cast<unsigned long long>(q.slow.load()));
}

void crash_line(const char* format, ...) {
    // One brief wait gives a regular writer time to finish. Repeating it for every frame delays the crash exit.
    static thread_local bool first_line = true;
    const bool wait = first_line;
    first_line = false;
    const auto lock = wait ? try_log_lock(20) : std::unique_lock(log_mutex(), std::try_to_lock);
    std::va_list arguments;
    va_start(arguments, format);
    if (lock.owns_lock()) {
        write_waiting_locked();  // (what was said before the crash, first)
        write_lines("", format, arguments);
    } else {
        write_crash_stderr("", format, arguments);
    }
    va_end(arguments);
}

void set_before_fatal(void (*wait)()) { g_before_fatal.store(wait, std::memory_order_release); }
void set_after_fatal(void (*tell)()) { g_after_fatal.store(tell, std::memory_order_release); }

namespace {
std::atomic<bool> g_stopping{false}, g_box_up{false};
thread_local bool tl_stopping = false;

#if defined(_WIN32)
std::wstring wide(const std::string& text) {
    std::wstring w(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), w.data(), static_cast<int>(w.size()));
    return w;
}
DWORD WINAPI stop_box(void* why) {
    g_box_up = true;
    std::string text = static_cast<const char*>(why);
    if (g_build[0]) text += std::string("\n\n") + g_build;
    if (g_log_name[0]) text += std::string("\nWhat led to it is in ") + g_log_name;
    // Not owned by the game's window, whose thread may be the one stopping or be waiting for it; above it, as it may fill
    // the screen.
    MessageBoxW(nullptr, wide(text).c_str(), L"The game has stopped", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    g_box_up = false;
    return 0;
}
#endif

constexpr int kMemoryTries = 40;
constexpr auto kMemoryPause = std::chrono::milliseconds(50);
std::atomic<int64_t> g_memory_refused{INT64_MIN};  // when the last wait ended in vain (steady clock, ms)
std::atomic<unsigned> g_memory_waits{0};
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// (Nothing is logged here: the log needs memory of its own, and a lock its caller may hold.)
void wait_for_memory() {
    thread_local int tries = 0;
    thread_local int64_t last = 0;
    const int64_t now = steady_ms(), refused = g_memory_refused.load(std::memory_order_relaxed);
    if (refused != INT64_MIN && now - refused < 10'000) throw std::bad_alloc();
    if (now - last > 1000) tries = 0;  // (another request: this one's calls are 50 ms apart)
    if (++tries > kMemoryTries) {
        tries = 0;
        g_memory_refused.store(now, std::memory_order_relaxed);
        throw std::bad_alloc();
    }
    g_memory_waits.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::sleep_for(kMemoryPause);
    last = steady_ms();
}
}  // namespace

void ask_again_for_memory() { std::set_new_handler(wait_for_memory); }

void describe_memory(char* text, unsigned room) {
#if defined(_WIN32)
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (GlobalMemoryStatusEx(&m)) {
        std::snprintf(text, room, "; the PC refused memory with %llu MB left of %llu, the page file's among them (asked again %u times)",
                      static_cast<unsigned long long>(m.ullAvailPageFile >> 20), static_cast<unsigned long long>(m.ullTotalPageFile >> 20),
                      g_memory_waits.load(std::memory_order_relaxed));
        return;
    }
#endif
    std::snprintf(text, room, "; the system refused memory (asked again %u times)", g_memory_waits.load(std::memory_order_relaxed));
}

bool begin_stop() {
    if (tl_stopping) return true;
    tl_stopping = true;
    if (g_stopping.exchange(true, std::memory_order_acq_rel)) {
        // (Longer than fatal's waits for the files and the log together.)
        for (int i = 0; i < 150 || g_box_up.load(std::memory_order_relaxed); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::_Exit(70);  // (the first never finished)
    }
    return false;
}

bool stderr_seen() {
#if defined(_WIN32)
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (!GetConsoleMode(out, &mode)) return true;  // a file, a pipe, or thrown away on purpose
    DWORD processes[2] = {};
    return GetConsoleProcessList(processes, 2) > 1;  // (alone on it: the console closes with the game)
#else
    return true;
#endif
}

void show_stop([[maybe_unused]] const char* why) {
#if defined(_WIN32)
    if (stderr_seen() || std::getenv("RR7_QUIET")) return;
    // On a thread of its own: a box on the window's thread would run the window's messages, and with them the renderer that
    // has just failed.
    if (const HANDLE box = CreateThread(nullptr, 0, stop_box, const_cast<char*>(why), 0, nullptr)) {
        // (A thread can't start while the one that failed holds the system's loader lock: then there's no box, and the game
        // ends without it.)
        if (WaitForSingleObject(box, 5000) == WAIT_TIMEOUT && g_box_up) WaitForSingleObject(box, INFINITE);
        CloseHandle(box);
    }
#endif
}

void fatal(const char* format, ...) {
    (void)begin_stop();
    // (Taken, so a fatal from inside the wait, or a second thread's, doesn't wait again.)
    if (void (*const wait)() = g_before_fatal.exchange(nullptr, std::memory_order_acq_rel)) wait();
    std::va_list arguments;
    va_start(arguments, format);
    char text[1024];
    std::va_list copy;
    va_copy(copy, arguments);
    const int length = std::vsnprintf(text, sizeof text, format, copy);
    va_end(copy);
    if (length < 0) text[0] = '\0';
    // The lock stays held until the exit: let go here, a second thread stopping at the same moment took it and
    // wrote a second "stopped:" block (and build lines) after the first. It now waits until the process ends.
    // (Waited for longer than a crash's: with another program using the disk one write has taken about 3 s, and the reason
    // for the stop then went to stderr alone, which a closed console has thrown away.)
    const auto lock = try_log_lock(500);
    if (lock.owns_lock()) {
#if defined(QILIN_IOS)
        if (g_build[0] && length >= 0 && static_cast<std::size_t>(length) < sizeof text)
            std::snprintf(text + length, sizeof text - static_cast<std::size_t>(length), "\n\n%s", g_build);
#endif
        write_waiting_locked();  // (what was said before, first)
        put_build(stderr);
        put_build(g_log);
        write_lines("stopped: ", format, arguments);
    } else {
        write_crash_stderr("stopped: ", format, arguments);
    }
    va_end(arguments);
    if (void (*const tell)() = g_after_fatal.exchange(nullptr, std::memory_order_acq_rel)) tell();
#if defined(QILIN_IOS)
    if (g_fatal_hook) {
        crash_line("  (said on the screen)");  // (a fault's report can't be, there: the next start tells of one without this line)
        g_fatal_hook(text);
    }
#else
    show_stop(text);
#endif
    // At once: other threads may be running, and the objects they use must not be torn down under them.
    std::_Exit(70);
}

}  // namespace qilin::rt
