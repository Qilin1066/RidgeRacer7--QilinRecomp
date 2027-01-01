#include "kernel.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "gcm.hpp"
#include "kernel_sched.hpp"
#include "disturb.hpp"
#include "machine.hpp"
#include "renderer.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"
#include "syscall_names.hpp"
#include "trace.hpp"

namespace rr7 {

namespace {

struct Where {
    uint32_t thread = 0;
    std::atomic<const char*> what{nullptr};
    std::atomic<uint32_t> number{0}, from{0}, first{0};
    std::atomic<const char*> last_what{nullptr};  // the last call it made (`what` and `number` say only what it is in now)
    std::atomic<uint32_t> last_number{0};
    uint64_t listed = 0;  // its calls at the last list (log_guest_threads; g_where_mutex)
    uint32_t host = 0;    // its host thread, for the system (Windows: where it is in the game's code)
    char name[32] = "";   // (g_where_mutex; read without it by the thread itself)
    std::atomic<uint64_t> calls{0};
    PastCall past[16] = {};  // a ring of the thread's last calls (written by the thread itself)
    std::atomic<const Cpu*> cpu{nullptr};  // its registers, when it is a PPU thread (for its instruction: RR7_PROFILE)
    std::atomic<bool> ended{false};        // its host thread has ended (RR7_PROFILE no longer counts it)
    // The top of its stack, as its registers were given (RR7_PROFILE_HITCH walks its frames' back chain only below it).
    std::atomic<uint32_t> stack_top{0};
    std::atomic<uint8_t> mark{0};  // inside a call: what it waits for, if anything (WaitMark, kernel_sched.hpp)
    char apart[64] = {};  // (each thread writes its own at every call: not on a cache line of the next one's)
};
thread_local uint32_t t_thread = 0;
thread_local Where* t_where = nullptr;
thread_local const Cpu* t_cpu = nullptr;
thread_local int t_native_depth = 0;  // native calls the thread is inside (more than one: a handler called the game back)
std::mutex g_where_mutex;
std::deque<Where> g_where;  // one for each guest thread there is, and those ended not yet reused
std::vector<Where*> g_spare;  // ended ones, to be reused (the game starts SPURS tasks every frame: each a guest thread)

// A thread's record made ready for another guest thread (under g_where_mutex, while no thread writes it).
void reset_where(Where& w, uint32_t id) {
    w.thread = id;
    w.what.store(nullptr, std::memory_order_relaxed);
    w.number.store(0, std::memory_order_relaxed);
    w.from.store(0, std::memory_order_relaxed);
    w.first.store(0, std::memory_order_relaxed);
    w.last_what.store(nullptr, std::memory_order_relaxed);
    w.last_number.store(0, std::memory_order_relaxed);
    w.listed = 0;
    w.calls.store(0, std::memory_order_relaxed);
    std::fill(std::begin(w.past), std::end(w.past), PastCall{});
    w.cpu.store(nullptr, std::memory_order_relaxed);
    w.ended.store(false, std::memory_order_relaxed);
    w.stack_top.store(0, std::memory_order_relaxed);
    w.mark.store(0, std::memory_order_relaxed);
}

// Called with g_where_mutex held.
void retire_where() {
    if (!t_where) return;
    t_where->cpu.store(nullptr, std::memory_order_relaxed);
    t_where->ended.store(true, std::memory_order_relaxed);
    g_spare.push_back(t_where);
    t_where = nullptr;
    t_wait_mark = nullptr;
}

}  // namespace

// Marks the thread's Where as the host thread ends, and clears its registers from it before its stack (which holds
// them) is gone: not every guest thread ends through run_thread (a callback's thread, made by become_guest_thread,
// just ends), and SPU threads end by themselves.
struct EndOnExit {
    ~EndOnExit();
};
thread_local EndOnExit t_end_on_exit;

uint32_t current_thread() { return t_thread; }
const char* current_thread_name() { return t_where && t_where->name[0] ? t_where->name : qilin::rt::this_thread_name(); }
void set_current_thread(uint32_t id, const char* name) {
    t_thread = id;
    trace::t_thread = id;
    static_cast<void>(&t_end_on_exit);  // (made, so that it is destroyed with the thread)
    const std::lock_guard lock(g_where_mutex);
    if (!id) {
        retire_where();
        return;
    }
    // A host thread that becomes another guest thread (a SPURS task's kept host thread) keeps its record; a new one
    // takes an ended thread's if there is one. Only the thread itself writes its record outside the lock.
    if (!t_where) {
        if (g_spare.empty()) {
            t_where = &g_where.emplace_back();
        } else {
            t_where = g_spare.back();
            g_spare.pop_back();
        }
    }
    reset_where(*t_where, id);
    std::snprintf(t_where->name, sizeof t_where->name, "%s", name ? name : "");
    t_where->host = host_thread_id();
    t_wait_mark = &t_where->mark;
}

EndOnExit::~EndOnExit() {
    const std::lock_guard lock(g_where_mutex);
    retire_where();
}

// What a thread is doing on its way into a native call and back out of it, for RR7_PROFILE's samples: without these, that
// time was put down to the import's stub (the last of the game's instructions to touch memory), which looked like the
// import's own cost.
constexpr const char* kRingingTheRsx = "the RSX's check at a call (rsx_poke)";
constexpr const char* kBackOnACore = "taking a core back, or giving way, after a call";

void thread_enters(const char* what, uint32_t number, uint32_t from, uint32_t first) {
    ++t_native_depth;
    if (t_where) t_where->number.store(0, std::memory_order_relaxed), t_where->what.store(kRingingTheRsx, std::memory_order_relaxed);
    rsx_poke();  // (the RSX may be waiting for a word this thread has just written: put, a label)
    if (!t_where) return;
    t_where->number.store(number, std::memory_order_relaxed);
    t_where->from.store(from, std::memory_order_relaxed);
    t_where->first.store(first, std::memory_order_relaxed);
    t_where->last_number.store(number, std::memory_order_relaxed);
    t_where->last_what.store(what, std::memory_order_relaxed);
    t_where->what.store(what, std::memory_order_relaxed);
    const uint64_t calls = t_where->calls.load(std::memory_order_relaxed);
    t_where->past[calls % 16] = {number ? nullptr : what, number, from};
    t_where->calls.store(calls + 1, std::memory_order_relaxed);  // (only its own thread counts: no locked addition)
}

void thread_waits_in(const char* what) {
    if (!t_where) return;
    t_where->what.store(what, std::memory_order_relaxed);
}

size_t past_calls(PastCall* out, size_t most) {
    if (!t_where) return 0;
    const uint64_t calls = t_where->calls.load(std::memory_order_relaxed);
    size_t n = 0;
    for (; n < most && n < 16 && n < calls; ++n) out[n] = t_where->past[(calls - 1 - n) % 16];
    return n;
}
void set_current_cpu(const Cpu* cpu) {
    t_cpu = cpu;
    // (Under the lock RR7_PROFILE's sampling holds: never while a sample reads them.)
    const std::lock_guard lock(g_where_mutex);
    if (t_where) {
        t_where->cpu.store(cpu, std::memory_order_relaxed);
        // (Every caller sets r1 first, 0x80 under the stack's top.)
        t_where->stack_top.store(cpu ? static_cast<uint32_t>(cpu->r[1]) + 0x80u : 0u, std::memory_order_relaxed);
    }
}
const Cpu* current_cpu() { return t_cpu; }

void thread_leaves() {
    if (t_where) t_where->number.store(0, std::memory_order_relaxed), t_where->what.store(kBackOnACore, std::memory_order_relaxed);
    // Back to the game's code: on a token (a wait gives it up and takes it back itself; this is only in case one didn't),
    // and giving way to a thread of better priority waiting for one, as the console would have when it became ready. Not
    // inside another native call (the game's function a handler calls back): the handler may hold a lock of its own.
    take_core();
    if (--t_native_depth == 0) {
        switch_point();
        disturb::at(disturb::Place::call);
    }
    if (t_where) t_where->what.store(nullptr, std::memory_order_relaxed);
}

namespace {
// A call by name: an import's, or a system call's number and name.
std::string named_call(const char* what, uint32_t number) {
    if (!number) return what ? what : "nothing";
    const qilin::SystemCallName* const known = qilin::system_call_name(number);
    return "system call " + std::to_string(number) + (known ? " (" + std::string(known->name) + ")" : std::string());
}
}  // namespace

// One line a thread: its name, whether it moves (its calls since the list before), and what it is in: a call and what that
// waits for (the call's first argument names the object of most that wait), or the game's own code and where there.
void log_guest_threads() {
    const std::lock_guard lock(g_where_mutex);
    for (Where& w : g_where) {
        if (!w.thread || w.ended.load(std::memory_order_relaxed)) continue;
        const char* const what = w.what.load(std::memory_order_relaxed);
        const uint32_t number = w.number.load(std::memory_order_relaxed), from = w.from.load(std::memory_order_relaxed), first = w.first.load(std::memory_order_relaxed);
        const auto mark = static_cast<WaitMark>(w.mark.load(std::memory_order_relaxed));
        const uint64_t calls = w.calls.load(std::memory_order_relaxed);
        char text[192], caller[40] = "";
        std::string where;
        if (calls) std::snprintf(caller, sizeof caller, ", called from %08x", from);
        if (what) {
            where = "inside " + named_call(what, number);
            if (calls) std::snprintf(text, sizeof text, " on %08x%s", first, caller), where += text;
            where += mark == WaitMark::blocked ? ": it waits" : mark == WaitMark::core ? ": it waits for a core" : "";
        } else {
            where = "in the game's own code" + places_in_game(w.host);
            if (calls) where += ", last out of " + named_call(w.last_what.load(std::memory_order_relaxed), w.last_number.load(std::memory_order_relaxed)) + caller;
        }
        std::snprintf(text, sizeof text, "watch: thread %08x%s%s%s, %llu calls to the system (%llu since the last list); ", w.thread, w.name[0] ? " (" : "", w.name,
                      w.name[0] ? ")" : "", static_cast<unsigned long long>(calls), static_cast<unsigned long long>(calls - w.listed));
        w.listed = calls;
        qilin::rt::log("%s%s", text, where.c_str());
    }
}

void start_watch() {
    const char* const seconds = std::getenv("RR7_WATCH");
    if (!seconds) return;
    // (Digits only: read by atoi, a value that isn't a number was 0 seconds, and the run stopped at once.)
    char* end = nullptr;
    const long asked = std::strtol(seconds, &end, 10);
    if (!std::isdigit(static_cast<unsigned char>(*seconds)) || *end || asked <= 0 || asked > 86400)
        qilin::rt::fatal("RR7_WATCH is a number of seconds from 1 to 86400, not \"%s\"", seconds);
    std::thread([wait = static_cast<int>(asked)] {
        std::this_thread::sleep_for(std::chrono::seconds(wait));
        log_guest_threads();
        qilin::rt::fatal("the watch's %d seconds are over", wait);
    }).detach();
}

namespace {

// RR7_PROFILE's counts: by thread, by place. A place is an import the runtime provides (its name's address, with the top
// bit set), a numbered system call (its number, with the next bit set too) or the start of a lifted function; 0 is the
// game's own code where no instruction is known (an SPU thread's).
constexpr uint64_t kSystemCall = uint64_t{1} << 63, kNumbered = uint64_t{1} << 62;
// A call's place with what it was waiting for at the sample (WaitMark: blocked in its wait, or for a core token), so
// that its time waiting is told apart from its own work.
constexpr int kMarkShift = 59;
constexpr uint64_t kMarkBits = uint64_t{3} << kMarkShift;
std::mutex g_profile_mutex;
std::map<uint32_t, std::map<uint64_t, uint64_t>> g_profile;
std::atomic<bool> g_profiling{false};

// RR7_PROFILE_HITCH=<ms>: a ring of the last samples kept whatever the flip, and at each flip that comes more than <ms>
// after the one before (a hitch, wherever it falls: a course's load moves by tens of flips between runs), the samples of
// that gap summed and logged by thread: the lifted functions it was in, the instructions in the commonest one and the
// callers it was reached from (its stack's back chain). A fixed RR7_PROFILE=<first>-<last> missed the hitch twice.
struct Sample {
    int64_t at = 0;  // steady clock, ns
    uint32_t thread = 0;
    uint64_t place = 0;
    uint32_t pc = 0;
    uint32_t callers[3] = {};  // the return addresses of its three innermost frames' callers (0: none known)
    uint32_t r5 = 0;           // (a copy's or a fill's count of bytes, where the function is the C library's)
};
constexpr size_t kRing = size_t{1} << 15;  // ~1.5 s of a 20-thread game sampled each millisecond
std::vector<Sample> g_ring;  // (g_profile_mutex)
uint64_t g_ring_next = 0;
struct Hitch {
    uint64_t flip = 0;
    int64_t from = 0, to = 0;
    RendererFaults faults;
    uint64_t page_faults = 0;  // the host's, the process's (process_page_faults)
};
std::vector<Hitch> g_hitches;  // to be summed (g_profile_mutex)
unsigned g_hitches_told = 0;
constexpr unsigned kHitchesTold = 12;

unsigned hitch_ms() {
    static const unsigned ms = [] {
        const char* const v = std::getenv("RR7_PROFILE_HITCH");
        if (!v || !*v) return 0u;
        char* end = nullptr;
        const unsigned long n = std::strtoul(v, &end, 10);
        if (*end || n == 0 || n > 10000) {
            std::fprintf(stderr, "RR7_PROFILE_HITCH=%s: use a flip gap in milliseconds (1-10000). Hitches are not profiled.\n", v);
            return 0u;
        }
        return static_cast<unsigned>(n);
    }();
    return ms;
}

int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t guest_word(uint32_t address) {
    uint32_t v;
    std::memcpy(&v, guest_memory() + address, 4);
    return std::byteswap(v);
}

// A thread's callers by its stack's back chain (each frame's first doubleword the caller's frame, its LR saved 16 bytes
// into that frame), read while the thread runs: only frames between its stack pointer and its stack's top (memory the
// thread has used, so mapped), each above the last.
void walk_callers(const Cpu& cpu, uint32_t top, uint32_t (&callers)[3]) {
    uint64_t r1;
    std::memcpy(&r1, &cpu.r[1], 8);
    uint32_t sp = static_cast<uint32_t>(r1);
    if (!top || sp >= top || top - sp > (64u << 20) || (sp & 7)) return;
    for (uint32_t& caller : callers) {
        const uint32_t next = guest_word(sp + 4);  // (the doubleword's low word: addresses are 32-bit)
        if (next <= sp || next > top - 24 || (next & 7)) return;
        caller = guest_word(next + 20);
        sp = next;
    }
}

// A sample's place inside a call, by name: a system call's number and name, or the native call's (an import's).
std::string call_name(uint64_t place) {
    char text[160];
    const auto mark = static_cast<WaitMark>((place & kMarkBits) >> kMarkShift);
    const char* const waiting = mark == WaitMark::blocked ? " (blocked in its wait)" : mark == WaitMark::core ? " (waiting for a core)" : "";
    place &= ~kMarkBits;
    if (place & kNumbered) {
        const uint32_t number = static_cast<uint32_t>(place);
        const qilin::SystemCallName* name = qilin::system_call_name(number);
        std::snprintf(text, sizeof text, "system call %u (%.*s)%s", number, name ? static_cast<int>(name->name.size()) : 1, name ? name->name.data() : "?", waiting);
    } else {
        std::snprintf(text, sizeof text, "%s%s", reinterpret_cast<const char*>(place & ~kSystemCall), waiting);
    }
    return text;
}

// RR7_PROFILE_HITCH's waits (WaitSpan, kernel_sched.hpp): each wait that blocked, as it ends, in a ring of its own,
// written without a lock (a wait may end under the scheduler's lock, which no other lock may be taken under): a slot's
// sequence is odd while it is written, so that a reader skips a slot being written over.
struct WaitSlot {
    std::atomic<uint64_t> seq{0};
    std::atomic<uint64_t> place{0};  // the call it was in, as a sample's place (no mark)
    std::atomic<uint64_t> who{0};    // the thread (high half) and its waker (low half)
    std::atomic<int64_t> begun{0}, woken{0}, ended{0};
    std::atomic<uint8_t> kind{0}, timed_out{0};
};
constexpr size_t kWaitRing = size_t{1} << 15;
WaitSlot* g_wait_ring = nullptr;  // (made once, never freed: detached threads may still be ending waits)
std::atomic<uint64_t> g_wait_next{0};

uint64_t place_now() {
    if (!t_where) return 0;
    const char* const what = t_where->what.load(std::memory_order_relaxed);
    if (!what) return 0;
    const uint32_t number = t_where->number.load(std::memory_order_relaxed);
    return number ? kSystemCall | kNumbered | number : kSystemCall | reinterpret_cast<uintptr_t>(what);
}

void record_wait(const WaitSpan& span) {
    if (!t_thread) return;  // (a thread of the runtime's own)
    WaitSlot& slot = g_wait_ring[g_wait_next.fetch_add(1, std::memory_order_relaxed) % kWaitRing];
    const uint64_t seq = slot.seq.load(std::memory_order_relaxed);
    if (seq & 1) return;  // (another writer laps it: a record lost costs nothing)
    uint64_t expected = seq;
    if (!slot.seq.compare_exchange_strong(expected, seq + 1, std::memory_order_acquire, std::memory_order_relaxed)) return;
    slot.place.store(place_now(), std::memory_order_relaxed);
    slot.who.store(uint64_t{t_thread} << 32 | span.waker, std::memory_order_relaxed);
    slot.begun.store(span.begun, std::memory_order_relaxed);
    slot.woken.store(span.woken, std::memory_order_relaxed);
    slot.ended.store(span.ended, std::memory_order_relaxed);
    slot.kind.store(static_cast<uint8_t>(span.kind), std::memory_order_relaxed);
    slot.timed_out.store(span.timed_out, std::memory_order_relaxed);
    slot.seq.store(seq + 2, std::memory_order_release);
}

struct WaitCopy {
    uint64_t place = 0;
    uint32_t thread = 0, waker = 0;
    int64_t begun = 0, woken = 0, ended = 0;
    WaitKind kind = WaitKind::object;
    bool timed_out = false;
};

// The waits that went on (ended) in a hitch's gap, by thread: how long each thread was blocked in the gap, on what and
// woken by whom, and how long from its wake to going on (the host's share: the wake's delivery, the object's lock taken
// back; a core token's wait is a wait of its own). A wait still under way when the hitch is summed is not among them.
void sum_hitch_waits(const Hitch& h) {
    if (!g_wait_ring) return;
    std::vector<WaitCopy> waits;
    for (size_t i = 0; i < kWaitRing; ++i) {
        WaitSlot& slot = g_wait_ring[i];
        const uint64_t seq = slot.seq.load(std::memory_order_acquire);
        if (!seq || (seq & 1)) continue;
        WaitCopy w;
        w.ended = slot.ended.load(std::memory_order_relaxed);
        w.begun = slot.begun.load(std::memory_order_relaxed);
        if (w.ended < h.from || w.ended > h.to + 2'000'000 || w.begun > h.to) continue;  // (2 ms: a flip's own wake)
        w.place = slot.place.load(std::memory_order_relaxed);
        const uint64_t who = slot.who.load(std::memory_order_relaxed);
        w.thread = static_cast<uint32_t>(who >> 32), w.waker = static_cast<uint32_t>(who);
        w.woken = slot.woken.load(std::memory_order_relaxed);
        w.kind = static_cast<WaitKind>(slot.kind.load(std::memory_order_relaxed));
        w.timed_out = slot.timed_out.load(std::memory_order_relaxed) != 0;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) != seq) continue;  // (written over while read)
        waits.push_back(w);
    }
    const auto in_gap = [&h](const WaitCopy& w) { return std::max<int64_t>(0, std::min(w.ended, h.to) - std::max(w.begun, h.from)); };
    const auto late = [](const WaitCopy& w) { return w.woken && w.ended > w.woken ? w.ended - w.woken : int64_t{0}; };
    int64_t blocked = 0, late_all = 0, late_worst = 0, core = 0;
    uint32_t late_thread = 0, cores = 0;
    for (const WaitCopy& w : waits) {
        blocked += in_gap(w);
        late_all += late(w);
        if (late(w) > late_worst) late_worst = late(w), late_thread = w.thread;
        if (w.kind == WaitKind::core) core += w.ended - w.begun, ++cores;
    }
    qilin::rt::log("profile: hitch at flip %llu: %zu waits went on in the gap, %.1f ms blocked in it in all; from a wake to going on %.2f ms in all (worst %.3f ms, "
                   "thread %08x); %u waits for a core token, %.2f ms",
                   static_cast<unsigned long long>(h.flip), waits.size(), static_cast<double>(blocked) / 1e6, static_cast<double>(late_all) / 1e6,
                   static_cast<double>(late_worst) / 1e6, late_thread, cores, static_cast<double>(core) / 1e6);
    // By thread, the most blocked first; within a thread, by what it waited in and who ended it.
    struct Group {
        uint32_t count = 0;
        int64_t blocked_ns = 0, late_ns = 0, worst_ns = 0;
    };
    std::map<uint32_t, std::map<std::tuple<uint8_t, uint64_t, uint32_t>, Group>> by_thread;
    std::map<uint32_t, int64_t> thread_blocked;
    for (const WaitCopy& w : waits) {
        Group& g = by_thread[w.thread][{static_cast<uint8_t>(w.kind), w.place, w.timed_out ? UINT32_MAX : w.waker}];
        ++g.count, g.blocked_ns += in_gap(w), g.late_ns += late(w), g.worst_ns = std::max(g.worst_ns, late(w));
        thread_blocked[w.thread] += in_gap(w);
    }
    std::vector<std::pair<uint32_t, int64_t>> threads(thread_blocked.begin(), thread_blocked.end());
    std::ranges::sort(threads, [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t t = 0; t < threads.size() && t < 8; ++t) {
        const uint32_t thread = threads[t].first;
        std::vector<std::pair<std::tuple<uint8_t, uint64_t, uint32_t>, Group>> groups(by_thread[thread].begin(), by_thread[thread].end());
        std::ranges::sort(groups, [](const auto& a, const auto& b) { return a.second.blocked_ns > b.second.blocked_ns; });
        uint32_t n = 0;
        for (const auto& entry : groups) n += entry.second.count;
        std::string line;
        for (size_t i = 0; i < groups.size() && i < 4; ++i) {
            const auto& [key, g] = groups[i];
            const auto kind = static_cast<WaitKind>(std::get<0>(key));
            const uint32_t waker = std::get<2>(key);
            char by[48];
            if (waker == UINT32_MAX) std::snprintf(by, sizeof by, "its time ran out");
            else if (kind == WaitKind::hold) std::snprintf(by, sizeof by, "for the RSX");
            else if (waker) std::snprintf(by, sizeof by, "%s %08x", kind == WaitKind::core ? "given by" : "woken by", waker);
            else std::snprintf(by, sizeof by, "%s", kind == WaitKind::core ? "lent" : "woken by the runtime");
            const std::string call = std::get<1>(key) ? call_name(std::get<1>(key)) : std::string("the game's code");
            char part[320];
            std::snprintf(part, sizeof part, "%s%.2f ms x%u %s in %s, %s (wake to going on %.3f ms, worst %.3f)", i ? "; " : "", static_cast<double>(g.blocked_ns) / 1e6,
                          g.count, kind == WaitKind::core ? "for a core" : kind == WaitKind::hold ? "at a hold" : "blocked", call.c_str(), by,
                          static_cast<double>(g.late_ns) / 1e6, static_cast<double>(g.worst_ns) / 1e6);
            line += part;
        }
        qilin::rt::log("profile: hitch at flip %llu: thread %08x, %u waits, %.2f ms of the gap: %s", static_cast<unsigned long long>(h.flip), thread, n,
                       static_cast<double>(threads[t].second) / 1e6, line.c_str());
    }
}

void sum_hitch(const Hitch& h) {
    // By thread: its samples in the gap, and by place.
    std::map<uint32_t, std::map<uint64_t, uint32_t>> places;
    std::map<uint32_t, uint32_t> samples;
    for (const Sample& s : g_ring)
        if (s.at >= h.from && s.at <= h.to && s.thread) ++samples[s.thread], ++places[s.thread][s.place];
    const double ms = static_cast<double>(h.to - h.from) / 1e6;
    qilin::rt::log("profile: hitch at flip %llu (%.1f ms since the last): %llu writes to the textures' read-only pages, %llu surfaces written back when touched (%.2f ms), "
                   "%llu page faults in the host's process",
                   static_cast<unsigned long long>(h.flip), ms, static_cast<unsigned long long>(h.faults.watch_faults),
                   static_cast<unsigned long long>(h.faults.writebacks), static_cast<double>(h.faults.writeback_ns) / 1e6, static_cast<unsigned long long>(h.page_faults));
    for (const auto& [thread, by_place] : places) {
        // (Only threads that spent most of the gap in the game's own code: the rest waited. An SPU thread has no place
        // known, and a thread found at one instruction throughout is waiting outside the game's code, as a call through
        // a pointer into the system leaves its last instruction where it was.)
        uint32_t own = 0;
        for (const auto& [place, n] : by_place)
            if (!(place & kSystemCall) && place) own += n;
        if (own * 2 < samples[thread] || own < 5) continue;
        uint32_t first_pc = 0;
        bool one_pc = true;
        for (const Sample& s : g_ring)
            if (s.at >= h.from && s.at <= h.to && s.thread == thread) {
                if (!first_pc) first_pc = s.pc;
                else if (s.pc != first_pc) one_pc = false;
            }
        if (one_pc) continue;
        std::vector<std::pair<uint64_t, uint32_t>> top(by_place.begin(), by_place.end());
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string line;
        for (size_t i = 0; i < top.size() && i < 8; ++i) {
            char part[224];
            if (top[i].first & kSystemCall) std::snprintf(part, sizeof part, "%s%u in %s", i ? ", " : "", top[i].second, call_name(top[i].first).c_str());
            else std::snprintf(part, sizeof part, "%s%u in %08x", i ? ", " : "", top[i].second, static_cast<uint32_t>(top[i].first));
            line += part;
        }
        qilin::rt::log("profile: hitch at flip %llu (%.1f ms since the last): thread %08x, %u samples: %s", static_cast<unsigned long long>(h.flip), ms, thread,
                       samples[thread], line.c_str());
        // Within the commonest of the game's functions: its instructions, and where it was called from.
        uint64_t hot = 0;
        for (const auto& [place, n] : top)
            if (!(place & kSystemCall) && place) {
                hot = place;
                break;
            }
        if (!hot) continue;
        std::map<uint32_t, uint32_t> pcs;
        std::map<std::array<uint32_t, 3>, uint32_t> chains;
        uint64_t at_start = 0, start_bytes = 0;  // (samples at its first instruction: the host's memcpy, where it is that)
        for (const Sample& s : g_ring)
            if (s.at >= h.from && s.at <= h.to && s.thread == thread && s.place == hot) {
                ++pcs[s.pc];
                if (s.pc == hot) ++at_start, start_bytes += s.r5;
                std::array<uint32_t, 3> chain;
                for (size_t i = 0; i < 3; ++i) chain[i] = lifted_function_at(s.callers[i]);
                ++chains[chain];
            }
        std::vector<std::pair<uint32_t, uint32_t>> hot_pcs(pcs.begin(), pcs.end());
        std::ranges::sort(hot_pcs, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::vector<std::pair<std::array<uint32_t, 3>, uint32_t>> hot_chains(chains.begin(), chains.end());
        std::ranges::sort(hot_chains, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string where;
        for (size_t i = 0; i < hot_pcs.size() && i < 4; ++i) {
            char part[48];
            std::snprintf(part, sizeof part, "%s%08x x%u", i ? ", " : "", hot_pcs[i].first, hot_pcs[i].second);
            where += part;
        }
        std::string from;
        for (size_t i = 0; i < hot_chains.size() && i < 3; ++i) {
            char part[64];
            const auto& c = hot_chains[i].first;
            std::snprintf(part, sizeof part, "%s%08x<%08x<%08x x%u", i ? "; " : "", c[0], c[1], c[2], hot_chains[i].second);
            from += part;
        }
        char sizes[64] = "";
        if (at_start) std::snprintf(sizes, sizeof sizes, " (r5 %llu on average at its start)", static_cast<unsigned long long>(start_bytes / at_start));
        qilin::rt::log("profile: hitch at flip %llu: in %08x at %s%s; called from %s", static_cast<unsigned long long>(h.flip), static_cast<uint32_t>(hot), where.c_str(),
                       sizes, from.c_str());
    }
}

}  // namespace

void profile_hitch_flip(uint64_t flip) {
    if (!hitch_ms()) return;
    // (The gap since the flip before, and the renderer's faults in it.)
    static int64_t last = 0;
    static RendererFaults last_faults;
    static uint64_t last_page_faults = 0;
    const int64_t now = steady_ns();
    const RendererFaults faults = renderer_faults();
    const uint64_t page_faults = process_page_faults();
    if (last && flip > 2 && now - last >= int64_t{hitch_ms()} * 1000000) {
        const RendererFaults in_gap{faults.watch_faults - last_faults.watch_faults, faults.writebacks - last_faults.writebacks, faults.writeback_ns - last_faults.writeback_ns};
        const std::lock_guard lock(g_profile_mutex);
        if (g_hitches_told + g_hitches.size() < kHitchesTold) g_hitches.push_back({flip, last, now, in_gap, page_faults - last_page_faults});
    }
    last = now, last_faults = faults, last_page_faults = page_faults;
}

void start_profile() {
    // (As the host's threads are: RR7_PROFILE=0 is off, and <first>-<last> samples only between those flips. The guest's
    // threads were sampled the whole run whatever the range, so a hitch's flips were lost among the rest.)
    const bool hitches = hitch_ms() != 0;
    if (!profile_asked() && !hitches) return;
    g_profiling = profile_asked();
    if (hitches) {
        g_ring.resize(kRing);
        g_wait_ring = new WaitSlot[kWaitRing];
        set_wait_hook(record_wait);
        qilin::rt::log("profile: the guest's threads sampled for flip gaps over %u ms (RR7_PROFILE_HITCH)", hitch_ms());
    }
    std::thread([hitches] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const bool counted = g_profiling && profile_in_window();
            if (!counted && !hitches) continue;
            std::vector<Sample> seen;
            const int64_t now = steady_ns();
            {
                const std::lock_guard lock(g_where_mutex);
                for (const Where& w : g_where) {
                    if (w.ended.load(std::memory_order_relaxed)) continue;
                    Sample s;
                    s.at = now, s.thread = w.thread;
                    if (const char* what = w.what.load(std::memory_order_relaxed)) {
                        const uint32_t number = w.number.load(std::memory_order_relaxed);
                        s.place = number ? kSystemCall | kNumbered | number : kSystemCall | reinterpret_cast<uintptr_t>(what);
                        s.place |= uint64_t{std::min<uint8_t>(w.mark.load(std::memory_order_relaxed), 3)} << kMarkShift;
                    } else if (const Cpu* cpu = w.cpu.load(std::memory_order_relaxed)) {
                        // (Read while the thread runs: a sample, which may be a moment stale.)
                        std::memcpy(&s.pc, &cpu->pc, 4);
                        uint64_t r5;
                        std::memcpy(&r5, &cpu->r[5], 8);
                        s.r5 = static_cast<uint32_t>(std::min<uint64_t>(r5, UINT32_MAX));
                        s.place = lifted_function_at(s.pc);
                        if (hitches) walk_callers(*cpu, w.stack_top.load(std::memory_order_relaxed), s.callers);
                    }
                    seen.push_back(s);
                }
            }
            const std::lock_guard lock(g_profile_mutex);
            if (counted)
                for (const Sample& s : seen) ++g_profile[s.thread][s.place];
            if (!hitches) continue;
            for (const Sample& s : seen) g_ring[g_ring_next++ % kRing] = s;
            // (A hitch is summed once its gap is a few samples past: its flip is told before the sampler's tick ends.)
            for (const Hitch& h : g_hitches)
                if (g_hitches_told < kHitchesTold) ++g_hitches_told, sum_hitch(h), sum_hitch_waits(h);
            g_hitches.clear();
        }
    }).detach();
}

void profile_report() {
    if (!g_profiling) return;
    host_profile_report();
    const std::lock_guard lock(g_profile_mutex);
    // (A thread sampled for under a fortieth of the longest-lived one's samples is left out: one that lived half a second
    // of a 20 s run, or a few milliseconds of a short RR7_PROFILE=<first>-<last> range, where a fixed 500 left out all.)
    uint64_t most = 0;
    for (const auto& [thread, places] : g_profile) {
        uint64_t total = 0;
        for (const auto& [place, n] : places) total += n;
        most = std::max(most, total);
    }
    for (const auto& [thread, places] : g_profile) {
        uint64_t total = 0;
        for (const auto& [place, n] : places) total += n;
        if (total * 40 < most) continue;
        std::vector<std::pair<uint64_t, uint64_t>> top(places.begin(), places.end());
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string line;
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            char part[160];
            const double share = 100.0 * static_cast<double>(top[i].second) / static_cast<double>(total);
            if (top[i].first & kSystemCall)
                std::snprintf(part, sizeof part, "%s%.0f%% in %s", i ? ", " : "", share, call_name(top[i].first).c_str());
            else if (top[i].first)
                std::snprintf(part, sizeof part, "%s%.0f%% in %08x", i ? ", " : "", share, static_cast<uint32_t>(top[i].first));
            else
                std::snprintf(part, sizeof part, "%s%.0f%% in its own code", i ? ", " : "", share);
            line += part;
        }
        qilin::rt::log("profile: thread %08x, %llu samples: %s", thread, static_cast<unsigned long long>(total), line.c_str());
    }
}

uint32_t load32(uint32_t address) {
    uint32_t v;
    std::memcpy(&v, guest_memory() + address, 4);
    return std::byteswap(v);
}
void store32(uint32_t address, uint32_t value) {
    const uint32_t v = std::byteswap(value);
    std::memcpy(guest_memory() + address, &v, 4);
}
uint64_t load64(uint32_t address) {
    uint64_t v;
    std::memcpy(&v, guest_memory() + address, 8);
    return std::byteswap(v);
}
void store64(uint32_t address, uint64_t value) {
    const uint64_t v = std::byteswap(value);
    std::memcpy(guest_memory() + address, &v, 8);
}

}  // namespace rr7
