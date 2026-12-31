// When the host stops the process for a bad memory access (or anything
// else it would otherwise end silently for), say so: which guest address
// was touched, on which guest thread, and through which lifted functions
// the thread got there. Then stop, as for every other unknown. The report
// goes where every other message does: the console and ridgeracer7.log
// (on Windows the console closes with the game, so the file is what is
// left to read). An exception nothing caught (std::terminate) is reported
// the same way.
// Each report line is flushed as it is written. Exit without flushing other
// streams, which may be blocked in the thread that was interrupted.
//
// The functions are found from the host's return addresses: a lifted
// function is host code, so the table of lifted functions, sorted by host
// address, names the function each return address is in.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "gcm.hpp"
#include "guest_thread.hpp"
#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/host/writes_under_way.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "stop_state.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define QILIN_HAS_BACKTRACE 1
#endif
#endif

namespace rr7 {

namespace {

struct HostFunction {
    uintptr_t host;
    uint32_t guest;
};
std::vector<HostFunction> g_by_host;  // sorted by host address
std::vector<uint32_t> g_starts;       // the lifted functions' guest addresses, sorted
uintptr_t g_guest_base = 0;
bool g_installed = false;

// RR7_WATCH_WRITES=<guest address, hex> (a development aid): the page holding it is made read-only; each write there
// faults, is remembered (the guest thread, and the last of its instructions to touch memory) and let through, and a
// watcher thread makes the page read-only again each millisecond, logging who wrote last whenever the word at the
// address goes from non-zero to zero.
std::atomic<bool> g_watching{false};
uint32_t g_watch_address = 0;
std::atomic<uint64_t> g_last_writer{0};  // thread << 32 | instruction

// Guest pages [from, to) made read-only (true) or readable and writable; false if the host refused (not committed).
bool protect_read_only(uint64_t from, uint64_t to, bool read_only);

bool watch_fault(uint32_t guest) {
    if (!g_watching.load(std::memory_order_relaxed)) return false;
    const uint32_t page = guest_page_size();
    if (guest / page != g_watch_address / page) return false;
    const uint64_t from = uint64_t{guest} / page * page;
    if (!protect_read_only(from, from + page, false)) return false;
    const Cpu* cpu = current_cpu();
    g_last_writer = uint64_t{current_thread()} << 32 | (cpu ? cpu->pc : 0u);
    return true;
}

void start_write_watch() {
    const char* text = std::getenv("RR7_WATCH_WRITES");
    if (!text) return;
    std::string_view address(text);
    if (address.starts_with("0x") || address.starts_with("0X")) address.remove_prefix(2);
    const auto end = address.data() + address.size();
    const auto parsed = std::from_chars(address.data(), end, g_watch_address, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        qilin::rt::fatal("RR7_WATCH_WRITES requires a 32-bit hexadecimal address. Received \"%s\".", text);
    const uint32_t page = guest_page_size();
    if (g_watch_address % page > page - sizeof(uint32_t))
        qilin::rt::fatal("RR7_WATCH_WRITES requires the word at %08x to fit in one guest page.", g_watch_address);
    g_watching = true;
    std::thread([page] {
        const uint64_t from = uint64_t{g_watch_address} / page * page;
        // (Not before the RSX's memory is set up: the page isn't the game's until then.)
        while (rsx_setup().io_size == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint32_t last = 0, writes_seen = 0;
        uint64_t last_writer = 0;
        for (;;) {
            if (!protect_read_only(from, from + page, true)) {
                g_watching = false;
                qilin::rt::log("(watch) the host could not protect the page at %08x", g_watch_address);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const uint32_t now = load32(g_watch_address);
            const uint64_t writer = g_last_writer.load();
            if (writer != last_writer && writes_seen < 40) {
                ++writes_seen;
                qilin::rt::log("(watch) %08x is %08x; written last by thread %08x, its instruction at %08x", g_watch_address, now, static_cast<uint32_t>(writer >> 32),
                               static_cast<uint32_t>(writer));
            }
            last_writer = writer;
            if (last != 0 && now == 0)
                qilin::rt::log("(watch) %08x became zero (was %08x); written last by thread %08x, its instruction at %08x", g_watch_address, last,
                               static_cast<uint32_t>(writer >> 32), static_cast<uint32_t>(writer));
            last = now;
        }
    }).detach();
}

// The guest address a host address is, if it is in the guest's memory.
bool to_guest(uintptr_t address, uint32_t& guest) {
    if (!g_guest_base || address < g_guest_base || address - g_guest_base >= (uint64_t{1} << 32)) return false;
    guest = static_cast<uint32_t>(address - g_guest_base);
    return true;
}

std::string module_place(uintptr_t address);  // (below: "game.exe+0x1234")
// Prints the lifted functions these host addresses are in, innermost first (each line to the console and the log:
// report.hpp's crash_line).
void print_guest_stack(const uintptr_t* frames, size_t count) {
    if (const Cpu* cpu = current_cpu(); cpu && cpu->pc) {
        qilin::rt::crash_line("  the last of the game's instructions to touch memory was at %08x", cpu->pc);
        // (The registers are as the lifted code last wrote them back: current only in code lifted with --registers.)
        for (unsigned i = 0; i < 32; i += 4)
            qilin::rt::crash_line("  r%-2u %016llx  r%-2u %016llx  r%-2u %016llx  r%-2u %016llx", i, static_cast<unsigned long long>(cpu->r[i]), i + 1,
                         static_cast<unsigned long long>(cpu->r[i + 1]), i + 2, static_cast<unsigned long long>(cpu->r[i + 2]), i + 3, static_cast<unsigned long long>(cpu->r[i + 3]));
    }
    // A development aid: RR7_DUMP=<address>[,<address>...] in hex prints 96 bytes of guest memory at each.
    if (const char* list = std::getenv("RR7_DUMP")) {
        while (*list) {
            char* end = nullptr;
            const uint32_t at = static_cast<uint32_t>(std::strtoul(list, &end, 16));
            if (end == list) break;
            std::string line;
            char byte[4];
            for (uint32_t i = 0; i < 96; ++i) {
                std::snprintf(byte, sizeof byte, "%s%02x", i % 4 == 0 ? " " : "", guest_memory()[at + i]);
                line += byte;
            }
            qilin::rt::crash_line("  memory at %08x:%s", at, line.c_str());
            list = *end == ',' ? end + 1 : end;
        }
    }
    PastCall past[16];
    const size_t calls = past_calls(past, 16);
    for (size_t i = 0; i < calls; ++i) {
        if (past[i].what) qilin::rt::crash_line("  %s it called %s (from %08x)", i ? "before that" : "its last call to the system:", past[i].what, past[i].from);
        else qilin::rt::crash_line("  %s system call %u (at %08x)", i ? "before that" : "its last call to the system:", past[i].number, past[i].from);
    }
    // (Before the game's code is known, report_uncaught's case, only the runtime's own functions can be named.)
    const uintptr_t first = g_by_host.empty() ? 0 : g_by_host.front().host, last = g_by_host.empty() ? 0 : g_by_host.back().host + 0x100000;
    size_t shown = 0;
    for (size_t i = 0; i < count && shown < 24; ++i) {
        if (frames[i] < first || frames[i] >= last) continue;
        auto it = std::upper_bound(g_by_host.begin(), g_by_host.end(), frames[i], [](uintptr_t a, const HostFunction& f) { return a < f.host; });
        if (it == g_by_host.begin()) continue;
        --it;
        qilin::rt::crash_line("  %s the game's function %08x", shown == 0 ? "in" : "called from", it->guest);
        ++shown;
    }
    if (shown == 0) {
        qilin::rt::crash_line("  (not in the game's code: in the runtime's own)");
        // (Its functions, where the program has symbols for them.)
        for (size_t i = 0; i < count && i < 12; ++i)
        {
            const std::string place = host_place(frames[i]);
            qilin::rt::crash_line("  %s %s%s%s", i ? "called from" : "in", module_place(frames[i]).c_str(), place.empty() ? "" : ": ", place.c_str());
        }
    }
}

// One report at a time, whole (report.hpp's begin_stop). Something going wrong inside the report ends the process at once:
// the report would only fail again.
void begin_report() {
    if (!qilin::rt::begin_stop()) return;
    std::fputs("(crashed again while reporting a crash)\n", stderr);
    std::_Exit(70);
}

// What the program knows of itself (stop_state.hpp), under the report's own lines.
void say_stop_state() {
    stop_state::report([](const char* line) { qilin::rt::crash_line("  %s", line); });
}

// What stopped the game, kept for the box shown at the end (report.hpp's show_stop).
char g_stop_reason[512] = "";
[[noreturn]] void end_report() {
    say_stop_state();
    // (A save, the settings or a capture another thread is writing: two seconds at most, and never for this thread's own.)
    if (!qilin::host::settle_writes()) qilin::rt::crash_line("  (a file was still being written when the game ended)");
    qilin::rt::show_stop(g_stop_reason);
    std::_Exit(70);
}

// A host code address as module+offset ("ridgeracer7.exe+0x1a2b3c"): the modules load at another base each run, so the bare
// address was nothing a map file or a debugger could look up.
std::string module_place(uintptr_t address) {
    char text[384];
#if defined(_WIN32)
    HMODULE module = nullptr;
    char path[MAX_PATH];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) &&
        module && GetModuleFileNameA(module, path, sizeof path) > 0) {
        const char* name = path;
        for (const char* p = path; *p; ++p)
            if (*p == '\\' || *p == '/') name = p + 1;
        std::snprintf(text, sizeof text, "%s+0x%llx", name, static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
        return text;
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(address), &info) && info.dli_fname && info.dli_fbase) {
        const char* const slash = std::strrchr(info.dli_fname, '/');
        std::snprintf(text, sizeof text, "%s+0x%llx", slash ? slash + 1 : info.dli_fname,
                      static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(info.dli_fbase)));
        return text;
    }
#endif
    std::snprintf(text, sizeof text, "%p", reinterpret_cast<void*>(address));
    return text;
}

// The report's first lines: the build (report.hpp's build_line: a report pasted on its own says what produced it), then
// what stopped the game.
void describe(const char* what, uintptr_t address, bool has_address) {
    std::snprintf(g_stop_reason, sizeof g_stop_reason, "Ridge Racer 7 met a fault it couldn't go on from: %s.%s", what,
                  stop_state::computer_refused.load(std::memory_order_relaxed) ? " The computer had no memory left to give the game: close other programs, or let the system manage its page file." : "");
    if (const char* build = qilin::rt::build_line(); *build) qilin::rt::crash_line("%s", build);
    if (has_address && address >= g_guest_base && address - g_guest_base < (uint64_t{1} << 32))
        qilin::rt::crash_line("stopped: %s at guest address %08x, which is not memory the game has (thread %08x)", what, static_cast<uint32_t>(address - g_guest_base),
                     current_thread());
    else if (has_address && address >= g_guest_base && address - g_guest_base < (uint64_t{1} << 32) + 0x10000)
        // (The guard reserved past the 4 GiB, runtime/src/memory.cpp: an access that ran off the end of guest memory.)
        qilin::rt::crash_line("stopped: %s at %llu bytes past the end of the guest's 4 GiB of memory (thread %08x)", what,
                              static_cast<unsigned long long>(address - g_guest_base - (uint64_t{1} << 32)), current_thread());
    else if (has_address && g_guest_base && address < g_guest_base && g_guest_base - address <= 0x10000)
        // (The guard below it: an access through a null pointer with a negative displacement.)
        qilin::rt::crash_line("stopped: %s at %llu bytes before the start of the guest's memory (thread %08x)", what,
                              static_cast<unsigned long long>(g_guest_base - address), current_thread());
    else if (has_address)
        qilin::rt::crash_line("stopped: %s at host address %p, outside the guest's memory (thread %08x)", what, reinterpret_cast<void*>(address), current_thread());
    else
        qilin::rt::crash_line("stopped: %s (thread %08x)", what, current_thread());
}

#if defined(_WIN32)

// Before anything else sees an access violation: one on a page the renderer made unreadable (a surface still to be
// written back) is the renderer's to resolve, and the access is made again.
LONG WINAPI on_first_chance(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    uint32_t guest = 0;
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2 && record.ExceptionInformation[0] == 1 && spu_store_fault(static_cast<uintptr_t>(record.ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2 || !to_guest(static_cast<uintptr_t>(record.ExceptionInformation[1]), guest))
        return EXCEPTION_CONTINUE_SEARCH;
    if (record.ExceptionInformation[0] == 1 && watch_fault(guest)) return EXCEPTION_CONTINUE_EXECUTION;
    return renderer_fault(guest) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

// An MSVC C++ exception nothing caught (code E06D7363): this filter takes the place of the runtime library's, which would
// have called std::terminate, so it was reported as a bare code. Its record holds a magic number, the object thrown, its
// ThrowInfo and (64-bit) the module the ThrowInfo's offsets count from: the type's decorated name, and the message when it
// derives from std::exception without a virtual base.
bool cxx_exception([[maybe_unused]] const EXCEPTION_RECORD& r, [[maybe_unused]] char* out, [[maybe_unused]] size_t n) {
#if defined(_MSC_VER)
    if (r.ExceptionCode != 0xE06D7363u || r.NumberParameters < 4) return false;
    const ULONG_PTR magic = r.ExceptionInformation[0];
    if (magic != 0x19930520u && magic != 0x19930521u && magic != 0x19930522u) return false;
    const auto* object = reinterpret_cast<const char*>(r.ExceptionInformation[1]);
    const auto* info = reinterpret_cast<const int*>(r.ExceptionInformation[2]);
    const auto* image = reinterpret_cast<const char*>(r.ExceptionInformation[3]);
    if (!info || !image) return false;
    const auto* types = reinterpret_cast<const int*>(image + info[3]);  // ThrowInfo: attributes, unwind, forward, types
    const char* name = nullptr;
    const char* message = nullptr;
    for (int i = 0; i < types[0] && i < 64; ++i) {
        // CatchableType: properties, type, this-displacement (member, virtual base, its offset), size, copy.
        const auto* type = reinterpret_cast<const int*>(image + types[1 + i]);
        const char* decorated = image + type[1] + 2 * sizeof(void*);  // TypeDescriptor: vtable, spare, name
        if (!name) name = decorated;
        if (object && type[3] == -1 && std::strcmp(decorated, ".?AVexception@std@@") == 0)
            message = reinterpret_cast<const std::exception*>(object + type[2])->what();
    }
    if (!name) return false;
    char memory[160] = "";
    if (std::strstr(name, "bad_alloc")) qilin::rt::describe_memory(memory, sizeof memory);
    std::snprintf(out, n, "an exception nothing caught (%s)%s%s%s", name, message ? ": " : "", message ? message : "", memory);
    return true;
#else
    return false;
#endif
}

LONG WINAPI on_exception(EXCEPTION_POINTERS* info) {
    begin_report();
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    switch (record.ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
        describe(record.ExceptionInformation[0] == 1 ? "a write" : record.ExceptionInformation[0] == 8 ? "running code" : "a read",
                 static_cast<uintptr_t>(record.ExceptionInformation[1]), true);
        break;
    case EXCEPTION_STACK_OVERFLOW: describe("the host's stack is used up (the game's calls are too deep for it)", 0, false); break;
    case EXCEPTION_ILLEGAL_INSTRUCTION: describe("the host met an instruction it can't run", 0, false); break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: describe("a division by zero in host code", 0, false); break;
    case EXCEPTION_IN_PAGE_ERROR:
        describe("a page that couldn't be read in (the program's file or a mapped one, on a drive that went away?)", 0, false);
        break;
    default: {
        char what[640];
        if (!cxx_exception(record, what, sizeof what)) std::snprintf(what, sizeof what, "the host raised exception %08lx", static_cast<unsigned long>(record.ExceptionCode));
        describe(what, 0, false);
        break;
    }
    }
    // Walk the stack from where it happened.
    CONTEXT context = *info->ContextRecord;
    uintptr_t frames[256];
    size_t count = 0;
    while (count < std::size(frames)) {
#if defined(_M_ARM64)
        const DWORD64 pc = context.Pc;
#else
        const DWORD64 pc = context.Rip;
#endif
        if (!pc) break;
        frames[count++] = static_cast<uintptr_t>(pc);
        DWORD64 image = 0;
        const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(pc, &image, nullptr);
        if (!function) break;
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, pc, function, &context, &handler_data, &establisher, nullptr);
    }
    print_guest_stack(frames, count);
    end_report();
}

void report_from_here(const char* what);

// What Microsoft's C library does past the exception filter, each of which ended the program with no report: std::abort (a
// library's failed check) shows its own box or none and exits with code 3; an invalid argument to it (a closed file, a null
// format) and a pure virtual call end the program at once (a fast fail, which no exception filter sees).
void __cdecl on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    report_from_here("an invalid argument to the C library (a closed or null file, a null format, a size past a buffer)");
}
[[maybe_unused]] void __cdecl on_purecall() { report_from_here("a pure virtual function called (an object used while it was being made or destroyed)"); }

void install() {
    if (!AddVectoredExceptionHandler(1, on_first_chance)) qilin::rt::fatal("the host refused an exception handler");
    SetUnhandledExceptionFilter(on_exception);
    ULONG guarantee = 0x10000;  // room to report a used-up stack (this thread's; each guest thread's: guest_thread.cpp)
    SetThreadStackGuarantee(&guarantee);
}

// The host's return addresses from here, innermost first.
size_t capture_frames(uintptr_t* frames, size_t room) {
    void* raw[62];
    const USHORT count = RtlCaptureStackBackTrace(1, static_cast<DWORD>(std::min<size_t>(room, std::size(raw))), raw, nullptr);
    for (USHORT i = 0; i < count; ++i) frames[i] = reinterpret_cast<uintptr_t>(raw[i]);
    return count;
}

#else

// What si_code adds to the signal: for a fault on memory, whether nothing was mapped there or the mapping refused the
// access, which tells a stray pointer from a write to read-only data.
const char* signal_text(int signal, int code) {
    switch (signal) {
    case SIGSEGV: return code == SEGV_MAPERR ? "an access (nothing mapped there)" : code == SEGV_ACCERR ? "an access (the mapping refuses it)" : "an access";
    case SIGBUS:
        return code == BUS_ADRALN   ? "a misaligned access"
               : code == BUS_OBJERR ? "an access (the object behind the mapping failed: a mapped file cut short?)"
                                    : "an access";
    case SIGILL:
        return code == ILL_ILLOPC || code == ILL_ILLOPN ? "the host met an instruction it can't run (a build for a newer processor?)"
                                                        : "the host met an instruction it can't run";
    case SIGFPE: return code == FPE_INTDIV ? "a division by zero in host code" : "an arithmetic fault in host code";
    case SIGTRAP: return "a trap instruction (a check compiled into the program failed)";
    default: return "an abort (std::abort: a check in the program or a library failed)";
    }
}

void on_signal(int signal, siginfo_t* info, void*) {
    if ((signal == SIGSEGV || signal == SIGBUS) && spu_store_fault(reinterpret_cast<uintptr_t>(info->si_addr))) return;
    // (A page the renderer made unreadable: its to resolve, and the access is made again when this returns.)
    if (uint32_t guest = 0; (signal == SIGSEGV || signal == SIGBUS) && to_guest(reinterpret_cast<uintptr_t>(info->si_addr), guest) && (watch_fault(guest) || renderer_fault(guest)))
        return;
    begin_report();
    describe(signal_text(signal, info->si_code),
             reinterpret_cast<uintptr_t>(info->si_addr), signal == SIGSEGV || signal == SIGBUS);
#if defined(QILIN_HAS_BACKTRACE)
    void* raw[256];
    const int count = backtrace(raw, 256);
    uintptr_t frames[256];
    for (int i = 0; i < count; ++i) frames[i] = reinterpret_cast<uintptr_t>(raw[i]);
    print_guest_stack(frames, static_cast<size_t>(count));
#endif
    end_report();
}

size_t capture_frames([[maybe_unused]] uintptr_t* frames, [[maybe_unused]] size_t room) {
#if defined(QILIN_HAS_BACKTRACE)
    void* raw[62];
    const int count = backtrace(raw, static_cast<int>(std::min<size_t>(room, std::size(raw))));
    for (int i = 0; i < count; ++i) frames[i] = reinterpret_cast<uintptr_t>(raw[i]);
    return count > 0 ? static_cast<size_t>(count) : 0;
#else
    return 0;
#endif
}

void install() {
    struct sigaction action {};
    action.sa_sigaction = on_signal;
    // On the thread's own signal stack (guest_thread.hpp's use_signal_stack): a fault from a used-up stack can't be
    // reported on that stack, and the program ended without a word.
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    use_signal_stack();
    // (Not reset after the first: another thread crashing meanwhile waits in begin_report. SIGTRAP too: on ARM64 a trap a
    // compiler or a library puts in is a brk instruction, which raises it, and it ended the program with no report. SIGABRT:
    // std::abort, a library's failed check.)
    for (const int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(signal, &action, nullptr);
}

#endif

// An exception nothing caught (a std::bad_alloc, a container's range check, a path the standard library couldn't
// convert): what it says, where the thread was, and the end, where the C++ runtime alone would end the program without
// a word in the log.
[[noreturn]] void on_terminate() {
    begin_report();
    std::string what = "an error nothing caught (std::terminate)";
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            what = std::string("an exception nothing caught: ") + x.what();
            if (dynamic_cast<const std::bad_alloc*>(&x)) {
                char memory[160] = "";
                qilin::rt::describe_memory(memory, sizeof memory);
                what += memory;
            }
        } catch (...) {
            what = "an exception nothing caught";
        }
    }
    describe(what.c_str(), 0, false);
    uintptr_t frames[62];
    print_guest_stack(frames, capture_frames(frames, std::size(frames)));
    end_report();
}

#if defined(_WIN32)
// A stop told by the C library, on the thread that met it.
void report_from_here(const char* what) {
    begin_report();
    describe(what, 0, false);
    uintptr_t frames[62];
    print_guest_stack(frames, capture_frames(frames, std::size(frames)));
    end_report();
}
void __cdecl on_abort(int) { report_from_here("an abort (std::abort: a check in the program or a library failed)"); }
#endif

}  // namespace

// The game ended itself with an error, its own abort() most often (a failed check, an exception its code catches nowhere). Its
// window only went away, with nothing to say why.
void report_game_ended(int code) {
    if (!code) return;
    begin_report();
    char what[160];
    std::snprintf(what, sizeof what, "the game ended itself with code %d (its own program found something wrong)", code);
    describe(what, 0, false);
    uintptr_t frames[62];
    print_guest_stack(frames, capture_frames(frames, std::size(frames)));
    say_stop_state();
    if (!qilin::host::settle_writes()) qilin::rt::crash_line("  (a file was still being written when the game ended)");
    qilin::rt::show_stop(g_stop_reason);
}

void report_uncaught() {
    std::set_terminate(on_terminate);
#if defined(_WIN32)
#if defined(_MSC_VER)
    (void)_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    (void)_set_purecall_handler(on_purecall);
#endif
    (void)std::signal(SIGABRT, on_abort);
    (void)_set_invalid_parameter_handler(on_invalid_parameter);
#endif
}

void report_faults(std::span<const qilin::rt::LiftedFunction> functions) {
    g_guest_base = reinterpret_cast<uintptr_t>(guest_memory());
    g_by_host.reserve(functions.size());
    for (const qilin::rt::LiftedFunction& f : functions) g_by_host.push_back({reinterpret_cast<uintptr_t>(f.fn), f.address});
    std::ranges::sort(g_by_host, {}, &HostFunction::host);
    g_starts.reserve(functions.size());
    for (const qilin::rt::LiftedFunction& f : functions) g_starts.push_back(f.address);
    std::ranges::sort(g_starts);
    install();
    g_installed = true;
    start_write_watch();
}

// A stop the runtime decides on (report.hpp's fatal) said what was asked of it, and never which of the game's functions
// asked: where the thread is, as for a fault.
void say_where_and_state() {
    if (g_installed && current_thread()) {
        uintptr_t frames[62];
        print_guest_stack(frames, capture_frames(frames, std::size(frames)));
    }
    say_stop_state();
}

bool faults_handled() { return g_installed; }

uint32_t lifted_function_at(uint32_t address) {
    const auto it = std::ranges::upper_bound(g_starts, address);
    return it == g_starts.begin() ? 0 : *std::prev(it);
}

uint32_t guest_page_size() {
    static const uint32_t size = [] {
#if defined(_WIN32)
        SYSTEM_INFO info;
        GetSystemInfo(&info);
        return static_cast<uint32_t>(info.dwPageSize);
#else
        return static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
    }();
    return size;
}

namespace {
bool protect_read_only(uint64_t from, uint64_t to, bool read_only) {
    void* const at = guest_memory() + from;
#if defined(_WIN32)
    DWORD old = 0;
    return VirtualProtect(at, static_cast<SIZE_T>(to - from), read_only ? PAGE_READONLY : PAGE_READWRITE, &old) != 0;
#else
    return mprotect(at, static_cast<size_t>(to - from), read_only ? PROT_READ : PROT_READ | PROT_WRITE) == 0;
#endif
}
}  // namespace

void guest_protect_writes(uint64_t from, uint64_t to) {
    if (!protect_read_only(from, to, true))
        qilin::rt::fatal("the host refused to make guest pages %08llx to %08llx read-only", static_cast<unsigned long long>(from), static_cast<unsigned long long>(to));
}

void guest_protect(uint64_t from, uint64_t to, bool access) {
    void* const at = guest_memory() + from;
#if defined(_WIN32)
    DWORD old = 0;
    if (!VirtualProtect(at, static_cast<SIZE_T>(to - from), access ? PAGE_READWRITE : PAGE_NOACCESS, &old))
        qilin::rt::fatal("the host refused to make guest pages %08llx to %08llx %s (error %lu)", static_cast<unsigned long long>(from), static_cast<unsigned long long>(to),
                         access ? "readable" : "unreadable", static_cast<unsigned long>(GetLastError()));
#else
    if (mprotect(at, static_cast<size_t>(to - from), access ? PROT_READ | PROT_WRITE : PROT_NONE) != 0)
        qilin::rt::fatal("the host refused to make guest pages %08llx to %08llx %s", static_cast<unsigned long long>(from), static_cast<unsigned long long>(to),
                         access ? "readable" : "unreadable");
#endif
}

}  // namespace rr7
