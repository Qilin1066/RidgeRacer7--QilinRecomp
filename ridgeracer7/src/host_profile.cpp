// RR7_PROFILE's host threads (machine.hpp): the RSX's thread and the renderer's workers, sampled as the guest's are, but
// by their host call stacks: every millisecond a thread is stopped for a moment, its stack walked, and the functions on
// it counted. The report names each thread's commonest functions, by its own time (the function it was in) and by the
// time under it (anywhere on the stack): where its frame goes, our code's or the driver's.
//
// The threads SPURS tasks run on are sampled only while they run one, and their samples are the task's program's, whichever
// thread it ran on: the report names each program's functions, and its hottest places (64 bytes of code each), which tell
// a function's loops apart where the lifted code has no symbols.
//
// Windows on x64 only, where the system unwinds a stopped thread's stack itself (elsewhere the threads are not sampled).
// Names come from the program's symbols (DbgHelp, at the report): built with RR7_HOST_SYMBOLS (CMakeLists.txt) they are
// every function's; without, a function is its module and offset.
//
// RR7_PROFILE_GUEST=1, with RR7_PROFILE: the game's threads as well (kernel.cpp samples those by the system call or the last
// instruction to touch memory, which names a function only in code lifted with --pc). Samples in the system are left out of
// theirs, only counted, so that the shares are of what the thread did while it ran.
//
// RR7_PROFILE=1 samples the whole run; RR7_PROFILE=<first flip>-<last flip> only between those flips (as RR7_TRACE).

#include "machine.hpp"

#include "qilin/rt/report.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define RR7_HOST_PROFILE 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace rr7 {

namespace {

std::atomic<uint64_t> g_flip{0};
uint64_t g_first = 0, g_last = UINT64_MAX;  // the flips sampled between (RR7_PROFILE=<first>-<last>)

bool asked() {
    static const bool on = [] {
        const char* const v = std::getenv("RR7_PROFILE");
        // (Unset, empty or 0: off; 0 turned it on.)
        if (!v || !*v || std::strcmp(v, "0") == 0) return false;
        if (std::strcmp(v, "1") == 0) return true;
        const std::string_view range(v);
        const auto dash = range.find('-');
        const auto parse = [](std::string_view text, uint64_t& n) {
            const auto end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, n);
            return result.ec == std::errc{} && result.ptr == end;
        };
        if (dash != range.npos && parse(range.substr(0, dash), g_first) && parse(range.substr(dash + 1), g_last) && g_first <= g_last)
            return true;
        std::fprintf(stderr, "RR7_PROFILE=%s: use 1 or <first>-<last> with the first flip no greater than the last. Profiling is disabled.\n", v);
        return false;
    }();
    return on;
}

#ifdef RR7_HOST_PROFILE

constexpr int kDepth = 48;

struct Samples {
    uint64_t count = 0;
    std::unordered_map<uint64_t, uint64_t> self;   // by address: the function it was in
    std::unordered_map<uint64_t, uint64_t> under;  // by address: a function on its stack (each address once a sample)
    std::unordered_map<uint64_t, uint64_t> from;   // by address: where the function it was in was called from
};
struct HostThread {
    std::string name;
    HANDLE handle;
    const std::atomic<const char*>* work = nullptr;  // a thread that runs named work (profile_work_thread): what, null when none
    Samples samples;                                 // (not used by those)
    bool guest = false;                              // one of the game's (RR7_PROFILE_GUEST)
    uint64_t in_system = 0;                          // a game's thread's samples in the system, not among `samples`
    // Its processor time and the wall clock at its first sample in the window and at its last (100 ns units): how much of
    // a core it took, whatever its samples say (a sample finds a thread in a wait as readily as at work).
    uint64_t cpu_first = 0, cpu_last = 0, wall_first = 0, wall_last = 0;
};

std::mutex g_mutex;
std::deque<HostThread> g_threads;
std::map<std::string, Samples> g_work;  // the named work's, by its name
std::once_flag g_started;
thread_local HostThread* t_sampled = nullptr;  // the calling thread's, where it is one of the game's

// The return addresses on a stopped thread's stack, the innermost first (no memory is allocated: the thread may hold the
// heap's lock).
int walk(HANDLE thread, uint64_t (&pcs)[kDepth]) {
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(thread, &c)) return 0;
    int n = 0;
    while (n < kDepth && c.Rip) {
        pcs[n++] = c.Rip;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
        if (!entry) {
            if (n > 1) break;  // (only the innermost may be a leaf function without unwinding data: past it, the walk is lost)
            c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
            c.Rsp += 8;
            continue;
        }
        PVOID handler_data = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, entry, &c, &handler_data, &frame, nullptr);
    }
    return n;
}

void count(Samples& s, const uint64_t (&pcs)[kDepth], int n) {
    ++s.count;
    ++s.self[pcs[0]];
    if (n > 1) ++s.from[pcs[1] - 1];
    for (int i = 0; i < n; ++i) {
        const uint64_t pc = i ? pcs[i] - 1 : pcs[i];  // (a return address is past its call)
        bool again = false;
        for (int j = 0; j < i && !again; ++j) again = pcs[j] == pcs[i];
        if (!again) ++s.under[pc];
    }
}

// Whether an address is in ntdll, where a thread that waits is.
bool in_ntdll(uint64_t pc) {
    static const MODULEINFO m = [] {
        MODULEINFO info{};
        if (!GetModuleInformation(GetCurrentProcess(), GetModuleHandleA("ntdll.dll"), &info, sizeof info)) info = {};
        return info;
    }();
    const auto base = reinterpret_cast<uint64_t>(m.lpBaseOfDll);
    return pc >= base && pc - base < m.SizeOfImage;
}

void sample() {
    in_ntdll(0);  // (looked up before any thread is stopped)
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const uint64_t flip = g_flip.load(std::memory_order_relaxed);
        if (flip < g_first || flip > g_last) continue;
        const std::lock_guard lock(g_mutex);
        for (HostThread& t : g_threads) {
            if (!t.handle) continue;  // (it has ended)
            uint64_t pcs[kDepth];
            if (t.work && !t.work->load(std::memory_order_relaxed)) continue;  // (idle: not stopped for nothing)
            if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) continue;
            const int n = walk(t.handle, pcs);
            const char* const work = t.work ? t.work->load(std::memory_order_relaxed) : nullptr;  // (while it is stopped)
            ResumeThread(t.handle);
            if (!n) continue;
            if (t.work) {
                if (work) count(g_work[work], pcs, n);
                continue;
            }
            FILETIME created, ended, kernel, user, now;
            if (GetThreadTimes(t.handle, &created, &ended, &kernel, &user)) {
                GetSystemTimeAsFileTime(&now);
                const auto ticks = [](const FILETIME& f) { return (uint64_t{f.dwHighDateTime} << 32) | f.dwLowDateTime; };
                t.cpu_last = ticks(kernel) + ticks(user), t.wall_last = ticks(now);
                if (!t.samples.count && !t.in_system) t.cpu_first = t.cpu_last, t.wall_first = t.wall_last;
            }
            if (t.guest && in_ntdll(pcs[0])) {
                ++t.in_system;
                continue;
            }
            count(t.samples, pcs, n);
        }
    }
}

// The start of the function an address is in, from its unwinding data (0 if it has none). A function split into pieces has
// data for each, those after the first chained to it: the first piece's start.
uint64_t function_start(uint64_t pc) {
    DWORD64 base = 0;
    const RUNTIME_FUNCTION* entry = RtlLookupFunctionEntry(pc, &base, nullptr);
    if (!entry) return 0;
    constexpr uint8_t kChained = 4;  // (UNW_FLAG_CHAININFO, in the upper five bits of the data's first byte)
    for (int most = 0; most < 32; ++most) {
        const auto* const data = reinterpret_cast<const uint8_t*>(base + entry->UnwindData);
        if (!((data[0] >> 3) & kChained)) break;
        // (After its codes, two bytes each and an even number of them.)
        entry = reinterpret_cast<const RUNTIME_FUNCTION*>(data + 4 + 2 * ((data[2] + 1u) & ~1u));
    }
    return base + entry->BeginAddress;
}

// A function's name by an address in it: its symbol, or its module and the offset there.
std::string name_of(uint64_t pc) {
    static const bool symbols = [] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }();
    char buffer[sizeof(SYMBOL_INFO) + 512];
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO), symbol->MaxNameLen = 511;
    DWORD64 offset = 0;
    char module_path[MAX_PATH] = "?";
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(pc), &module))
        GetModuleFileNameA(module, module_path, MAX_PATH);
    const char* module_name = std::max(std::strrchr(module_path, '\\'), std::strrchr(module_path, '/'));
    module_name = module_name ? module_name + 1 : module_path;
    // The symbol only if the address is within it: past its size it is the nearest name before code that has none of its
    // own (the lifted code is built without symbols). A public symbol has no size: taken within 64 KiB.
    if (symbols && SymFromAddr(GetCurrentProcess(), pc, &offset, symbol)) {
        if (symbol->Size ? offset < symbol->Size : offset < 0x10000) return std::string(module_name) + "!" + symbol->Name;
    }
    char s[MAX_PATH + 32];
    std::snprintf(s, sizeof s, "%s+%llx", module_name, static_cast<unsigned long long>(pc - reinterpret_cast<uint64_t>(module)));
    // (Without symbols, the function's start, so a function's addresses count together.)
    if (const uint64_t start = function_start(pc))
        std::snprintf(s, sizeof s, "%s+%llx", module_name, static_cast<unsigned long long>(start - reinterpret_cast<uint64_t>(module)));
    return s;
}

// The source line an address is from, after its function's name ("" without symbols for it).
std::string line_of(uint64_t pc) {
    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof line;
    DWORD displacement = 0;
    name_of(pc);  // (symbols loaded)
    if (!SymGetLineFromAddr64(GetCurrentProcess(), pc, &displacement, &line) || !line.FileName) return name_of(pc);
    const char* file = std::max(std::strrchr(line.FileName, '\\'), std::strrchr(line.FileName, '/'));
    char s[64];
    std::snprintf(s, sizeof s, " %s:%lu", file ? file + 1 : line.FileName, static_cast<unsigned long>(line.LineNumber));
    return name_of(pc) + s;
}

void report(const char* what, const std::unordered_map<uint64_t, uint64_t>& by_address, uint64_t samples, size_t most, bool lines = false) {
    std::map<std::string, uint64_t> by_name;
    for (const auto& [pc, n] : by_address) by_name[lines ? line_of(pc) : name_of(pc)] += n;
    std::vector<std::pair<std::string, uint64_t>> top(by_name.begin(), by_name.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t i = 0; i < top.size() && i < most; ++i)
        qilin::rt::log("profile:   %s %5.1f%% %s", what, 100.0 * static_cast<double>(top[i].second) / static_cast<double>(samples), top[i].first.c_str());
}

// The hottest 64 bytes of code, each with the function it is in: a loop shows as the few that hold it.
void report_places(const Samples& s, size_t most) {
    std::unordered_map<uint64_t, uint64_t> by_place;
    for (const auto& [pc, n] : s.self) by_place[pc & ~uint64_t{63}] += n;
    std::vector<std::pair<uint64_t, uint64_t>> top(by_place.begin(), by_place.end());
    std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    for (size_t i = 0; i < top.size() && i < most; ++i) {
        const uint64_t place = top[i].first, middle = place + 32, start = function_start(middle);
        qilin::rt::log("profile:   place %5.1f%% %s, %lld bytes in", 100.0 * static_cast<double>(top[i].second) / static_cast<double>(s.count), name_of(middle).c_str(),
                       start ? static_cast<long long>(place) - static_cast<long long>(start) : 0ll);
    }
}

// How much of its samples found it in a system call: waiting, mostly.
double in_system(const Samples& s) {
    const HMODULE system[] = {GetModuleHandleA("ntdll.dll"), GetModuleHandleA("win32u.dll")};
    uint64_t n = 0;
    for (const auto& [pc, times] : s.self) {
        HMODULE module = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(pc), &module) && module &&
            std::ranges::find(system, module) != std::end(system))
            n += times;
    }
    return 100.0 * static_cast<double>(n) / static_cast<double>(s.count);
}

void report(const Samples& s) {
    report("own  ", s.self, s.count, 30);
    report("under", s.under, s.count, 40);
    // RR7_PROFILE_LINES: by source line too (its own time, and the calls a line makes).
    if (std::getenv("RR7_PROFILE_LINES")) {
        report("line ", s.self, s.count, 60, true);
        report("calls", s.under, s.count, 80, true);
        report("from ", s.from, s.count, 40, true);  // (the line that called where it was: an inlined operation's out-of-line part's caller)
    }
}

// The calling thread among those sampled.
void add_thread(const char* name, const std::atomic<const char*>* work, bool guest = false) {
    HANDLE handle = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return;
    {
        const std::lock_guard lock(g_mutex);
        HostThread& t = g_threads.emplace_back();
        t.name = name, t.handle = handle, t.work = work, t.guest = guest;
        if (guest) t_sampled = &t;
    }
    std::call_once(g_started, [] { std::thread(sample).detach(); });
}

#endif

}  // namespace

void profile_host_thread([[maybe_unused]] const char* name) {
    if (!asked()) return;
#ifdef RR7_HOST_PROFILE
    add_thread(name, nullptr);
#endif
}

void profile_guest_thread([[maybe_unused]] uint32_t id) {
    static const bool wanted = [] {
        const char* const v = std::getenv("RR7_PROFILE_GUEST");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    if (!wanted || !asked()) return;
#ifdef RR7_HOST_PROFILE
    char name[32];
    std::snprintf(name, sizeof name, "of the game's %08x", static_cast<unsigned>(id));
    add_thread(name, nullptr, true);
#endif
}

void profile_guest_thread_ends() {
#ifdef RR7_HOST_PROFILE
    if (!t_sampled) return;
    // (With the lock held the sampler isn't in this thread's stack, which is gone soon after: it walked one that was, and
    // the run ended with a fault.)
    const std::lock_guard lock(g_mutex);
    CloseHandle(t_sampled->handle);
    t_sampled->handle = nullptr, t_sampled = nullptr;
#endif
}

void profile_work_thread([[maybe_unused]] const std::atomic<const char*>& work) {
    if (!asked()) return;
#ifdef RR7_HOST_PROFILE
    add_thread("", &work);
#endif
}

uint64_t process_page_faults() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof counters;
    return GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters) ? counters.PageFaultCount : 0;
#else
    rusage usage{};
    return getrusage(RUSAGE_SELF, &usage) == 0 ? static_cast<uint64_t>(usage.ru_minflt) + static_cast<uint64_t>(usage.ru_majflt) : 0;
#endif
}

std::string host_place([[maybe_unused]] uintptr_t pc) {
#ifdef RR7_HOST_PROFILE
    return line_of(pc);
#else
    return {};
#endif
}

void profile_flip(uint64_t flip) { g_flip.store(flip, std::memory_order_relaxed); }

bool profile_asked() { return asked(); }

bool profile_in_window() {
    const uint64_t flip = g_flip.load(std::memory_order_relaxed);
    return flip >= g_first && flip <= g_last;
}

void host_profile_report() {
#ifdef RR7_HOST_PROFILE
    if (!asked()) return;
    const std::lock_guard lock(g_mutex);
    for (const HostThread& t : g_threads) {
        if (t.work || t.samples.count < 100) continue;
        const double core = t.wall_last > t.wall_first ? 100.0 * static_cast<double>(t.cpu_last - t.cpu_first) / static_cast<double>(t.wall_last - t.wall_first) : 0.0;
        if (t.guest) {
            qilin::rt::log("profile: host thread %s, %llu samples running and %llu in the system, %.0f%% of a core; of those running, by its own time, then by the time under each:",
                           t.name.c_str(), static_cast<unsigned long long>(t.samples.count), static_cast<unsigned long long>(t.in_system), core);
            report(t.samples);
            continue;
        }
        qilin::rt::log("profile: host thread %s, %llu samples, %.0f%% of a core, %.0f%% of the samples in the system (waits, mostly); by its own time, then by the time under each:", t.name.c_str(),
                       static_cast<unsigned long long>(t.samples.count), core, in_system(t.samples));
        report(t.samples);
        if (t.name.starts_with("SPU")) report_places(t.samples, 24);  // (lifted code: no symbols)
    }
    std::vector<std::pair<const std::string*, const Samples*>> work;
    for (const auto& [name, samples] : g_work) work.emplace_back(&name, &samples);
    std::ranges::sort(work, [](const auto& a, const auto& b) { return a.second->count > b.second->count; });
    for (const auto& [name, samples] : work) {
        if (samples->count < 50) continue;
        qilin::rt::log("profile: SPU task %s, %llu samples on all its threads, %.0f%% of them in the system (waits, mostly); by its own time, then by the time under each, then its hottest places:",
                       name->c_str(), static_cast<unsigned long long>(samples->count), in_system(*samples));
        report(*samples);
        report_places(*samples, 24);
    }
#endif
}

}  // namespace rr7
