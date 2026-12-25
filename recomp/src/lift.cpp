#include "lift.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

namespace qilin {

using ppu::Insn;
using ppu::Op;

std::string fn_name(uint32_t address) { return std::format("fn_{:08X}", address); }

namespace {

constexpr unsigned kXer = 1, kLr = 8, kCtr = 9;

// Bits mb to me inclusive, numbered from 0 at the most significant, wrapping round if mb > me.
uint64_t mask64(unsigned mb, unsigned me) {
    const uint64_t from = ~uint64_t{0} >> mb;
    const uint64_t to = me == 63 ? ~uint64_t{0} : ~(~uint64_t{0} >> (me + 1));
    return mb <= me ? (from & to) : (from | to);
}

std::string hex64(uint64_t v) { return v < 10 ? std::format("{}ull", v) : std::format("0x{:X}ull", v); }
std::string hex32(uint32_t v) { return std::format("0x{:08X}u", v); }

// " + 16ull" or " - 16ull": a signed constant added to a 64-bit value.
std::string plus(int32_t v) {
    return v < 0 ? std::format(" - {}ull", static_cast<uint64_t>(-static_cast<int64_t>(v))) : std::format(" + {}ull", static_cast<uint64_t>(v));
}
// A sign-extended constant as a 64-bit value.
std::string imm64(int64_t v) { return hex64(static_cast<uint64_t>(v)); }

// `pattern` with each '$' replaced by x and each '#' by y.
std::string fill(std::string_view pattern, const std::string& x, const std::string& y = {}) {
    std::string out;
    for (const char ch : pattern) {
        if (ch == '$') out += x;
        else if (ch == '#') out += y;
        else out += ch;
    }
    return out;
}

// Nothing runs on past it.
bool terminator(const Insn& in) {
    const bool always = (in.rd() & 0x14) == 0x14;
    switch (in.op) {
    case Op::b: return !in.lk();
    case Op::bc: case Op::bclr: case Op::bcctr: return always && !in.lk();
    case Op::tw: case Op::td: case Op::twi: case Op::tdi: return in.rd() == 31;
    default: return false;
    }
}

}  // namespace

bool in_slice(const Insn& in, std::string* why) {
    const auto no = [&](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    if (!in.valid()) return no("an invalid word");
    const ppu::Spec& s = ppu::spec(in.op);
    if (s.flags & ppu::kVector) {
        switch (in.op) {
        case Op::lvx: case Op::stvx: case Op::lvsl: case Op::lvsr: case Op::vand: case Op::vandc: case Op::vor: case Op::vxor: case Op::vnor:
        case Op::vmrghw: case Op::vmrglw: case Op::vadduwm: case Op::vaddfp: case Op::vsubfp: case Op::vmaxfp: case Op::vminfp:
        case Op::vcmpequw: case Op::vcmpeqfp: case Op::vsel: case Op::vperm: case Op::vsldoi: case Op::vmaddfp: case Op::vnmsubfp:
        case Op::vspltw: case Op::vspltisw: case Op::vcfsx: case Op::vctsxs: case Op::vrefp: case Op::vrsqrtefp:
            return true;
        default: return no(std::format("VMX ({})", s.name));
        }
    }
    if (s.flags & ppu::kFloat) {
        switch (in.op) {
        case Op::mtfsfi: case Op::mtfsb0: case Op::mtfsb1: case Op::mcrfs:
            return no(std::format("FPSCR access ({})", s.name));
        case Op::fres: case Op::frsqrte: return no(std::format("an estimate ({})", s.name));
        default: break;
        }
        if ((s.flags & ppu::kRc) && in.rc()) return no(std::format("floating-point record form ({}.)", s.name));
    }
    if ((s.flags & ppu::kOe) && in.oe()) return no(std::format("overflow-enable form ({}o)", s.name));
    switch (in.op) {
    case Op::lmw: case Op::stmw: case Op::lswi: case Op::lswx: case Op::stswi: case Op::stswx:
        return no("multiple or string load/store");
    case Op::lwarx: case Op::ldarx: case Op::stwcx_rc: case Op::stdcx_rc: return no("atomic sequence");
    case Op::mcrxr: return no("mcrxr");
    case Op::dcbz: return no("dcbz");
    case Op::mfspr: case Op::mtspr: {
        const unsigned n = in.spr();
        if (n == kXer || n == kLr || n == kCtr) return true;
        return no(std::format("special-purpose register {}", n));
    }
    default: return true;
    }
}

namespace {

using Slots = std::bitset<kRegisterSlots>;

// ---- what a callee reads and writes (register_effects) ----
// Each function's own part, read off its lifted text as the lifter's dataflow reads it (assigned and used below): per
// instruction, its pieces of text in order, each with what it reads and assigns, and its direct calls (and tail calls);
// and its calls of what isn't known (through a register, a system call, a hook) and throws. A call to a function gives
// its effects at that point; a trap gives nothing.
struct FactEvent {
    Slots uses, defs;
    bool call = false;
    uint32_t callee = 0;
    // The event is where the function leaves (a return or a trap, or with `call` a tail call), or a call or leave whose
    // callee isn't known (`unknown`).
    bool leaves = false, unknown = false;
    bool maybe = false;   // a call that may not happen
    bool trap = false;    // a trap: doesn't come back
    bool system = false;  // a system call: its number in r11
    bool throws = false;  // __builtin_eh_return's epilogue, the pad's address in lr
    int site = -1;        // the lifter's sync site there
};
struct FunctionFacts {
    uint32_t start = 0;
    bool unread = false;   // a local declared that the text wasn't seen to read or write: taken to read and write everything
    bool outside = true;   // LiftInput::called_from_outside
    bool replaced = false; // LiftInput::native: the host's function may run instead, and write less
    Slots entry;           // read before its first instruction
    std::vector<size_t> pads;  // its landing pads' instructions
    std::vector<std::vector<FactEvent>> events;
    std::vector<std::vector<size_t>> succ;
    std::vector<uint32_t> callees;
};

// A backward pass over one function: what is read at each instruction's start before it is written, with the program's
// effects at its calls and `after` read after its returns. `at_call(event, live)` sees each call and what is read after
// it (after a tail call: `after`), growing from round to round. A call that may come back at a landing pad reads what
// the pads do (`pads`); one that may not happen leaves everything as it was.
struct Live {
    std::vector<Slots> in;
    Slots pads;
};
template <class AtCall>
Live liveness(const FunctionFacts& f, const EffectsTable& table, const Slots& after, const AtCall& at_call) {
    const size_t n = f.events.size();
    Live out;
    out.in.resize(n);
    Slots thrown = table.pad_reads;  // (eh_return reads the stack pointer and the pad's address)
    thrown.set(1).set(104);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = n; k-- > 0;) {
            Slots live;
            for (const size_t s : f.succ[k]) live |= out.in[s];
            for (size_t i = f.events[k].size(); i-- > 0;) {
                const FactEvent& ev = f.events[k][i];
                if (ev.trap) continue;
                if (ev.throws) {
                    live |= thrown;
                } else if (ev.call || ev.unknown) {
                    const Slots next = ev.leaves ? after : live;
                    at_call(ev, next);
                    const auto known = ev.call ? table.find(ev.callee) : table.end();
                    Slots reads = known != table.end() ? known->second.reads : table.unknown_reads;
                    if (ev.call && known == table.end()) reads.set();  // (not lifted, or not one of the program's)
                    if (ev.system) reads.set(11);
                    if (!ev.leaves && !ev.maybe) live.reset();
                    live |= reads | (known != table.end() ? next & ~known->second.always : next) | out.pads;
                } else if (ev.leaves) {
                    live |= after;
                } else {
                    live = (live & ~ev.defs) | ev.uses;
                }
            }
            if (live != out.in[k]) out.in[k] = live, changed = true;
        }
        Slots pads = out.pads;
        for (const size_t k : f.pads) pads |= out.in[k];
        if (pads != out.pads) out.pads = pads, changed = true;
    }
    return out;
}

class Emitter {
public:
    explicit Emitter(const LiftInput& f) : f_(f) {
        for (const auto& [a, in] : f.insns) present_.insert(a);
        for (const JumpTable& t : f.tables) tables_[t.at] = &t;
    }

    Lifted run() {
        Lifted out;
        if (!prepare(out)) return out;
        if (!flow()) {
            out.why = error_;
            out.why_at = f_.start;
            return out;
        }
        std::string body;
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            if (labels_.contains(f_.insns[k].first)) body += std::format("L_{:08X}:\n", f_.insns[k].first);
            // A loop's head: guest memory read again each time round (another thread, an SPU or the RSX may change
            // it), and a loop that only reads memory is not one the compiler may take to end or drop.
            if (loop_heads_.contains(f_.insns[k].first)) body += "loop_fence();\n";
            for (const auto& [before, code] : f_.host_before)
                if (before == f_.insns[k].first) body += code;
            body += text_[k];
        }
        body = expand(body);
        if (!f_.left_out.empty()) {  // (the way of another's: quick_way puts it together)
            for (size_t p = 0; (p = body.find(" return;", p)) != std::string::npos; p += 8) body.replace(p, 8, " return true;");
            out.code = std::format("static bool {}_quick(Cpu& c) {{\n    if (!commands_clear_of_frame(c.mem, c.r[3], c.r[1])) return false;\n{}{}}}\n", fn_name(f_.start), prologue(), body);
            out.ok = true;
            return out;
        }
        out.code = f_.landing_pads.empty() ? std::format("void {}(Cpu& c) {{\n{}{}}}\n", fn_name(f_.start), prologue(), body) : entered_at_pads(body);
        if (const NativeBody host = native(); host.function && f_.landing_pads.empty()) {
            // (Its instructions as a body of their own, called only where the host's can't stand in.)
            const std::string name = fn_name(f_.start);
            out.code = std::format("{4}\nstatic void {0}_lifted(Cpu& c) {{\n{1}{2}}}\n"
                                   "void {0}(Cpu& c) {{\n{3}    if (!{5}(c)) {0}_lifted(c);\n}}\n",
                                   name, prologue(), body, f_.keep_pc ? std::format("    c.pc = 0x{:08X}u;\n", f_.start) : std::string(), host.include, host.function);
        }
        if (const std::string quick = quick_way(); !quick.empty()) {
            const std::string name = fn_name(f_.start);
            out.code = std::format("{1}QILIN_NOINLINE static void {0}_whole(Cpu& c) {{\n{2}{3}}}\nvoid {0}(Cpu& c) {{\n    if (!{0}_quick(c)) {0}_whole(c);\n}}\n", name, quick,
                                   prologue(), body);
            out.quick = true;
        }
        if (f_.rr7_camera_update)
            out.code.insert(0, "namespace rr7 { void update_camera_draw_distance(uint8_t*, uint32_t); }\n");
        if (!f_.rr7_distance_loads.empty())
            out.code.insert(0, "namespace rr7 { uint64_t read_draw_distance(const uint8_t*, uint32_t); }\n");
        if (!f_.declarations.empty()) out.code.insert(0, f_.declarations);
        out.ok = true;
        out.catches = !f_.landing_pads.empty();
        out.eh_returns = eh_returns_;
        out.narrowed = narrowed_;
        return out;
    }

    // What the function itself does to the registers, for register_effects: false if it doesn't lift.
    bool facts(FunctionFacts& out) {
        Lifted unused;
        if (!prepare(unused) || !cut()) return false;
        collect(out);
        return true;
    }

private:
    NativeBody native() const { return f_.native_copy ? NativeBody{"#include \"qilin/rt/native_calls.hpp\"", "native_copy"} : f_.native; }

    // cut()'s events as register_effects and read_after_return take them.
    void collect(FunctionFacts& out) const {
        out.start = f_.start;
        out.outside = f_.called_from_outside;
        out.replaced = native().function != nullptr;
        if (out.replaced) out.entry |= Slots(0x7F8);  // (the host's reads its arguments: r3 to r10)
        if (f_.rr7_camera_update) out.entry.set(3);
        if (!f_.landing_pads.empty()) out.entry.set(1);  // (run_with_landing_pads)
        for (const uint32_t pad : f_.landing_pads) out.pads.push_back(index(pad));
        out.succ = succ_;
        out.events.resize(events_.size());
        Locals mentioned;
        for (size_t k = 0; k < events_.size(); ++k)
            for (const Event& e : events_[k]) {
                FactEvent fe;
                if (e.site < 0) {
                    fe.uses = e.uses;
                    fe.defs = e.defs;
                    mentioned |= e.uses | e.defs;
                } else {
                    if (e.reload) continue;
                    const Site& site = sites_[static_cast<size_t>(e.site)];
                    if (site.kind == Site::kFlush) continue;
                    fe.site = e.site;
                    fe.leaves = site.kind == Site::kLeave;
                    fe.maybe = site.kind == Site::kCallIf;
                    fe.trap = site.reach == Site::kTrap;
                    fe.system = site.reach == Site::kSystem;
                    fe.throws = site.reach == Site::kThrow;
                    if (site.reach != Site::kDirect) {
                        fe.unknown = site.reach != Site::kNothing && site.reach != Site::kTrap;
                        if (fe.leaves || fe.unknown) out.events[k].push_back(fe);
                        continue;
                    }
                    fe.call = true;
                    fe.callee = site.callee;
                    out.callees.push_back(site.callee);
                }
                out.events[k].push_back(fe);
            }
        // Every local the function declares must be one its text was seen to read or write: else the reading of the
        // text above has missed something, and the function is taken to read and write everything.
        if ((declared() & ~mentioned).any()) out.unread = true;
        std::ranges::sort(out.callees);
        out.callees.erase(std::ranges::unique(out.callees).begin(), out.callees.end());
    }

    // ---- the way through a function that makes no call (LiftInput::quick_way) ----
    //
    // A compiled function that may call saves the registers it uses in its stack frame before it knows whether it will, and
    // loads them again at its end. The host's compiler must do all of that, and keep what the calls need besides. On the
    // way without a call the saved registers are the Cpu's, unchanged: lifted on its own, that way neither loads them nor
    // writes them back, and has the host's registers to itself. (It still stores them in the frame: memory is as the
    // function leaves it.) Where the whole function would call, it gives up, having written only what the whole function,
    // run from its start, writes first again.
    //
    // That a register loaded from the frame is the one saved there is read off the instructions (Frame). So is that every
    // store goes to the frame, to the context r3 points to or to the commands its `current` does; and that those two are
    // clear of the frame is checked as it runs: cpu.hpp's commands_clear_of_frame.
    struct Frame {
        struct Value {
            // Local `at`'s at the function's start; the stack pointer's then, and `at`; something made of the context's `current`.
            enum Kind : uint8_t { kUnknown, kEntry, kPlace, kCommands } kind = kUnknown;
            int32_t at = 0;
            bool operator==(const Value&) const = default;
        };
        std::array<Value, kRegisterSlots> local{};
        std::map<int32_t, Value> saved;  // doublewords stored whole, by their place from the stack pointer at the start
        bool operator==(const Frame&) const = default;

        bool as_at_start(size_t n) const { return local[n] == (n == 1 ? Value{Value::kPlace, 0} : Value{Value::kEntry, static_cast<int32_t>(n)}); }
        void meet(const Frame& o) {
            for (size_t n = 0; n < local.size(); ++n)
                if (local[n] != o.local[n]) local[n] = {};
            std::erase_if(saved, [&](const auto& s) { const auto it = o.saved.find(s.first); return it == o.saved.end() || it->second != s.second; });
        }
    };
    // What an instruction leaves of that; and where it stores, if it does.
    enum class Stores : uint8_t { kNothing, kFrame, kCommands, kElsewhere };
    Stores in_frame(size_t k, Frame& s) const {
        const Insn& in = f_.insns[k].second;
        using Value = Frame::Value;
        const unsigned d = in.rd(), a = in.ra();
        const auto moved = [](Value v, int32_t by) { return v.kind == Value::kPlace ? Value{Value::kPlace, v.at + by} : v.kind == Value::kCommands ? v : Value{}; };
        const Value context{Value::kEntry, 3};
        size_t to = kLocals;
        Value made;
        Stores stores = Stores::kNothing;
        int32_t size = 0, by = 0;
        switch (in.op) {
        case Op::addi: to = d; made = a ? moved(s.local[a], in.simm()) : Value{}; break;
        case Op::or_: to = a; made = d == in.rb() ? s.local[d] : Value{}; break;
        case Op::rldicl: case Op::rlwinm: to = a; made = s.local[d].kind == Value::kCommands ? s.local[d] : Value{}; break;
        case Op::add: to = d; made = s.local[a].kind == Value::kCommands ? s.local[a] : s.local[in.rb()].kind == Value::kCommands ? s.local[in.rb()] : Value{}; break;
        case Op::lwz: to = d; made = a && s.local[a] == context && in.simm() == 8 ? Value{Value::kCommands, 0} : Value{}; break;
        case Op::mfspr: to = d; made = in.spr() == kLr ? s.local[kLrAt] : Value{}; break;
        case Op::mtspr:
            if (in.spr() == kLr) to = kLrAt, made = s.local[d];
            break;
        case Op::ld:
            to = d;
            if (const Value from = a ? moved(s.local[a], in.ds()) : Value{}; from.kind == Value::kPlace)
                if (const auto it = s.saved.find(from.at); it != s.saved.end()) made = it->second;
            break;
        case Op::stb: size = 1; by = in.simm(); break;
        case Op::sth: size = 2; by = in.simm(); break;
        case Op::stw: case Op::stfs: size = 4; by = in.simm(); break;
        case Op::std: case Op::stdu: size = 8; by = in.ds(); break;
        default:
            if (text_[k].find("write") != std::string::npos || text_[k].find("stvx") != std::string::npos) stores = Stores::kElsewhere;
            break;
        }
        if (size) {
            const Value place = a ? moved(s.local[a], by) : Value{};
            stores = place.kind == Value::kPlace ? Stores::kFrame : place.kind == Value::kCommands || (a && s.local[a] == context && by >= 0 && by + size <= 12) ? Stores::kCommands : Stores::kElsewhere;
            if (stores == Stores::kFrame) {
                std::erase_if(s.saved, [&](const auto& one) { return one.first < place.at + size && one.first + 8 > place.at; });
                if (size == 8 && s.local[d].kind != Value::kUnknown) s.saved[place.at] = s.local[d];
            }
            if (in.op == Op::stdu) to = a, made = place;
        }
        for (size_t n = 0; n < s.local.size(); ++n)
            if (assigns_[k][n]) s.local[n] = {};
        if (to < kLocals) s.local[to] = made;
        return stores;
    }
    // The frame at each instruction reached from the first through those `within`.
    std::vector<std::optional<Frame>> frames(const std::vector<bool>& within) const {
        std::vector<std::optional<Frame>> at(f_.insns.size());
        Frame start;
        for (size_t n = 0; n < kLocals; ++n) start.local[n] = {Frame::Value::kEntry, static_cast<int32_t>(n)};
        start.local[1] = {Frame::Value::kPlace, 0};
        at[0] = start;
        std::vector<size_t> work{0};
        while (!work.empty()) {
            const size_t k = work.back();
            work.pop_back();
            Frame s = *at[k];
            in_frame(k, s);
            for (const size_t to : succ_[k]) {
                if (!within[to]) continue;
                Frame met = s;
                if (at[to]) met.meet(*at[to]);
                if (at[to] && met == *at[to]) continue;
                at[to] = std::move(met);
                work.push_back(to);
            }
        }
        return at;
    }
    // The way without a call, lifted as a function that returns whether it went it; or nothing where there is no such way,
    // or the function writes anything but its frame before it is known to go it.
    std::string quick_way() const {
        const size_t n = f_.insns.size();
        if (!f_.quick_way || !f_.effects || f_.keep_pc || f_.keep_registers || !n || !f_.landing_pads.empty() || !f_.copies.empty() || !f_.tables.empty() ||
            !f_.host_before.empty() || native().function || !f_.rr7_distance_loads.empty() || f_.rr7_camera_update)
            return {};
        // What it reaches without a call, and what of that reaches a return so.
        std::vector<bool> plain(n), returns(n), reached(n), within(n);
        for (size_t k = 0; k < n; ++k) {
            plain[k] = true;
            for (const Event& e : events_[k])
                if (e.site >= 0) (sites_[static_cast<size_t>(e.site)].reach == Site::kNothing ? returns : plain)[k] = sites_[static_cast<size_t>(e.site)].reach == Site::kNothing;
            if (text_[k].find("c.") != std::string::npos) plain[k] = false;  // (the Cpu's own: XER's count, the FPSCR)
        }
        std::vector<size_t> work{0};
        if (plain[0]) reached[0] = true;
        while (!work.empty()) {
            const size_t k = work.back();
            work.pop_back();
            for (const size_t to : succ_[k])
                if (plain[to] && !reached[to]) reached[to] = true, work.push_back(to);
        }
        for (bool again = true; again;) {
            again = false;
            for (size_t k = n; k-- > 0;) {
                const bool in = reached[k] && (returns[k] || std::ranges::any_of(succ_[k], [&](size_t to) { return within[to]; }));
                if (in && !within[k]) within[k] = again = true;
            }
        }
        if (!within[0]) return {};
        // Where it gives up nothing may have been written: from there back, only the frame.
        const std::vector<std::optional<Frame>> frame = frames(within);
        std::vector<bool> before(n);
        LiftInput way = f_;
        way.quick_way = false;
        std::erase_if(way.insns, [&](const auto& i) { return !within[index(i.first)]; });
        for (size_t k = 0; k < n; ++k) {
            if (!within[k]) way.left_out.insert(f_.insns[k].first);
            before[k] = within[k] && std::ranges::any_of(succ_[k], [&](size_t to) { return !within[to]; });
        }
        if (std::ranges::find(before, true) == before.end()) return {};  // (it never calls)
        for (bool again = true; again;) {
            again = false;
            for (size_t k = n; k-- > 0;)
                if (within[k] && !before[k] && std::ranges::any_of(succ_[k], [&](size_t to) { return before[to]; })) before[k] = again = true;
        }
        for (size_t k = 0; k < n; ++k)
            if (within[k]) {
                Frame s = *frame[k];
                const Stores stores = in_frame(k, s);
                if (stores == Stores::kElsewhere || (before[k] && stores == Stores::kCommands)) return {};
            }
        const Lifted out = Emitter(way).run();
        return out.ok ? out.code : std::string();
    }

    // ---- small functions copied in (LiftInput::copies) ----
    // The copy an address of `insns` lies in, or nullptr: the function's own code.
    const InlineCopy* copy_of(uint32_t a) const {
        if (a < kCopies) return nullptr;
        const auto it = std::ranges::upper_bound(f_.copies, a, {}, &InlineCopy::at);
        return &*std::prev(it);
    }
    // The copy that stands for the call (or tail call) at `a`, or nullptr.
    const InlineCopy* copy_for(uint32_t a) const {
        const auto it = calls_copied_.find(a);
        return it == calls_copied_.end() ? nullptr : it->second;
    }
    // The guest's own address of an instruction.
    uint32_t real(uint32_t a) const {
        const InlineCopy* const c = copy_of(a);
        return c ? a - c->at + c->of : a;
    }
    // Where a branch at `a` goes: an instruction of the same body (`inside`, an address of `insns`), or a function.
    struct Target {
        uint32_t to;
        bool inside;
    };
    Target goes_to(uint32_t a, const Insn& in) const {
        const InlineCopy* const c = copy_of(a);
        const uint32_t t = in.branch_target(real(a));
        if (!c) return {t, present_.contains(t)};
        if (in.lk()) return {t, false};  // (a call, of the copied function itself perhaps: of the function, not the copy)
        return t >= c->of && t - c->of < c->size && present_.contains(t - c->of + c->at) ? Target{t - c->of + c->at, true} : Target{t, false};
    }
    // The label a return at `a` goes to, in a copy whose call was not a tail call; or 0.
    uint32_t goes_back(uint32_t a) const {
        const InlineCopy* const c = copy_of(a);
        return c ? c->back : 0;
    }

    // The function's text, with placeholders: false (and why in `out`) if it isn't lifted.
    bool prepare(Lifted& out) {
        for (const auto& [a, in] : f_.insns) {
            std::string why;
            if (!in_slice(in, &why)) {
                out.why = why;
                out.why_at = a;
                return false;
            }
        }
        for (const InlineCopy& c : f_.copies) {
            calls_copied_[c.call] = &c;
            labels_.insert(c.at);
            if (c.back) labels_.insert(c.back);
        }
        // Labels: every branch target inside the function, every switch target, every landing pad.
        for (const auto& [a, in] : f_.insns) {
            if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
                const Target t = goes_to(a, in);
                if (t.inside) labels_.insert(t.to);
                if (t.inside && t.to <= a && !counted_loop(t.to, a)) loop_heads_.insert(t.to);
            }
            if (const auto it = tables_.find(a); it != tables_.end())
                for (const uint32_t t : it->second->targets) {
                    labels_.insert(t);
                    if (t <= a) loop_heads_.insert(t);
                }
        }
        for (const uint32_t pad : f_.landing_pads) {
            if (!present_.contains(pad)) {
                out.why = std::format("a landing pad at {:08X} that the function doesn't reach", pad);
                out.why_at = pad;
                return false;
            }
            labels_.insert(pad);
        }
        // Each instruction's text, with placeholders for what the dataflow below decides: the registers written back
        // and read again at each sync site (@S n@, @L n@), each condition-register bit read (@B..@), and each
        // compare's saved operands (@K..@).
        text_.resize(f_.insns.size());
        defs_.assign(f_.insns.size(), {});
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            const auto& [a, in] = f_.insns[k];
            k_ = k;
            std::string line;
            if (!insn(a, in, line)) {
                out.why = error_;
                out.why_at = a;
                return false;
            }
            if (f_.keep_pc && (line.find("read") != std::string::npos || line.find("write") != std::string::npos))
                line = std::format("    c.pc = 0x{:08X}u;{}\n", real(a), f_.keep_registers ? " " + site(Site::kFlush) : std::string()) + line;
            const bool last = k + 1 == f_.insns.size();
            const uint32_t next = last ? 0 : f_.insns[k + 1].first;
            if (!terminator(in) && !tables_.contains(a) && (last || next != a + 4)) {
                // Execution continues past this instruction into code that isn't the next one we have.
                if (f_.falls_into == a + 4) {
                    line += std::format("    {} {}(c); return;\n", site(Site::kLeave, Site::kDirect, a + 4), fn_name(a + 4));
                } else if (f_.left_out.contains(a + 4)) {
                    line += "    return false;\n";
                } else {
                    out.why = std::format("execution runs on to {:08X}", a + 4);
                    out.why_at = a;
                    return false;
                }
            }
            text_[k] = std::move(line);
        }
        return known_addresses();
    }

    // ---- what is known of the registers at each instruction, whatever way led there ----
    //
    // Compiled guest code makes nearly every address anew: `li r0,880; stvx v21,r1,r0`, `addi r9,r1,272; lvx v0,0,r9`,
    // `clrldi r9,r9,32; lwz r0,4(r9)`. Taken as written, each access has an address of its own to the host's compiler,
    // which must add it up, and can't tell that two are one place (a vector kept in the stack frame and read back) or
    // two (a store there, and a load from the matrix beside it). So each is written from the register it was made of and
    // a displacement, where that is the same on every way to it and the register hasn't changed since.
    //
    // Only the low 32 bits are spoken of: all that an address uses. The sum isn't wrapped to 32 bits again, for
    // cpu.hpp's place() and its reason, so displacements are kept to the 16 signed bits it allows.
    struct Low {
        enum Kind : uint8_t { kUnknown, kConstant, kFrom } kind = kUnknown;  // `plus`; the register `reg`'s value and `plus`
        unsigned reg = 0;
        int32_t plus = 0;
        bool operator==(const Low&) const = default;
    };
    struct Known {
        std::array<Low, 32> low{};
        uint32_t zeroed = 0;  // the vector registers that hold zero
    };
    // `x` and a displacement, in terms of what `x`'s register was made of; or unknown.
    Low sum(Low x, int64_t plus) const {
        if (x.kind == Low::kFrom && known_ && known_->low[x.reg].kind != Low::kUnknown) {
            const Low of = known_->low[x.reg];
            if (of.kind == Low::kFrom || x.plus == 0) x = {of.kind, of.reg, of.plus + x.plus};
        }
        const int64_t all = int64_t{x.plus} + plus;
        if (x.kind == Low::kUnknown || all < -32768 || all > 32767) return {};
        x.plus = static_cast<int32_t>(all);
        return x;
    }
    // rA + rB, where one of them is a known constant.
    Low added(unsigned a, unsigned b) const {
        const Low y = sum({Low::kFrom, b, 0}, 0);
        const Low x = sum({Low::kFrom, a, 0}, 0);
        if (y.kind == Low::kConstant && x.kind != Low::kConstant) return sum({Low::kFrom, a, 0}, y.plus);
        if (x.kind == Low::kConstant && y.kind != Low::kConstant) return sum({Low::kFrom, b, 0}, x.plus);
        return {};
    }
    // An indexed access's address: rA|0 + rB. (Only there does r0 as rA mean zero: `add r0,r0,r6` adds r0.)
    Low indexed(unsigned a, unsigned b) const { return a ? added(a, b) : sum({Low::kFrom, b, 0}, 0); }
    // What instruction `k` leaves known.
    void leaves_known(size_t k, Known& s) {
        const Insn& in = f_.insns[k].second;
        const unsigned d = in.rd(), a = in.ra(), b = in.rb();
        // A call may change any register, and what is read again after it is the Cpu's.
        if (text_[k].find("@L") != std::string::npos) {
            s = {};
            return;
        }
        for (const auto& [before, code] : f_.host_before)  // (it runs first, and may change some)
            if (before == f_.insns[k].first) forget(s, assigned(code));
        Low made;
        unsigned to = 32;
        known_ = &s;
        if (in.op == Op::addi) {
            to = d;
            made = a ? sum({Low::kFrom, a, 0}, in.simm()) : Low{Low::kConstant, 0, in.simm()};
        } else if (in.op == Op::add && d != 1) {
            to = d;
            made = added(a, b);
        } else if (in.op == Op::or_ && d == b) {
            to = a;
            made = sum({Low::kFrom, d, 0}, 0);
        } else if (in.op == Op::rldicl && in.sh6() == 0 && in.mb6() <= 32) {  // (clrldi: the low word as it was)
            to = a;
            made = sum({Low::kFrom, d, 0}, 0);
        }
        known_ = nullptr;
        const bool zero = (in.op == Op::vxor && a == b) || (in.op == Op::vor && a == b && ((s.zeroed >> a) & 1u) != 0);
        const Slots& changed = known_defs_[k];
        forget(s, changed);
        if (zero) s.zeroed |= 1u << d;
        if (to < 32 && !(made.kind == Low::kFrom && changed[made.reg])) s.low[to] = made;
    }
    static void forget(Known& s, const Slots& changed) {
        for (unsigned n = 0; n < 32; ++n) {
            if (changed[kVrAt + n]) s.zeroed &= ~(1u << n);
            if (!changed[n]) continue;
            s.low[n] = {};
            for (Low& x : s.low)
                if (x.kind == Low::kFrom && x.reg == n) x = {};
        }
    }
    bool host_code_at(uint32_t a) const {
        return std::ranges::any_of(f_.host_before, [&](const auto& code) { return code.first == a; });
    }
    // To a fixed point over the function, from everything known down; then the accesses' texts again with it.
    bool known_addresses() {
        const size_t n = f_.insns.size();
        if (!n || f_.keep_pc) return true;
        known_defs_.resize(n);
        for (size_t k = 0; k < n; ++k) known_defs_[k] = assigned(text_[k]);
        std::vector<Known> in(n);
        std::vector<bool> reached(n), queued(n);
        std::vector<size_t> work;
        const auto enter = [&](size_t k) {
            reached[k] = true;
            if (!queued[k]) queued[k] = true, work.push_back(k);
        };
        for (const uint32_t pad : f_.landing_pads) enter(index(pad));
        enter(0);
        while (!work.empty()) {
            const size_t k = work.back();
            work.pop_back();
            queued[k] = false;
            Known s = in[k];
            leaves_known(k, s);
            for (const size_t to : successors(k)) {
                if (to >= n) {
                    error_ = "a branch to an instruction that isn't there (a fault in the lifter)";
                    return false;
                }
                Known met = in[to];
                if (!reached[to]) {
                    met = s;
                } else {
                    for (unsigned r = 0; r < 32; ++r)
                        if (met.low[r] != s.low[r]) met.low[r] = {};
                    met.zeroed &= s.zeroed;
                    if (met.low == in[to].low && met.zeroed == in[to].zeroed) continue;
                }
                in[to] = met;
                enter(to);
            }
        }
        for (size_t k = 0; k < n; ++k) {
            const auto& [a, op] = f_.insns[k];
            if (!reached[k] || text_[k].find('@') != std::string::npos || host_code_at(a)) continue;
            const bool access = text_[k].find("(m, ") != std::string::npos;
            if (!access && !(op.op == Op::vmaddfp && in[k].zeroed)) continue;
            if (access && text_[k].find("return;") != std::string::npos) continue;
            known_ = &in[k];
            zeroed_ = in[k].zeroed;
            k_ = k;
            std::string line;
            const bool ok = insn(a, op, line);
            known_ = nullptr;
            zeroed_ = 0;
            if (!ok) return false;
            text_[k] = std::move(line);
        }
        return true;
    }

    // A function with landing pads: the guest's unwinder "returns" into one of them from further down the stack (the
    // eh_return epilogue below throws GuestUnwind). The function is lifted twice: `fn_X_start` entered at its start,
    // as any function is, and `fn_X_pad`, which reads the registers and goes to a pad through a switch at its top, so
    // that only what the pads reach is compiled in it. `fn_X` hands both to the runtime's run_with_landing_pads,
    // whose try runs the second when an exception is for a pad of this activation's (cpu.hpp). The try is in the
    // runtime, once, and neither body has more than one way in from outside: each compiles as a plain function does.
    std::string entered_at_pads(const std::string& body) const {
        std::string enter, pads;
        for (const uint32_t pad : f_.landing_pads) {
            enter += std::format(" case {}: goto L_{:08X};", hex32(pad), pad);
            pads += std::format("{}{}", pads.empty() ? "" : ", ", hex32(pad));
        }
        const std::string name = fn_name(f_.start);
        return std::format("static void {0}_start(Cpu& c) {{\n{1}{3}}}\n"
                           "static void {0}_pad(Cpu& c, uint32_t pad) {{\n{1}    switch (pad) {{{2} default: c.hooks->trap(c, {5}, \"not a landing pad\"); return; }}\n{3}}}\n"
                           "void {0}(Cpu& c) {{\n    static constexpr uint32_t kPads[] = {{{4}}};\n    run_with_landing_pads(c, &{0}_start, &{0}_pad, kPads);\n}}\n",
                           name, prologue(), enter, body, pads, hex32(f_.start));
    }

    // Is the branch at `a` back to `head` one that counts CTR down, with nothing between that sets CTR, calls or leaves
    // by a call? Then the loop ends whatever memory holds, so nothing in it waits for another thread, and its loads
    // need not be made again each time round.
    bool counted_loop(uint32_t head, uint32_t a) const {
        const Insn* const latch = at(a);
        if (!latch || latch->op != Op::bc || (latch->rd() & 4) || latch->lk()) return false;
        for (auto it = std::ranges::lower_bound(f_.insns, head, {}, &std::pair<uint32_t, Insn>::first); it != f_.insns.end() && it->first <= a; ++it) {
            const Insn& in = it->second;
            const bool branch = in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr;
            if ((branch && in.lk()) || in.op == Op::sc || (in.op == Op::mtspr && in.spr() == kCtr) || in.op == Op::bcctr) return false;
        }
        return true;
    }

    // The instruction at `a`, if the function has one there.
    const Insn* at(uint32_t a) const {
        const auto it = std::ranges::lower_bound(f_.insns, a, {}, &std::pair<uint32_t, Insn>::first);
        return it != f_.insns.end() && it->first == a ? &it->second : nullptr;
    }

    // Register uses, recorded as the body is emitted.
    std::string R(unsigned n) {
        gprs_.insert(n);
        return std::format("r{}", n);
    }
    std::string CR(unsigned n) {
        crs_.insert(n);
        return std::format("cr{}", n);
    }
    std::string F(unsigned n) {
        fprs_.insert(n);
        return std::format("f{}", n);
    }
    std::string V(unsigned n) {
        vrs_.insert(n);
        return std::format("v{}", n);
    }
    std::string use(const char* n) {
        specials_.insert(n);
        return n;
    }
    std::string SO() { return use("so"); }
    std::string OV() { return use("ov"); }
    std::string CA() { return use("ca"); }
    std::string LR() { return use("lr"); }
    std::string CTR() { return use("ctr"); }

    std::string prologue() const {
        std::string p;
        if (f_.rr7_camera_update) p += "    rr7::update_camera_draw_distance(c.mem, static_cast<uint32_t>(c.r[3]));\n";
        if (memory_) p += "    uint8_t* const m = c.mem;\n";
        for (const unsigned n : gprs_) p += std::format("    uint64_t r{0} = c.r[{0}];\n", n);
        for (const unsigned n : crs_) p += std::format("    uint32_t cr{0} = (c.cr >> {1}) & 15u;\n", n, 28 - 4 * n);
        for (const unsigned n : fprs_) p += std::format("    double f{0} = c.f[{0}];\n", n);
        for (const unsigned n : vrs_) p += std::format("    vmx::Reg v{0} = vmx::get(c.v[{0}]);\n", n);
        if (specials_.contains("lr")) p += "    uint64_t lr = c.lr;\n";
        if (specials_.contains("ctr")) p += "    uint64_t ctr = c.ctr;\n";
        if (specials_.contains("so")) p += "    uint32_t so = c.xer_so;\n";
        if (specials_.contains("ov")) p += "    uint32_t ov = c.xer_ov;\n";
        if (specials_.contains("ca")) p += "    uint32_t ca = c.xer_ca;\n";
        // A compare's operands, kept for the branches that read its result (bit_text below).
        for (unsigned n = 0; n < 8; ++n) {
            if (saved_int_[n]) p += std::format("    uint64_t k{0}a = 0, k{0}b = 0;\n", n);
            if (saved_float_[n]) p += std::format("    double k{0}x = 0, k{0}y = 0;\n", n);
        }
        for (unsigned n = 0; n < 32; ++n)
            if (saved_bool_[n]) p += std::format("    bool kb{} = false;\n", n);
        for (unsigned n = 0; n < 8; ++n)
            if (lazy_[n] && selector_[n]) p += std::format("    uint32_t kf{} = 0u;\n", n);
        return p;
    }

    // ---- the dataflow: what each sync site writes back, and which compares a branch reads directly ----
    //
    // The locals are written back before anything outside the function can see the state (calls, returns, traps),
    // and read again after a call. A local is written back only where it may differ from the Cpu: where some path
    // from the function's start (whose locals were read from the Cpu), from a call (after which every local is read
    // again) or from a write-back has assigned it. That is exact, not a guess about the callee: a local not written
    // back holds what the Cpu holds already. A sync site's text is a placeholder until this is known.
    //
    // A condition-register bit is read straight from the compare that set it when every definition of it reaching
    // the read is a compare of one kind (signed integers, unsigned integers, floating point) or a CR logical
    // operation: the compare's operands are kept in locals (k7a and k7b; k7x and k7y; kb30) and the branch is
    // `if (k7a == k7b)`, which the compiler makes one compare and jump. Otherwise the bit is read from the field's
    // local. The field's local is set at each compare for the reads that can't fold and the write-backs, unless every
    // read of the field there is (a lazy field): every bit read folds, nothing reads the local itself (mfcr, mcrf, a CR
    // logical operation's own field), and at each write-back where it may have changed the field's reaching
    // definitions are all compares of one kind. Then the compares only keep their operands, and the write-back forms
    // the field from them (compare_s(k7a, k7b, so)): a compare and branch in a loop costs no more than that, where
    // before the field was built on every pass for the one write-back at the loop's exit.
    struct Site {
        enum Kind : uint8_t {
            kLeave,   // the function leaves (a return, a tail call, a trap, a throw): written back, nothing after
            kCall,    // a call: written back, then read again
            kCallIf,  // a call that may not happen
            kFlush,   // written back, and the function goes on (--registers: before each memory access)
        } kind;
        // What runs there: nothing of the guest's (a return; a trap, which doesn't come back), a lifted function by its
        // address, or anything at all (a call through a register; a system call, which reads r11 too; a hook; a throw).
        enum Reach : uint8_t { kNothing, kTrap, kDirect, kAll, kSystem, kThrow } reach = kAll;
        uint32_t callee = 0;
    };
    // What each condition-register bit's reaching definitions are, as the dataflow carries them.
    enum Fold : uint8_t { kUnreached, kOpaque, kSigned, kUnsigned, kFloat, kBool };
    static constexpr unsigned kFprAt = 32, kVrAt = 64, kCrAt = 96, kLrAt = 104, kCtrAt = 105, kSoAt = 106, kOvAt = 107, kCaAt = 108, kLocals = 109;
    using Locals = std::bitset<kLocals>;
    static_assert(kLocals == kRegisterSlots, "lift.hpp's RegisterEffects number the locals as the dataflow does");
    struct Save {
        Fold kind;        // kSigned, kUnsigned, kFloat (a field's bits) or kBool (one bit)
        unsigned target;  // the field, or for kBool the bit
        std::string a, b;
        std::string field = {};  // a compare's assignment of its field (`cr7 = compare_s(...);`), left out where the field is lazy
    };

    // A sync site's placeholder (its write-back).
    std::string site(Site::Kind kind, Site::Reach reach = Site::kAll, uint32_t callee = 0) {
        sites_.push_back({kind, reach, callee});
        return std::format("@S{}@", sites_.size() - 1);
    }
    // A call's sync site: the write-back before it and what is read again after it. `callee` is the lifted function
    // called, or 0 for anything else (a call through a register, a system call, a hook).
    std::pair<std::string, std::string> call_site(bool conditional, uint32_t callee = 0, Site::Reach unknown = Site::kAll) {
        std::string out = site(conditional ? Site::kCallIf : Site::kCall, callee ? Site::kDirect : unknown, callee);
        return {std::move(out), std::format("@L{}@", sites_.size() - 1)};
    }
    // Notes the current instruction's definition of condition-register bits, of a kind a later read can fold; the
    // placeholder is where its operands are kept, if any read does fold.
    std::string saves(Fold kind, unsigned target, std::string a, std::string b = {}) {
        if (kind == kBool) defs_[k_][target] = kBool;
        else
            for (unsigned i = 0; i < (kind == kFloat ? 4u : 3u); ++i) defs_[k_][4 * target + i] = kind;  // (an integer compare's SO bit isn't kept)
        saves_.push_back({kind, target, std::move(a), std::move(b)});
        return std::format("@K{}@", saves_.size() - 1);
    }
    // A compare: its field set to `value` (unless the field turns out lazy), and its operands noted as saves() does.
    // The placeholder @F n.field@ counts as an assignment of the field for the dataflow.
    std::string compare_into(Fold kind, unsigned field, const std::string& value, std::string a, std::string b) {
        const std::string keep = saves(kind, field, std::move(a), std::move(b));
        saves_.back().field = std::format("{} = {};", CR(field), value);
        return std::format("@F{}.{}@{}", saves_.size() - 1, field, keep);
    }

    // The local a name in the lifted text is, or -1.
    static int local_index(std::string_view t) {
        const auto number = [&](size_t from, unsigned limit) -> int {
            if (from >= t.size() || t.size() - from > 2 || (t.size() - from == 2 && t[from] == '0')) return -1;
            unsigned v = 0;
            for (size_t i = from; i < t.size(); ++i) {
                if (t[i] < '0' || t[i] > '9') return -1;
                v = v * 10 + static_cast<unsigned>(t[i] - '0');
            }
            return v < limit ? static_cast<int>(v) : -1;
        };
        if (t == "lr") return kLrAt;
        if (t == "ctr") return kCtrAt;
        if (t == "so") return kSoAt;
        if (t == "ov") return kOvAt;
        if (t == "ca") return kCaAt;
        if (t.starts_with("cr")) {
            const int n = number(2, 8);
            return n < 0 ? -1 : static_cast<int>(kCrAt) + n;
        }
        if (t.empty()) return -1;
        const int n = number(1, 32);
        if (n < 0) return -1;
        switch (t[0]) {
        case 'r': return n;
        case 'f': return static_cast<int>(kFprAt) + n;
        case 'v': return static_cast<int>(kVrAt) + n;
        default: return -1;
        }
    }
    // The locals a piece of lifted text assigns: `x = `, `x -= ` and the like, and the carry's out-parameter `, ca)`;
    // and, unless `compares` is false, the fields of the compares' placeholders.
    static Locals assigned(std::string_view s, bool compares = true) {
        Locals out;
        const auto word = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'; };
        for (size_t i = 0; i < s.size();) {
            if (s[i] == '@') {  // a placeholder; a compare's field (@F n.field@) is an assignment
                const size_t end = s.find('@', i + 1);
                if (compares && i + 1 < s.size() && s[i + 1] == 'F' && end != std::string_view::npos) {
                    const size_t dot = s.find('.', i);
                    if (dot != std::string_view::npos && dot + 2 == end) out.set(kCrAt + static_cast<size_t>(s[dot + 1] - '0'));
                }
                i = end == std::string_view::npos ? s.size() : end + 1;
                continue;
            }
            if (!word(s[i])) {
                ++i;
                continue;
            }
            const size_t start = i;
            while (i < s.size() && word(s[i])) ++i;
            if ((start > 0 && (s[start - 1] == '.' || s[start - 1] == ':')) || (s[start] >= '0' && s[start] <= '9')) continue;
            const int n = local_index(s.substr(start, i - start));
            if (n < 0) continue;
            size_t j = i;
            while (j < s.size() && s[j] == ' ') ++j;
            const bool plain = j < s.size() && s[j] == '=' && (j + 1 >= s.size() || s[j + 1] != '=');
            const bool compound = j + 1 < s.size() && std::string_view("-+|&^").find(s[j]) != std::string_view::npos && s[j + 1] == '=';
            const bool out_parameter = n == static_cast<int>(kCaAt) && j < s.size() && s[j] == ')';
            if (plain || compound || out_parameter) out.set(static_cast<size_t>(n));
        }
        return out;
    }

    // The locals a piece of lifted text reads: every name of one that isn't the target of a plain assignment (`x = `)
    // or the carry's out-parameter (`, ca)`); in the placeholders, the bit reads' fields and what the compares read.
    Locals used(std::string_view s) const {
        Locals out;
        const auto word = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'; };
        for (size_t i = 0; i < s.size();) {
            if (s[i] == '@') {
                const size_t end = s.find('@', i + 1);
                if (end == std::string_view::npos) break;
                const std::string body(s.substr(i + 2, end - i - 2));
                switch (s[i + 1]) {
                case 'T': case 'V': out.set(kCrAt + std::stoul(body.substr(body.find('.') + 1)) / 4); break;
                case 'F': out |= used(saves_[std::stoul(body.substr(0, body.find('.')))].field); break;
                case 'K': {
                    const Save& v = saves_[std::stoul(body)];
                    out |= used(v.a) | used(v.b);
                    break;
                }
                default: break;
                }
                i = end + 1;
                continue;
            }
            if (s[i] == '"') {  // a string (a trap's message)
                const size_t end = s.find('"', i + 1);
                i = end == std::string_view::npos ? s.size() : end + 1;
                continue;
            }
            if (s.substr(i, 2) == "//") break;  // a comment, to the end of the line
            if (!word(s[i])) {
                ++i;
                continue;
            }
            const size_t start = i;
            while (i < s.size() && word(s[i])) ++i;
            if ((start > 0 && (s[start - 1] == '.' || s[start - 1] == ':' || (s[start - 1] == '>' && start > 1 && s[start - 2] == '-'))) || (s[start] >= '0' && s[start] <= '9'))
                continue;
            const int n = local_index(s.substr(start, i - start));
            if (n < 0) continue;
            size_t j = i;
            while (j < s.size() && s[j] == ' ') ++j;
            const bool plain = j < s.size() && s[j] == '=' && (j + 1 >= s.size() || s[j + 1] != '=');
            const bool out_parameter = n == static_cast<int>(kCaAt) && j < s.size() && s[j] == ')';  // (add_carry's and sraw's last: assigned())
            if (!plain && !out_parameter) out.set(static_cast<size_t>(n));
        }
        return out;
    }

    // The function's locals.
    Locals declared() const {
        Locals d;
        for (const unsigned n : gprs_) d.set(n);
        for (const unsigned n : fprs_) d.set(kFprAt + n);
        for (const unsigned n : vrs_) d.set(kVrAt + n);
        for (const unsigned n : crs_) d.set(kCrAt + n);
        const std::pair<const char*, unsigned> specials[] = {{"lr", kLrAt}, {"ctr", kCtrAt}, {"so", kSoAt}, {"ov", kOvAt}, {"ca", kCaAt}};
        for (const auto& [name, at] : specials)
            if (specials_.contains(name)) d.set(at);
        return d;
    }

    static Fold join(Fold x, Fold y) { return x == kUnreached ? y : y == kUnreached ? x : x == y ? x : kOpaque; }

    size_t index(uint32_t a) const {
        return static_cast<size_t>(std::ranges::lower_bound(f_.insns, a, {}, &std::pair<uint32_t, Insn>::first) - f_.insns.begin());
    }
    // Where execution may go from an instruction, within the function.
    std::vector<size_t> successors(size_t k) const {
        const size_t n = f_.insns.size();
        const auto& [a, in] = f_.insns[k];
        std::vector<size_t> next;
        if (const auto it = tables_.find(a); it != tables_.end()) {
            for (const uint32_t t : it->second->targets) next.push_back(index(t));
        } else if (const InlineCopy* const copy = copy_for(a)) {
            next.push_back(index(copy->at));
        } else {
            if (!terminator(in) && k + 1 < n && f_.insns[k + 1].first == a + 4) next.push_back(k + 1);
            const bool branch = in.op == Op::b || in.op == Op::bc, leaves = in.op == Op::bclr || in.op == Op::bcctr;
            if (branch && !in.lk() && goes_to(a, in).inside) next.push_back(index(goes_to(a, in).to));
            else if ((branch || leaves) && !in.lk() && goes_back(a)) next.push_back(index(goes_back(a)));
        }
        return next;
    }
    // Successors, and each instruction's text cut at its sync sites (what each piece reads and assigns).
    bool cut() {
        const size_t n = f_.insns.size();
        std::vector<std::vector<size_t>>& succ = succ_;
        succ.assign(n, {});
        std::vector<std::vector<Event>>& events = events_;
        events.assign(n, {});
        std::vector<Locals>& assigns = assigns_;
        assigns.assign(n, {});
        for (size_t k = 0; k < n; ++k) {
            const uint32_t a = f_.insns[k].first;
            succ[k] = successors(k);
            const std::string_view t = text_[k];
            for (const auto& [before, code] : f_.host_before)  // (what the host's code there reads is read)
                if (before == a) events[k].push_back({-1, assigned(code), used(code)});
            size_t from = 0;
            for (size_t p = 0; (p = t.find('@', p)) != std::string_view::npos;) {
                const size_t end = t.find('@', p + 1);
                if (end == std::string_view::npos) {
                    error_ = "a placeholder of the lifter's cut short (a fault in the lifter)";
                    return false;
                }
                if (t[p + 1] == 'S' || t[p + 1] == 'L') {
                    events[k].push_back({-1, assigned(t.substr(from, p - from)), used(t.substr(from, p - from))});
                    events[k].push_back({std::stoi(std::string(t.substr(p + 2, end - p - 2))), {}, {}, t[p + 1] == 'L'});
                    from = end + 1;
                }
                p = end + 1;
            }
            events[k].push_back({-1, assigned(t.substr(from)), used(t.substr(from))});
            assigns[k] = assigned(t);
            for (const auto& [before, code] : f_.host_before)
                if (before == a) assigns[k] |= assigned(code);
        }
        return true;
    }

    // What each sync site writes back and reads again, by what is known of the whole program (register_effects):
    // - before a call, what the callee may read, and of what it may write and what is read after it before being written
    //   (`live`), all but what it always writes: a register it may write and on some path doesn't must be in the Cpu,
    //   since the local is read again after the call; one nobody reads after it needn't be;
    // - after it, what it may write (with SO, every CR field, whose lazy forms take SO from its local);
    // - at a return, what any caller may read before writing it.
    // What the callee neither reads nor writes stays in the local, still to be written back. In a function with landing
    // pads, a call may come back at one: what the pads read is in the Cpu before each. Where nothing is known, everything.
    void site_masks() {
        Locals all;
        all.set();
        site_write_.assign(sites_.size(), all);
        site_read_.assign(sites_.size(), all);
        if (!f_.effects || f_.keep_registers) return;
        FunctionFacts facts;
        collect(facts);
        if (facts.unread) return;
        const auto self = f_.effects->find(f_.start);
        const Locals after = self == f_.effects->end() ? all : self->second.after;
        std::vector<Locals> live(sites_.size());
        const Locals pads = liveness(facts, *f_.effects, after, [&](const FactEvent& ev, const Locals& next) { live[static_cast<size_t>(ev.site)] |= next; }).pads;
        Locals fields;
        for (unsigned n = 0; n < 8; ++n) fields.set(kCrAt + n);
        for (size_t i = 0; i < sites_.size(); ++i) {
            const Site& site = sites_[i];
            if (site.kind == Site::kFlush || site.reach == Site::kTrap || site.reach == Site::kThrow) continue;
            if (site.reach == Site::kNothing) {
                site_write_[i] = after;
                continue;
            }
            const auto known = site.reach == Site::kDirect ? f_.effects->find(site.callee) : f_.effects->end();
            if (site.reach == Site::kDirect && known == f_.effects->end()) continue;
            RegisterEffects callee = known != f_.effects->end() ? known->second : RegisterEffects{f_.effects->unknown_reads, all, {}, {}};
            if (site.reach == Site::kSystem) callee.reads.set(11);
            if (site.kind == Site::kLeave) {
                site_write_[i] = callee.reads | (after & ~callee.always) | pads;
                narrowed_ += site_write_[i] != all;
                continue;
            }
            if (callee.writes[kSoAt]) callee.writes |= fields;
            site_write_[i] = callee.reads | (live[i] & callee.writes & ~callee.always) | pads;
            site_read_[i] = callee.writes;
            narrowed_ += site_write_[i] != all;
        }
    }

    bool flow() {
        const size_t n = f_.insns.size();
        if (!cut()) return false;
        site_masks();
        // Of a way without a call (left_out): the registers it leaves as it was entered with, the Cpu's still.
        std::vector<std::optional<Frame>> frame;
        if (!f_.left_out.empty()) frame = frames(std::vector<bool>(n, true));
        const std::vector<std::vector<size_t>>& succ = succ_;
        const std::vector<std::vector<Event>>& events = events_;
        const std::vector<Locals>& assigns = assigns_;
        // What each instruction reads again after its calls.
        std::vector<Locals> reloads(n);
        for (size_t k = 0; k < n; ++k)
            for (const Event& e : events[k])
                if (e.reload) reloads[k] |= site_read_[static_cast<size_t>(e.site)];
        // Forward to a fixed point: the locals that may differ from the Cpu, and each CR bit's reaching definitions.
        std::vector<Locals> dirty_in(n);
        std::vector<std::array<Fold, 32>> fold_in(n);
        for (auto& f : fold_in) f.fill(kUnreached);
        std::vector<bool> reached(n);
        const auto enter = [&](size_t k) {  // the start, and a landing pad (entered with every local read from the Cpu)
            reached[k] = true;
            fold_in[k].fill(kOpaque);
        };
        if (n) enter(0);
        for (const uint32_t pad : f_.landing_pads) enter(index(pad));
        site_dirty_.assign(sites_.size(), {});
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = 0; k < n; ++k) {
                if (!reached[k]) continue;
                Locals cur = dirty_in[k];
                for (const Event& e : events[k]) {
                    if (e.site < 0) {
                        cur |= e.defs;
                        continue;
                    }
                    if (e.reload) continue;
                    const size_t site = static_cast<size_t>(e.site);
                    site_dirty_[site] |= cur & site_write_[site];
                    // After a call: what was written back is in the Cpu, what is read again is the Cpu's; the rest
                    // (neither read nor written by the callee) is as it was. A call that may not happen changes nothing.
                    const Site::Kind kind = sites_[site].kind;
                    // (What the callee may write is read again, so it is the Cpu's even where nothing needed it written back.)
                    if (kind == Site::kCall) cur &= ~(site_write_[site] | site_read_[site]);
                    if (kind == Site::kFlush) cur.reset();
                }
                if (!frame.empty() && frame[k]) {
                    Frame s = *frame[k];
                    in_frame(k, s);
                    for (size_t local = 0; local < kLocals; ++local)
                        if (s.as_at_start(local)) cur.reset(local);
                }
                std::array<Fold, 32> fold = fold_in[k];
                for (unsigned field = 0; field < 8; ++field)
                    if (assigns[k][kCrAt + field])
                        for (unsigned i = 0; i < 4; ++i) fold[4 * field + i] = kOpaque;
                for (unsigned bit = 0; bit < 32; ++bit)
                    if (defs_[k][bit] != kUnreached) fold[bit] = defs_[k][bit];
                for (unsigned field = 0; field < 8; ++field)
                    if (reloads[k][kCrAt + field])
                        for (unsigned i = 0; i < 4; ++i) fold[4 * field + i] = kOpaque;
                for (const size_t s : succ[k]) {
                    const Locals merged = dirty_in[s] | cur;
                    std::array<Fold, 32> joined{};
                    for (unsigned bit = 0; bit < 32; ++bit) joined[bit] = join(fold_in[s][bit], fold[bit]);
                    if (!reached[s] || merged != dirty_in[s] || joined != fold_in[s]) {
                        reached[s] = true;
                        dirty_in[s] = merged;
                        fold_in[s] = joined;
                        changed = true;
                    }
                }
            }
        }
        fold_ = std::move(fold_in);
        lazy_fields(assigns);
        const Locals all = declared();
        for (const Locals& d : site_dirty_)
            if ((d & ~all).any()) {
                error_ = "a local to be written back that the function doesn't declare (a fault in the lifter)";
                return false;
            }
        return true;
    }

    // Does a bit read fold (bit_text below)? Unreached code doesn't count against a lazy field.
    static bool folds(Fold kind, unsigned bit) {
        return kind == kUnreached || kind == kFloat || kind == kBool || ((kind == kSigned || kind == kUnsigned) && (bit & 3) != 3);
    }
    // The kind a field's local can be formed from at a write-back, or kOpaque: all its bits' reaching definitions
    // compares of one kind (an integer compare's SO bit is the `so` it was made with: see lazy_fields).
    static Fold field_kind(const std::array<Fold, 32>& fold, unsigned field) {
        const Fold k = fold[4 * field];
        if (k == kUnreached) return fold[4 * field + 1] == kUnreached && fold[4 * field + 2] == kUnreached ? kUnreached : kOpaque;
        if (k != kSigned && k != kUnsigned && k != kFloat) return kOpaque;
        for (unsigned i = 1; i < (k == kFloat ? 4u : 3u); ++i)
            if (fold[4 * field + i] != k) return kOpaque;
        return k;
    }
    // Which fields are lazy (see "the dataflow"), and how each write-back forms them. Where compares and the field as
    // the Cpu held it (at the start, after a call) both reach a write-back, or compares of different kinds, a small
    // local says which (kf7: 0 the field's local, else the kind of the last compare); the compiler sees it constant
    // on each path, so it costs nothing on them.
    static unsigned kind_code(Fold kind) { return kind == kSigned ? 1u : kind == kUnsigned ? 2u : 3u; }
    void lazy_fields(const std::vector<Locals>& assigns) {
        bool has_compare[8] = {}, int_compare[8] = {};
        for (const Save& v : saves_)
            if (!v.field.empty()) {
                has_compare[v.target] = true;
                int_compare[v.target] |= v.kind != kFloat;
                kinds_[v.target] |= 1u << kind_code(v.kind);
            }
        for (unsigned f = 0; f < 8; ++f) lazy_[f] = has_compare[f];
        // An integer compare's SO bit is XER's SO when it ran: the write-back's `so` is that one unless the function
        // sets SO itself (mtxer) somewhere.
        bool sets_so = false;
        for (const Locals& a : assigns) sets_so |= a[kSoAt];
        for (unsigned f = 0; f < 8; ++f)
            if (sets_so && int_compare[f]) lazy_[f] = false;
        site_kind_.assign(sites_.size(), {});
        const auto word = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'; };
        for (size_t k = 0; k < text_.size(); ++k) {
            const std::string_view t = text_[k];
            // Any other assignment of the field (mtcrf, mcrf, a CR logical operation, a vector compare's CR6).
            const Locals literal = assigned(t, false);
            for (unsigned f = 0; f < 8; ++f)
                if (literal[kCrAt + f]) lazy_[f] = false;
            // Bit reads that don't fold, and the field's local read by name (outside the placeholders, as anything
            // but the target of a plain assignment).
            for (size_t i = 0; i < t.size(); ++i) {
                if (t[i] == '@') {
                    const size_t end = t.find('@', i + 1);
                    if (end == std::string_view::npos) break;
                    if (t[i + 1] == 'T' || t[i + 1] == 'V') {
                        const std::string_view body = t.substr(i + 2, end - i - 2);
                        const unsigned bit = static_cast<unsigned>(std::stoul(std::string(body.substr(body.find('.') + 1))));
                        if (!folds(fold_[k][bit], bit)) lazy_[bit >> 2] = false;
                    }
                    i = end;
                    continue;
                }
                if (t.substr(i, 2) != "cr" || i + 2 >= t.size() || t[i + 2] < '0' || t[i + 2] > '7') continue;
                if ((i > 0 && (word(t[i - 1]) || t[i - 1] == '.' || t[i - 1] == ':')) || (i + 3 < t.size() && word(t[i + 3]))) continue;
                size_t j = i + 3;
                while (j < t.size() && t[j] == ' ') ++j;
                const bool assignment = j < t.size() && t[j] == '=' && (j + 1 >= t.size() || t[j + 1] != '=');
                if (!assignment) lazy_[t[i + 2] - '0'] = false;
            }
            // The write-backs: the fields' reaching definitions there (the instruction's own, if it assigned the
            // field before the site).
            std::array<Fold, 32> after = fold_[k];
            for (unsigned field = 0; field < 8; ++field)
                if (assigns[k][kCrAt + field])
                    for (unsigned i = 0; i < 4; ++i) after[4 * field + i] = kOpaque;
            for (unsigned bit = 0; bit < 32; ++bit)
                if (defs_[k][bit] != kUnreached) after[bit] = defs_[k][bit];
            Locals before;
            for (const Event& e : events_[k]) {
                if (e.site < 0) {
                    before |= e.defs;
                    continue;
                }
                if (e.reload) continue;
                const size_t site = static_cast<size_t>(e.site);
                for (unsigned field = 0; field < 8; ++field) {
                    if (!site_dirty_[site][kCrAt + field]) continue;
                    const Fold kind = field_kind(before[kCrAt + field] ? after : fold_[k], field);
                    site_kind_[site][field] = kind;
                    if (kind == kOpaque) selector_[field] = true;
                }
            }
        }
        for (unsigned f = 0; f < 8; ++f)
            if (lazy_[f])
                for (const Save& v : saves_)
                    if (!v.field.empty() && v.target == f) (v.kind == kFloat ? saved_float_ : saved_int_)[f] = true;
    }

    // A read of condition-register bit `bit` at the current instruction: as a truth value (`truth`) or as 0 or 1.
    std::string cr_read(unsigned bit, bool truth) {
        CR(bit >> 2);
        return std::format("@{}{}.{}@", truth ? 'T' : 'V', k_, bit);
    }
    // A bit read, now that the dataflow is done.
    std::string bit_text(size_t k, unsigned bit, bool truth) {
        const unsigned field = bit >> 2, which = bit & 3;
        const Fold kind = fold_[k][bit];
        std::string e;
        switch (kind) {
        case kSigned: case kUnsigned:
            if (which == 3) break;
            saved_int_[field] = true;
            e = which == 2 ? std::format("k{0}a == k{0}b", field)
                : kind == kSigned ? std::format("static_cast<int64_t>(k{0}a) {1} static_cast<int64_t>(k{0}b)", field, which == 0 ? '<' : '>')
                                  : std::format("k{0}a {1} k{0}b", field, which == 0 ? '<' : '>');
            break;
        case kFloat:
            saved_float_[field] = true;
            // (through fp's compares, which read denormals as the guest does when the thread treats them as zero)
            e = which == 3 ? std::format("fp::fnan(k{0}x) || fp::fnan(k{0}y)", field)
                : which == 2 ? std::format("fp::feq(k{0}x, k{0}y)", field)
                             : std::format("fp::{1}(k{0}x, k{0}y)", field, which == 0 ? "flt" : "fgt");
            break;
        case kBool:
            saved_bool_[bit] = true;
            e = std::format("kb{}", bit);
            break;
        default: break;
        }
        if (e.empty()) return truth ? std::format("(cr{} & {}u)", field, 8u >> which) : std::format("((cr{} >> {}) & 1u)", field, 3 - which);
        return truth ? "(" + e + ")" : "static_cast<uint32_t>(" + e + ")";
    }

    // The placeholders, filled in.
    std::string expand(const std::string& code) {
        const auto write_back = [&](size_t site) {
            const Locals& d = site_dirty_[site];
            std::string s;
            for (const unsigned n : gprs_)
                if (d[n]) s += std::format("c.r[{0}] = r{0}; ", n);
            for (const unsigned n : fprs_)
                if (d[kFprAt + n]) s += std::format("c.f[{0}] = f{0}; ", n);
            for (const unsigned n : vrs_)
                if (d[kVrAt + n]) s += std::format("vmx::put(c.v[{0}], v{0}); ", n);
            uint32_t keep = 0xFFFFFFFFu;
            std::string merged;
            for (const unsigned n : crs_)
                if (d[kCrAt + n]) {
                    keep &= ~(15u << (28 - 4 * n));
                    std::string value = std::format("cr{}", n);
                    if (lazy_[n]) {
                        const auto formed = [&](Fold kind) {
                            return kind == kSigned ? std::format("compare_s(static_cast<int64_t>(k{0}a), static_cast<int64_t>(k{0}b), so)", n)
                                 : kind == kUnsigned ? std::format("compare_u(k{0}a, k{0}b, so)", n)
                                                     : std::format("fp::fcompare(k{0}x, k{0}y)", n);
                        };
                        const Fold kind = site_kind_[site][n];
                        if (kind == kSigned || kind == kUnsigned || kind == kFloat) value = formed(kind);
                        else if (kind == kOpaque)
                            for (const Fold k : {kFloat, kUnsigned, kSigned})
                                if (kinds_[n] & (1u << kind_code(k))) value = std::format("(kf{} == {}u ? {} : {})", n, kind_code(k), formed(k), value);
                    }
                    merged += std::format("{}({} << {})", merged.empty() ? "" : " | ", value, 28 - 4 * n);
                }
            if (!merged.empty()) s += keep ? std::format("c.cr = (c.cr & {}) | {}; ", hex32(keep), merged) : std::format("c.cr = {}; ", merged);
            const std::pair<const char*, unsigned> specials[] = {{"lr", kLrAt}, {"ctr", kCtrAt}};
            for (const auto& [name, at] : specials)
                if (d[at]) s += std::format("c.{0} = {0}; ", name);
            const std::pair<const char*, unsigned> xer[] = {{"so", kSoAt}, {"ov", kOvAt}, {"ca", kCaAt}};
            for (const auto& [name, at] : xer)
                if (d[at]) s += std::format("c.xer_{0} = {0}; ", name);
            return s;
        };
        const auto read_again = [&](size_t site) {
            const Locals& d = site_read_[site];
            std::string s;
            for (const unsigned n : gprs_)
                if (d[n]) s += std::format("r{0} = c.r[{0}]; ", n);
            for (const unsigned n : fprs_)
                if (d[kFprAt + n]) s += std::format("f{0} = c.f[{0}]; ", n);
            for (const unsigned n : vrs_)
                if (d[kVrAt + n]) s += std::format("v{0} = vmx::get(c.v[{0}]); ", n);
            for (const unsigned n : crs_)
                if (d[kCrAt + n]) s += std::format("cr{0} = (c.cr >> {1}) & 15u; ", n, 28 - 4 * n);
            for (unsigned n = 0; n < 8; ++n)
                if (lazy_[n] && selector_[n] && d[kCrAt + n]) s += std::format("kf{} = 0u; ", n);
            const std::pair<const char*, unsigned> specials[] = {{"lr", kLrAt}, {"ctr", kCtrAt}};
            for (const auto& [name, at] : specials)
                if (specials_.contains(name) && d[at]) s += std::format("{0} = c.{0}; ", name);
            const std::pair<const char*, unsigned> xer[] = {{"so", kSoAt}, {"ov", kOvAt}, {"ca", kCaAt}};
            for (const auto& [name, at] : xer)
                if (specials_.contains(name) && d[at]) s += std::format("{0} = c.xer_{0}; ", name);
            return s;
        };
        // Two passes: the bit reads decide which compares keep their operands.
        const auto pass = [&](const std::string& in, bool keeps) {
            std::string out;
            out.reserve(in.size() + in.size() / 2);
            size_t from = 0;
            for (size_t p; (p = in.find('@', from)) != std::string::npos;) {
                const size_t end = in.find('@', p + 1);
                const char kind = in[p + 1];
                const std::string body = in.substr(p + 2, end - p - 2);
                out.append(in, from, p - from);
                from = end + 1;
                if (keeps != (kind == 'K')) {
                    out.append(in, p, end + 1 - p);
                    continue;
                }
                switch (kind) {
                case 'S': out += write_back(std::stoul(body)); break;
                case 'F': {
                    const Save& v = saves_[std::stoul(body.substr(0, body.find('.')))];
                    if (!lazy_[v.target]) out += " " + v.field;
                    else if (selector_[v.target]) out += std::format(" kf{} = {}u;", v.target, kind_code(v.kind));
                    break;
                }
                case 'L': out += read_again(std::stoul(body)); break;
                case 'T': case 'V': {
                    const size_t dot = body.find('.');
                    out += bit_text(std::stoul(body.substr(0, dot)), static_cast<unsigned>(std::stoul(body.substr(dot + 1))), kind == 'T');
                    break;
                }
                case 'K': {
                    const Save& s = saves_[std::stoul(body)];
                    if (s.kind == kBool) {
                        if (saved_bool_[s.target]) out += std::format(" kb{} = {};", s.target, s.a);
                    } else if (s.kind == kFloat) {
                        if (saved_float_[s.target]) out += std::format(" k{0}x = {1}; k{0}y = {2};", s.target, s.a, s.b);
                    } else if (saved_int_[s.target]) {
                        out += std::format(" k{0}a = static_cast<uint64_t>({1}); k{0}b = static_cast<uint64_t>({2});", s.target, s.a, s.b);
                    }
                    break;
                }
                default: break;
                }
            }
            out.append(in, from);
            return out;
        };
        return pass(pass(code, false), true);
    }

    // The condition of a bc/bclr/bcctr, after decrementing CTR if BO says so.
    std::string condition(const Insn& in, std::string& pre) {
        const unsigned bo = in.rd(), bi = in.ra();
        std::vector<std::string> parts;
        if (!(bo & 4)) {
            pre += std::format("{0} -= 1ull; ", CTR());
            parts.push_back((bo & 2) ? "ctr == 0ull" : "ctr != 0ull");
        }
        if (!(bo & 0x10)) {
            const std::string bit = cr_read(bi, true);
            parts.push_back((bo & 8) ? bit : "!" + bit);
        }
        if (parts.empty()) return "true";
        std::string c = parts[0];
        for (size_t k = 1; k < parts.size(); ++k) c += " && " + parts[k];
        return c;
    }

    // A transfer at `pc` to `to` that leaves the function: a tail call. In a copy, a call that goes on after the copy's.
    bool tail_to(uint32_t pc, uint32_t to, bool conditional, std::string& out) {
        if (f_.left_out.contains(to)) {
            out = "return false;";
            return true;
        }
        if (!f_.is_function || !f_.is_function(to)) {
            error_ = std::format("branch to {:08X}, which is neither in the function nor a function", to);
            return false;
        }
        if (const uint32_t label = goes_back(pc)) {
            const auto [out_s, in_s] = call_site(conditional, to);
            out = std::format("{} {}(c); {} goto L_{:08X};", out_s, fn_name(to), in_s, label);
        } else {
            out = std::format("{} {}(c); return;", site(Site::kLeave, Site::kDirect, to), fn_name(to));
        }
        return true;
    }
    // A return: in a copy, to after its call.
    std::string give_back(uint32_t pc) {
        if (const uint32_t label = goes_back(pc)) return std::format("goto L_{:08X};", label);
        return site(Site::kLeave, Site::kNothing) + " return;";
    }

    // The low word of register `x` rotated left by n and masked, m's upper half zero: as a shift where the mask leaves
    // nothing that came round. (The general form, rot32, repeats the word in both halves.)
    static std::string rotate32(const std::string& x, unsigned n, uint64_t m) {
        if (m >> 32) return std::format("rot32({}, {}u) & {}", x, n, hex64(m));
        if (n == 0) return std::format("{} & {}", x, hex64(m));
        if ((m & ((uint64_t{1} << n) - 1)) == 0) return std::format("({} << {}) & {}", x, n, hex64(m));
        if (m >> n == 0) return std::format("({} >> {}) & {}", x, 32 - n, hex64(m));
        return std::format("rotw({}, {}u) & {}", x, n, hex64(m));
    }
    static std::string rotate64(const std::string& x, unsigned n, uint64_t m) {
        if (n == 0) return m == ~uint64_t{0} ? x : std::format("{} & {}", x, hex64(m));
        const uint64_t low = (uint64_t{1} << n) - 1;  // the bits that came round from the top
        if ((m & low) == 0) return m == ~low ? std::format("{} << {}", x, n) : std::format("({} << {}) & {}", x, n, hex64(m));
        if ((m & ~low) == 0) return m == low ? std::format("{} >> {}", x, 64 - n) : std::format("({} >> {}) & {}", x, 64 - n, hex64(m));
        return m == ~uint64_t{0} ? std::format("std::rotl({}, {})", x, n) : std::format("std::rotl({}, {}) & {}", x, n, hex64(m));
    }

    // One bit of the condition register, as 0 or 1.
    std::string cr_bit(unsigned bit) { return cr_read(bit, false); }
    // The guest's memory as lifted code addresses it: a local copy of the base, which a store can't be taken to change.
    std::string mem() {
        memory_ = true;
        return "m";
    }

    bool insn(uint32_t pc, const Insn& in, std::string& out) {
        const unsigned d = in.rd(), a = in.ra(), b = in.rb();
        const bool record_form = (ppu::spec(in.op).flags & ppu::kRc) && in.rc();
        const auto line = [&](std::string s) { out = "    " + s + "\n"; };
        // The result register, then the record form on it.
        const auto result = [&](unsigned dst, std::string expr, bool record = false) {
            std::string s = std::format("{} = {};", R(dst), expr);
            if (record_form || record) {
                s += compare_into(kSigned, 0, std::format("record(r{}, {})", dst, SO()), std::format("r{}", dst), "0");
            }
            line(s);
        };
        // Effective addresses, as the 64-bit sum (an update form writes it back whole) and truncated to an address.
        const auto ea_d = [&](int32_t disp) { return a ? R(a) + plus(disp) : imm64(disp); };
        const auto ea_x = [&] { return a ? std::format("{} + {}", R(a), R(b)) : R(b); };
        const auto addr = [](const std::string& ea) { return std::format("static_cast<uint32_t>({})", ea); };
        // Loads: `wrap` turns what was read into the register's value ("{}" is the read).
        // With a displacement (_d), the base register and the displacement apart: cpu.hpp's read32(m, base, disp).
        // (From the register it was made of, where that is known: known_addresses.)
        const auto place = [&](int32_t disp) {
            if (!a) return addr(imm64(disp));
            const Low from = sum({Low::kFrom, a, 0}, disp);
            return from.kind == Low::kFrom ? std::format("{}, {}", R(from.reg), from.plus) : std::format("{}, {}", R(a), disp);
        };
        // Of two registers: the one and a displacement where the other's value is known, else their sum as an address.
        const auto place_x = [&] {
            const Low from = indexed(a, b);
            return from.kind == Low::kFrom ? std::format("{}, {}", R(from.reg), from.plus) : addr(ea_x());
        };
        // For a vector, whose address loses its low four bits after the sum: only a displacement that has none.
        const auto place_v = [&] {
            const Low from = indexed(a, b);
            return from.kind == Low::kFrom && from.plus % 16 == 0 ? std::format("{}, {}", R(from.reg), from.plus) : addr(ea_x());
        };
        const auto moved = [&](int32_t disp) { return std::format("{0} = {0}{1};", R(a), plus(disp)); };
        const auto load_d = [&](const char* read, int32_t disp, bool update, const char* wrap = "$") {
            const std::string value = fill(wrap, std::format("{}({}, {})", read, mem(), place(disp)));
            line(update ? std::format("{} = {}; {}", R(d), value, moved(disp)) : std::format("{} = {};", R(d), value));
        };
        const auto store_d = [&](const char* write, int32_t disp, bool update) {
            const std::string s = std::format("{}({}, {}, {});", write, mem(), place(disp), R(d));
            line(update ? s + " " + moved(disp) : s);
        };
        const auto load = [&](const char* read, const std::string& ea, bool update, const char* wrap = "$") {
            if (update) {
                line(std::format("{{ const uint64_t ea = {}; {} = {}; {} = ea; }}", ea, R(d),
                                 fill(wrap, std::format("{}({}, static_cast<uint32_t>(ea))", read, mem())), R(a)));
            } else {
                const std::string value = std::format("{}({}, {})", read, mem(), place_x());
                line(std::format("{} = {};", R(d), fill(wrap, value)));
            }
        };
        const auto store = [&](const char* write, const std::string& ea, bool update, const char* wrap = "$") {
            const std::string value = fill(wrap, R(d));
            if (update) line(std::format("{{ const uint64_t ea = {}; {}({}, static_cast<uint32_t>(ea), {}); {} = ea; }}", ea, write, mem(), value, R(a)));
            else line(std::format("{}({}, {}, {});", write, mem(), place_x(), value));
        };
        const char* const kSext8 = "static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>($)))";
        const char* const kSext16 = "static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>($)))";
        const char* const kSext32 = "static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>($)))";
        const char* const kSwap16 = "std::byteswap(static_cast<uint16_t>($))";
        const char* const kSwap32 = "std::byteswap(static_cast<uint32_t>($))";
        const char* const kSwap64 = "std::byteswap(static_cast<uint64_t>($))";
        const auto carry = [&](const std::string& x, const std::string& y, const std::string& carry_in) {
            const std::string ca = CA();
            result(d, std::format("add_carry({}, {}, {}, {})", x, y, carry_in, ca));
        };
        const auto cr_logic = [&](const char* format) {
            const std::string x = cr_bit(a), y = cr_bit(b);
            const unsigned shift = 3 - (d & 3);
            const std::string field = CR(d >> 2);
            line(std::format("{{ const uint32_t bit = ({}) & 1u; {} = ({} & {}u) | (bit << {});{} }}", fill(format, x, y), field, field, 15u & ~(1u << shift), shift,
                             saves(kBool, d, "bit != 0u")));
        };
        const auto trap = [&](const std::string& x, const std::string& y) {
            const std::string leave = site(Site::kLeave, Site::kTrap);  // (a trap doesn't come back)
            if (d == 31) line(std::format("{} c.hooks->trap(c, {}, \"trap\"); return;", leave, hex32(real(pc))));
            else line(std::format("if (trap_on({}u, {}, {})) {{ {} c.hooks->trap(c, {}, \"trap\"); return; }}", d, x, y, leave, hex32(real(pc))));
        };
        // Floating-point loads, stores and operations: the helpers are cpu.hpp's fp:: functions.
        const auto fload = [&](const char* read, const std::string& ea, bool update, const char* wrap, bool distance = false) {
            if (update) line(std::format("{{ const uint64_t ea = {}; {} = {}; {} = ea; }}", ea, F(d), fill(wrap, std::format("{}({}, static_cast<uint32_t>(ea))", read, mem())), R(a)));
            else line(std::format("{} = {};", F(d), fill(wrap, std::format("{}({}, {})", read, mem(), distance ? addr(ea) : place_x()))));
        };
        const auto fstore = [&](const char* write, const std::string& ea, bool update, const char* wrap) {
            if (update) line(std::format("{{ const uint64_t ea = {}; {}({}, static_cast<uint32_t>(ea), {}); {} = ea; }}", ea, write, mem(), fill(wrap, F(d)), R(a)));
            else line(std::format("{}({}, {}, {});", write, mem(), place_x(), fill(wrap, F(d))));
        };
        const auto fload_d = [&](const char* read, int32_t disp, bool update, const char* wrap) {
            const std::string s = std::format("{} = {};", F(d), fill(wrap, std::format("{}({}, {})", read, mem(), place(disp))));
            line(update ? s + " " + moved(disp) : s);
        };
        const auto fstore_d = [&](const char* write, int32_t disp, bool update, const char* wrap) {
            const std::string s = std::format("{}({}, {}, {});", write, mem(), place(disp), fill(wrap, F(d)));
            line(update ? s + " " + moved(disp) : s);
        };
        const auto fp1 = [&](const char* fn) { line(std::format("{} = fp::{}({});", F(d), fn, F(b))); };
        const auto fp2 = [&](const char* fn, unsigned x, unsigned y) { line(std::format("{} = fp::{}({}, {});", F(d), fn, F(x), F(y))); };
        const auto fp3 = [&](const char* fn) { line(std::format("{} = fp::{}({}, {}, {});", F(d), fn, F(a), F(in.rc_reg()), F(b))); };
        // A two-operand vector operation; a recording compare also sets CR6 from its result.
        const auto vx2 = [&](const char* fn, bool compare = false) {
            std::string s = std::format("{} = vmx::{}({}, {});", V(d), fn, V(a), V(b));
            if (compare && in.oe()) s += std::format(" {} = vmx::cr6(v{});", CR(6), d);
            line(s);
        };
        const auto s32 = [&](unsigned n) { return std::format("static_cast<int32_t>({})", R(n)); };
        const auto s64 = [&](unsigned n) { return std::format("static_cast<int64_t>({})", R(n)); };
        const auto u32 = [&](unsigned n) { return std::format("static_cast<uint32_t>({})", R(n)); };

        if (const InlineCopy* const copy = copy_for(pc)) {
            line(in.lk() ? std::format("{} = {}; goto L_{:08X};", LR(), hex64(real(pc) + 4), copy->at) : std::format("goto L_{:08X};", copy->at));
            return true;
        }
        if (in.link_next(pc)) {
            std::string pre;
            if (in.op == Op::bc && !(in.rd() & 4)) pre = std::format("{} -= 1ull; ", CTR());
            line(std::format("{}{} = {};", pre, LR(), hex64(real(pc) + 4)));
            return true;
        }

        switch (in.op) {
        // ---------------------------------------------------------------- integer arithmetic
        case Op::addi: result(d, a ? R(a) + plus(in.simm()) : imm64(in.simm())); return true;
        case Op::addis: result(d, a ? std::format("{} + {}", R(a), imm64(int64_t{in.simm()} << 16)) : imm64(int64_t{in.simm()} << 16)); return true;
        case Op::add:
            if (d == 1 && (a == 1) != (b == 1)) {
                // The stack pointer moved by a register: only __builtin_eh_return's epilogue does this, and only as
                // `add r1,r1,rX` straight before the return. It is the guest's unwinder installing a landing pad's
                // context: LR is the pad and rX how much further up the stack its frame is; rX is 0 when the function
                // returns normally. Anything else is a shape this lifter doesn't know, and the function isn't lifted.
                const Insn* next = at(pc + 4);
                if (record_form || !next || next->op != Op::bclr || next->lk() || (next->rd() & 0x14) != 0x14) {
                    error_ = "the stack pointer moved by a register, not as __builtin_eh_return's epilogue (add r1,r1,rX; blr)";
                    return false;
                }
                const std::string by = R(a == 1 ? b : a);
                LR();  // (synced for eh_return, which reads the pad from it)
                ++eh_returns_;
                line(std::format("{0} = {0} + {1}; if ({1} != 0ull) {{ {2} eh_return(c); }}", R(1), by, site(Site::kLeave, Site::kThrow)));
                return true;
            }
            result(d, std::format("{} + {}", R(a), R(b)));
            return true;
        case Op::subf: result(d, std::format("{} - {}", R(b), R(a))); return true;
        case Op::neg: result(d, std::format("0ull - {}", R(a))); return true;
        case Op::addic: carry(R(a), imm64(in.simm()), "0u"); return true;
        case Op::addic_rc: {
            const std::string ca = CA();
            result(d, std::format("add_carry({}, {}, 0u, {})", R(a), imm64(in.simm()), ca), true);
            return true;
        }
        case Op::subfic: carry("~" + R(a), imm64(in.simm()), "1u"); return true;
        case Op::addc: carry(R(a), R(b), "0u"); return true;
        case Op::subfc: carry("~" + R(a), R(b), "1u"); return true;
        case Op::adde: carry(R(a), R(b), CA()); return true;
        case Op::subfe: carry("~" + R(a), R(b), CA()); return true;
        case Op::addze: carry(R(a), "0ull", CA()); return true;
        case Op::subfze: carry("~" + R(a), "0ull", CA()); return true;
        case Op::addme: carry(R(a), "~0ull", CA()); return true;
        case Op::subfme: carry("~" + R(a), "~0ull", CA()); return true;
        case Op::mulli: result(d, std::format("{} * {}", R(a), imm64(in.simm()))); return true;
        case Op::mullw: result(d, std::format("static_cast<uint64_t>(int64_t{{{}}} * int64_t{{{}}})", s32(a), s32(b))); return true;
        case Op::mulld: result(d, std::format("{} * {}", R(a), R(b))); return true;
        case Op::mulhw: result(d, std::format("mulhw({}, {})", R(a), R(b))); return true;
        case Op::mulhwu: result(d, std::format("mulhwu({}, {})", R(a), R(b))); return true;
        case Op::mulhd: result(d, std::format("mulhd({}, {})", R(a), R(b))); return true;
        case Op::mulhdu: result(d, std::format("mulhdu({}, {})", R(a), R(b))); return true;
        case Op::divw: result(d, std::format("divw({}, {})", R(a), R(b))); return true;
        case Op::divwu: result(d, std::format("divwu({}, {})", R(a), R(b))); return true;
        case Op::divd: result(d, std::format("divd({}, {})", R(a), R(b))); return true;
        case Op::divdu: result(d, std::format("divdu({}, {})", R(a), R(b))); return true;

        // ---------------------------------------------------------------- compare
        case Op::cmp: case Op::cmpi: case Op::cmpl: case Op::cmpli: {
            const bool is_signed = in.op == Op::cmp || in.op == Op::cmpi;
            const std::string x = in.l() ? (is_signed ? s64(a) : R(a)) : (is_signed ? s32(a) : u32(a));
            const std::string y = in.op == Op::cmpi ? std::format("int64_t{{{}}}", in.simm())
                                : in.op == Op::cmpli ? std::format("{}u", in.uimm())
                                : in.l() ? (is_signed ? s64(b) : R(b)) : (is_signed ? s32(b) : u32(b));
            const unsigned field = in.crfd();
            line(compare_into(is_signed ? kSigned : kUnsigned, field, std::format("compare_{}({}, {}, {})", is_signed ? 's' : 'u', x, y, SO()), x, y));
            return true;
        }

        // ---------------------------------------------------------------- logical (the result is rA, the source rS = d)
        case Op::ori:
            if (in.uimm() == 0 && a == d) line("// nop");
            else result(a, std::format("{} | {}ull", R(d), in.uimm()));
            return true;
        case Op::oris: result(a, std::format("{} | {}", R(d), hex64(uint64_t{in.uimm()} << 16))); return true;
        case Op::xori: result(a, std::format("{} ^ {}ull", R(d), in.uimm())); return true;
        case Op::xoris: result(a, std::format("{} ^ {}", R(d), hex64(uint64_t{in.uimm()} << 16))); return true;
        case Op::andi_rc: result(a, std::format("{} & {}ull", R(d), in.uimm()), true); return true;
        case Op::andis_rc: result(a, std::format("{} & {}", R(d), hex64(uint64_t{in.uimm()} << 16)), true); return true;
        case Op::and_: result(a, std::format("{} & {}", R(d), R(b))); return true;
        case Op::or_: result(a, d == b ? R(d) : std::format("{} | {}", R(d), R(b))); return true;
        case Op::xor_: result(a, std::format("{} ^ {}", R(d), R(b))); return true;
        case Op::andc: result(a, std::format("{} & ~{}", R(d), R(b))); return true;
        case Op::orc: result(a, std::format("{} | ~{}", R(d), R(b))); return true;
        case Op::nor: result(a, std::format("~({} | {})", R(d), R(b))); return true;
        case Op::nand: result(a, std::format("~({} & {})", R(d), R(b))); return true;
        case Op::eqv: result(a, std::format("~({} ^ {})", R(d), R(b))); return true;
        case Op::extsb: result(a, fill(kSext8, R(d))); return true;
        case Op::extsh: result(a, fill(kSext16, R(d))); return true;
        case Op::extsw: result(a, fill(kSext32, R(d))); return true;
        case Op::cntlzw: result(a, std::format("static_cast<uint64_t>(std::countl_zero({}))", u32(d))); return true;
        case Op::cntlzd: result(a, std::format("static_cast<uint64_t>(std::countl_zero({}))", R(d))); return true;

        // ---------------------------------------------------------------- rotate and shift
        case Op::rlwinm: result(a, rotate32(R(d), b, mask64(in.mb() + 32, in.me() + 32))); return true;
        case Op::rlwnm: result(a, std::format("rot32({}, static_cast<unsigned>({})) & {}", R(d), R(b), hex64(mask64(in.mb() + 32, in.me() + 32)))); return true;
        case Op::rlwimi: {
            const uint64_t m = mask64(in.mb() + 32, in.me() + 32);
            result(a, std::format("({}) | ({} & {})", rotate32(R(d), b, m), R(a), hex64(~m)));
            return true;
        }
        case Op::rldicl: result(a, rotate64(R(d), in.sh6(), mask64(in.mb6(), 63))); return true;
        case Op::rldicr: result(a, rotate64(R(d), in.sh6(), mask64(0, in.mb6()))); return true;
        case Op::rldic: result(a, rotate64(R(d), in.sh6(), mask64(in.mb6(), 63 - in.sh6()))); return true;
        case Op::rldimi: {
            const uint64_t m = mask64(in.mb6(), 63 - in.sh6());
            result(a, std::format("({}) | ({} & {})", rotate64(R(d), in.sh6(), m), R(a), hex64(~m)));
            return true;
        }
        case Op::rldcl: result(a, std::format("std::rotl({}, static_cast<int>({} & 63u)) & {}", R(d), R(b), hex64(mask64(in.mb6(), 63)))); return true;
        case Op::rldcr: result(a, std::format("std::rotl({}, static_cast<int>({} & 63u)) & {}", R(d), R(b), hex64(mask64(0, in.mb6())))); return true;
        case Op::slw: result(a, std::format("slw({}, {})", R(d), R(b))); return true;
        case Op::srw: result(a, std::format("srw({}, {})", R(d), R(b))); return true;
        case Op::sld: result(a, std::format("sld({}, {})", R(d), R(b))); return true;
        case Op::srd: result(a, std::format("srd({}, {})", R(d), R(b))); return true;
        case Op::sraw: { const std::string ca = CA(); result(a, std::format("sraw({}, {}, {})", R(d), R(b), ca)); return true; }
        case Op::srawi: { const std::string ca = CA(); result(a, std::format("sraw({}, {}ull, {})", R(d), b, ca)); return true; }
        case Op::srad: { const std::string ca = CA(); result(a, std::format("srad({}, {}, {})", R(d), R(b), ca)); return true; }
        case Op::sradi: { const std::string ca = CA(); result(a, std::format("srad({}, {}ull, {})", R(d), in.sh6(), ca)); return true; }

        // ---------------------------------------------------------------- the condition register
        case Op::mcrf: line(std::format("{} = {};", CR(in.crfd()), CR(in.crfs()))); return true;
        case Op::mfcr: {
            std::string all;
            for (unsigned n = 0; n < 8; ++n) all += std::format("{}({} << {})", n ? " | " : "", CR(n), 28 - 4 * n);
            result(d, std::format("uint64_t{{{}}}", all));
            return true;
        }
        case Op::mfocrf: {  // the one field named; the rest of the register is undefined: here, zero
            const unsigned n = static_cast<unsigned>(std::countl_zero(static_cast<uint8_t>(in.crm())));
            result(d, std::format("uint64_t{{{} << {}}}", CR(n), 28 - 4 * n));
            return true;
        }
        case Op::mtcrf: case Op::mtocrf: {
            std::string s;
            for (unsigned n = 0; n < 8; ++n)
                if (in.crm() & (0x80u >> n)) s += std::format("{} = static_cast<uint32_t>({} >> {}) & 15u; ", CR(n), R(d), 28 - 4 * n);
            line(s.empty() ? "// mtcrf of no fields" : s);
            return true;
        }
        case Op::crand: cr_logic("$ & #"); return true;
        case Op::cror: cr_logic("$ | #"); return true;
        case Op::crxor: cr_logic("$ ^ #"); return true;
        case Op::crnand: cr_logic("~($ & #)"); return true;
        case Op::crnor: cr_logic("~($ | #)"); return true;
        case Op::creqv: cr_logic("~($ ^ #)"); return true;
        case Op::crandc: cr_logic("$ & ~#"); return true;
        case Op::crorc: cr_logic("$ | ~#"); return true;

        // ---------------------------------------------------------------- loads
        case Op::lbz: load_d("read8", in.simm(), false); return true;
        case Op::lbzu: load_d("read8", in.simm(), true); return true;
        case Op::lbzx: load("read8", ea_x(), false); return true;
        case Op::lbzux: load("read8", ea_x(), true); return true;
        case Op::lhz: load_d("read16", in.simm(), false); return true;
        case Op::lhzu: load_d("read16", in.simm(), true); return true;
        case Op::lhzx: load("read16", ea_x(), false); return true;
        case Op::lhzux: load("read16", ea_x(), true); return true;
        case Op::lha: load_d("read16", in.simm(), false, kSext16); return true;
        case Op::lhau: load_d("read16", in.simm(), true, kSext16); return true;
        case Op::lhax: load("read16", ea_x(), false, kSext16); return true;
        case Op::lhaux: load("read16", ea_x(), true, kSext16); return true;
        case Op::lwz: load_d("read32", in.simm(), false); return true;
        case Op::lwzu: load_d("read32", in.simm(), true); return true;
        case Op::lwzx: load("read32", ea_x(), false); return true;
        case Op::lwzux: load("read32", ea_x(), true); return true;
        case Op::lwa: load_d("read32", in.ds(), false, kSext32); return true;
        case Op::lwax: load("read32", ea_x(), false, kSext32); return true;
        case Op::lwaux: load("read32", ea_x(), true, kSext32); return true;
        case Op::ld: load_d("read64", in.ds(), false); return true;
        case Op::ldu: load_d("read64", in.ds(), true); return true;
        case Op::ldx: load("read64", ea_x(), false); return true;
        case Op::ldux: load("read64", ea_x(), true); return true;
        case Op::lhbrx: load("read16", ea_x(), false, "uint64_t{std::byteswap(static_cast<uint16_t>($))}"); return true;
        case Op::lwbrx: load("read32", ea_x(), false, "uint64_t{std::byteswap(static_cast<uint32_t>($))}"); return true;
        case Op::ldbrx: load("read64", ea_x(), false, kSwap64); return true;

        // ---------------------------------------------------------------- stores
        case Op::stb: store_d("write8", in.simm(), false); return true;
        case Op::stbu: store_d("write8", in.simm(), true); return true;
        case Op::stbx: store("write8", ea_x(), false); return true;
        case Op::stbux: store("write8", ea_x(), true); return true;
        case Op::sth: store_d("write16", in.simm(), false); return true;
        case Op::sthu: store_d("write16", in.simm(), true); return true;
        case Op::sthx: store("write16", ea_x(), false); return true;
        case Op::sthux: store("write16", ea_x(), true); return true;
        case Op::stw: store_d("write32", in.simm(), false); return true;
        case Op::stwu: store_d("write32", in.simm(), true); return true;
        case Op::stwx: store("write32", ea_x(), false); return true;
        case Op::stwux: store("write32", ea_x(), true); return true;
        case Op::std: store_d("write64", in.ds(), false); return true;
        case Op::stdu: store_d("write64", in.ds(), true); return true;
        case Op::stdx: store("write64", ea_x(), false); return true;
        case Op::stdux: store("write64", ea_x(), true); return true;
        case Op::sthbrx: store("write16", ea_x(), false, kSwap16); return true;
        case Op::stwbrx: store("write32", ea_x(), false, kSwap32); return true;
        case Op::stdbrx: store("write64", ea_x(), false, kSwap64); return true;

        // ---------------------------------------------------------------- floating point (cpu.hpp's fp::)
        case Op::lfs:
            if (std::ranges::find(f_.rr7_distance_loads, pc) != f_.rr7_distance_loads.end()) fload("rr7::read_draw_distance", ea_d(in.simm()), false, "fp::load_single($)", true);
            else fload_d("read32", in.simm(), false, "fp::load_single($)");
            return true;
        case Op::lfsu: fload_d("read32", in.simm(), true, "fp::load_single($)"); return true;
        case Op::lfsx: fload("read32", ea_x(), false, "fp::load_single($)"); return true;
        case Op::lfsux: fload("read32", ea_x(), true, "fp::load_single($)"); return true;
        case Op::lfd: fload_d("read64", in.simm(), false, "fp::from_bits($)"); return true;
        case Op::lfdu: fload_d("read64", in.simm(), true, "fp::from_bits($)"); return true;
        case Op::lfdx: fload("read64", ea_x(), false, "fp::from_bits($)"); return true;
        case Op::lfdux: fload("read64", ea_x(), true, "fp::from_bits($)"); return true;
        case Op::stfs: fstore_d("write32", in.simm(), false, "fp::store_single($)"); return true;
        case Op::stfsu: fstore_d("write32", in.simm(), true, "fp::store_single($)"); return true;
        case Op::stfsx: fstore("write32", ea_x(), false, "fp::store_single($)"); return true;
        case Op::stfsux: fstore("write32", ea_x(), true, "fp::store_single($)"); return true;
        case Op::stfd: fstore_d("write64", in.simm(), false, "fp::bits($)"); return true;
        case Op::stfdu: fstore_d("write64", in.simm(), true, "fp::bits($)"); return true;
        case Op::stfdx: fstore("write64", ea_x(), false, "fp::bits($)"); return true;
        case Op::stfdux: fstore("write64", ea_x(), true, "fp::bits($)"); return true;
        case Op::stfiwx: fstore("write32", ea_x(), false, "fp::bits($)"); return true;  // the low word of the register's bits
        case Op::fmr: line(std::format("{} = {};", F(d), F(b))); return true;
        // The FPSCR (the C library's fegetenv and fesetenv): mffs reads it into the low word, the high word 0 (*undefined in
        // the architecture; a stated choice*); mtfsf writes fields of it (cpu.hpp), and calls the hook when that leaves a
        // mode this runtime doesn't provide.
        case Op::mffs: line(std::format("{} = std::bit_cast<double>(uint64_t{{c.fpscr}});", F(d))); return true;
        case Op::mtfsf:
        {
            const auto [out_s, in_s] = call_site(true);
            line(std::format("c.fpscr = fpscr_fields(c.fpscr, {}u, {}); if (c.fpscr & 0xFFu) {{ {} c.hooks->fpscr_mode(c, {}); {} }}", in.fm(), F(b), out_s, hex32(real(pc)), in_s));
        }
            return true;
        case Op::fneg: fp1("fneg"); return true;
        case Op::fabs: fp1("fabs"); return true;
        case Op::fnabs: fp1("fnabs"); return true;
        case Op::frsp: fp1("frsp"); return true;
        case Op::fcfid: fp1("fcfid"); return true;
        case Op::fctiw: fp1("fctiw"); return true;
        case Op::fctiwz: fp1("fctiwz"); return true;
        case Op::fctid: fp1("fctid"); return true;
        case Op::fctidz: fp1("fctidz"); return true;
        case Op::fsqrt: fp1("fsqrt"); return true;
        case Op::fsqrts: fp1("fsqrts"); return true;
        case Op::fadd: fp2("fadd", a, b); return true;
        case Op::fadds: fp2("fadds", a, b); return true;
        case Op::fsub: fp2("fsub", a, b); return true;
        case Op::fsubs: fp2("fsubs", a, b); return true;
        case Op::fdiv: fp2("fdiv", a, b); return true;
        case Op::fdivs: fp2("fdivs", a, b); return true;
        case Op::fmul: fp2("fmul", a, in.rc_reg()); return true;
        case Op::fmuls: fp2("fmuls", a, in.rc_reg()); return true;
        case Op::fmadd: fp3("fmadd"); return true;
        case Op::fmadds: fp3("fmadds"); return true;
        case Op::fmsub: fp3("fmsub"); return true;
        case Op::fmsubs: fp3("fmsubs"); return true;
        case Op::fnmadd: fp3("fnmadd"); return true;
        case Op::fnmadds: fp3("fnmadds"); return true;
        case Op::fnmsub: fp3("fnmsub"); return true;
        case Op::fnmsubs: fp3("fnmsubs"); return true;
        case Op::fsel: fp3("fsel"); return true;
        case Op::fcmpu: case Op::fcmpo:  // (they differ in the exceptions they raise, which are not kept)
            line(compare_into(kFloat, in.crfd(), std::format("fp::fcompare({}, {})", F(a), F(b)), F(a), F(b)));
            return true;

        // ---------------------------------------------------------------- VMX (vmx.hpp)
        case Op::lvx: line(std::format("{} = vmx::lvx_reg({}, {});", V(d), mem(), place_v())); return true;
        case Op::stvx: line(std::format("vmx::stvx({}, {}, {});", mem(), place_v(), V(d))); return true;
        case Op::lvsl: line(std::format("{} = vmx::lvsl_reg({});", V(d), addr(ea_x()))); return true;
        case Op::lvsr: line(std::format("{} = vmx::lvsr_reg({});", V(d), addr(ea_x()))); return true;
        case Op::vand: vx2("vand"); return true;
        case Op::vandc: vx2("vandc"); return true;
        case Op::vor: vx2("vor"); return true;
        case Op::vxor:  // (of a register with itself: zero, whatever it held, and so not a read of it)
            if (a == b) line(std::format("{} = vmx::zero();", V(d)));
            else vx2("vxor");
            return true;
        case Op::vnor: vx2("vnor"); return true;
        case Op::vmrghw: vx2("vmrghw"); return true;
        case Op::vmrglw: vx2("vmrglw"); return true;
        case Op::vadduwm: vx2("vadduwm"); return true;
        case Op::vaddfp: vx2("vaddfp"); return true;
        case Op::vsubfp: vx2("vsubfp"); return true;
        case Op::vmaxfp: vx2("vmaxfp"); return true;
        case Op::vminfp: vx2("vminfp"); return true;
        case Op::vcmpequw: vx2("vcmpequw", true); return true;
        case Op::vcmpeqfp: vx2("vcmpeqfp", true); return true;
        case Op::vsel: line(std::format("{} = vmx::vsel({}, {}, {});", V(d), V(a), V(b), V(in.rc_reg()))); return true;
        case Op::vperm: line(std::format("{} = vmx::vperm({}, {}, {});", V(d), V(a), V(b), V(in.rc_reg()))); return true;
        case Op::vsldoi: line(std::format("{} = vmx::vsldoi<{}>({}, {});", V(d), in.shb(), V(a), V(b))); return true;
        case Op::vmaddfp:
            if (zeroed_ & (1u << b)) line(std::format("{} = vmx::vmaddfp_zero({}, {});", V(d), V(a), V(in.rc_reg())));
            else line(std::format("{} = vmx::vmaddfp({}, {}, {});", V(d), V(a), V(in.rc_reg()), V(b)));
            return true;
        case Op::vnmsubfp: line(std::format("{} = vmx::vnmsubfp({}, {}, {});", V(d), V(a), V(in.rc_reg()), V(b))); return true;
        case Op::vspltw: line(std::format("{} = vmx::vspltw<{}>({});", V(d), a & 3, V(b))); return true;
        case Op::vspltisw: line(in.vsimm() ? std::format("{} = vmx::every({});", V(d), hex32(static_cast<uint32_t>(in.vsimm()))) : std::format("{} = vmx::zero();", V(d))); return true;
        case Op::vrefp: line(std::format("{} = vmx::vrefp({});", V(d), V(b))); return true;
        case Op::vrsqrtefp: line(std::format("{} = vmx::vrsqrtefp({});", V(d), V(b))); return true;
        case Op::vcfsx: line(std::format("{} = vmx::vcfsx({}, {}u);", V(d), V(b), a)); return true;
        case Op::vctsxs: line(std::format("{} = vmx::vctsxs({}, {}u);", V(d), V(b), a)); return true;

        // ---------------------------------------------------------------- LR, CTR, XER
        case Op::mfspr:
            if (in.spr() == kLr) result(d, LR());
            else if (in.spr() == kCtr) result(d, CTR());
            else result(d, std::format("(uint64_t{{{}}} << 31) | (uint64_t{{{}}} << 30) | (uint64_t{{{}}} << 29) | (c.xer_bc & 0x7Fu)", SO(), OV(), CA()));
            return true;
        case Op::mtspr:
            if (in.spr() == kLr) line(std::format("{} = {};", LR(), R(d)));
            else if (in.spr() == kCtr) line(std::format("{} = {};", CTR(), R(d)));
            else
                line(std::format("{0} = static_cast<uint32_t>({3} >> 31) & 1u; {1} = static_cast<uint32_t>({3} >> 30) & 1u; "
                                 "{2} = static_cast<uint32_t>({3} >> 29) & 1u; c.xer_bc = static_cast<uint32_t>({3}) & 0x7Fu;",
                                 SO(), OV(), CA(), R(d)));
            return true;

        // ---------------------------------------------------------------- ordering: the host's fences
        // Another thread (the RSX's above all: commands written, then the put pointer moved) must see the game's memory
        // accesses in the order these promise, so they are fences, not nothing: the compiler may otherwise move the
        // game's stores past them, and an ARM host's memory reorders them too. sync: a full fence; lwsync and eieio
        // (which orders stores, as the game uses it): acquire and release, a compiler barrier on x86; isync: acquire.
        case Op::sync:
            line(in.ls() == 1 ? "fence_ordered();  // lwsync" : "fence_full();  // sync");
            return true;
        case Op::eieio: line("fence_ordered();  // eieio"); return true;
        case Op::isync: line("fence_acquire();  // isync"); return true;

        // ---------------------------------------------------------------- nothing to do on a host
        case Op::dcbt: case Op::dcbtst: case Op::dcbst: case Op::dcbf: case Op::icbi:
            line(std::format("// {}", ppu::spec(in.op).name));
            return true;

        // ---------------------------------------------------------------- traps and system calls
        case Op::tw: trap(s32(a), s32(b)); return true;
        case Op::twi: trap(s32(a), std::format("{}", in.simm())); return true;
        case Op::td: trap(s64(a), s64(b)); return true;
        case Op::tdi: trap(s64(a), std::format("{}", in.simm())); return true;
        case Op::sc: {
            const auto [out_s, in_s] = call_site(false, 0, Site::kSystem);
            line(std::format("{} c.hooks->system_call(c, {}); {}", out_s, hex32(real(pc)), in_s));
            return true;
        }
        case Op::mftb:  // the whole time base, or (register 269) its upper half
            result(d, in.spr() == 268 ? std::string("c.hooks->time_base(c)") : std::string("c.hooks->time_base(c) >> 32"));
            return true;

        // ---------------------------------------------------------------- branches
        case Op::b: {
            const auto [t, inside] = goes_to(pc, in);
            if (in.lk()) {
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("call to {:08X}, which is not a function", t);
                    return false;
                }
                const auto [out_s, in_s] = call_site(false, t);
                line(std::format("{} = {}; {} {}(c); {}", LR(), hex64(real(pc) + 4), out_s, fn_name(t), in_s));
                return true;
            }
            if (inside) {
                line(std::format("goto L_{:08X};", t));
                return true;
            }
            std::string s;
            if (!tail_to(pc, t, false, s)) return false;
            line(s);
            return true;
        }
        case Op::bc: {
            const auto [t, inside] = goes_to(pc, in);
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("call to {:08X}, which is not a function", t);
                    return false;
                }
                const auto [out_s, in_s] = call_site(cond != "true", t);
                line(cond == "true" ? std::format("{}{} = {}; {} {}(c); {}", pre, LR(), hex64(real(pc) + 4), out_s, fn_name(t), in_s)
                                    : std::format("{}{} = {}; if ({}) {{ {} {}(c); {} }}", pre, LR(), hex64(real(pc) + 4), cond, out_s, fn_name(t), in_s));
                return true;
            }
            std::string go;
            if (inside) go = std::format("goto L_{:08X};", t);
            else if (!tail_to(pc, t, cond != "true", go)) return false;
            line(cond == "true" ? pre + go : std::format("{}if ({}) {{ {} }}", pre, cond, go));
            return true;
        }
        case Op::bclr: {
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {  // a call through LR
                const auto [out_s, in_s] = call_site(cond != "true");
                line(cond == "true" ? std::format("{}{{ const uint64_t to = {}; {} = {}; {} call_through(c, static_cast<uint32_t>(to) & ~3u); {} }}", pre, LR(), LR(),
                                                  hex64(real(pc) + 4), out_s, in_s)
                                    : std::format("{}{{ const uint64_t to = {}; {} = {}; if ({}) {{ {} call_through(c, static_cast<uint32_t>(to) & ~3u); {} }} }}", pre,
                                                  LR(), LR(), hex64(real(pc) + 4), cond, out_s, in_s));
                return true;
            }
            const std::string go = give_back(pc);
            line(cond == "true" ? pre + go : std::format("{}if ({}) {{ {} }}", pre, cond, go));
            return true;
        }
        case Op::bcctr: {
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                const auto [out_s, in_s] = call_site(cond != "true");
                line(cond == "true" ? std::format("{}{} = {}; {} call_through(c, static_cast<uint32_t>({}) & ~3u); {}", pre, LR(), hex64(real(pc) + 4), out_s, CTR(), in_s)
                                    : std::format("{}{} = {}; if ({}) {{ {} call_through(c, static_cast<uint32_t>({}) & ~3u); {} }}", pre, LR(), hex64(real(pc) + 4), cond,
                                                  out_s, CTR(), in_s));
                return true;
            }
            if (const auto it = tables_.find(pc); it != tables_.end()) {
                // A switch: CTR holds the address of one of the table's targets.
                std::set<uint32_t> targets(it->second->targets.begin(), it->second->targets.end());
                std::string s = std::format("switch (static_cast<uint32_t>({})) {{", CTR());
                for (const uint32_t t : targets) {
                    if (!present_.contains(t)) {
                        error_ = std::format("a switch's target {:08X} is not in the function", t);
                        return false;
                    }
                    s += std::format(" case {}: goto L_{:08X};", hex32(t), t);
                }
                s += std::format(" default: {} c.hooks->trap(c, {}, \"a switch jumped outside its table\"); return; }}", site(Site::kLeave, Site::kTrap), hex32(pc));
                line(s);
                return true;
            }
            if (const uint32_t label = goes_back(pc)) {  // in a copy: a call through CTR, then on after the copy's own
                const auto [out_s, in_s] = call_site(cond != "true");
                const std::string go = std::format("{} call_through(c, static_cast<uint32_t>({}) & ~3u); {} goto L_{:08X};", out_s, CTR(), in_s, label);
                line(cond == "true" ? pre + go : std::format("{}if ({}) {{ {} }}", pre, cond, go));
                return true;
            }
            const std::string leave = site(Site::kLeave);
            line(cond == "true" ? std::format("{}{} call_through(c, static_cast<uint32_t>({}) & ~3u); return;", pre, leave, CTR())
                                : std::format("{}if ({}) {{ {} call_through(c, static_cast<uint32_t>({}) & ~3u); return; }}", pre, cond, leave, CTR()));
            return true;
        }
        default:
            error_ = std::format("the lifter has no case for {}", ppu::spec(in.op).name);
            return false;
        }
    }

    const LiftInput& f_;
    std::vector<std::string> text_;               // each instruction's text, with placeholders
    std::vector<std::array<Fold, 32>> defs_;      // each instruction's foldable definitions of CR bits (kUnreached: none)
    std::vector<std::array<Fold, 32>> fold_;      // each instruction's CR bits on entry, from the dataflow
    std::vector<Site> sites_;
    std::vector<Locals> site_dirty_;              // what each sync site writes back
    std::vector<Save> saves_;
    bool saved_int_[8] = {}, saved_float_[8] = {}, saved_bool_[32] = {};
    bool lazy_[8] = {};                            // fields formed only where written back (lazy_fields)
    bool selector_[8] = {};                        // ... with a local (kf7) saying from what, at some write-back
    unsigned kinds_[8] = {};                       // the kinds of compare into each field (1 << kind_code)
    std::vector<std::array<Fold, 8>> site_kind_;  // at each sync site, each field's reaching compares' kind
    struct Event {
        int site;            // or -1: a piece of text, which assigns `defs` and reads `uses`
        Locals defs, uses;
        bool reload = false;  // the site's read again (@L), not its write-back (@S)
    };
    std::vector<std::vector<Event>> events_;      // each instruction's text cut at its sync sites
    std::vector<std::vector<size_t>> succ_;       // each instruction's successors
    std::vector<Locals> assigns_;                 // what each instruction assigns
    std::vector<Locals> site_write_, site_read_;  // what each sync site writes back (of what has changed) and reads again
    unsigned narrowed_ = 0;                       // calls whose sync the callee's effects narrowed
    const Known* known_ = nullptr;                // what is known where the instruction being emitted stands, once it is
    uint32_t zeroed_ = 0;                         // ... and the vector registers that hold zero there
    std::vector<Locals> known_defs_;              // what each instruction assigns, before that
    bool memory_ = false;
    size_t k_ = 0;                                // the instruction being emitted
    std::set<uint32_t> present_, labels_, loop_heads_;
    std::map<uint32_t, const JumpTable*> tables_;
    std::map<uint32_t, const InlineCopy*> calls_copied_;  // the calls that copies stand for
    std::set<unsigned> gprs_, crs_, fprs_, vrs_;
    std::set<std::string> specials_;
    std::string error_;
    unsigned eh_returns_ = 0;
};

}  // namespace

Lifted lift(const LiftInput& f) { return Emitter(f).run(); }

bool writes_commands(const LiftInput& f) {
    bool room = false, current = false, moved = false, callback = false, calls = false;
    std::bitset<32> context;  // r3, and what it is copied to
    context.set(3);
    for (const auto& [_, in] : f.insns)
        if (in.op == Op::or_ && in.rd() == 3 && in.rb() == 3) context.set(in.ra());
    for (const auto& [_, in] : f.insns) {
        const bool branch = in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr;
        if (branch && in.lk() && in.op != Op::bcctr) return false;
        calls |= branch && in.lk();
        if (!context[in.ra()]) continue;
        room |= in.op == Op::lwz && in.simm() == 4, current |= in.op == Op::lwz && in.simm() == 8;
        callback |= in.op == Op::lwz && in.simm() == 12, moved |= in.op == Op::stw && in.simm() == 8;
    }
    return calls && room && current && moved && callback;
}

std::bitset<kRegisterSlots> abi_after_return() {
    // The registers it keeps, r1, r2, r13-r31, f14-f31, v20-v31 and CR2-CR4, and the results the runtime reads: r3, f1.
    Slots s;
    s.set(1).set(2).set(3).set(32 + 1).set(96 + 2).set(96 + 3).set(96 + 4);
    for (unsigned r = 13; r < 32; ++r) s.set(r);
    for (unsigned r = 14; r < 32; ++r) s.set(32 + r);
    for (unsigned r = 20; r < 32; ++r) s.set(64 + r);
    return s;
}

namespace {

// Each function's own part, of those that lift, in their order; read on every processor.
std::vector<std::pair<const LiftInput*, FunctionFacts>> own_facts(const std::vector<LiftInput>& functions) {
    std::vector<std::optional<FunctionFacts>> read(functions.size());
    for_each_index(functions.size(), [&](size_t i) {
        FunctionFacts one;
        if (Emitter(functions[i]).facts(one)) read[i] = std::move(one);
    });
    std::vector<std::pair<const LiftInput*, FunctionFacts>> out;
    out.reserve(functions.size());
    for (size_t i = 0; i < functions.size(); ++i)
        if (read[i]) out.emplace_back(&functions[i], std::move(*read[i]));
    return out;
}

}  // namespace

// The effects, from each function's own part (Emitter::facts) and its callees' effects, each to a fixed point over the
// program's calls (a recursion adds only what its other paths do):
// - `always`: the greatest set each way to a return writes, forward from the start and the landing pads;
// - `writes`: all it assigns and all its callees may write;
// - `reads`: backward from its returns (`liveness`), each piece of text reading what it uses after killing what it
//   assigns, each call what its callee may read, less what follows it and the callee always writes;
// - `after`: from the callers down, what each reads after its calls; a function called from outside also what is read
//   after any call through a register, and `after_outside`.
EffectsTable register_effects(const std::vector<LiftInput>& functions, const Slots& after_outside) {
    std::vector<FunctionFacts> facts;
    for (auto& [f, one] : own_facts(functions)) facts.push_back(std::move(one));
    const size_t count = facts.size();
    Slots all;
    all.set();
    EffectsTable table;
    table.reserve(count);
    std::vector<RegisterEffects*> effects(count);
    std::unordered_map<uint32_t, size_t> at;
    std::unordered_map<uint32_t, std::vector<size_t>> callers;
    std::vector<size_t> reach_unknown, throwing;
    for (size_t i = 0; i < count; ++i) {
        const FunctionFacts& f = facts[i];
        effects[i] = &table[f.start];  // (a map's elements stay where they are)
        *effects[i] = f.unread ? RegisterEffects{all, all, {}, all} : RegisterEffects{{}, {}, f.replaced ? Slots{} : all, {}};
        at[f.start] = i;
        for (const uint32_t callee : f.callees) callers[callee].push_back(i);
        bool unknown = false, throws = false;
        for (const auto& events : f.events)
            for (const FactEvent& ev : events) unknown |= ev.unknown && !ev.throws, throws |= ev.throws;
        if (unknown) reach_unknown.push_back(i);
        if (throws) throwing.push_back(i);
    }
    // Functions still to be looked at (again), callees before callers to begin with, as the addresses mostly have it.
    std::vector<size_t> work;
    std::vector<bool> queued(count, false);
    const auto queue = [&](size_t i) {
        if (!queued[i]) queued[i] = true, work.push_back(i);
    };
    const auto queue_callers = [&](uint32_t start) {
        if (const auto it = callers.find(start); it != callers.end())
            for (const size_t c : it->second) queue(c);
    };
    const auto each = [&](const auto& visit) {
        for (size_t i = count; i-- > 0;) queue(i);
        while (!work.empty()) {
            const size_t i = work.back();
            work.pop_back();
            queued[i] = false;
            if (!facts[i].unread) visit(facts[i], *effects[i]);
        }
    };
    // always
    each([&](const FunctionFacts& f, RegisterEffects& e) {
        const size_t n = f.events.size();
        if (!n || f.replaced) return;
        std::vector<Slots> in(n, all);
        in[0].reset();
        for (const size_t pad : f.pads) in[pad].reset();
        Slots at_returns;
        for (bool again = true; again;) {
            again = false;
            at_returns = all;
            for (size_t k = 0; k < n; ++k) {
                Slots now = in[k];
                for (const FactEvent& ev : f.events[k]) {
                    if (ev.trap || ev.throws) continue;
                    if (ev.call) {
                        const auto it = table.find(ev.callee);
                        const Slots callee = it == table.end() ? Slots{} : it->second.always;
                        if (ev.leaves) at_returns &= now | callee;
                        else if (!ev.maybe) now |= callee;
                    } else if (ev.leaves) {
                        at_returns &= now;
                    } else if (!ev.unknown) {
                        now |= ev.defs;
                    }
                }
                for (const size_t s : f.succ[k])
                    if (const Slots met = in[s] & now; met != in[s]) in[s] = met, again = true;
            }
        }
        if (at_returns != e.always) e.always = at_returns, queue_callers(f.start);
    });
    // writes
    each([&](const FunctionFacts& f, RegisterEffects& e) {
        Slots writes;
        for (const auto& events : f.events)
            for (const FactEvent& ev : events) {
                if (ev.trap) continue;
                if (ev.call) {
                    const auto it = table.find(ev.callee);
                    writes |= it == table.end() ? all : it->second.writes;
                } else {
                    writes |= ev.unknown ? all : ev.defs;
                }
            }
        if (writes != e.writes) e.writes = writes, queue_callers(f.start);
    });
    // reads: with what a call of something unknown reads, and what a throw does, growing with them
    for (unsigned r = 1; r <= 10; ++r) table.unknown_reads.set(r);
    table.unknown_reads.set(13).set(104);
    for (unsigned r = 1; r <= 13; ++r) table.unknown_reads.set(32 + r);
    for (unsigned r = 2; r <= 13; ++r) table.unknown_reads.set(64 + r);
    for (const FunctionFacts& f : facts)
        if (f.unread) table.unknown_reads.set(), table.pad_reads.set();
    const auto ignore = [](const FactEvent&, const Slots&) {};
    each([&](const FunctionFacts& f, RegisterEffects& e) {
        const Live live = liveness(f, table, {}, ignore);
        const Slots reads = f.entry | (live.in.empty() ? Slots{} : live.in[0]);
        if ((live.pads & ~table.pad_reads).any()) {
            table.pad_reads |= live.pads;
            for (const size_t i : throwing) queue(i);
        }
        if (reads == e.reads) return;
        e.reads = reads;
        queue_callers(f.start);
        if (f.outside && (reads & ~table.unknown_reads).any()) {
            table.unknown_reads |= reads;
            for (const size_t i : reach_unknown) queue(i);
        }
    });
    // after
    const auto grow = [&](size_t i, const Slots& by) {
        if ((by & ~effects[i]->after).none()) return;
        effects[i]->after |= by;
        queue(i);
    };
    for (const FunctionFacts& f : facts)
        if (f.unread)
            for (const uint32_t callee : f.callees)
                if (const auto it = at.find(callee); it != at.end()) effects[it->second]->after = all;
    const auto grow_outside = [&](const Slots& by) {
        if ((by & ~table.unknown_after).none()) return;
        table.unknown_after |= by;
        for (size_t i = 0; i < count; ++i)
            if (facts[i].outside) grow(i, table.unknown_after);
    };
    grow_outside(after_outside);
    each([&](const FunctionFacts& f, RegisterEffects& e) {
        const Slots after = e.after;  // (a recursion may add to it: then the function is queued again)
        liveness(f, table, after, [&](const FactEvent& ev, const Slots& live) {
            if (ev.unknown) grow_outside(live);
            else if (const auto it = at.find(ev.callee); it != at.end()) grow(it->second, live);
        });
    });
    return table;
}

namespace {

// Functions still to be looked at (again): each once to begin with, the last first (callees before callers, as the
// addresses mostly have it), then the callers of one that changed (`visit` returns whether it did).
template <class Visit>
void to_fixed_point(const std::vector<FunctionFacts>& facts, const Visit& visit) {
    std::unordered_map<uint32_t, std::vector<size_t>> callers;
    for (size_t i = 0; i < facts.size(); ++i)
        for (const uint32_t callee : facts[i].callees) callers[callee].push_back(i);
    std::vector<size_t> work(facts.size());
    for (size_t i = 0; i < work.size(); ++i) work[i] = i;
    std::vector<bool> queued(facts.size(), true);
    while (!work.empty()) {
        const size_t i = work.back();
        work.pop_back();
        queued[i] = false;
        if (!visit(facts[i])) continue;
        if (const auto it = callers.find(facts[i].start); it != callers.end())
            for (const size_t c : it->second)
                if (!queued[c]) queued[c] = true, work.push_back(c);
    }
}

}  // namespace

std::vector<ReadAfter> read_after_return(const std::vector<LiftInput>& functions, const std::vector<Replaced>& replaced, bool wanted_where) {
    Slots args, results, all;
    all.set();
    for (unsigned r = 3; r <= 10; ++r) args.set(r);
    for (unsigned f = 1; f <= 13; ++f) args.set(32 + f);
    for (unsigned v = 2; v <= 13; ++v) args.set(64 + v);
    results.set(3).set(4).set(64 + 2);
    // What a call the lifter can't see into may change (through a register, a system call, which gives results in
    // r3-r10, a hook): the ABI's volatile registers, r0 r3-r12 f0-f13 v0-v19 cr0 cr1 cr5-cr7 ctr and XER's bits.
    Slots volatiles;
    volatiles.set(0);
    for (unsigned r = 3; r <= 12; ++r) volatiles.set(r);
    for (unsigned f = 0; f <= 13; ++f) volatiles.set(32 + f);
    for (unsigned v = 0; v <= 19; ++v) volatiles.set(64 + v);
    for (const unsigned field : {0u, 1u, 5u, 6u, 7u}) volatiles.set(96 + field);
    for (unsigned x = 105; x < kRegisterSlots; ++x) volatiles.set(x);
    for (unsigned f = 1; f <= 4; ++f) results.set(32 + f);
    std::vector<FunctionFacts> facts;
    std::vector<const LiftInput*> inputs;
    for (auto& [f, one] : own_facts(functions)) facts.push_back(std::move(one)), inputs.push_back(f);
    // What each function may read before writing it, as register_effects has it, but with a call or leave whose
    // callee isn't known reading the argument registers (not everything), and a landing pad reading nothing (it is
    // entered from the unwinder, with what that sets).
    std::unordered_map<uint32_t, Slots> reads;
    for (const FunctionFacts& f : facts) reads[f.start];
    const auto reads_of = [&](uint32_t callee) {
        const auto it = reads.find(callee);
        return it == reads.end() ? all : it->second;
    };
    // One function's backward pass: what is read at each instruction's start; `at_call` sees each direct call (and
    // tail call) with the instruction and what is read after it. Mode `own`: a call reads only the arguments its
    // callee may read, and a return the result registers.
    const auto pass = [&](const FunctionFacts& f, bool own, const auto& at_call) {
        const size_t n = f.events.size();
        std::vector<Slots> live_in(n);
        for (bool again = true; again;) {
            again = false;
            for (size_t k = n; k-- > 0;) {
                Slots live;
                for (const size_t s : f.succ[k]) live |= live_in[s];
                for (size_t i = f.events[k].size(); i-- > 0;) {
                    const FactEvent& ev = f.events[k][i];
                    if (ev.call) {
                        at_call(ev.callee, k, ev.leaves ? results : live);
                        live |= own ? reads_of(ev.callee) & args : reads_of(ev.callee);
                    } else if (ev.unknown) {
                        live |= args;
                    } else if (ev.leaves) {
                        if (own) live |= results;
                    } else {
                        live = (live & ~ev.defs) | ev.uses;
                    }
                }
                if (live != live_in[k]) live_in[k] = live, again = true;
            }
        }
        return n ? live_in[0] : Slots{};
    };
    const auto ignore = [](uint32_t, size_t, const Slots&) {};
    to_fixed_point(facts, [&](const FunctionFacts& f) {
        const Slots r = f.unread ? all : pass(f, false, ignore);
        Slots& old = reads[f.start];
        const bool changed = (r & ~old).any();
        old |= r;
        return changed;
    });
    // What each function writes on every way through it to a return (all, where none returns: the code after a call of
    // it isn't reached), its callees' included: the greatest fixed point, from everything down.
    std::unordered_map<uint32_t, Slots> always;
    for (const FunctionFacts& f : facts) always[f.start] = f.unread ? Slots{} : all;
    const auto always_of = [&](uint32_t callee) {
        const auto it = always.find(callee);
        return it == always.end() ? Slots{} : it->second;
    };
    to_fixed_point(facts, [&](const FunctionFacts& f) {
        const size_t n = f.events.size();
        if (!n || f.unread) return false;
        std::vector<Slots> in(n, all);
        in[0].reset();
        for (const size_t pad : f.pads) in[pad].reset();
        Slots at_returns = all;
        for (bool again = true; again;) {
            again = false;
            at_returns = all;
            for (size_t k = 0; k < n; ++k) {
                Slots now = in[k];
                for (const FactEvent& ev : f.events[k]) {
                    if (ev.call) {
                        if (ev.leaves) at_returns &= now | always_of(ev.callee);
                        else if (!ev.maybe) now |= always_of(ev.callee);
                    } else if (ev.leaves) {
                        at_returns &= now;
                    } else {
                        now |= ev.defs;
                    }
                }
                for (const size_t next : f.succ[k])
                    if (const Slots met = in[next] & now; met != in[next] && next != 0) in[next] = met, again = true;
            }
        }
        Slots& old = always[f.start];
        const bool changed = at_returns != old;
        old = at_returns;
        return changed;
    });
    // What the caller's own code reads of the call's set, forward from the call to its returns, through its later
    // calls (which may leave a register as it was); and where each register is first read, passed or returned.
    const auto walk_from = [&](const FunctionFacts& f, const LiftInput& in, size_t at, const Replaced& of, ReadAfter::Site& site) {
        std::vector<Slots> seen(f.events.size());
        std::vector<std::pair<size_t, Slots>> work;
        const auto say = [&](const Slots& which, size_t k, const std::string& how) {
            for (size_t slot = 0; slot < kRegisterSlots && site.where.size() < 4000; ++slot)
                if (which[slot]) site.where += std::format(" slot {} {} at {:08X};", slot, how, in.insns[k].first);
        };
        const auto walk = [&](size_t k, size_t from, Slots open) {
            for (size_t i = from; i < f.events[k].size() && open.any(); ++i) {
                const FactEvent& ev = f.events[k][i];
                if (ev.call || ev.unknown) {
                    const Slots passed = open & (ev.call ? reads_of(ev.callee) & args : args);
                    if (passed.any() && wanted_where) say(passed, k, ev.call ? std::format("passed to {:08X}", ev.callee) : std::string("passed through a register"));
                    if (ev.leaves && (open & results).any() && wanted_where) say(open & results, k, "returned by a tail call");
                    if (!ev.maybe) open &= ev.call ? ~always_of(ev.callee) : ~volatiles;
                    continue;
                }
                if (ev.leaves) {
                    if ((open & results).any() && wanted_where) say(open & results, k, "returned");
                    continue;
                }
                // (A copied function's argument registers are passed to it, as to one that is called: lift_input.)
                const Slots read = open & ev.uses & (in.insns[k].first >= kCopies ? ~args : all);
                if (read.any()) {
                    site.read |= read;
                    if (wanted_where) say(read, k, "read");
                }
                open &= ~(ev.uses | ev.defs);
            }
            for (const size_t next : f.succ[k])
                if ((open & ~seen[next]).any()) seen[next] |= open, work.emplace_back(next, open);
        };
        size_t from = 0;
        while (from < f.events[at].size() && !(f.events[at][from].call && f.events[at][from].callee == of.start)) ++from;
        walk(at, from + 1, of.watched);
        while (!work.empty()) {
            const auto [k, open] = work.back();
            work.pop_back();
            walk(k, 0, open);
        }
    };
    // Each caller of one of them on its own, on every processor; then its sites in the callers' order.
    std::vector<std::vector<ReadAfter>> found(facts.size());
    for_each_index(facts.size(), [&](size_t i) {
        const FunctionFacts& f = facts[i];
        const auto calls = [&](const Replaced& r) { return std::ranges::binary_search(f.callees, r.start); };
        if (std::ranges::none_of(replaced, calls)) return;
        found[i].resize(replaced.size());
        if (f.unread) {
            for (size_t r = 0; r < replaced.size(); ++r)
                if (calls(replaced[r])) found[i][r].unread.push_back(f.start);
            return;
        }
        std::map<std::pair<uint32_t, uint32_t>, Slots> live_after;  // (a pass's sets only grow: the union of what each round sees is the last)
        pass(f, true, [&](uint32_t callee, size_t k, const Slots& live) { live_after[{callee, inputs[i]->insns[k].first}] |= live; });
        for (size_t r = 0; r < replaced.size(); ++r)
            for (size_t k = 0; k < f.events.size(); ++k)
                for (const FactEvent& ev : f.events[k])
                    if (ev.call && ev.callee == replaced[r].start) {
                        ReadAfter::Site site{inputs[i]->insns[k].first, {}, {}, {}};
                        walk_from(f, *inputs[i], k, replaced[r], site);
                        if (const auto it = live_after.find({ev.callee, site.at}); it != live_after.end()) site.live = it->second;
                        found[i][r].sites.push_back(std::move(site));
                        break;
                    }
    });
    std::vector<ReadAfter> out(replaced.size());
    for (std::vector<ReadAfter>& one : found)
        for (size_t r = 0; r < one.size(); ++r) {
            for (ReadAfter::Site& site : one[r].sites) out[r].sites.push_back(std::move(site));
            out[r].unread.insert(out[r].unread.end(), one[r].unread.begin(), one[r].unread.end());
        }
    return out;
}

ReadAfter read_after_return(const std::vector<LiftInput>& functions, uint32_t of, const Slots& watched, bool wanted_where) {
    return std::move(read_after_return(functions, {{of, watched}}, wanted_where).front());
}

namespace {

// Is the function one that lift_input copies into its callers? Small, entered only at its start, left only by returns,
// tail calls and calls that are the lifter's plain ones; the smaller, the more of its callers get a copy.
bool copied(const Cfg& cfg, const Function& f) {
    if (f.words == 0 || f.words > kCopyWords || !f.landing_pads.empty() || !f.pads_beyond.empty() || !f.tables.empty() || !f.bad.empty() || f.runs_off) return false;
    if (cfg.no_return().contains(f.start)) return false;
    bool leaf = f.system_calls.empty() && f.calls.empty() && f.tails.empty() && f.indirect_calls.empty() && f.indirect_tails.empty();
    if (f.words > (leaf ? kCopyWords : 20)) return false;
    for (const uint32_t a : f.insns) {
        const Insn in = cfg.insn(a);
        if (a < f.start || a >= f.end || !in_slice(in)) return false;
        if (in.op == Op::add && in.rd() == 1) return false;  // __builtin_eh_return's epilogue
        if (in.op == Op::mtfsf || in.op == Op::mffs) return false;
    }
    return f.words <= 12 || cfg.call_sites(f.start) <= (leaf ? 12u : 6u);
}

// The small functions copied in place of their calls (InlineCopy), the ones the copies call too, a few deep.
void copy_small(const Cfg& cfg, LiftInput& in) {
    struct Call {
        uint32_t at, to, back;
        std::vector<uint32_t> in;  // the functions it is a copy of, outermost first
    };
    std::vector<Call> work;
    const auto look = [&](uint32_t a, uint32_t of, const Insn& i, uint32_t back, const std::vector<uint32_t>& inside, bool next) {
        if (i.op != Op::b || i.link_next(of) || (i.lk() && !next)) return;
        const uint32_t to = i.branch_target(of);
        const auto it = cfg.functions().find(to);
        if (it == cfg.functions().end() || to == in.start || std::ranges::find(inside, to) != inside.end() || !copied(cfg, it->second)) return;
        work.push_back({a, to, i.lk() ? a + 4 : back, inside});
    };
    std::set<uint32_t> own;
    for (const auto& [a, i] : in.insns) own.insert(a);
    for (const auto& [a, i] : in.insns)
        if (i.op == Op::b && (i.lk() || !own.contains(i.branch_target(a)))) look(a, a, i, 0, {}, own.contains(a + 4));
    size_t room = 300 + in.insns.size() / 2;  // (instructions added at most: no function grows out of hand)
    uint32_t at = kCopies;
    for (size_t w = 0; w < work.size(); ++w) {
        const Call call = work[w];
        const Function& f = cfg.functions().at(call.to);
        if (f.words > room) continue;
        room -= f.words;
        const uint32_t size = f.end - f.start;
        in.copies.push_back({call.at, at, f.start, size, call.back});
        std::vector<uint32_t> inside = call.in;
        inside.push_back(f.start);
        const std::set<uint32_t> body(f.insns.begin(), f.insns.end());
        for (const uint32_t a : f.insns) {
            const Insn i = cfg.insn(a);
            in.insns.emplace_back(a - f.start + at, i);
            if (inside.size() < 4 && i.op == Op::b && (i.lk() || !body.contains(i.branch_target(a))))
                look(a - f.start + at, a, i, call.back, inside, body.contains(a + 4));
        }
        at += size + 4;  // (a gap: no copy runs into the next)
    }
}

}  // namespace

LiftInput lift_input(const Cfg& cfg, const Function& f) {
    LiftInput in;
    in.start = f.start;
    in.insns.reserve(f.insns.size());
    for (const uint32_t a : f.insns) in.insns.emplace_back(a, cfg.insn(a));
    in.tables = f.tables;
    in.landing_pads = f.landing_pads;
    if (f.runs_off && cfg.functions().contains(f.bound)) in.falls_into = f.bound;
    in.is_function = [&cfg](uint32_t a) { return cfg.functions().contains(a); };
    copy_small(cfg, in);
    return in;
}

}  // namespace qilin
