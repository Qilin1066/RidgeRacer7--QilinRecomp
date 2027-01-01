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
#include "qilin/rt/thread_name.hpp"
#include "renderer.hpp"
#include "stop_state.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>
#include <unwind.h>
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
bool g_begins_known = false;  // the system says where a function's code begins (function_begin), as the table does

// Where the function begins that a host address is in, by its unwinding data; 0 where it has none (a small function that
// calls nothing may have none on Windows), or the system can't say (Apple's).
uintptr_t function_begin(uintptr_t address) {
#if defined(_WIN32)
    DWORD64 image = 0;
    const RUNTIME_FUNCTION* entry = RtlLookupFunctionEntry(address, &image, nullptr);
#if defined(_M_X64) || defined(__x86_64__)
    // (A part of a function put elsewhere names the function it is of, behind its own unwinding codes: UNW_FLAG_CHAININFO.)
    for (int i = 0; entry && i < 8; ++i) {
        const auto* info = reinterpret_cast<const uint8_t*>(image + entry->UnwindData);
        if (!((info[0] >> 3) & 4)) break;
        entry = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + 2 * ((info[2] + 1u) & ~1u));
    }
#endif
    return entry ? static_cast<uintptr_t>(image + entry->BeginAddress) : 0;
#elif defined(__APPLE__)
    // (Its linker folds neighbouring functions with the same unwinding into one entry: it would name the first of them.)
    (void)address;
    return 0;
#else
    // (One further on: GCC's looks a byte before, for return addresses; LLVM's, of Android, at the address itself.)
    return reinterpret_cast<uintptr_t>(_Unwind_FindEnclosingFunction(reinterpret_cast<void*>(address + 1)));
#endif
}

// Whether another function begins after the one at `begin` and up to `address`, which has no unwinding data: the small
// functions behind the game's last one in a file (the runtime's own) were taken for it.
bool another_begins([[maybe_unused]] uintptr_t begin, [[maybe_unused]] uintptr_t address) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    if (!g_begins_known) return false;
    if (address - begin > 0x40000) return true;  // (no function that calls nothing is that long)
    DWORD64 image = 0;
    for (uintptr_t at = (begin | 15) + 1; at <= address; at += 16) {
        // (Each begins at a multiple of 16, the bytes before it filled with int3.)
        const auto* code = reinterpret_cast<const uint8_t*>(at);
        if (code[-1] == 0xCC && (code[-2] == 0xCC || code[-2] == 0xC3)) return true;
        if (RtlLookupFunctionEntry(at, &image, nullptr)) return true;
    }
#endif
    return false;
}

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

struct ModulePlace {
    char text[384];
};
ModulePlace module_place(uintptr_t address);  // (below: "game.exe+0x1234")
std::atomic<bool> g_heap_damaged{false};      // the stop is the heap's own: nothing may be asked of it

// One frame of the runtime's, by its place in the program and, where the program has symbols for it, its name.
void print_host_frame(uintptr_t frame, bool innermost) {
    const std::string name = g_heap_damaged ? std::string() : host_place(frame);
    qilin::rt::crash_line("  %s %s%s%s", innermost ? "in" : "called from", module_place(frame).text, name.empty() ? "" : ": ", name.c_str());
}
// Prints the lifted functions these host addresses are in, innermost first (each line to the console and the log:
// report.hpp's crash_line). `fault`: the first is where it went wrong, so the runtime's functions the game's called to get
// there are said before them; else those are the way into the report itself.
void print_guest_stack(const uintptr_t* frames, size_t count, bool fault = false) {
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
    // (A return address is past its call, which may be its function's last instruction.)
    const auto game_function = [&](size_t i) { return lifted_function_of_host(frames[i] - (i ? 1 : 0)); };
    size_t own = 0;  // the runtime's frames before the first of the game's
    while (own < count && !game_function(own)) ++own;
    if (own == count) {
        qilin::rt::crash_line("  (not in the game's code: in the runtime's own)");
        for (size_t i = 0; i < count && i < 12; ++i) print_host_frame(frames[i], i == 0);
        return;
    }
    size_t shown = 0;
    if (fault && own) {
        qilin::rt::crash_line("  (in the runtime's own code, called by the game's)");
        for (; shown < own && shown < 12; ++shown) print_host_frame(frames[shown], shown == 0);
    }
    for (size_t i = own, most = shown + 24; i < count && shown < most; ++i)
        if (const uint32_t function = game_function(i)) qilin::rt::crash_line("  %s the game's function %08x", shown++ == 0 ? "in" : "called from", function);
}

// The host's registers where it went wrong: the values the fault came of, which the game's own registers above aren't (they
// are kept only by code lifted to). One that is an address of the game's memory is followed by the game's own number for it.
struct HostRegister {
    const char* name;
    uint64_t value;
};
void print_host_registers(const HostRegister* registers, size_t count) {
    for (size_t i = 0; i < count;) {
        char line[256];
        size_t used = 0;
        for (size_t n = 0; n < 4 && i < count; ++n, ++i) {
            uint32_t guest = 0;
            char game[24] = "";
            if (to_guest(static_cast<uintptr_t>(registers[i].value), guest)) std::snprintf(game, sizeof game, " (%08x)", guest);
            const int wrote = std::snprintf(line + used, sizeof line - used, "  %-3s %016llx%s", registers[i].name, static_cast<unsigned long long>(registers[i].value), game);
            if (wrote > 0) used = std::min(sizeof line - 1, used + static_cast<size_t>(wrote));
        }
        qilin::rt::crash_line("  host:%s", line);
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
ModulePlace module_place(uintptr_t address) {
    ModulePlace place{};
    char (&text)[sizeof place.text] = place.text;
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
        return place;
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(address), &info) && info.dli_fname && info.dli_fbase) {
        const char* const slash = std::strrchr(info.dli_fname, '/');
        std::snprintf(text, sizeof text, "%s+0x%llx", slash ? slash + 1 : info.dli_fname,
                      static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(info.dli_fbase)));
        return place;
    }
#endif
    std::snprintf(text, sizeof text, "%p", reinterpret_cast<void*>(address));
    return place;
}

// The report's first lines: the build (report.hpp's build_line: a report pasted on its own says what produced it), then
// what stopped the game.
void describe(const char* what, uintptr_t address, bool has_address) {
    std::snprintf(g_stop_reason, sizeof g_stop_reason, "Ridge Racer 7 met a fault it couldn't go on from: %s.%s", what,
                  stop_state::computer_refused.load(std::memory_order_relaxed) ? " The computer had no memory left to give the game: close other programs, or let the system manage its page file." : "");
    if (const char* build = qilin::rt::build_line(); *build) qilin::rt::crash_line("%s", build);
    // (By its name too: the RSX's, the sound's and the other threads of the runtime's own are all number 0.)
    char thread[64];
    const char* const name = current_thread_name();
    std::snprintf(thread, sizeof thread, "thread %08x%s%s", current_thread(), *name ? ", " : "", name);
    if (has_address && address >= g_guest_base && address - g_guest_base < (uint64_t{1} << 32))
        qilin::rt::crash_line("stopped: %s at guest address %08x, which is not memory the game has (%s)", what, static_cast<uint32_t>(address - g_guest_base),
                     thread);
    else if (has_address && address >= g_guest_base && address - g_guest_base < (uint64_t{1} << 32) + 0x10000)
        // (The guard reserved past the 4 GiB, runtime/src/memory.cpp: an access that ran off the end of guest memory.)
        qilin::rt::crash_line("stopped: %s at %llu bytes past the end of the guest's 4 GiB of memory (%s)", what,
                              static_cast<unsigned long long>(address - g_guest_base - (uint64_t{1} << 32)), thread);
    else if (has_address && g_guest_base && address < g_guest_base && g_guest_base - address <= 0x10000)
        // (The guard below it: an access through a null pointer with a negative displacement.)
        qilin::rt::crash_line("stopped: %s at %llu bytes before the start of the guest's memory (%s)", what,
                              static_cast<unsigned long long>(g_guest_base - address), thread);
    else if (has_address)
        qilin::rt::crash_line("stopped: %s at host address %p, outside the guest's memory (%s)", what, reinterpret_cast<void*>(address), thread);
    else
        qilin::rt::crash_line("stopped: %s (%s)", what, thread);
}

#if defined(_WIN32)

constexpr DWORD kHeapDamaged = 0xC0000374u;  // (STATUS_HEAP_CORRUPTION)
LONG WINAPI on_exception(EXCEPTION_POINTERS* info);

// Before anything else sees an access violation: one on a page the renderer made unreadable (a surface still to be
// written back) is the renderer's to resolve, and the access is made again.
LONG WINAPI on_first_chance(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    uint32_t guest = 0;
    // (The system ends a program whose heap it finds damaged without asking on_exception: this is the one place that hears of it.)
    if (record.ExceptionCode == kHeapDamaged) return on_exception(info);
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
    case kHeapDamaged:
        g_heap_damaged = true;
        describe("the program's own memory (its heap) was found damaged", 0, false);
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
        if (!pc && count) break;  // (0 at first: a call through a null pointer)
        frames[count++] = static_cast<uintptr_t>(pc);
        DWORD64 image = 0;
        const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(pc, &image, nullptr);
        if (!function) {
            // A function that calls nothing and keeps nothing has no unwinding data, and neither has address 0 after a call
            // there: where it returns to is at the stack's top, or in the link register. (Only the innermost can be one.)
            if (count > 1) break;
#if defined(_M_ARM64)
            context.Pc = context.Lr;
#else
            MEMORY_BASIC_INFORMATION stack{};
            if ((context.Rsp & 7) || !VirtualQuery(reinterpret_cast<const void*>(context.Rsp), &stack, sizeof stack) || stack.State != MEM_COMMIT ||
                (stack.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                break;
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
#endif
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, pc, function, &context, &handler_data, &establisher, nullptr);
    }
    print_guest_stack(frames, count, true);
    const CONTEXT& at = *info->ContextRecord;
#if defined(_M_ARM64)
    HostRegister registers[33];
    static constexpr char kNames[31][4] = {"x0",  "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",  "x8",  "x9",  "x10", "x11", "x12", "x13", "x14", "x15",
                                           "x16", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "fp",  "lr"};
    for (size_t i = 0; i < 31; ++i) registers[i] = {kNames[i], at.X[i]};
    registers[31] = {"sp", at.Sp}, registers[32] = {"pc", at.Pc};
#else
    const HostRegister registers[] = {{"rax", at.Rax}, {"rbx", at.Rbx}, {"rcx", at.Rcx}, {"rdx", at.Rdx}, {"rsi", at.Rsi}, {"rdi", at.Rdi},
                                      {"rbp", at.Rbp}, {"rsp", at.Rsp}, {"r8", at.R8},   {"r9", at.R9},   {"r10", at.R10}, {"r11", at.R11},
                                      {"r12", at.R12}, {"r13", at.R13}, {"r14", at.R14}, {"r15", at.R15}, {"rip", at.Rip}};
#endif
    print_host_registers(registers, std::size(registers));
    if (g_heap_damaged) {
        // No box: making one asks the heap, whose lock this thread may hold, and the program would stand still for ever.
        say_stop_state();
        (void)qilin::host::settle_writes();
        qilin::rt::crash_line("  (no message could be shown: the next start tells of it)");
        TerminateProcess(GetCurrentProcess(), 70);
    }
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

// Where the signal came, by the thread's registers: the instruction's address, the frame pointer, and the registers.
struct Interrupted {
    uintptr_t pc = 0, frame = 0;
    uintptr_t link = 0;  // ARM64: where the function last called returns to
    HostRegister registers[33];
    size_t count = 0;
};
void interrupted(const void* raw, Interrupted& out) {
    if (!raw) return;
    const auto& context = *static_cast<const ucontext_t*>(raw);
    [[maybe_unused]] const auto add = [&](const char* name, uint64_t value) {
        if (out.count < std::size(out.registers)) out.registers[out.count++] = {name, value};
    };
#if defined(__aarch64__)
    static constexpr char kNames[29][4] = {"x0",  "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",  "x8",  "x9",  "x10", "x11", "x12", "x13", "x14",
                                           "x15", "x16", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28"};
#if defined(__APPLE__)
    const auto& s = context.uc_mcontext->__ss;
    for (size_t i = 0; i < 29; ++i) add(kNames[i], s.__x[i]);
    const uint64_t fp = __darwin_arm_thread_state64_get_fp(s), lr = __darwin_arm_thread_state64_get_lr(s), sp = __darwin_arm_thread_state64_get_sp(s),
                   pc = __darwin_arm_thread_state64_get_pc(s);
#else
    const auto& s = context.uc_mcontext;
    for (size_t i = 0; i < 29; ++i) add(kNames[i], s.regs[i]);
    const uint64_t fp = s.regs[29], lr = s.regs[30], sp = s.sp, pc = s.pc;
#endif
    add("fp", fp), add("lr", lr), add("sp", sp), add("pc", pc);
    out.pc = static_cast<uintptr_t>(pc), out.frame = static_cast<uintptr_t>(fp), out.link = static_cast<uintptr_t>(lr);
#elif defined(__x86_64__)
#if defined(__APPLE__)
    const auto& s = context.uc_mcontext->__ss;
    add("rax", s.__rax), add("rbx", s.__rbx), add("rcx", s.__rcx), add("rdx", s.__rdx), add("rsi", s.__rsi), add("rdi", s.__rdi);
    add("rbp", s.__rbp), add("rsp", s.__rsp), add("r8", s.__r8), add("r9", s.__r9), add("r10", s.__r10), add("r11", s.__r11);
    add("r12", s.__r12), add("r13", s.__r13), add("r14", s.__r14), add("r15", s.__r15), add("rip", s.__rip);
    out.pc = static_cast<uintptr_t>(s.__rip), out.frame = static_cast<uintptr_t>(s.__rbp);
#else
    // (The registers' places in gregs, <sys/ucontext.h>'s order: their names there are macros GNU's extensions bring.)
    static constexpr struct { const char* name; size_t at; } kPlaces[] = {
        {"rax", 13}, {"rbx", 11}, {"rcx", 14}, {"rdx", 12}, {"rsi", 9}, {"rdi", 8}, {"rbp", 10}, {"rsp", 15}, {"r8", 0},
        {"r9", 1},   {"r10", 2},  {"r11", 3},  {"r12", 4},  {"r13", 5}, {"r14", 6}, {"r15", 7},  {"rip", 16}};
    for (const auto& place : kPlaces) add(place.name, static_cast<uint64_t>(context.uc_mcontext.gregs[place.at]));
    out.pc = static_cast<uintptr_t>(context.uc_mcontext.gregs[16]), out.frame = static_cast<uintptr_t>(context.uc_mcontext.gregs[10]);
#endif
#endif
}

// The interrupted thread's return addresses, innermost first: where it was interrupted, then those above.
size_t frames_from(const Interrupted& at, uintptr_t* frames, size_t room) {
    size_t count = 0;
    if (at.pc && count < room) frames[count++] = at.pc;
#if defined(__APPLE__)
    // (The system's backtrace follows only frames on the thread's own stack, and the handler runs on another: it starts off it
    // and ends at once. Every frame on the Mac begins with the one before it and the address it returns to.)
    const auto top = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    const uintptr_t bottom = top - pthread_get_stacksize_np(pthread_self());
    uintptr_t from = bottom;
#if defined(__aarch64__)
    // (A function that calls none has no frame of its own: the one that called it is in the link register alone, and was left
    // out. After a call of its own the register holds a place in the function itself.)
    const uintptr_t link = at.link & 0x0000007FFFFFFFFFull;
    const bool framed = at.frame >= bottom && at.frame % 16 == 0 && at.frame + 16 <= top;
    Dl_info here{}, caller{};
    if (link && count < room && !(framed && (reinterpret_cast<const uintptr_t*>(at.frame)[1] & 0x0000007FFFFFFFFFull) == link) &&
        dladdr(reinterpret_cast<const void*>(at.pc), &here) && dladdr(reinterpret_cast<const void*>(link), &caller) && here.dli_saddr != caller.dli_saddr)
        frames[count++] = link;
#endif
    for (uintptr_t frame = at.frame; count < room && frame >= from && frame % 16 == 0 && frame + 16 <= top;) {
        const auto* const words = reinterpret_cast<const uintptr_t*>(frame);
#if defined(__aarch64__)
        const uintptr_t back = words[1] & 0x0000007FFFFFFFFFull;  // (without a pointer's signature)
#else
        const uintptr_t back = words[1];
#endif
        if (!back) break;
        frames[count++] = back;
        from = frame + 16, frame = words[0];
    }
#elif defined(QILIN_HAS_BACKTRACE)
    // (Its first frames are the handler's: those after the interrupted instruction's are the thread's.)
    void* raw[256];
    const int got = backtrace(raw, 256);
    int own = 0;
    while (own < got && reinterpret_cast<uintptr_t>(raw[own]) != at.pc) ++own;
    if (own == got) own = -1, count = 0;  // (not found, as after a jump to no function: all of them, as they are)
    for (int i = own + 1; i < got && count < room; ++i) frames[count++] = reinterpret_cast<uintptr_t>(raw[i]);
#endif
    return count;
}

void on_signal(int signal, siginfo_t* info, void* context) {
    if ((signal == SIGSEGV || signal == SIGBUS) && spu_store_fault(reinterpret_cast<uintptr_t>(info->si_addr))) return;
    // (A page the renderer made unreadable: its to resolve, and the access is made again when this returns.)
    if (uint32_t guest = 0; (signal == SIGSEGV || signal == SIGBUS) && to_guest(reinterpret_cast<uintptr_t>(info->si_addr), guest) && (watch_fault(guest) || renderer_fault(guest)))
        return;
    begin_report();
    describe(signal_text(signal, info->si_code),
             reinterpret_cast<uintptr_t>(info->si_addr), signal == SIGSEGV || signal == SIGBUS);
    Interrupted at;
    interrupted(context, at);
    uintptr_t frames[256];
    print_guest_stack(frames, frames_from(at, frames, std::size(frames)), true);
    print_host_registers(at.registers, at.count);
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
    // (Not where a function's address in the table is a linker's jump to it, as in a build made to be linked again quickly.)
    g_begins_known = std::any_of(g_by_host.begin(), g_by_host.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(g_by_host.size(), 64)),
                                 [](const HostFunction& f) { return function_begin(f.host) == f.host; });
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

uint32_t lifted_function_of_host(uintptr_t address) {
    const auto after = std::upper_bound(g_by_host.begin(), g_by_host.end(), address, [](uintptr_t a, const HostFunction& f) { return a < f.host; });
    if (after == g_by_host.begin()) return 0;
    const HostFunction& found = *std::prev(after);
    // (What lies behind it may be the runtime's: after the last of them it all is.)
    if (const uintptr_t begin = g_begins_known ? function_begin(address) : 0) return begin == found.host ? found.guest : 0;
    if (another_begins(found.host, address)) return 0;
    return after != g_by_host.end() || address - found.host < 0x10000 ? found.guest : 0;
}

uint32_t host_thread_id() {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentThreadId());
#else
    return 0;
#endif
}

std::string places_in_game([[maybe_unused]] uint32_t host_thread) {
    std::string text;
#if defined(_WIN32)
    if (g_by_host.empty() || !host_thread || host_thread == GetCurrentThreadId()) return text;
    const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, host_thread);
    if (!thread) return text;
    // While it stands still nothing is asked that could wait for it (memory, the unwinder's lock): its registers and the top
    // of its stack are only copied.
    static uintptr_t stack[4096];  // (one list at a time: log_guest_threads' lock)
    size_t words = 0;
    uintptr_t pc = 0;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(thread, &context)) {
#if defined(_M_ARM64)
            pc = static_cast<uintptr_t>(context.Pc);
            const auto sp = static_cast<uintptr_t>(context.Sp);
#else
            pc = static_cast<uintptr_t>(context.Rip);
            const auto sp = static_cast<uintptr_t>(context.Rsp);
#endif
            MEMORY_BASIC_INFORMATION memory{};
            if (sp % 8 == 0 && VirtualQuery(reinterpret_cast<const void*>(sp), &memory, sizeof memory) && memory.State == MEM_COMMIT &&
                !(memory.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                words = std::min((reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize - sp) / 8, std::size(stack));
                std::memcpy(stack, reinterpret_cast<const void*>(sp), words * 8);
            }
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    char one[24];
    uint32_t before = lifted_function_of_host(pc);
    if (before) std::snprintf(one, sizeof one, " at %08x", before), text = one;
    for (size_t i = 0, shown = 0; i < words && shown < 6; ++i) {
        // (A return address into the game's code: only those, by where its functions lie, before anything dearer is asked.)
        if (stack[i] <= g_by_host.front().host || stack[i] >= g_by_host.back().host + 0x100000) continue;
        const uint32_t function = lifted_function_of_host(stack[i] - 1);
        if (!function || function == before) continue;
        std::snprintf(one, sizeof one, "%s%08x", shown++ ? ", " : " under ", function), text += one;
        before = function;
    }
#endif
    return text;
}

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
