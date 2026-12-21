// RR7_TRACE (trace.hpp says what it records): the start, the window of flips, and the file.
#include "trace.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <time.h>
#endif

#include "machine.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/rt/report.hpp"
#include "syscall_names.hpp"

namespace rr7::trace {

namespace {

uint64_t g_first = 0, g_last = 0;
bool g_written = false;  // under g_write_mutex
std::mutex g_write_mutex;
std::mutex g_names_mutex;
std::map<std::string, uint32_t> g_names;  // (numbered from 1)

bool decimal(std::string_view text, uint64_t& result) {
    if (text.empty()) return false;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result, 10);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

}  // namespace

void start() {
    const char* const asked = std::getenv("RR7_TRACE");
    if (!asked || !*asked) return;
    const std::string_view range(asked);
    const size_t dash = range.find('-');
    if (dash == range.npos || !decimal(range.substr(0, dash), g_first) ||
        !decimal(range.substr(dash + 1), g_last) || g_last <= g_first)
        qilin::rt::fatal("RR7_TRACE is <first flip>-<last flip>, the last after the first (it is \"%s\")", asked);
    const char* const events = std::getenv("RR7_TRACE_EVENTS");
    g_buffer.capacity = uint64_t{8} << 20;
    if (events && (!decimal(events, g_buffer.capacity) || g_buffer.capacity == 0 || g_buffer.capacity > SIZE_MAX / sizeof(Event)))
        qilin::rt::fatal("RR7_TRACE_EVENTS must be a positive event count in range (it is \"%s\")", events);
    try {
        g_buffer.events = new Event[static_cast<size_t>(g_buffer.capacity)];
    } catch (const std::bad_alloc&) {
        qilin::rt::fatal("trace: cannot allocate %llu events", static_cast<unsigned long long>(g_buffer.capacity));
    }
    g_buffer.start = std::chrono::steady_clock::now();
    qilin::rt::log("trace: flips %llu to %llu, at most %llu events, to trace.bin", static_cast<unsigned long long>(g_first), static_cast<unsigned long long>(g_last),
                   static_cast<unsigned long long>(g_buffer.capacity));
}

void at_flip(uint64_t flip) {
    if (!g_buffer.events) return;
    if (flip >= g_first && flip <= g_last && g_buffer.state.load(std::memory_order_relaxed) == State::waiting) {
        auto waiting = State::waiting;
        g_buffer.state.compare_exchange_strong(waiting, State::recording);
    }
    note(Kind::Flip, static_cast<uint32_t>(flip >> 32), static_cast<uint32_t>(flip));
}

void finish_flip(uint64_t flip) {
    if (g_buffer.events && flip == g_last) write();
}

uint64_t thread_cpu_ns() {
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    const auto ticks = [](const FILETIME& f) { return (uint64_t{f.dwHighDateTime} << 32) | f.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000u + static_cast<uint64_t>(t.tv_nsec);
#endif
}

uint32_t name(const char* text) {
    const std::lock_guard lock(g_names_mutex);
    return g_names.try_emplace(text, static_cast<uint32_t>(g_names.size() + 1)).first->second;
}

void write() {
    if (!g_buffer.events) return;
    const std::lock_guard output(g_write_mutex);
    if (g_written) return;
    stop_recording();
    const uint64_t taken = g_buffer.next.load();
    const uint64_t count = std::min(taken, g_buffer.capacity);
    // The names: the calls' (space 0: a system call's number, or kImport | an import's index) and the table's (space 1).
    struct Named {
        uint32_t space, key;
        std::string text;
    };
    std::vector<Named> named;
    std::set<uint32_t> calls;
    for (uint64_t i = 0; i < count; ++i)
        if (g_buffer.events[i].kind == Kind::Enter) calls.insert(g_buffer.events[i].key);
    for (const uint32_t key : calls) {
        if (key & kImport) {
            named.push_back({0, key, import_name(key & ~kImport)});
        } else {
            const qilin::SystemCallName* n = qilin::system_call_name(key);
            named.push_back({0, key, n ? std::string(n->name) : "system call " + std::to_string(key)});
        }
    }
    {
        const std::lock_guard lock(g_names_mutex);
        for (const auto& [text, number] : g_names) named.push_back({1, number, text});
    }
    g_written = qilin::host::cache_file::write_stream("trace.bin", [&](std::FILE* f) {
        const auto put32 = [f](uint32_t v) { return std::fwrite(&v, sizeof v, 1, f) == 1; };
        const auto put64 = [f](uint64_t v) { return std::fwrite(&v, sizeof v, 1, f) == 1; };
        if (std::fwrite("RR7TRACE", 1, 8, f) != 8 || !put32(1) || !put32(static_cast<uint32_t>(named.size())) ||
            !put64(count) || !put64(taken - count)) return false;
        for (const Named& n : named) {
            if (!put32(n.space) || !put32(n.key) || !put32(static_cast<uint32_t>(n.text.size())) ||
                std::fwrite(n.text.data(), 1, n.text.size(), f) != n.text.size()) return false;
        }
        return std::fwrite(g_buffer.events, sizeof(Event), static_cast<size_t>(count), f) == count;
    });
    if (!g_written) {
        qilin::rt::log("trace: trace.bin couldn't be written");
        return;
    }
    qilin::rt::log("trace: %llu events written to trace.bin (%llu lost to a full buffer)", static_cast<unsigned long long>(count),
                   static_cast<unsigned long long>(taken - count));
}

}  // namespace rr7::trace
