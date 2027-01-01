#include "qilin/rt/report.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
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

// ---- The lines on stderr ----
// Whoever reads them may have stopped: a console in which text is selected, a pipe to a program that waits. A write then lasts
// until they go on, and with it stood the log file, and after 8192 more lines the game. So the file is written first, and
// stderr by a thread of its own that holds nothing anybody else wants; written past the C library too, whose lock on the
// stream the program's end would wait for.
void write_stderr(const char* text, size_t size) {
#if defined(_WIN32)
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    char part[1024];  // (line ends as the C library writes them)
    DWORD n = 0, written = 0;
    for (size_t i = 0; i < size; ++i) {
        if (n + 2 > sizeof part) {
            if (!WriteFile(out, part, n, &written, nullptr)) return;
            n = 0;
        }
        if (text[i] == '\n') part[n++] = '\r';
        part[n++] = text[i];
    }
    if (n) WriteFile(out, part, n, &written, nullptr);
#else
    while (size > 0) {
        const auto n = ::write(STDERR_FILENO, text, size);
        if (n > 0) {
            text += n, size -= static_cast<size_t>(n);
        } else if (n < 0 && errno == EAGAIN) {  // (a terminal another program has set so)
            pollfd room{STDERR_FILENO, POLLOUT, 0};
            if (::poll(&room, 1, -1) < 0 && errno != EINTR) return;
        } else if (n == 0 || errno != EINTR) {
            return;
        }
    }
#endif
}
// What a stop may spend in all on waiting for stderr and for the two queues' locks, and on waiting for the log file's, whatever
// number of lines it says: another thread that stops meanwhile ends the process after 20 s (begin_stop), and would cut the report
// off.
std::atomic<int64_t> g_stop_waits_ns{3'000'000'000}, g_stop_log_waits_ns{5'000'000'000};
// A moment of the stop's waits, taken off what is left: false if nothing is.
bool stop_waits(std::atomic<int64_t>& left) {
    if (left <= 0) return false;
    const auto from = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    left -= std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count();
    return true;
}
// The stopping thread's own writing to stderr, where that has no thread: never a write that can last. False once nobody has read
// for all the stop has left (then it isn't tried again).
bool g_stderr_stuck = false;
#if defined(_WIN32)
char g_console_text[1024];
DWORD WINAPI write_console(void* size) {
    write_stderr(g_console_text, reinterpret_cast<size_t>(size));
    return 0;
}
#endif
bool write_stderr_in_time(const char* text, size_t size) {
    if (g_stderr_stuck) return false;
#if defined(_WIN32)
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    const DWORD kind = GetFileType(out);
    if (kind == FILE_TYPE_PIPE) {
        // (Made one that doesn't wait, for as long as this takes: it may be other programs' too.)
        DWORD before = 0;
        const bool told = GetNamedPipeHandleStateA(out, &before, nullptr, nullptr, nullptr, nullptr, 0) != 0;
        DWORD mode = (told ? before & PIPE_READMODE_MESSAGE : 0) | PIPE_NOWAIT;
        // (Refused as busy while text in it is still unread, this thread's last line for one.)
        while (!SetNamedPipeHandleState(out, &mode, nullptr, nullptr))
            if (GetLastError() != ERROR_PIPE_BUSY || !stop_waits(g_stop_waits_ns)) return !(g_stderr_stuck = true);
        char part[512];  // (line ends as the C library writes them)
        DWORD n = 0, at = 0;
        bool well = true;
        for (size_t i = 0; well && (i < size || at < n);) {
            if (at == n)
                for (n = at = 0; i < size && n + 2 <= sizeof part; ++i) {
                    if (text[i] == '\n') part[n++] = '\r';
                    part[n++] = text[i];
                }
            DWORD written = 0;
            if (!WriteFile(out, part + at, n - at, &written, nullptr)) well = false;  // (nobody is there to read it)
            else if (written) at += written;
            else if (!stop_waits(g_stop_waits_ns)) well = false;
        }
        mode = told ? before : 0;
        SetNamedPipeHandleState(out, &mode, nullptr, nullptr);
        g_stderr_stuck = !well;
        return well;
    }
    if (kind == FILE_TYPE_CHAR) {
        // (A console stands still while text in it is selected, and can't be asked. Text and thread are left to it then.)
        for (size_t at = 0; at < size;) {
            const size_t n = std::min(size - at, sizeof g_console_text);
            std::memcpy(g_console_text, text + at, n);
            at += n;
            const HANDLE thread = CreateThread(nullptr, 0, write_console, reinterpret_cast<void*>(n), 0, nullptr);
            if (!thread) return !(g_stderr_stuck = true);
            while (WaitForSingleObject(thread, 0) == WAIT_TIMEOUT)
                if (!stop_waits(g_stop_waits_ns)) {
                    g_stderr_stuck = true;
                    break;
                }
            CloseHandle(thread);
            if (g_stderr_stuck) return false;
        }
        return true;
    }
    write_stderr(text, size);  // (a file)
#else
    while (size > 0) {
        pollfd room{STDERR_FILENO, POLLOUT, 0};
        if (::poll(&room, 1, 0) <= 0) {
            if (!stop_waits(g_stop_waits_ns)) return !(g_stderr_stuck = true);
            continue;
        }
        const auto n = ::write(STDERR_FILENO, text, std::min<size_t>(size, 256));  // (a pipe with room has it for at least 512)
        if (n > 0) text += n, size -= static_cast<size_t>(n);
        else if (n == 0 || (errno != EINTR && errno != EAGAIN)) return !(g_stderr_stuck = true);
    }
#endif
    return true;
}
struct Echo {
    std::mutex mutex;
    std::condition_variable added;
    // In this order: what log() said, what a stop found still waiting for the log's thread (swapped in whole), the stop's own
    // text. (A stop may come from a thread that was in the middle of the heap: it allocates and frees nothing.)
    std::deque<std::string> lines, late;
    size_t lines_said = 0, late_said = 0;  // of the first ones, by write_here
    char stop[32768];
    size_t stop_from = 0, stop_to = 0;
    size_t left_out = 0;              // lines, since the last one taken in
    bool started = false;             // its thread was asked for
    std::atomic<bool> thread{false};  // and given
    std::atomic<bool> gone{false};    // and hasn't come for what there was to write
    std::atomic<bool> writing{false};  // somebody has one in hand (the mutex held, to change it)
    std::atomic<bool> in_write{false};  // and the system hasn't taken it yet
    std::atomic<size_t> waiting{0};              // what isn't on stderr yet, what is being written among it
    std::atomic<uint64_t> done{0};               // writes
    std::atomic<uint64_t> given_up{UINT64_MAX};  // `done` when a wait ended in vain with a write under way: the next doesn't wait
    void count() {  // (the mutex held, after each change)
        waiting = lines.size() - lines_said + late.size() - late_said + (stop_to - stop_from) + (writing ? 1 : 0);
    }
};
constexpr size_t kMostEchoed = 65536;  // past this many unread, lines are left out of stderr (they are in the log file)
Echo& echo() {
    static Echo* e = new Echo;  // (never destroyed, as the queue below)
    return *e;
}
int left_out_line(char (&text)[1024], size_t n) {
    return std::snprintf(text, sizeof text, "(the log: %llu lines left out here, where nobody read them in time; the log file has them)\n",
                         static_cast<unsigned long long>(n));
}
// stderr's thread: the next one written. False if there is none, or a stop is at it.
bool echo_one() {
    Echo& e = echo();
    std::string line;
    char text[1024];
    size_t size = 0;
    {
        const std::lock_guard lock(e.mutex);
        for (; e.lines_said; --e.lines_said) e.lines.pop_front();
        for (; e.late_said; --e.late_said) e.late.pop_front();
        if (e.writing) return false;
        if (!e.lines.empty()) {
            line = std::move(e.lines.front()), e.lines.pop_front();
        } else if (!e.late.empty()) {
            line = std::move(e.late.front()), e.late.pop_front();
        } else if (e.stop_from != e.stop_to) {
            size = std::min(sizeof text, e.stop_to - e.stop_from);
            std::memcpy(text, e.stop + e.stop_from, size);
            e.stop_from += size;
            if (e.stop_from == e.stop_to) e.stop_from = e.stop_to = 0;
        } else if (e.left_out) {
            size = static_cast<size_t>(left_out_line(text, std::exchange(e.left_out, 0)));
        } else {
            return false;
        }
        e.writing = e.in_write = true, e.gone = false;
        e.count();
    }
    if (size) write_stderr(text, size);
    else write_stderr(line.data(), line.size());
    e.in_write = false;
    const std::lock_guard lock(e.mutex);
    e.writing = false;
    ++e.done;
    e.count();
    return true;
}
void echo_thread() {
    Echo& e = echo();
    for (;;) {
        {
            std::unique_lock lock(e.mutex);
            e.added.wait(lock, [&] { return !e.writing && e.waiting != 0; });
        }
        while (echo_one()) {}
    }
}
// All of it written by this thread, the mutex held, nobody else at it: where stderr has no thread (any more). `write`:
// write_stderr, or a stop's write_stderr_in_time.
template <typename Write>
void write_here(Echo& e, Write&& write) {
    e.in_write = true;
    bool well = true;
    for (; well && e.lines_said < e.lines.size(); ++e.lines_said) well = write(e.lines[e.lines_said].data(), e.lines[e.lines_said].size());
    for (; well && e.late_said < e.late.size(); ++e.late_said) well = write(e.late[e.late_said].data(), e.late[e.late_said].size());
    if (well) (void)write(e.stop + e.stop_from, e.stop_to - e.stop_from);
    e.stop_from = e.stop_to = 0;
    e.in_write = false;
    ++e.done;
    e.count();
}
// A line of log()'s for stderr.
void say_on_stderr(std::string line) {
    Echo& e = echo();
    const std::lock_guard lock(e.mutex);
    if (!e.started) {
        e.started = true;
        try {
            std::thread(echo_thread).detach();
            e.thread = true;
        } catch (const std::exception&) {  // (none to be had: whoever says a line writes it, echo_without_thread)
        }
    }
    try {
        for (; e.lines_said; --e.lines_said) e.lines.pop_front();
        if (e.lines.size() >= kMostEchoed) {
            ++e.left_out;
            return;
        }
        if (e.left_out) {
            char text[1024];
            (void)left_out_line(text, e.left_out);
            e.lines.emplace_back(text);
            e.left_out = 0;
        }
        e.lines.push_back(std::move(line));
    } catch (const std::bad_alloc&) {
        ++e.left_out;
    }
    e.count();
    e.added.notify_one();
}
void echo_without_thread() {
    Echo& e = echo();
    if (e.thread) return;
    const std::lock_guard lock(e.mutex);
    if (!e.writing && e.waiting != 0) write_here(e, [](const char* text, size_t size) { return write_stderr(text, size), true; });
}

// Until all said so far is on stderr: as long as it goes on, `left` in all (what it took is taken off), and no longer than a
// second with nothing read. False if it isn't, and another thread is still at it.
bool wait_for_stderr(std::atomic<int64_t>& left) {
    using Clock = std::chrono::steady_clock;
    Echo& e = echo();
    const auto from = Clock::now();
    const int64_t most = std::max<int64_t>(left, 10'000'000);  // (always a moment: most lines need no more)
    auto moved = from;
    const auto spent = [&] { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - from).count(); };
    bool all = true;
    for (uint64_t seen = e.done; e.waiting != 0;) {
        if (e.writing && e.given_up == e.done) {
            all = false;
            break;
        }
        const auto now = Clock::now();
        if (const uint64_t done = e.done; done != seen) seen = done, moved = now;
        // (Nobody at it for a fifth of a second, with something to write: its thread has gone, as they do while the program ends.)
        if (!e.writing && now - moved > std::chrono::milliseconds(200)) e.gone = true;
        if (spent() >= most || !e.thread || (e.gone && !e.writing)) {
            all = false;
            break;
        }
        if (now - moved > std::chrono::seconds(1)) {
            e.given_up = seen;
            all = false;
            break;
        }
        if (now - from < std::chrono::milliseconds(2)) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    left -= spent();
    return all;
}
// A stop's hold of one of the two queues: never for longer than 200 ms, nor than the stop has left. The very thread that stops may
// have it (a fault on a damaged heap, in the middle of a push), and would wait for itself for ever.
std::unique_lock<std::mutex> stop_lock(std::mutex& mutex) {
    std::unique_lock lock(mutex, std::try_to_lock);
    const auto from = std::chrono::steady_clock::now();
    while (!lock.owns_lock() && std::chrono::steady_clock::now() - from < std::chrono::milliseconds(200) && stop_waits(g_stop_waits_ns)) (void)lock.try_lock();
    return lock;
}
// A stop's text on stderr, after what is on its way there. Nobody reading holds it up for no more than the stop has left.
void stop_on_stderr(const char* text, size_t size) {
    Echo& e = echo();
    {
        auto lock = stop_lock(e.mutex);
        if (!lock.owns_lock()) {
            if (!e.in_write) (void)write_stderr_in_time(text, size);  // (`writing` can't be taken back while this thread has the lock)
            return;
        }
        if (sizeof e.stop - e.stop_to < size) {
            if (e.writing || (e.thread && !e.gone)) return;  // (the log file has it)
            write_here(e, write_stderr_in_time);
        }
        std::memcpy(e.stop + e.stop_to, text, size);
        e.stop_to += size;
        e.count();
    }
    e.added.notify_one();
    if (e.thread && !e.gone && wait_for_stderr(g_stop_waits_ns)) return;
    if (e.thread && !e.gone) return;  // (still at it, for a reader slower than the stop can wait for)
    const auto lock = stop_lock(e.mutex);
    if (lock.owns_lock() && !e.writing) write_here(e, write_stderr_in_time);
}

// The build's line (set_build), if there is one, to `out`.
void put_build(std::FILE* out) {
    if (!out || !g_build[0]) return;
    std::fputs(g_build, out);
    std::fputc('\n', out);
    std::fflush(out);
}

// ---- log() lines written by a thread of their own ----
// A line's write (and its flush, to the log file) can take seconds when the disk is busy: Windows holds a
// writer back when too much is waiting to be written. Written by the thread that
// said it, the RSX's thread stalled about 3 s at each 600th flip's "flip <n>" line, and the sound's thread woke 3 s late
// after one of its "sound:" lines, with another program writing to the same disk. So log() hands the line over and goes
// on; a thread of the log's own writes them, in order. Whatever ends the process waits for them first: flush_log (the
// game's exit), the atexit handler, and fatal and crash_line, which write the waiting lines before their own.
struct Queue {
    std::mutex mutex;
    std::condition_variable added, emptied;
    std::deque<std::string> lines;
    bool writing = false;  // (a batch taken off `lines`, being written)
    size_t filed = 0;      // of the first lines: a stop has written them to the file, and couldn't hand them on
    // What the writes cost (log_write_report): the slowest, and how many took over 100 ms.
    std::atomic<uint64_t> written{0}, slow{0}, worst_ns{0};
};
constexpr size_t kMostWaiting = 8192;  // past this many lines waiting, a caller waits for room (a flood can't grow without end)
Queue& queue() {
    static Queue* q = new Queue;  // (never destroyed: the writer runs until the process ends)
    return *q;
}
// To the file, and then on to stderr, the log's mutex held (so both have the same order). The first `filed` are in the file.
void write_batch_locked(std::deque<std::string>& lines, size_t filed) {
    if (g_log) {
        for (size_t i = filed; i < lines.size(); ++i) std::fputs(lines[i].c_str(), g_log);
        std::fflush(g_log);
    }
    for (std::string& line : lines) say_on_stderr(std::move(line));
}
// A stop's: the waiting lines written before its own, the log's mutex held. Nothing is allocated, freed or waited for long.
void write_waiting_locked() {
    Queue& q = queue();
    Echo& e = echo();
    const auto lock = stop_lock(q.mutex);
    if (!lock.owns_lock() || q.lines.empty()) return;
    if (g_log) {
        for (; q.filed < q.lines.size(); ++q.filed) std::fputs(q.lines[q.filed].c_str(), g_log);
        std::fflush(g_log);
    }
    const auto handing = stop_lock(e.mutex);
    if (!handing.owns_lock() || !e.late.empty()) return;  // (the log's own thread hands them on, if it still gets to it)
    e.late.swap(q.lines);
    q.filed = 0;
    e.count();
}
// The log file is this stop's, from now until the process ends (let go of, another thread's lines came between the report's, or
// its slow write kept the next ones out). Waited for by the first lines, for as long as the stop has for it: a disk busy with
// another program has taken some 3 s for one write. What was said without it is kept, and written as it is had.
char g_unfiled[16384];
size_t g_unfiled_size = 0;
thread_local bool t_has_log = false;
bool stop_has_log() {
    if (t_has_log) return true;
    std::unique_lock lock(log_mutex(), std::try_to_lock);
    while (!lock.owns_lock() && stop_waits(g_stop_log_waits_ns)) (void)lock.try_lock();
    if (!lock.owns_lock()) return false;
    lock.release();
    write_waiting_locked();  // (what was said before, first)
    if (g_log && g_unfiled_size) std::fwrite(g_unfiled, 1, g_unfiled_size, g_log), std::fflush(g_log);
    g_unfiled_size = 0;
    return t_has_log = true;
}
// A stop's line, cut to what the stack holds.
struct StopLine {
    char text[2048];
    size_t size = 0;
    StopLine(const char* prefix, const char* format, std::va_list arguments) {
        const size_t prefix_size = std::strlen(prefix);
        std::memcpy(text, prefix, prefix_size);
        const size_t room = sizeof text - prefix_size - 1;
        const int formatted = std::vsnprintf(text + prefix_size, room, format, arguments);
        size = prefix_size + (formatted < 0 ? 0 : std::min(static_cast<size_t>(formatted), room - 1));
        text[size++] = '\n';
    }
};
// To the log file, whole; where that can't be had yet, as cut, for when it is.
void file_stop_line(const StopLine& line, const char* prefix, const char* format, std::va_list arguments) {
    if (!stop_has_log()) {
        if (sizeof g_unfiled - g_unfiled_size >= line.size) std::memcpy(g_unfiled + g_unfiled_size, line.text, line.size), g_unfiled_size += line.size;
        return;
    }
    if (!g_log) return;
    std::fputs(prefix, g_log);
    std::vfprintf(g_log, format, arguments);
    std::fputc('\n', g_log);
    std::fflush(g_log);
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
        size_t filed = 0;
        {
            // (The lines are taken only with the log's mutex held: taken before it, a fatal that got it in between found the
            // queue empty and ended the process, and the lines said just before the stop were in no log.)
            const std::lock_guard lock(log_mutex());
            {
                const std::lock_guard taking(q.mutex);
                batch.swap(q.lines);
                filed = std::exchange(q.filed, 0);
                q.writing = true;
                q.emptied.notify_all();  // (room again, for a caller waiting on a full queue)
            }
            write_batch_locked(batch, filed);
        }
        const auto took = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        echo_without_thread();
        q.written += batch.size();
        if (took > 100'000'000) ++q.slow;
        if (took > q.worst_ns.load()) q.worst_ns = took;
        batch.clear();
    }
}
// Every line said so far is in the log file, and on its way to stderr.
void flush_queue() {
    if (t_has_log) {  // (the game ended itself with an error: reported, and the end goes on. The log's own thread can't write now)
        write_waiting_locked();
        echo().added.notify_one();
        return;
    }
    Queue& q = queue();
    std::unique_lock lock(q.mutex);
    q.emptied.wait_for(lock, std::chrono::seconds(10), [&] { return q.lines.empty() && !q.writing; });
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
        {
            const std::lock_guard lock(log_mutex());
            if (g_log) std::fputs(line.c_str(), g_log), std::fflush(g_log);
            say_on_stderr(std::move(line));
        }
        echo_without_thread();
        return;
    }
    Queue& q = queue();
    std::unique_lock lock(q.mutex);
    if (q.lines.size() >= kMostWaiting) q.emptied.wait(lock, [&] { return q.lines.size() < kMostWaiting; });
    q.lines.push_back(std::move(line));
    q.added.notify_one();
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
    flush_queue();  // (the lines said before it go to the console alone, as before)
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
    flush_queue();
    std::atomic<int64_t> most{10'000'000'000};
    (void)wait_for_stderr(most);
    echo_without_thread();
}

void log_write_report() {
    const Queue& q = queue();
    log("the log: %llu lines written by its own thread; the slowest write took %.1f ms, %llu over 100 ms (each would have held the thread that said it)",
        static_cast<unsigned long long>(q.written.load()), static_cast<double>(q.worst_ns.load()) / 1e6, static_cast<unsigned long long>(q.slow.load()));
}

void crash_line(const char* format, ...) {
    std::va_list arguments, copy;
    va_start(arguments, format);
    va_copy(copy, arguments);
    const StopLine line("", format, copy);
    va_end(copy);
    if (stop_has_log()) write_waiting_locked();  // (what other threads said since)
    file_stop_line(line, "", format, arguments);
    va_end(arguments);
    stop_on_stderr(line.text, line.size);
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
        for (int i = 0; i < 200 || g_box_up.load(std::memory_order_relaxed); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // (The first never finished. Not by the C library's way, where the system calls each library first, under a lock that the
        // stuck one may hold.)
#if defined(_WIN32)
        TerminateProcess(GetCurrentProcess(), 70);
#endif
        std::_Exit(70);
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
    // All of it to the log file before any of it to stderr. (The file's lock stays held until the exit: let go, a second thread
    // stopping at the same moment wrote a second "stopped:" block after the first. It now waits until the process ends.)
#if defined(QILIN_IOS)
    if (g_build[0] && length >= 0 && static_cast<std::size_t>(length) < sizeof text)
        std::snprintf(text + length, sizeof text - static_cast<std::size_t>(length), "\n\n%s", g_build);
#endif
    va_copy(copy, arguments);
    const StopLine line("stopped: ", format, copy);
    va_end(copy);
    if (stop_has_log()) put_build(g_log);
    file_stop_line(line, "stopped: ", format, arguments);
    va_end(arguments);
    if (char build[sizeof g_build + 1]; g_build[0]) stop_on_stderr(build, static_cast<size_t>(std::snprintf(build, sizeof build, "%s\n", g_build)));
    stop_on_stderr(line.text, line.size);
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
