// RR7_TRACE (trace.hpp says what it records): the start, the window of flips, and the file.
#include "trace.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <time.h>
#endif

#include "machine.hpp"
#include "qilin/rt/report.hpp"
#include "syscall_names.hpp"

namespace rr7::trace {

namespace {

uint64_t g_first = 0, g_last = 0;
std::atomic<bool> g_written{false};
std::mutex g_names_mutex;
std::map<std::string, uint32_t> g_names;  // (numbered from 1)

}  // namespace

void start() {
    const char* const asked = std::getenv("RR7_TRACE");
    if (!asked || !*asked) return;
    char* end = nullptr;
    g_first = std::strtoull(asked, &end, 10);
    g_last = end && *end == '-' ? std::strtoull(end + 1, nullptr, 10) : 0;
    if (g_last <= g_first) qilin::rt::fatal("RR7_TRACE is <first flip>-<last flip>, the last after the first (it is \"%s\")", asked);
    const char* const events = std::getenv("RR7_TRACE_EVENTS");
    g_buffer.capacity = events ? std::strtoull(events, nullptr, 10) : uint64_t{8} << 20;
    g_buffer.events = new Event[g_buffer.capacity];  // (its pages are touched only as events fill it)
    g_buffer.start = std::chrono::steady_clock::now();
    qilin::rt::log("trace: flips %llu to %llu, at most %llu events, to trace.bin", static_cast<unsigned long long>(g_first), static_cast<unsigned long long>(g_last),
                   static_cast<unsigned long long>(g_buffer.capacity));
}

void at_flip(uint64_t flip) {
    if (!g_buffer.events) return;
    if (flip == g_first) g_buffer.on.store(true, std::memory_order_relaxed);
    note(Kind::Flip, 0, static_cast<uint32_t>(flip));
    if (flip == g_last) {
        g_buffer.on.store(false, std::memory_order_relaxed);
        // (On a thread of its own, a moment later: an event begun just before the stop is then in place.)
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            write();
        }).detach();
    }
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
    if (!g_buffer.events || g_written.exchange(true)) return;
    g_buffer.on.store(false, std::memory_order_relaxed);
    const uint64_t taken = g_buffer.next.load();
    const uint64_t count = std::min(taken, g_buffer.capacity);
    std::FILE* f = std::fopen("trace.bin", "wb");
    if (!f) {
        qilin::rt::log("trace: trace.bin couldn't be written");
        return;
    }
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
    const auto put32 = [f](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    const auto put64 = [f](uint64_t v) { std::fwrite(&v, 8, 1, f); };
    std::fwrite("RR7TRACE", 1, 8, f);
    put32(1);  // (the format's version)
    put32(static_cast<uint32_t>(named.size()));
    put64(count);
    put64(taken - count);  // (events lost to a full buffer)
    for (const Named& n : named) {
        put32(n.space), put32(n.key), put32(static_cast<uint32_t>(n.text.size()));
        std::fwrite(n.text.data(), 1, n.text.size(), f);
    }
    std::fwrite(g_buffer.events, sizeof(Event), count, f);
    std::fclose(f);
    qilin::rt::log("trace: %llu events written to trace.bin (%llu lost to a full buffer)", static_cast<unsigned long long>(count),
                   static_cast<unsigned long long>(taken - count));
}

}  // namespace rr7::trace
