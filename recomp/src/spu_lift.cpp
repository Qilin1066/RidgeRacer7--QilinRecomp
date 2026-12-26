#include "spu_lift.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "spu_loops.hpp"

namespace qilin {

using spu::Insn;
using spu::Op;

std::string spu_fn_name(uint32_t address) { return std::format("fn_{:05X}", address); }

bool spu_in_slice(const Insn& in, std::string* why) {
    const auto no = [&](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    if (!in.valid()) return no("an invalid word");
    const spu::Spec& s = spu::spec(in.op);
    switch (in.op) {
    case Op::fa: case Op::fs: case Op::fm: case Op::fma: case Op::fms: case Op::fnms: case Op::fceq: case Op::fcgt: case Op::fcmeq: case Op::fcmgt:
    case Op::frest: case Op::frsqest: case Op::fi: case Op::dfa: case Op::dfs: case Op::dfm: case Op::fesd: case Op::frds:
        return true;
    // The scale is 155 or 173 less the field, and is defined only from 0 to 127.
    case Op::csflt: case Op::cuflt:
        if (in.u8() < 28 || in.u8() > 155) return no(std::format("an {} whose scale the instruction set leaves undefined", s.name));
        return true;
    case Op::cflts: case Op::cfltu:
        if (in.u8() < 46 || in.u8() > 173) return no(std::format("an {} whose scale the instruction set leaves undefined", s.name));
        return true;
    case Op::fscrrd: case Op::fscrwr: return true;
    default:
        if (s.flags & spu::kFloat) return no(std::format("SPU floating point the game doesn't use ({})", s.name));
        break;
    }
    switch (in.op) {
    case Op::iret: case Op::bisled: return no(std::format("SPU interrupts ({})", s.name));
    case Op::mfspr: case Op::mtspr: return no(std::format("an SPU special-purpose register ({})", s.name));
    case Op::bi: case Op::bisl: case Op::biz: case Op::binz: case Op::bihz: case Op::bihnz:
        if (in.d() || in.e()) return no(std::format("SPU interrupts (a {} that enables or disables them)", s.name));
        return true;
    default: return true;
    }
}

namespace {

// Instructions a checked run (Emitter::checked_run) may hold: those that only write registers (loads among them: a run
// holds no store, so the local store doesn't change under it). Not branches and calls, stores, channels, stops, halts or
// the float status register; nor what sets the float unit to round to nearest for itself (spu_fp.hpp, NearestMode: the
// double-precision instructions, fesd and frds, and the estimates' tables). A run's tested copy has no branch, and Apple's
// Clang moved the run's single-precision arithmetic across that change of mode: rounded to nearest, a unit off (the
// differential test's float runs, on macOS ARM64).
bool run_safe(Op op) {
    if (spu::spec(op).flags & (spu::kBranch | spu::kStore)) return false;
    switch (op) {
    case Op::rdch: case Op::rchcnt: case Op::wrch: case Op::stop: case Op::stopd:
    case Op::heq: case Op::hgt: case Op::hlgt: case Op::heqi: case Op::hgti: case Op::hlgti:
    case Op::fscrrd: case Op::fscrwr:
    case Op::dfa: case Op::dfs: case Op::dfm: case Op::fesd: case Op::frds: case Op::frest: case Op::frsqest: return false;
    default: return true;
    }
}
// The instructions whose result a run checks once, at its end (spu_fp.hpp, RunCheck), rather than each at once.
bool run_checked(Op op) { return op == Op::fa || op == Op::fs || op == Op::fm || op == Op::fma || op == Op::fms || op == Op::fnms; }
// Instructions to which a zero's sign is nothing: a -0 operand gives what +0 would (a sum, difference or product that
// isn't zero doesn't depend on a zero's sign, and the float compares take -0 for +0).
bool zero_blind(Op op) { return run_checked(op) || op == Op::fceq || op == Op::fcgt || op == Op::fcmeq || op == Op::fcmgt; }
bool zero_blind_read(Op op) { return zero_blind(op) || op == Op::cflts || op == Op::cfltu; }
// The fewest of them that make a run worth its two copies.
constexpr int kRunChecked = 3;

std::string hex(uint32_t v) { return std::format("0x{:08X}u", v); }
// A constant in every word; in both halves of every word; in every byte.
std::string splat(uint32_t word) { return std::format("spu::splat({})", hex(word)); }
std::string splat_half(uint32_t half) { return splat((half & 0xffffu) * 0x10001u); }
std::string splat_byte(uint32_t byte) { return splat((byte & 0xffu) * 0x01010101u); }

using Words = std::array<uint32_t, 4>;
// fsmbi's constant: each of 16 bits a byte of ones or zeros, the top bit the first byte.
Words byte_mask(uint32_t bits) {
    Words w{};
    for (unsigned i = 0; i < 16; ++i)
        if (bits & (0x8000u >> i)) w[i >> 2] |= 0xffu << (24 - 8 * (i & 3));
    return w;
}
std::string constant(const Words& w) {
    if (w[0] == w[1] && w[0] == w[2] && w[0] == w[3]) return splat(w[0]);
    return std::format("spu::quad({}, {}, {}, {})", hex(w[0]), hex(w[1]), hex(w[2]), hex(w[3]));
}

uint32_t byte_of(const Words& w, unsigned i) { return (w[(i & 15) >> 2] >> (24 - 8 * (i & 3))) & 0xffu; }
void set_byte(Words& w, unsigned i, uint32_t v) { w[i >> 2] |= v << (24 - 8 * (i & 3)); }
// What cbd and its like give: `size` bytes of the first operand's preferred element put into the second's at `address`.
Words insertion_control(uint32_t address, unsigned size) {
    Words w{0x10111213u, 0x14151617u, 0x18191a1bu, 0x1c1d1e1fu};
    const unsigned from = address & 15u & ~(size - 1), preferred = size < 4 ? 4 - size : 0;
    for (unsigned i = 0; i < size; ++i) {
        const unsigned at = from + i;
        w[at >> 2] = (w[at >> 2] & ~(0xffu << (24 - 8 * (at & 3)))) | ((preferred + i) << (24 - 8 * (at & 3)));
    }
    return w;
}
unsigned insertion_size(Op op) {
    switch (op) {
    case Op::cbd: case Op::cbx: return 1;
    case Op::chd: case Op::chx: return 2;
    case Op::cwd: case Op::cwx: return 4;
    case Op::cdd: case Op::cdx: return 8;
    default: return 0;
    }
}
bool is_move(const Insn& in) { return (in.op == Op::ori && in.i10() == 0) || (in.op == Op::shlqbyi && (in.i7() & 0x1f) == 0); }
// A shuffle's control that takes whole words of its operands (or constants), each in its place in a word.
bool whole_words(const Words& control) {
    return std::ranges::all_of(control, [](uint32_t w) { return (w >> 24 & 0xe3u) == 0 && w == (w >> 24) * 0x01010101u + 0x00010203u; });
}

// What is known of the registers at a place in a function, whichever way execution came there: those that hold a constant;
// those that hold cbd's or its like's mask for an element of some bytes, whose select (`i5`: spu::insertion_select) was
// worked out where the mask was; and those of which every byte is below 32 (a shufb's control that only picks bytes).
struct Facts {
    SpuRegisters constant, picks;
    std::array<Words, 128> values{};       // of the constants
    std::array<uint8_t, 128> inserts{};    // the element's size, or 0
    const Words* known(unsigned n) const { return constant.test(n) ? &values[n] : nullptr; }
    void forget(unsigned n) { constant.reset(n), picks.reset(n), inserts[n] = 0; }
    // Only what both ways in know the same. True if that is less than was known.
    bool meet(const Facts& other) {
        bool less = false;
        for (unsigned n = 0; n < 128; ++n) {
            if (constant.test(n) && !(other.constant.test(n) && other.values[n] == values[n])) constant.reset(n), less = true;
            if (picks.test(n) && !other.picks.test(n)) picks.reset(n), less = true;
            if (inserts[n] && inserts[n] != other.inserts[n]) inserts[n] = 0, less = true;
        }
        return less;
    }
};

// The constant an instruction gives, if its operands are constants (or it loads one of the program's), worked out as the
// SPU does.
std::optional<Words> folded(const SpuCfg* cfg, uint32_t pc, const Insn& in, const Facts& facts) {
    const auto at = [&](unsigned n) { return facts.known(n); };
    const uint32_t i10 = static_cast<uint32_t>(in.i10()), i7 = static_cast<uint32_t>(in.i7()), u16 = in.u16();
    const auto all = [](uint32_t w) { return Words{w, w, w, w}; };
    const auto each = [](const Words& x, const Words& y, auto f) { return Words{f(x[0], y[0]), f(x[1], y[1]), f(x[2], y[2]), f(x[3], y[3])}; };
    const auto load = [&](uint32_t address) -> std::optional<Words> { return cfg ? cfg->constant(address) : std::nullopt; };
    switch (in.op) {
    case Op::il: return all(static_cast<uint32_t>(in.i16()));
    case Op::ilh: return all((u16 & 0xffffu) * 0x10001u);
    case Op::ilhu: return all(u16 << 16);
    case Op::ila: return all(in.u18());
    case Op::fsmbi: return byte_mask(u16);
    case Op::iohl:
        if (const Words* x = at(in.rt())) return each(*x, all(u16), [](uint32_t p, uint32_t q) { return p | q; });
        return std::nullopt;
    case Op::lqa: return load(in.absolute());
    case Op::lqr: return load(in.relative(pc));
    case Op::brsl:
        if (in.relative(pc) == pc + 4) return Words{pc + 4, 0, 0, 0};
        return std::nullopt;
    default: break;
    }
    const spu::Form form = spu::spec(in.op).form;
    if (form == spu::Form::rrr) {
        const Words *const x = at(in.ra()), *const y = at(in.rb()), *const z = at(in.rt());
        if (!x || !y || !z) return std::nullopt;
        Words r{};
        if (in.op == Op::selb) {
            for (unsigned i = 0; i < 4; ++i) r[i] = ((*x)[i] & ~(*z)[i]) | ((*y)[i] & (*z)[i]);
            return r;
        }
        if (in.op == Op::shufb) {
            for (unsigned i = 0; i < 16; ++i) {
                const uint32_t c = byte_of(*z, i);
                set_byte(r, i, c >= 0xe0u ? 0x80u : c >= 0xc0u ? 0xffu : c >= 0x80u ? 0u : byte_of(c & 0x10u ? *y : *x, c));
            }
            return r;
        }
        return std::nullopt;
    }
    if (form != spu::Form::rr && form != spu::Form::ri7 && form != spu::Form::ri7_index && form != spu::Form::ri10 && form != spu::Form::ri10_index) return std::nullopt;
    const Words* const x = at(in.ra());
    if (!x) return std::nullopt;
    const auto plus = [](uint32_t p, uint32_t q) { return p + q; };
    const auto from = [](uint32_t p, uint32_t q) { return q - p; };
    const auto both = [](uint32_t p, uint32_t q) { return p & q; };
    const auto either = [](uint32_t p, uint32_t q) { return p | q; };
    const auto one_of = [](uint32_t p, uint32_t q) { return p ^ q; };
    const uint32_t bytes = (i10 & 0xffu) * 0x01010101u;
    switch (in.op) {
    case Op::lqd: return load((*x)[0] + (i10 << 4));
    case Op::ai: return each(*x, all(i10), plus);
    case Op::sfi: return each(*x, all(i10), from);
    case Op::andi: return each(*x, all(i10), both);
    case Op::ori: return each(*x, all(i10), either);
    case Op::xori: return each(*x, all(i10), one_of);
    case Op::andbi: return each(*x, all(bytes), both);
    case Op::orbi: return each(*x, all(bytes), either);
    case Op::xorbi: return each(*x, all(bytes), one_of);
    case Op::shli: return each(*x, all(i7 & 0x3fu), [](uint32_t p, uint32_t n) { return n > 31 ? 0u : p << n; });
    case Op::rotmi: return each(*x, all((0u - i7) & 0x3fu), [](uint32_t p, uint32_t n) { return n > 31 ? 0u : p >> n; });
    case Op::rotqbyi: case Op::shlqbyi: {
        const unsigned n = in.op == Op::rotqbyi ? i7 & 15u : i7 & 31u;
        Words r{};
        for (unsigned i = 0; i < 16; ++i)
            if (in.op == Op::rotqbyi || i + n < 16) set_byte(r, i, byte_of(*x, i + n));
        return r;
    }
    case Op::cbd: case Op::chd: case Op::cwd: case Op::cdd: return insertion_control((*x)[0] + i7, insertion_size(in.op));
    default: break;
    }
    const Words* const y = form == spu::Form::rr ? at(in.rb()) : nullptr;
    if (!y) return std::nullopt;
    switch (in.op) {
    case Op::lqx: return load((*x)[0] + (*y)[0]);
    case Op::a: return each(*x, *y, plus);
    case Op::sf: return each(*x, *y, from);
    case Op::and_: return each(*x, *y, both);
    case Op::or_: return each(*x, *y, either);
    case Op::xor_: return each(*x, *y, one_of);
    case Op::cbx: case Op::chx: case Op::cwx: case Op::cdx: return insertion_control((*x)[0] + (*y)[0], insertion_size(in.op));
    default: return std::nullopt;
    }
}

constexpr uint32_t kNoTarget = 0xffffffffu;
// The target of a branch whose target is in the instruction.
uint32_t direct_target(const Insn& in, uint32_t pc) {
    switch (in.op) {
    case Op::br: case Op::brsl: case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz: return in.relative(pc);
    case Op::bra: case Op::brasl: return in.absolute();
    default: return kNoTarget;
    }
}
// A branch and link to the next instruction: how SPU code reads its own address, and no call.
bool own_address(const Insn& in, uint32_t pc) { return (in.op == Op::brsl || in.op == Op::brasl) && direct_target(in, pc) == pc + 4; }

// What an instruction makes known, from what is known before it.
struct Lesson {
    std::optional<Words> value;
    uint8_t insert = 0;
    bool picks = false;
    SpuRegisters forgotten, written;
};
Lesson lesson(const SpuCfg* cfg, uint32_t pc, const Insn& in, const Facts& facts) {
    Lesson l;
    l.value = folded(cfg, pc, in, facts);
    if (l.value) l.picks = std::ranges::all_of(*l.value, [](uint32_t w) { return (w & 0xe0e0e0e0u) == 0; });
    else l.insert = static_cast<uint8_t>(insertion_size(in.op)), l.picks = l.insert != 0;  // (0x10 to 0x1F, and 0 to 7)
    if (is_move(in)) l.insert = facts.inserts[in.ra()], l.picks = facts.picks.test(in.ra());
    if (in.op == Op::andbi && !l.value) l.picks = (in.i10() & 0xe0) == 0 || facts.picks.test(in.ra());
    if (cfg && (spu::spec(in.op).flags & spu::kCall) && !own_address(in, pc)) l.forgotten = cfg->sync(pc).changed;
    l.written = spu_uses(in).written;
    return l;
}
void learn(Facts& facts, const Lesson& l) {
    const SpuRegisters gone = l.forgotten | l.written;
    if (gone.none()) return;
    for (unsigned n = 0; n < 128; ++n) {
        if (!gone.test(n)) continue;
        facts.forget(n);
        if (!l.written.test(n)) continue;
        if (l.value) facts.constant.set(n), facts.values[n] = *l.value;
        facts.inserts[n] = l.insert;
        facts.picks.set(n, l.picks);
    }
}

// The double-precision instructions of a block that can be worked out together, in a function of their own that sets the
// float unit to round to nearest once for all of them (spu_fp.hpp, DoubleMode), where each alone sets it and puts it back.
// A group is worked out at its first instruction (`at`), from registers as they are there and from earlier groups'
// results; the others' results wait in its array until their own instruction's place.
struct DoubleGroup {
    uint32_t at = 0;
    std::vector<std::string> inputs;   // expressions, where the group stands
    std::vector<std::string> body;     // the statements between the inputs and the outputs
    std::vector<std::pair<unsigned, bool>> outputs;  // the values left for the lifted code, and whether each is a frds's
};
struct DoubleResult {
    size_t group = 0;
    int slot = -1;  // the place of its result among the group's outputs; -1: only the group reads it
};
bool is_double(Op op) { return op == Op::dfa || op == Op::dfs || op == Op::dfm || op == Op::fesd || op == Op::frds; }

// The function's shape that every pass of the emitter shares.
struct Shape {
    std::vector<uint32_t> at;          // its instructions' addresses
    std::set<uint32_t> labels;
    std::map<uint32_t, Facts> facts;   // at each label
    std::vector<SpuRegisters> signs;   // after each instruction: the registers in which a zero's sign may still tell
    std::vector<DoubleGroup> groups;
    std::map<uint32_t, DoubleResult> doubles;
    std::map<uint32_t, const SpuLoop*> loops;  // at their heads: those with a host version (spu_loops.hpp)
};

// The registers a function uses are locals (`r3`), those it needs read from the Spu at its start. Around a call and before
// a return only what the other side needs is written back or read again (SpuCfg::sync): the placeholders, `@O:12@` and
// `@I:12@` with an index into the emitter's list, filled in when the registers the function uses are known.
constexpr std::string_view kOutAll = "@O:all@";

class Emitter {
public:
    Emitter(const SpuCfg* cfg, const SpuFunction& f, const Shape& shape, std::set<unsigned> scalars = {})
        : cfg_(cfg), f_(f), shape_(shape), labels_(shape.labels), scalars_(std::move(scalars)) {
        for (const SpuJumpTable& t : f.tables) tables_[t.at] = &t;
    }
    // The registers that want a local for their preferred word: those whose preferred word the function read, and those
    // whose word one with a local could have been made from.
    // The registers some instruction gave a preferred word other than the vector's or a constant.
    const std::set<unsigned>& given() const { return given_; }
    std::set<unsigned> wanted() const {
        std::set<unsigned> w = preferred_read_;
        w.insert(wanted_.begin(), wanted_.end());
        return w;
    }

    // One instruction (not a branch: those need the function around them), as a whole function's body.
    bool one(uint32_t pc, const Insn& in, std::string& out) {
        std::string line;
        if (!instruction(pc, in, line)) return false;
        out = finish(line + std::format("   {}\n", kOutAll));
        return true;
    }

    SpuLifted run() {
        SpuLifted out;
        const std::vector<uint32_t>& at = shape_.at;
        present_.insert(at.begin(), at.end());
        std::string body;
        for (size_t k = 0; k < at.size(); ++k) {
            uint32_t a = at[k];
            Insn in = cfg_->at(a);
            if (labels_.contains(a)) {
                body += std::format("L_{:05X}: ;\n", a);
                facts_ = shape_.facts.at(a);  // (what every way in knows)
                loaded_.clear();
                if (const auto loop = shape_.loops.find(a); loop != shape_.loops.end()) body += host_loop(*loop->second), out.host_loops = true;
                if (const auto fill = fill_loop(at, k)) fills_[fill->load] = *fill;
                if (const auto block = block_loop(at, k)) body += block_ahead(*block);
            }
            if (const auto fill = fills_.find(a); fill != fills_.end()) body += fill_ahead(fill->second);
            std::string line;
            if (const size_t end = run_end(at, k); end > k) {
                // A checked run, its last instruction's way on looked at below as any instruction's.
                if (!checked_run(at, k, end, line)) {
                    out.why = error_;
                    out.why_at = a;
                    return out;
                }
                k = end - 1, a = at[k], in = cfg_->at(a);
            } else if (!instruction(a, in, line)) {
                out.why = error_;
                out.why_at = a;
                return out;
            }
            body += line;
            if (ends(in, a) || present_.contains(a + 4)) continue;
            // Execution goes on past this instruction to something that isn't this function's next instruction.
            if (in.word != 0 && cfg_->functions().contains(a + 4)) {
                body += std::format("   {} {}(s); return;\n", before(a, true), spu_fn_name(a + 4));
            } else if (in.op == Op::stop || in.op == Op::stopd) {
                body += std::format("    s.hooks->halt(s, {}, \"the program went on after a stop that ends it\");\n", hex(a));
            } else {
                out.why = std::format("execution runs on to {:05X}, which is not code", a + 4);
                out.why_at = a;
                return out;
            }
        }
        for (size_t g = 0; g < shape_.groups.size(); ++g) out.code += double_group(g);
        out.code += std::format("void {}(Spu& s) {{\n{}}}\n", spu_fn_name(f_.start), finish(body));
        out.ok = true;
        return out;
    }

private:
    // A register read, and one written (whose constant, if it held one, is no longer known).
    std::string R(unsigned n) {
        used_.insert(n);
        read_now_.insert(n);
        return std::format("r{}", n);
    }
    std::string D(unsigned n) {
        written_.insert(n);
        written_now_.insert(n);
        facts_.forget(n);
        loaded_.erase(n);
        std::erase_if(loaded_, [n](const auto& entry) { return entry.second.base == n; });
        used_.insert(n);
        return std::format("r{}", n);
    }
    // A register's preferred word as an expression, if it has one that doesn't read the register: a constant known
    // here, or its local.
    std::optional<std::string> scalar(unsigned n) {
        if (const Words* const k = facts_.known(n)) return hex((*k)[0]);
        if (scalars_.contains(n)) {
            used_.insert(n);
            read_now_.insert(n);
            return std::format("p{}", n);
        }
        return std::nullopt;
    }
    // The preferred word of the register this instruction writes, as `expression` (made of scalar()'s), if it has a
    // local; otherwise it is copied from the register after the instruction (instruction()).
    // (`constant`: a constant, which doesn't make a register worth a local by itself: within a block it is known anyway.)
    void set_scalar(unsigned n, const std::string& expression, bool constant = false) {
        if (!scalars_.contains(n)) return;
        extra_ += std::format(" p{} = {};", n, expression);
        scalar_now_.insert(n);
        if (!constant) given_.insert(n);
    }
    // One instruction's line, with the locals of the preferred words it wrote kept.
    bool instruction(uint32_t pc, const Insn& in, std::string& line) {
        extra_.clear();
        written_now_.clear();
        read_now_.clear();
        scalar_now_.clear();
        const Lesson learnt = lesson(cfg_, pc, in, facts_);
        std::string first;  // (its double-precision group's work, before it)
        const unsigned target = spu::spec(in.op).form == spu::Form::rrr ? in.rt4() : in.rt();
        if (const auto it = shape_.doubles.find(pc); it != shape_.doubles.end()) {
            double_result(pc, in, it->second, first, line);
        } else if (learnt.value && learnt.written.test(target) && !(spu::spec(in.op).flags & spu::kBranch)) {
            // A constant, whatever the instruction.
            line = std::format("    {} = {};\n", D(target), constant(*learnt.value));
            set_scalar(target, hex((*learnt.value)[0]), true);
        } else if (!insn(pc, in, line)) {
            return false;
        }
        learn(facts_, learnt);
        for (const unsigned n : written_now_)
            if (scalars_.contains(n) && !scalar_now_.contains(n))
                extra_ += any_zero_ ? std::format(" p{0} = spu::word0_plus_zero(r{0});", n) : std::format(" p{0} = r{0}.w[0];", n);
        if (!extra_.empty() && !line.empty() && line.back() == '\n') line.insert(line.size() - 1, extra_);
        line.insert(0, first);
        return true;
    }
    // A loop that fills memory with one quadword, as the programs that make vertices do with the whole of their buffers
    // first (compiled from `for (uint16_t i = 0; i < n; ++i) to[i] = value;`, with n read again each time):
    //     and t, i, 0xffff;  shli t, t, 4;  ahi i, i, 1;  stqx value, t, to;  lqd x, n's;  rotqby x, x, n's;
    //     clgth x, x, i;  brhnz x, the first of these
    // in about that order, with n's address worked out among them. Before it reads n, a fill of all but the last of those
    // left can stand in for as many times round (spu.hpp, fill_ahead), i gone on by as many; the last leaves every other
    // register as they would.
    struct Fill {
        uint32_t load = 0;                // where n is read
        unsigned to = 0, i = 0, value = 0;
        Insn from, turn;                  // the load, and the rotate that brings n to its place
    };
    std::optional<Fill> fill_loop(const std::vector<uint32_t>& at, size_t k) const {
        constexpr size_t kLongest = 16;
        if (!cfg_) return std::nullopt;
        const uint32_t head = at[k];
        size_t end = k;
        while (end < at.size() && end < k + kLongest && at[end] == head + 4 * (end - k) && (end == k || !labels_.contains(at[end])) && !(spu::spec(cfg_->at(at[end]).op).flags & spu::kBranch)) ++end;
        if (end >= at.size() || end >= k + kLongest || at[end] != head + 4 * (end - k) || labels_.contains(at[end])) return std::nullopt;
        const Insn back = cfg_->at(at[end]);
        if (back.op != Op::brhnz || back.relative(at[end]) != head) return std::nullopt;
        // Who writes what in it, and the values so far this time round: i's low half, that times 16, n's quadword, n, the compare.
        SpuRegisters written;
        for (size_t j = k; j < end; ++j) written |= spu_uses(cfg_->at(at[j])).written;
        const Facts& known = shape_.facts.at(head);
        const auto holds = [&](unsigned n, uint32_t w) {
            const Words* const v = written.test(n) ? nullptr : known.known(n);
            return v && *v == Words{w, w, w, w};
        };
        enum class Has { nothing, steady, low, offset, quadword, count, more };
        std::map<unsigned, Has> now;
        const auto has = [&](unsigned n) {
            if (!written.test(n)) return Has::steady;
            const auto it = now.find(n);
            return it == now.end() ? Has::nothing : it->second;
        };
        Fill fill;
        bool counted = false, stored = false, loaded = false;
        const auto counter = [&](unsigned n) { return written.test(n) && (fill.i == n || fill.i == 0) && n != 0; };
        for (size_t j = k; j < end; ++j) {
            const Insn in = cfg_->at(at[j]);
            const unsigned t = in.rt(), a = in.ra(), b = in.rb();
            Has result = Has::nothing;
            switch (in.op) {
            case Op::nop: case Op::lnop: case Op::hbr: case Op::hbra: case Op::hbrr: continue;
            case Op::and_:
                if (counted || !counter(a) || !holds(b, 0xffffu)) return std::nullopt;
                fill.i = a, result = Has::low;
                break;
            case Op::shli:
                if (has(a) != Has::low || (in.i7() & 0x3f) != 4) return std::nullopt;
                result = Has::offset;
                break;
            case Op::ahi: case Op::ah:
                if (counted || t != a || fill.i != a || (in.op == Op::ahi ? in.i10() != 1 : !holds(b, 0x00010001u))) return std::nullopt;
                counted = true;
                continue;
            case Op::a: case Op::ai:
                // (Part of n's address: the same each time.)
                if (has(a) != Has::steady || (in.op == Op::a && has(b) != Has::steady)) return std::nullopt;
                result = Has::steady;
                break;
            case Op::stqx: {
                const bool first = has(a) == Has::offset;
                const unsigned to = first ? b : a;
                if (stored || has(first ? a : b) != Has::offset || written.test(to) || written.test(t)) return std::nullopt;
                stored = true, fill.to = to, fill.value = t;
                continue;
            }
            case Op::lqd: case Op::lqx:
                if (loaded || !stored || !counted || has(a) != Has::steady || (in.op == Op::lqx && has(b) != Has::steady)) return std::nullopt;
                loaded = true, fill.load = at[j], fill.from = in, result = Has::quadword;
                break;
            case Op::rotqby: case Op::rotqbyi:
                if (has(a) != Has::quadword || (in.op == Op::rotqby && has(b) != Has::steady)) return std::nullopt;
                // (The host's fill reads it at the load: worked out after that, it would be the round before's.)
                for (uint32_t from = fill.load; in.op == Op::rotqby && from < at[j]; from += 4)
                    if (spu_uses(cfg_->at(from)).written.test(b)) return std::nullopt;
                fill.turn = in, result = Has::count;
                break;
            case Op::clgth:
                if (has(a) != Has::count || b != fill.i || !counted) return std::nullopt;
                result = Has::more;
                break;
            default: return std::nullopt;
            }
            if (t == fill.i) return std::nullopt;
            now[t] = result;
        }
        // (The load may take the place of what its own address, or the rotate's, came from.)
        if (has(back.rt()) != Has::more || (fill.turn.op == Op::rotqby && fill.turn.rb() == fill.from.rt())) return std::nullopt;
        return fill;
    }
    // A loop that fills or copies memory by quadwords, as the programs' compiler makes of memset and memcpy, all in one
    // block, with a counter that goes down:
    //     stqd value, 0(to);  ai to, to, 16;  ai n, n, -16;  brnz n    (or clgti x, n, 15;  brnz x)
    // or with `lqd value, 0(from);  ai from, from, 16` before, or two such loads, a quadword apart, and a shufb of the two.
    // At its head a host's fill or copy can stand in for all but the last of its rounds (spu.hpp, fill_quads), the counter
    // and the addresses gone on by as many: the last leaves every other register as they would.
    struct Block {
        std::map<unsigned, uint32_t> steps;  // the registers that go on, and by how much a round
        unsigned to = 0, from = 0, value = 0, control = 0, counter = 0;
        uint32_t to_offset = 0, from_offset = 0, step = 0;
        bool to_zero = false, copies = false, askew = false;
    };
    std::optional<Block> block_loop(const std::vector<uint32_t>& at, size_t k) const {
        constexpr size_t kLongest = 16;
        if (!cfg_) return std::nullopt;
        const uint32_t head = at[k];
        size_t end = k;
        while (end < at.size() && end < k + kLongest && at[end] == head + 4 * (end - k) && (end == k || !labels_.contains(at[end])) && !(spu::spec(cfg_->at(at[end]).op).flags & spu::kBranch)) ++end;
        if (end >= at.size() || end >= k + kLongest || at[end] != head + 4 * (end - k) || labels_.contains(at[end])) return std::nullopt;
        const Insn back = cfg_->at(at[end]);
        if (back.op != Op::brnz || back.relative(at[end]) != head) return std::nullopt;
        SpuRegisters written;
        for (size_t j = k; j < end; ++j) written |= spu_uses(cfg_->at(at[j])).written;
        Block block;
        std::map<unsigned, uint32_t> gone;     // by how much each has gone on so far this round
        std::map<unsigned, uint32_t> loaded;   // the quadword each holds: its place from the first
        std::optional<unsigned> joined, tested;  // the shuffle's result; the compare's
        const auto place = [&](unsigned reg, const Insn& in) { return (static_cast<uint32_t>(in.i10()) << 4) + (gone.contains(reg) ? gone[reg] : 0u); };
        bool stored = false;
        for (size_t j = k; j < end; ++j) {
            const Insn in = cfg_->at(at[j]);
            const unsigned t = in.rt(), a = in.ra();
            switch (in.op) {
            case Op::nop: case Op::lnop: case Op::hbr: case Op::hbra: case Op::hbrr: break;
            case Op::ai:
                if (t != a || gone.contains(t) || loaded.contains(t) || joined == t || tested == t) return std::nullopt;
                gone[t] = static_cast<uint32_t>(in.i10());
                break;
            case Op::lqd: {
                if (stored || (block.copies && a != block.from) || loaded.size() == 2 || loaded.contains(t) || t == a || joined) return std::nullopt;
                const uint32_t offset = place(a, in);
                if (!block.copies) block.from = a, block.from_offset = offset, block.copies = true;
                loaded[t] = offset - block.from_offset;
                break;
            }
            case Op::shufb: {
                const unsigned rt = in.rt4();
                if (joined || loaded.size() != 2 || !loaded.contains(a) || !loaded.contains(in.rb()) || loaded[a] != 0 || loaded[in.rb()] != 16 || written.test(t)) return std::nullopt;
                if (rt != a && rt != in.rb() && gone.contains(rt)) return std::nullopt;
                joined = rt, block.control = t, block.askew = true;
                break;
            }
            case Op::stqd:
                if (stored) return std::nullopt;
                stored = true, block.to = a, block.to_offset = place(a, in), block.value = t;
                if (block.copies ? joined ? *joined != t : loaded.size() != 1 || !loaded.contains(t) : written.test(t)) return std::nullopt;
                break;
            case Op::clgti:
                if (tested || !gone.contains(a) || loaded.contains(t) || joined == t || gone.contains(t)) return std::nullopt;
                tested = t, block.counter = a;
                if (static_cast<uint32_t>(in.i10()) + 1 != 0u - gone[a]) return std::nullopt;
                break;
            default: return std::nullopt;
            }
        }
        if (!stored) return std::nullopt;
        if (tested ? *tested != back.rt() : !gone.contains(back.rt())) return std::nullopt;
        if (!tested) block.counter = back.rt(), block.to_zero = true;
        block.step = 0u - gone[block.counter];
        // (Its registers all different, each stepped by what its use asks for, and nothing else in it.)
        if (block.step == 0 || block.step > 16 || block.counter == block.to || (block.copies && (block.counter == block.from || block.from == block.to))) return std::nullopt;
        if (!gone.contains(block.to) || gone[block.to] != 16 || (block.copies && (!gone.contains(block.from) || gone[block.from] != 16))) return std::nullopt;
        if (gone.size() != (block.copies ? 3u : 2u)) return std::nullopt;
        for (const auto& [n, by] : gone)
            if (loaded.contains(n) || joined == n || tested == n) return std::nullopt;
        block.steps = std::move(gone);
        return block;
    }
    std::string block_ahead(const Block& block) {
        const auto place = [&](unsigned n, uint32_t offset) { return std::format("{} + {}", preferred_word(n), hex(offset)); };
        std::string call = std::format("spu::{}({}, {}", block.askew ? "copy_askew" : block.copies ? "copy_quads" : "fill_quads", LS(), place(block.to, block.to_offset));
        if (block.copies) call += ", " + place(block.from, block.from_offset);
        if (!block.copies || block.askew) call += ", " + R(block.askew ? block.control : block.value);
        // (Called for four rounds or more: fewer are as soon done.)
        std::string line = std::format("    if (const uint32_t left = spu::rounds_down({}, {}u, {}); left > 3) {{ const uint32_t ahead = {}, left);", preferred_word(block.counter), block.step,
                                       block.to_zero ? "true" : "false", call);
        for (const auto& [n, by] : block.steps) {
            line += std::format(" {} = spu::a({}, spu::splat(ahead * {}));", D(n), R(n), hex(by));
            if (scalars_.contains(n)) line += std::format(" p{0} = r{0}.w[0];", n);
        }
        return line + " }\n";
    }
    // A preferred word read: its local, or a constant known here.
    std::string preferred_word(unsigned n) {
        preferred_read_.insert(n);
        if (const auto k = scalar(n)) return *k;
        return std::format("{}.w[0]", R(n));
    }
    std::string fill_ahead(const Fill& fill) {
        const std::string from = fill.from.op == Op::lqd ? std::format("{} + {}", preferred_word(fill.from.ra()), hex(static_cast<uint32_t>(fill.from.i10()) << 4))
                                                         : std::format("{} + {}", preferred_word(fill.from.ra()), preferred_word(fill.from.rb()));
        const std::string turn = fill.turn.op == Op::rotqby ? preferred_word(fill.turn.rb()) : hex(static_cast<uint32_t>(fill.turn.i7()));
        const std::string call = std::format("spu::fill_ahead({}, {}, {}, {}, {}, {})", LS(), preferred_word(fill.to), R(fill.i), R(fill.value), from, turn);
        std::string line = std::format("    if (const uint32_t ahead = {}) {{ {} = spu::ah(r{}, spu::splat(ahead * 0x00010001u));", call, D(fill.i), fill.i);
        if (scalars_.contains(fill.i)) line += std::format(" p{0} = r{0}.w[0];", fill.i);
        return line + " }\n";
    }
    // The call of a loop's host version at its head. The registers it moves on go through copies: a register's local whose
    // address is taken would live in memory all through the function.
    // One that wouldn't do any iteration says for how many more the lifted loop is to go on alone.
    std::string host_loop(const SpuLoop& loop) {
        std::string copies, arguments, back;
        for (const unsigned n : loop.carried) {
            copies += std::format(" SpuReg k{0} = {1};", n, R(n));
            arguments += std::format(", k{}", n);
        }
        for (const unsigned n : loop.read) arguments += std::format(", {}", R(n));
        for (const unsigned n : loop.carried) {
            back += std::format(" {} = k{};", D(n), n);
            if (scalars_.contains(n)) back += std::format(" p{0} = r{0}.w[0];", n);
        }
        return std::format("    if (hold_{0:05X}) --hold_{0:05X}; else {{{1} hold_{0:05X} = spu::loops::{2}({3}{4});{5} }}\n", f_.start + loop.head, copies, loop.kernel, LS(), arguments, back);
    }
    // A double-precision instruction's place: its group's work (`first`), if it is the group's first, and its own result.
    void double_result(uint32_t pc, const Insn& in, const DoubleResult& result, std::string& first, std::string& line) {
        const DoubleGroup& group = shape_.groups[result.group];
        if (group.at == pc) {
            first = "   ";
            for (size_t i = 0; i < group.inputs.size(); ++i) {
                const std::string& from = group.inputs[i];
                if (from[0] == 'r') R(static_cast<unsigned>(std::stoul(from.substr(1))));
                first += std::format(" d{}[{}] = {};", result.group, i, from);
            }
            first += std::format(" {}(d{});\n", double_group_name(result.group), result.group);
        }
        const std::string to = D(in.rt());
        if (result.slot >= 0) {
            line = std::format("    {} = d{}[{}];\n", to, result.group, group.inputs.size() + static_cast<size_t>(result.slot));
        } else {
            line = std::format("    // {}: read only by its group\n", spu::spec(in.op).name);
            written_now_.erase(in.rt());  // (nothing reads the register: nor its preferred word)
        }
    }
    std::string double_group_name(size_t g) const { return std::format("doubles_{:05X}", shape_.groups[g].at); }
    std::string double_group(size_t g) const {
        const DoubleGroup& group = shape_.groups[g];
        std::string out = std::format("static QILIN_SPU_NOINLINE void {}(SpuReg* io) {{\n    const spu::DoubleMode mode;\n", double_group_name(g));
        for (size_t i = 0; i < group.inputs.size(); ++i) out += std::format("    const SpuReg x{0} = spu::pinned_in(io[{0}]);\n", i);
        for (const std::string& statement : group.body) out += std::format("    {}\n", statement);
        for (size_t i = 0; i < group.outputs.size(); ++i)
            out += std::format("    spu::pinned_out(io[{}], spu::{}(v{}));\n", group.inputs.size() + i, group.outputs[i].second ? "singles_result" : "doubles_result", group.outputs[i].first);
        return out + "}\n";
    }
    // The placeholders for what a call, a tail call or a return at `at` needs written back before it (`past`: running on
    // past it), and for what is read again after a call.
    std::string before(uint32_t at, bool past = false) {
        syncs_.push_back(cfg_->sync(at, past).needed);
        return std::format("@O:{}@", syncs_.size() - 1);
    }
    std::string after(uint32_t at) {
        const SpuSync& sync = cfg_->sync(at);
        syncs_.push_back(sync.after & sync.changed);
        return std::format("@I:{}@", syncs_.size() - 1);
    }
    // Where a checked run starting at at[k] ends (the index past it), or k: instructions one after another in a block (no
    // label but the first's), each one a run may hold, kRunChecked or more of them checked.
    size_t run_end(const std::vector<uint32_t>& at, size_t k) const {
        if (!cfg_) return k;
        size_t j = k;
        int checked = 0;
        while (j < at.size() && (j == k || (at[j] == at[j - 1] + 4 && !labels_.contains(at[j]))) && run_safe(cfg_->at(at[j]).op)) {
            checked += run_checked(cfg_->at(at[j]).op);
            ++j;
        }
        return checked >= kRunChecked ? j : k;
    }
    // Instructions at[k] to at[end - 1] as a checked run (spu_fp.hpp, RunCheck): when the way is `relaxed`, a copy whose
    // float results are tested once, at its end; else, or when that test finds a lane the host can't stand in for (the
    // registers the run read and then overwrote put back first), the instructions as outside a run. Both copies are made
    // from what the block knew before the run (its constants, its loads), and leave the same.
    bool checked_run(const std::vector<uint32_t>& at, size_t k, size_t end, std::string& out) {
        const Facts known = facts_;
        const auto loaded = loaded_;
        std::string fast, exact;
        std::set<unsigned> inputs, written;  // the registers read before the run writes them, and those it writes
        // What each instruction reads and writes (a first pass, its text thrown away).
        std::vector<std::set<unsigned>> reads, writes;
        run_check_ = true;
        for (size_t j = k; j < end; ++j) {
            std::string line;
            if (!instruction(at[j], cfg_->at(at[j]), line)) return run_check_ = false;
            reads.push_back(read_now_), writes.push_back(written_now_);
            for (const unsigned n : read_now_)
                if (!written.contains(n)) inputs.insert(n);
            written.insert(written_now_.begin(), written_now_.end());
        }
        // The checked results whose zero may stay -0 (spu_fp.hpp, AnyZero): those whose zero's sign nothing can tell on any
        // way on from here (zero_signs, below).
        std::vector<bool> any_zero(end - k, false);
        for (size_t i = 0; i < end - k; ++i)
            any_zero[i] = run_checked(cfg_->at(at[k + i]).op) && writes[i].size() == 1 && !shape_.signs[k + i].test(*writes[i].begin());
        facts_ = known, loaded_ = loaded;
        for (size_t j = k; j < end; ++j) {
            std::string line;
            any_zero_ = any_zero[j - k];
            if (!instruction(at[j], cfg_->at(at[j]), line)) return run_check_ = any_zero_ = false;
            fast += "    " + line;
        }
        run_check_ = any_zero_ = false;
        facts_ = known, loaded_ = loaded;
        for (size_t j = k; j < end; ++j) {
            std::string line;
            if (!instruction(at[j], cfg_->at(at[j]), line)) return false;
            exact += "    " + line;
        }
        std::string save, restore;
        for (const unsigned n : inputs) {
            if (!written.contains(n)) continue;
            save += std::format(" const SpuReg q{0} = r{0};", n), restore += std::format(" r{0} = q{0};", n);
            if (known.inserts[n]) save += std::format(" const SpuReg qi{0} = i{0};", n), restore += std::format(" i{0} = qi{0};", n);
            if (scalars_.contains(n)) save += std::format(" const uint32_t qp{0} = p{0};", n), restore += std::format(" p{0} = qp{0};", n);
        }
        out = std::format("    {{  // a checked run (spu_fp.hpp, RunCheck)\n"
                          "       {}\n"
                          "        bool exact = !spu::relaxed_run();\n"
                          "        if (!exact) {{\n"
                          "            spu::RunCheck run_check;\n"
                          "{}"
                          "            if (run_check.any()) [[unlikely]] {{{} exact = true; }}\n"
                          "        }}\n"
                          "        if (exact) [[unlikely]] {{\n"
                          "{}"
                          "        }}\n"
                          "    }}\n",
                          save, indent(fast), restore, indent(exact));
        return true;
    }
    static std::string indent(const std::string& lines) {
        std::string out;
        size_t from = 0;
        while (from < lines.size()) {
            const size_t to = lines.find('\n', from);
            out += "    " + lines.substr(from, to - from + 1);
            from = to == std::string::npos ? lines.size() : to + 1;
        }
        return out;
    }
    std::string LS() {
        uses_ls_ = true;
        return "ls";
    }

    // The locals' declarations, then the body with its placeholders filled in.
    std::string finish(const std::string& body) const {
        std::string r;
        for (const unsigned n : used_) {
            // (A register the function doesn't need from its caller starts as nothing: every way to a read of it writes it.)
            const bool needed = !cfg_ || cfg_->needed(f_.start).test(n);
            r += needed ? std::format("    SpuReg r{0} = s.r[{0}];\n", n) : std::format("    SpuReg r{}{{}};\n", n);
        }
        for (const unsigned n : scalars_)
            if (used_.contains(n)) r += std::format("    uint32_t p{0} = r{0}.w[0];\n", n);
        for (const auto& [head, loop] : shape_.loops) r += std::format("    uint32_t hold_{:05X} = 0;\n", head);  // (host_loop)
        for (const unsigned n : selects_) r += std::format("    SpuReg i{}{{}};\n", n);
        for (size_t g = 0; g < shape_.groups.size(); ++g)
            r += std::format("    SpuReg d{}[{}];\n", g, shape_.groups[g].inputs.size() + shape_.groups[g].outputs.size());
        if (uses_ls_) r += "    uint8_t* const ls = s.ls;\n";
        // The body with its placeholders filled in, in one walk.
        r.reserve(r.size() + 2 * body.size());
        size_t from = 0;
        for (size_t at; (at = body.find('@', from)) != std::string::npos;) {
            r.append(body, from, at - from);
            const size_t end = body.find('@', at + 1);
            const std::string what = body.substr(at, end + 1 - at);
            const bool writes = what[1] == 'O';
            const SpuRegisters which = what == kOutAll ? SpuRegisters{}.set() : syncs_[std::stoul(what.substr(3))];
            for (const unsigned n : writes ? written_ : used_) {
                if (!which.test(n)) continue;
                r += writes ? std::format(" s.r[{0}] = r{0};", n) : std::format(" r{0} = s.r[{0}];", n);
                if (!writes && scalars_.contains(n)) r += std::format(" p{0} = r{0}.w[0];", n);
            }
            from = end + 1;
        }
        r.append(body, from);
        return r;
    }

    // Nothing runs on past it.
    bool ends(const Insn& in, uint32_t) const { return in.op == Op::br || in.op == Op::bra || in.op == Op::bi; }

    bool fail(std::string why) {
        error_ = std::move(why);
        return false;
    }

    // "goto L;" for a target in the function, or a tail call and a return for another function's start.
    bool jump(uint32_t pc, uint32_t target, std::string& out) {
        if (present_.contains(target)) {
            out = std::format("goto L_{:05X};", target);
            return true;
        }
        if (cfg_->functions().contains(target)) {
            out = std::format("{{{} {}(s); return; }}", before(pc), spu_fn_name(target));
            return true;
        }
        return fail(std::format("a branch to {:05X}, which is neither in the function nor a function", target));
    }
    std::string ret(uint32_t pc) { return std::format("{{{} return; }}", before(pc)); }

    bool insn(uint32_t pc, const Insn& in, std::string& out) {
        const unsigned t = in.rt(), a = in.ra(), b = in.rb();
        const uint32_t i10 = static_cast<uint32_t>(in.i10()), i7 = static_cast<uint32_t>(in.i7()), u16 = in.u16();
        const auto line = [&](std::string text) { out = "    " + std::move(text) + "\n"; };
        // rt = f(ra, rb); rt = f(ra); rt = f(ra, a constant or a count).
        const auto rr = [&](const char* f) {
            const std::string x = R(a), y = R(b);
            line(std::format("{} = spu::{}({}, {});", D(t), f, x, y));
        };
        const auto r1 = [&](const char* f) {
            const std::string x = R(a);
            line(std::format("{} = spu::{}({});", D(t), f, x));
        };
        const auto ri = [&](const char* f, const std::string& k) {
            const std::string x = R(a);
            line(std::format("{} = spu::{}({}, {});", D(t), f, x, k));
        };
        // The rrr forms: the target is rt4, and rt is the third source.
        const auto rrr = [&](const char* f) {
            const std::string x = R(a), y = R(b), z = R(t);
            line(std::format("{} = spu::{}({}, {}, {});", D(in.rt4()), f, x, y, z));
        };
        // ...in a checked run's copy that tests its float results at its end (checked_run).
        const auto rr_checked = [&](const char* f) {
            const std::string x = R(a), y = R(b);
            line(std::format("{} = spu::{}({}, {}, run_check{});", D(t), f, x, y, any_zero_ ? ", spu::any_zero" : ""));
        };
        const auto rrr_checked = [&](const char* f) {
            const std::string x = R(a), y = R(b), z = R(t);
            line(std::format("{} = spu::{}({}, {}, {}, run_check{});", D(in.rt4()), f, x, y, z, any_zero_ ? ", spu::any_zero" : ""));
        };
        // rt = the control that puts an element of `size` bytes at `address`, and its select.
        const auto insertion = [&](const std::string& address, unsigned size) {
            const std::string select = std::format("i{} = spu::insertion_select({}, {});", t, address, size);
            line(std::format("{} {} = spu::insertion_mask({}, {});", select, D(t), address, size));
            selects_.insert(t);
        };
        // rt = a constant.
        const auto set = [&](const Words& w) {
            line(std::format("{} = {};", D(t), constant(w)));
            set_scalar(t, hex(w[0]), true);
        };
        const auto preferred = [&](unsigned n) { return preferred_word(n); };
        // The preferred word of a result, from those of its operands, when they have them.
        // (An operand's, or nothing, and then the next pass gives it a local if the result has one.)
        const auto operand = [&](unsigned target, unsigned x) {
            auto p = scalar(x);
            if (!p && scalars_.contains(target)) wanted_.insert(x);
            return p;
        };
        const auto scalar2 = [&](unsigned target, unsigned x, unsigned y, const char* form) {
            const auto p = operand(target, x), q = operand(target, y);
            if (p && q) set_scalar(target, std::vformat(form, std::make_format_args(*p, *q)));
        };
        const auto scalar_k = [&](unsigned target, unsigned x, uint32_t k, const char* form) {
            const std::string kk = hex(k);
            if (const auto p = operand(target, x)) set_scalar(target, std::vformat(form, std::make_format_args(*p, kk)));
        };
        // (A hook may change the local store: what was loaded is not known to be there after it.)
        const auto hook = [&] { loaded_.clear(); };
        const std::string count_i = hex(i7);
        const std::string link = std::format("spu::scalar({})", hex(pc + 4));
        const auto move = [&](unsigned from) {
            const std::string x = R(from);
            const auto p = operand(t, from);
            const bool select = facts_.inserts[from] != 0;
            line(std::format("{} = {};", D(t), x));
            if (p) set_scalar(t, *p);
            if (select) extra_ += std::format(" i{} = i{};", t, from), selects_.insert(t);
        };

        switch (in.op) {
        // ---------------------------------------------------------------- memory
        case Op::lqd: {
            const std::string x = preferred(a);
            line(std::format("{} = spu::load({}, {} + {});", D(t), LS(), x, hex(i10 << 4)));
            if (t != a) loaded_[t] = {a, i10 << 4};
            return true;
        }
        case Op::lqx: {
            const std::string x = preferred(a), y = preferred(b);
            line(std::format("{} = spu::load({}, {} + {});", D(t), LS(), x, y));
            return true;
        }
        case Op::lqa: line(std::format("{} = spu::load({}, {});", D(t), LS(), hex(in.absolute()))); return true;
        case Op::lqr: line(std::format("{} = spu::load({}, {});", D(t), LS(), hex(in.relative(pc)))); return true;
        case Op::stqd: hook(), line(std::format("spu::store({}, {} + {}, {});", LS(), preferred(a), hex(i10 << 4), R(t))); return true;
        case Op::stqx: hook(), line(std::format("spu::store({}, {} + {}, {});", LS(), preferred(a), preferred(b), R(t))); return true;
        case Op::stqa: hook(), line(std::format("spu::store({}, {}, {});", LS(), hex(in.absolute()), R(t))); return true;
        case Op::stqr: hook(), line(std::format("spu::store({}, {}, {});", LS(), hex(in.relative(pc)), R(t))); return true;
        case Op::cbd: case Op::chd: case Op::cwd: case Op::cdd: {
            const unsigned size = in.op == Op::cbd ? 1 : in.op == Op::chd ? 2 : in.op == Op::cwd ? 4 : 8;
            const std::string x = preferred(a);
            insertion(std::format("{} + {}", x, hex(i7)), size);
            return true;
        }
        case Op::cbx: case Op::chx: case Op::cwx: case Op::cdx: {
            const unsigned size = in.op == Op::cbx ? 1 : in.op == Op::chx ? 2 : in.op == Op::cwx ? 4 : 8;
            const std::string x = preferred(a), y = preferred(b);
            insertion(std::format("{} + {}", x, y), size);
            return true;
        }

        // ---------------------------------------------------------------- constants
        case Op::il: {
            const uint32_t k = static_cast<uint32_t>(in.i16());
            set({k, k, k, k});
            return true;
        }
        case Op::ilh: {
            const uint32_t k = (u16 & 0xffffu) * 0x10001u;
            set({k, k, k, k});
            return true;
        }
        case Op::ilhu: set({u16 << 16, u16 << 16, u16 << 16, u16 << 16}); return true;
        case Op::ila: set({in.u18(), in.u18(), in.u18(), in.u18()}); return true;
        case Op::iohl: {
            // (After the ilhu that comes before it in the block: one constant.)
            if (const Words* const k = facts_.known(t)) {
                Words w = *k;
                for (uint32_t& word : w) word |= u16;
                set(w);
                return true;
            }
            const std::string x = R(t);
            line(std::format("{} = spu::or_({}, {});", D(t), x, splat(u16)));
            return true;
        }
        case Op::fsmbi: set(byte_mask(u16)); return true;

        // ---------------------------------------------------------------- arithmetic
        case Op::a: rr("a"), scalar2(t, a, b, "{} + {}"); return true;
        case Op::ah: rr("ah"); return true;
        case Op::sf: rr("sf"), scalar2(t, b, a, "{} - {}"); return true;
        case Op::sfh: rr("sfh"); return true;
        case Op::ai: ri("a", splat(i10)), scalar_k(t, a, i10, "{} + {}"); return true;
        case Op::ahi: ri("ah", splat_half(i10)); return true;
        case Op::sfi: ri("sf", splat(i10)), scalar_k(t, a, i10, "{1} - {0}"); return true;
        case Op::sfhi: ri("sfh", splat_half(i10)); return true;
        case Op::addx: case Op::sfx: case Op::cgx: case Op::bgx: {
            const char* f = in.op == Op::addx ? "addx" : in.op == Op::sfx ? "sfx" : in.op == Op::cgx ? "cgx" : "bgx";
            const std::string x = R(a), y = R(b), z = R(t);
            line(std::format("{} = spu::{}({}, {}, {});", D(t), f, x, y, z));
            return true;
        }
        case Op::cg: rr("cg"); return true;
        case Op::bg: rr("bg"); return true;
        case Op::mpy: rr("mpy"); return true;
        case Op::mpyu: rr("mpyu"); return true;
        case Op::mpyh: rr("mpyh"); return true;
        case Op::mpys: rr("mpys"); return true;
        case Op::mpyhh: rr("mpyhh"); return true;
        case Op::mpyhhu: rr("mpyhhu"); return true;
        case Op::mpyi: ri("mpy", splat(i10)); return true;
        case Op::mpyui: ri("mpyu", splat(i10)); return true;
        case Op::mpya: {
            const std::string x = R(a), y = R(b), z = R(t);
            line(std::format("{} = spu::a(spu::mpy({}, {}), {});", D(in.rt4()), x, y, z));
            return true;
        }
        case Op::mpyhha: case Op::mpyhhau: {
            const std::string x = R(a), y = R(b), z = R(t);
            line(std::format("{} = spu::a(spu::{}({}, {}), {});", D(t), in.op == Op::mpyhha ? "mpyhh" : "mpyhhu", x, y, z));
            return true;
        }
        case Op::clz: r1("clz"); return true;
        case Op::cntb: r1("cntb"); return true;
        case Op::fsmb: r1("fsmb"); return true;
        case Op::fsmh: r1("fsmh"); return true;
        case Op::fsm: r1("fsm"); return true;
        case Op::gbb: r1("gbb"); return true;
        case Op::gbh: r1("gbh"); return true;
        case Op::gb: r1("gb"); return true;
        case Op::avgb: rr("avgb"); return true;
        case Op::absdb: rr("absdb"); return true;
        case Op::sumb: rr("sumb"); return true;
        case Op::xsbh: r1("xsbh"); return true;
        case Op::xshw: r1("xshw"); return true;
        case Op::xswd: r1("xswd"); return true;

        // ---------------------------------------------------------------- logic
        case Op::and_: rr("and_"), scalar2(t, a, b, "{} & {}"); return true;
        case Op::andc: rr("andc"); return true;
        case Op::or_: rr("or_"), scalar2(t, a, b, "{} | {}"); return true;
        case Op::orc: rr("orc"); return true;
        case Op::xor_: rr("xor_"), scalar2(t, a, b, "{} ^ {}"); return true;
        case Op::nand: rr("nand"); return true;
        case Op::nor: rr("nor"); return true;
        case Op::eqv: rr("eqv"); return true;
        case Op::orx: r1("orx"); return true;
        case Op::andi: ri("and_", splat(i10)), scalar_k(t, a, i10, "{} & {}"); return true;
        case Op::andhi: ri("and_", splat_half(i10)); return true;
        case Op::andbi: ri("and_", splat_byte(i10)); return true;
        case Op::ori:
            if (i10 == 0) move(a);  // (the compiler's move)
            else ri("or_", splat(i10)), scalar_k(t, a, i10, "{} | {}");
            return true;
        case Op::orhi: ri("or_", splat_half(i10)); return true;
        case Op::orbi: ri("or_", splat_byte(i10)); return true;
        case Op::xori: ri("xor_", splat(i10)), scalar_k(t, a, i10, "{} ^ {}"); return true;
        case Op::xorhi: ri("xor_", splat_half(i10)); return true;
        case Op::xorbi: ri("xor_", splat_byte(i10)); return true;
        case Op::selb: rrr("selb"); return true;
        case Op::shufb:
            // (By a constant, or by a mask cbd or its like made.)
            if (const Words* const k = facts_.known(t)) {
                const Words c = *k;
                const std::string x = R(a), y = R(b);
                line(std::format("{} = spu::shuffle<{}, {}, {}, {}>({}, {});", D(in.rt4()), hex(c[0]), hex(c[1]), hex(c[2]), hex(c[3]), x, y));
            } else if (const unsigned size = facts_.inserts[t]) {
                const std::string x = R(a), y = R(b);
                R(t);
                line(std::format("{} = spu::insert<{}>({}, {}, i{});", D(in.rt4()), size, x, y, t));
            } else if (a == b) {
                const std::string x = R(a), control = R(t);
                line(std::format("{} = spu::shufb_same({}, {});", D(in.rt4()), x, control));
            } else {
                rrr(facts_.picks.test(t) ? "shufb_picks" : "shufb");
            }
            return true;

        // ---------------------------------------------------------------- shifts and rotates
        case Op::shlh: rr("shlh"); return true;
        case Op::shl: rr("shl"); return true;
        case Op::roth: rr("roth"); return true;
        case Op::rot: rr("rot"); return true;
        case Op::rothm: rr("rothm"); return true;
        case Op::rotm: rr("rotm"); return true;
        case Op::rotmah: rr("rotmah"); return true;
        case Op::rotma: rr("rotma"); return true;
        // (one count for every element: the helpers' immediate forms)
        case Op::shlhi: ri("shlhi", count_i); return true;
        case Op::shli:
            ri("shli", count_i);
            if ((i7 & 0x3fu) > 31) set_scalar(t, "0u", true);
            else scalar_k(t, a, i7 & 0x3fu, "{} << {}");
            return true;
        case Op::rothi: ri("rothi", count_i); return true;
        case Op::roti: ri("roti", count_i); return true;
        case Op::rothmi: ri("rothmi", count_i); return true;
        case Op::rotmi: ri("rotmi", count_i); return true;
        case Op::rotmahi: ri("rotmahi", count_i); return true;
        case Op::rotmai: ri("rotmai", count_i); return true;
        case Op::shlqbi: ri("shlqbi", preferred(b)); return true;
        case Op::shlqby: ri("shlqby", preferred(b)); return true;
        case Op::shlqbybi: ri("shlqbybi", preferred(b)); return true;
        case Op::rotqbi: ri("rotqbi", preferred(b)); return true;
        case Op::rotqby: {
            // (After `lqd x, k(b)`, with nothing stored since: the word at b + k, which is one load, not a shuffle's.)
            const auto from = loaded_.find(a);
            const bool fused = from != loaded_.end() && from->second.base == b;
            const uint32_t offset = fused ? from->second.offset : 0;
            const auto base = fused ? operand(t, b) : std::nullopt;
            ri("rotqby", preferred(b));
            if (fused && base) set_scalar(t, std::format("spu::word_at({}, {} + {})", LS(), *base, hex(offset)));
            return true;
        }
        case Op::rotqbybi: ri("rotqbybi", preferred(b)); return true;
        case Op::rotqmbi: ri("rotqmbi", preferred(b)); return true;
        case Op::rotqmby: ri("rotqmby", preferred(b)); return true;
        case Op::rotqmbybi: ri("rotqmbybi", preferred(b)); return true;
        case Op::shlqbii: ri("shlqbi", count_i); return true;
        case Op::shlqbyi:
            if ((i7 & 0x1fu) == 0) move(a);  // (the compiler's other move)
            else ri("shlqby", count_i);
            return true;
        case Op::rotqbii: ri("rotqbi", count_i); return true;
        case Op::rotqbyi: ri("rotqby", count_i); return true;
        case Op::rotqmbii: ri("rotqmbi", count_i); return true;
        case Op::rotqmbyi: ri("rotqmby", count_i); return true;

        // ---------------------------------------------------------------- compares and halts
        case Op::ceq: rr("ceq"), scalar2(t, a, b, "({} == {} ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::ceqh: rr("ceqh"); return true;
        case Op::ceqb: rr("ceqb"); return true;
        case Op::cgt: rr("cgt"), scalar2(t, a, b, "(static_cast<int32_t>({}) > static_cast<int32_t>({}) ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::cgth: rr("cgth"); return true;
        case Op::cgtb: rr("cgtb"); return true;
        case Op::clgt: rr("clgt"), scalar2(t, a, b, "({} > {} ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::clgth: rr("clgth"); return true;
        case Op::clgtb: rr("clgtb"); return true;
        case Op::ceqi: ri("ceq", splat(i10)), scalar_k(t, a, i10, "({} == {} ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::ceqhi: ri("ceqh", splat_half(i10)); return true;
        case Op::ceqbi: ri("ceqb", splat_byte(i10)); return true;
        case Op::cgti: ri("cgt", splat(i10)), scalar_k(t, a, i10, "(static_cast<int32_t>({}) > static_cast<int32_t>({}) ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::cgthi: ri("cgth", splat_half(i10)); return true;
        case Op::cgtbi: ri("cgtb", splat_byte(i10)); return true;
        case Op::clgti: ri("clgt", splat(i10)), scalar_k(t, a, i10, "({} > {} ? 0xFFFFFFFFu : 0u)"); return true;
        case Op::clgthi: ri("clgth", splat_half(i10)); return true;
        case Op::clgtbi: ri("clgtb", splat_byte(i10)); return true;
        case Op::heq: line(std::format("if ({} == {}) s.hooks->halt(s, {}, \"heq\");", preferred(a), preferred(b), hex(pc))); return true;
        case Op::hgt:
            line(std::format("if (static_cast<int32_t>({}) > static_cast<int32_t>({})) s.hooks->halt(s, {}, \"hgt\");", preferred(a), preferred(b), hex(pc)));
            return true;
        case Op::hlgt: line(std::format("if ({} > {}) s.hooks->halt(s, {}, \"hlgt\");", preferred(a), preferred(b), hex(pc))); return true;
        case Op::heqi: line(std::format("if ({} == {}) s.hooks->halt(s, {}, \"heqi\");", preferred(a), hex(i10), hex(pc))); return true;
        case Op::hgti: line(std::format("if (static_cast<int32_t>({}) > {}) s.hooks->halt(s, {}, \"hgti\");", preferred(a), in.i10(), hex(pc))); return true;
        case Op::hlgti: line(std::format("if ({} > {}) s.hooks->halt(s, {}, \"hlgti\");", preferred(a), hex(i10), hex(pc))); return true;

        // ---------------------------------------------------------------- floating point (spu_fp.hpp)
        case Op::fa: run_check_ ? rr_checked("fa") : rr("fa"); return true;
        case Op::fs: run_check_ ? rr_checked("fs") : rr("fs"); return true;
        case Op::fm: run_check_ ? rr_checked("fm") : rr("fm"); return true;
        case Op::fceq: rr("fceq"); return true;
        case Op::fcgt: rr("fcgt"); return true;
        case Op::fcmeq: rr("fcmeq"); return true;
        case Op::fcmgt: rr("fcmgt"); return true;
        case Op::fi: rr("fi"); return true;
        case Op::dfa: rr("dfa"); return true;
        case Op::dfs: rr("dfs"); return true;
        case Op::dfm: rr("dfm"); return true;
        case Op::frest: r1("frest"); return true;
        case Op::frsqest: r1("frsqest"); return true;
        case Op::fesd: r1("fesd"); return true;
        case Op::frds: r1("frds"); return true;
        // The status and control register (spu.hpp). Double precision rounds to nearest here: another mode halts.
        case Op::fscrrd: line(std::format("{} = spu::fscrrd(s);", D(t))); return true;
        case Op::fscrwr:
            line(std::format("spu::fscrwr(s, {}); if (s.fpscr[0] & 0xF00u) s.hooks->halt(s, {}, \"a double-precision rounding mode other than to nearest, "
                             "which this runtime doesn't provide\");",
                             R(a), hex(pc)));
            return true;
        case Op::fma: case Op::fms: {
            // (The addend zero, as compiled code has many: the product, cut off the same.)
            const Words* const k = facts_.known(t);
            if (k && std::ranges::all_of(*k, [](uint32_t w) { return (w & 0x7f800000u) == 0; })) {
                const std::string x = R(a), y = R(b);
                line(std::format("{} = spu::fm({}, {}{});", D(in.rt4()), x, y, !run_check_ ? "" : any_zero_ ? ", run_check, spu::any_zero" : ", run_check"));
            } else {
                const char* const f = in.op == Op::fma ? "fma" : "fms";
                run_check_ ? rrr_checked(f) : rrr(f);
            }
            return true;
        }
        case Op::fnms: run_check_ ? rrr_checked("fnms") : rrr("fnms"); return true;
        case Op::csflt: case Op::cuflt: case Op::cflts: case Op::cfltu: {
            const bool to_float = in.op == Op::csflt || in.op == Op::cuflt;
            const std::string x = R(a);
            line(std::format("{} = spu::{}({}, {});", D(t), spu::spec(in.op).name, x, (to_float ? 155 : 173) - static_cast<int>(in.u8())));
            return true;
        }

        // ---------------------------------------------------------------- channels and stops
        // (The hooks but native_call don't see the registers: nothing is written back for them.)
        // The parts of a memory transfer are fields (Spu::transfer): channel 24, which tags are complete, always says all
        // that were asked about, and 23, when to say so, changes nothing.
        case Op::rdch:
            if (a == 24) return line(std::format("{} = spu::scalar(s.transfer[6]);", D(t))), true;
            hook(), line(std::format("{} = spu::scalar(s.hooks->read_channel(s, {}u, {}));", D(t), a, hex(pc))); return true;
        case Op::rchcnt: hook(), line(std::format("{} = spu::scalar(s.hooks->channel_count(s, {}u, {}));", D(t), a, hex(pc))); return true;
        case Op::wrch:
            if (a >= 16 && a <= 22 && a != 21) return line(std::format("s.transfer[{}] = {};", a - 16, preferred(t))), true;
            if (a == 23) return out = "    // wrch 23\n", true;
            hook(), line(std::format("s.hooks->write_channel(s, {}u, {}, {});", a, preferred(t), hex(pc))); return true;
        case Op::stop: hook(), line(std::format("s.hooks->stop(s, {}, {});", hex(in.u14()), hex(pc))); return true;
        case Op::stopd: hook(), line(std::format("s.hooks->stop(s, 0x00003FFFu, {});", hex(pc))); return true;
        case Op::nop: case Op::lnop: case Op::sync: case Op::dsync: case Op::hbr: case Op::hbra: case Op::hbrr:
            out = std::format("    // {}\n", spu::spec(in.op).name);
            return true;

        // ---------------------------------------------------------------- branches
        case Op::br: case Op::bra: {
            std::string go;
            if (!jump(pc, direct_target(in, pc), go)) return false;
            line(go);
            return true;
        }
        case Op::brsl: case Op::brasl: {
            const uint32_t target = direct_target(in, pc);
            // A branch and link to the next instruction is how SPU code reads its own address (`brsl $126, .+4`, the sound
            // core's position-independent code): the register is set and execution goes on there, once. Not a call: as
            // one, the code after it ran twice, the second time on the first's results (the sound core's division of
            // doubles gave infinity for 1 / 8, and the race's sound was NaNs, then saturated, until round 4).
            if (target == pc + 4) {
                line(std::format("{} = {};", D(t), link));
                return true;
            }
            if (!cfg_->functions().contains(target)) return fail(std::format("a call to {:05X}, which is not a function", target));
            {
                const std::string out_s = before(pc), in_s = after(pc);
                line(std::format("{} = {};{} {}(s);{}", D(t), link, out_s, spu_fn_name(target), in_s));
            }
            hook();  // (the callee may change the local store, and registers)
            return true;
        }
        case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz: {
            std::string go;
            if (!jump(pc, direct_target(in, pc), go)) return false;
            const bool half = in.op == Op::brhz || in.op == Op::brhnz, zero = in.op == Op::brz || in.op == Op::brhz;
            line(std::format("if (({}{}) {} 0u) {}", preferred(t), half ? " & 0xFFFFu" : "", zero ? "==" : "!=", go));
            return true;
        }
        case Op::bi: {
            if (const auto it = tables_.find(pc); it != tables_.end()) {
                std::string cases;
                std::set<uint32_t> seen;
                for (const uint32_t target : it->second->targets)
                    if (seen.insert(target).second) cases += std::format(" case {}: goto L_{:05X};", hex(target), target);
                line(std::format("switch ({} & 0x3FFFCu) {{{} default: s.hooks->halt(s, {}, \"a switch to an address outside its table\"); }}", preferred(a), cases, hex(pc)));
                return true;
            }
            // $0 holds the address a call left there: this is the function's return.
            if (a == 0) line(ret(pc));
            else line(std::format("{{ const uint32_t target = {} & 0x3FFFCu;{} call(s, target, {}); return; }}", preferred(a), before(pc), hex(pc)));
            return true;
        }
        case Op::bisl: {
            const std::string target = preferred(a);
            const std::string out_s = before(pc), in_s = after(pc);
            line(std::format("{{ const uint32_t target = {} & 0x3FFFCu; {} = {};{} call(s, target, {});{} }}", target, D(t), link, out_s, hex(pc), in_s));
            hook();
            return true;
        }
        case Op::biz: case Op::binz: case Op::bihz: case Op::bihnz: {
            const bool half = in.op == Op::bihz || in.op == Op::bihnz, zero = in.op == Op::biz || in.op == Op::bihz;
            const std::string go = a == 0 ? ret(pc) : std::format("{{ const uint32_t target = {} & 0x3FFFCu;{} call(s, target, {}); return; }}", preferred(a), before(pc), hex(pc));
            line(std::format("if (({}{}) {} 0u) {}", preferred(t), half ? " & 0xFFFFu" : "", zero ? "==" : "!=", go));
            return true;
        }
        default: return fail(std::format("the lifter has no case for {}", spu::spec(in.op).name));
        }
    }

    const SpuCfg* cfg_;  // null for spu_lift_one: only branches and run() read it
    const SpuFunction& f_;
    const Shape& shape_;
    std::map<uint32_t, const SpuJumpTable*> tables_;
    std::set<uint32_t> present_;
    const std::set<uint32_t>& labels_;
    std::set<unsigned> used_, written_;  // the registers the function reads or writes, and those it writes
    Facts facts_;                        // what is known of the registers here
    std::set<unsigned> selects_;         // the registers that ever hold an insertion's mask: each has a select, `i5`
    std::vector<SpuRegisters> syncs_;    // the placeholders' registers
    // The registers whose preferred word has a local of its own (`p3`), kept equal to it at every write: those whose
    // preferred word the function reads (as the first pass found). Where an instruction's result has a preferred word
    // that is cheaper to have from its operands' (a sum, a compare, the word a pointer points at), the local has it from
    // them, so that an address or a branch's condition needn't wait for the vector.
    std::set<unsigned> scalars_, preferred_read_, wanted_, given_;
    std::set<unsigned> written_now_, scalar_now_;  // this instruction's writes, and those whose scalar it set
    std::set<unsigned> read_now_;                  // the registers (or their scalars) this instruction reads
    bool run_check_ = false;                       // making a checked run's tested copy (checked_run)
    bool any_zero_ = false;                        // ...and this instruction's result may stay -0 (spu_fp.hpp, AnyZero)
    std::string extra_;                            // this instruction's statements for the scalars
    // Registers holding a quadword an lqd loaded, by its base register (unchanged since) and offset, within a block and
    // with nothing stored or called since.
    struct Loaded {
        unsigned base;
        uint32_t offset;
    };
    std::map<unsigned, Loaded> loaded_;
    std::map<uint32_t, Fill> fills_;  // by where each reads its count
    bool uses_ls_ = false;
    std::string error_;
};

}  // namespace

namespace {

// The function's instructions and labels: the code words from its start to its end, every branch's target inside it, and
// every switch's. False, with `out` saying why, if the lifter doesn't know one of the instructions.
bool find_labels(const SpuCfg& cfg, const SpuFunction& f, Shape& shape, SpuLifted& out) {
    for (uint32_t a = f.start; a < f.end; a += 4) {
        if (!cfg.is_code(a)) continue;
        shape.at.push_back(a);
        if (std::string why; !spu_in_slice(cfg.at(a), &why)) {
            out.why = why;
            out.why_at = a;
            return false;
        }
    }
    for (const uint32_t a : shape.at) {
        const Insn in = cfg.at(a);
        if (const uint32_t t = direct_target(in, a); t != kNoTarget && std::ranges::binary_search(shape.at, t) && !(spu::spec(in.op).flags & spu::kCall)) shape.labels.insert(t);
    }
    for (const SpuJumpTable& table : f.tables) shape.labels.insert(table.targets.begin(), table.targets.end());
    return true;
}

using Ways = std::vector<std::vector<size_t>>;
bool runs_on(const Ways& next, size_t k) { return std::ranges::find(next[k], k + 1) != next[k].end(); }

// The places in `shape.at` execution goes on to from the one at `k`, inside the function.
std::vector<size_t> goes_to(const SpuCfg& cfg, const SpuFunction& f, const Shape& shape, size_t k) {
    std::vector<size_t> next;
    const uint32_t a = shape.at[k];
    const Insn in = cfg.at(a);
    const uint32_t flags = spu::spec(in.op).flags;
    const auto to = [&](uint32_t target) {
        if (const auto it = std::ranges::lower_bound(shape.at, target); it != shape.at.end() && *it == target) next.push_back(static_cast<size_t>(it - shape.at.begin()));
    };
    if ((flags & spu::kBranch) && !(flags & spu::kCall)) {
        if (const uint32_t t = direct_target(in, a); t != kNoTarget) {
            to(t);
        } else if (const auto table = std::ranges::find(f.tables, a, &SpuJumpTable::at); table != f.tables.end()) {
            for (const uint32_t target : table->targets) to(target);
        }
        if (!(flags & spu::kConditional)) return next;
    }
    if (in.word != 0) to(a + 4);
    return next;
}

// What is known at each label, whichever way in: each way's facts met, until nothing changes.
void find_facts(const SpuCfg& cfg, Shape& shape, const Ways& next) {
    std::map<uint32_t, Facts>& at = shape.facts;
    if (shape.at.empty()) return;
    if (shape.labels.contains(shape.at[0])) at[shape.at[0]];  // (from the caller: nothing known)
    bool again = true;
    const auto arrive = [&](uint32_t label, const Facts& with) {
        const auto [it, first] = at.try_emplace(label, with);
        if (first) {
            again = true;
            return;
        }
        if (it->second.meet(with)) again = true;
    };
    while (again) {
        again = false;
        std::optional<Facts> here = Facts{};
        for (size_t k = 0; k < shape.at.size(); ++k) {
            const uint32_t a = shape.at[k];
            if (shape.labels.contains(a)) {
                if (here && k && runs_on(next, k - 1)) arrive(a, *here);
                const auto it = at.find(a);
                if (it == at.end()) here.reset();  // (no way in seen yet)
                else here = it->second;
            } else if (k && !runs_on(next, k - 1)) {
                here = Facts{};  // (reached by nothing seen: nothing is known there)
            }
            if (!here) continue;
            learn(*here, lesson(&cfg, a, cfg.at(a), *here));
            for (const size_t n : next[k])
                if (n != k + 1 || shape.labels.contains(shape.at[n])) arrive(shape.at[n], *here);
        }
    }
    for (const uint32_t label : shape.labels) at[label];
}

// Which registers hold, after each instruction, a value in which a zero's sign may still tell (something may read it as
// bits, store it or hand it over): backwards along every path. A copy, and a shuffle of whole words by a constant, tell
// it where their result's does.
void zero_signs(const SpuCfg& cfg, const SpuFunction& f, Shape& shape, const Ways& next) {
    const size_t count = shape.at.size();
    std::vector<SpuUses> uses(count);
    std::vector<bool> copies(count, false);
    Facts facts;
    for (size_t k = 0; k < count; ++k) {
        const uint32_t a = shape.at[k];
        const Insn in = cfg.at(a);
        if (shape.labels.contains(a)) facts = shape.facts.at(a);
        else if (k && !runs_on(next, k - 1)) facts = Facts{};
        uses[k] = spu_uses(in);
        if (is_move(in)) {
            copies[k] = true;
        } else if (in.op == Op::shufb) {
            const Words* const control = facts.known(in.rt());
            copies[k] = control && whole_words(*control);
        } else if (zero_blind_read(in.op)) {
            uses[k].read.reset();
        }
        learn(facts, lesson(&cfg, a, in, facts));
    }
    shape.signs.assign(count, {});
    std::vector<SpuRegisters> live(count);
    for (bool again = true; again;) {
        again = false;
        for (size_t k = count; k-- > 0;) {
            const uint32_t a = shape.at[k];
            const Insn in = cfg.at(a);
            const uint32_t flags = spu::spec(in.op).flags;
            const bool call = (flags & spu::kCall) && !own_address(in, a), branch = (flags & spu::kBranch) && !(flags & spu::kCall);
            SpuRegisters out;
            for (const size_t n : next[k]) out |= live[n];
            if (in.word != 0 && !runs_on(next, k) && (!branch || (flags & spu::kConditional)) && cfg.functions().contains(a + 4)) out |= cfg.sync(a, true).needed;
            shape.signs[k] = out;
            SpuRegisters before = out & ~uses[k].written;
            if (call) {
                const SpuSync& sync = cfg.sync(a);
                before = (((out & ~sync.changed) | sync.needed) & ~uses[k].written) | uses[k].read;
            } else if (copies[k]) {
                if (out.test(in.op == Op::shufb ? in.rt4() : in.rt())) {
                    before.set(in.ra());
                    if (in.op == Op::shufb) before.set(in.rb());
                }
            } else {
                before |= uses[k].read;
                if (branch) {
                    // (A way out of the function: a tail call, a return, a jump through a register.)
                    const uint32_t target = direct_target(in, a);
                    const bool leaves = target != kNoTarget ? !std::ranges::binary_search(shape.at, target) : std::ranges::find(f.tables, a, &SpuJumpTable::at) == f.tables.end();
                    if (leaves) before |= cfg.sync(a).needed;
                }
            }
            if (before != live[k]) live[k] = before, again = true;
        }
    }
}

// The double-precision instructions, block by block, each into the earliest group of its block that can have its operands
// (DoubleGroup).
void group_doubles(const SpuCfg& cfg, Shape& shape, const Ways& next) {
    struct Value {
        size_t group;      // among the block's
        unsigned number;   // among its group's statements
        bool single;       // a frds's
    };
    const size_t count = shape.at.size();
    for (size_t from = 0, to = 0; from < count; from = to) {
        // A block: up to a label, or past a branch or a call.
        to = from + 1;
        while (to < count && !shape.labels.contains(shape.at[to]) && !(spu::spec(cfg.at(shape.at[to - 1]).op).flags & spu::kBranch) && runs_on(next, to - 1)) ++to;
        const size_t first_group = shape.groups.size();
        std::map<size_t, Value> values;     // by the instruction's place
        std::vector<size_t> places;         // the groups' first instructions' places
        std::array<ptrdiff_t, 128> last{};  // the place each register was last written at in this block, or -1
        last.fill(-1);
        for (size_t k = from; k < to; ++k) {
            const Insn in = cfg.at(shape.at[k]);
            if (is_double(in.op)) {
                const bool two = in.op != Op::fesd && in.op != Op::frds;
                std::vector<unsigned> operands{in.ra()};
                if (two) operands.push_back(in.rb());
                // Whether a group can have an operand: its own result (a double, for all but fesd), an earlier group's, or
                // a register written before it.
                const auto has = [&](size_t g, unsigned n) {
                    if (last[n] < 0) return true;
                    const auto value = values.find(static_cast<size_t>(last[n]));
                    if (value == values.end()) return static_cast<size_t>(last[n]) < places[g];
                    if (value->second.group == g) return !value->second.single && in.op != Op::fesd;
                    return value->second.group < g;
                };
                size_t g = 0;
                while (g < places.size() && !std::ranges::all_of(operands, [&](unsigned n) { return has(g, n); })) ++g;
                if (g == places.size()) places.push_back(k), shape.groups.emplace_back().at = shape.at[k];
                DoubleGroup& group = shape.groups[first_group + g];
                std::vector<std::string> names;
                for (const unsigned n : operands) {
                    const auto value = last[n] < 0 ? values.end() : values.find(static_cast<size_t>(last[n]));
                    if (value != values.end() && value->second.group == g) {
                        names.push_back(std::format("v{}", value->second.number));
                        continue;
                    }
                    // (An earlier group's not yet in its register: its place filled in below, when its group's outputs are known.)
                    const bool waits = value != values.end() && static_cast<size_t>(last[n]) >= places[g];
                    const std::string text = waits ? std::format("d:{}", last[n]) : std::format("r{}", n);
                    auto it = std::ranges::find(group.inputs, text);
                    if (it == group.inputs.end()) group.inputs.push_back(text), it = group.inputs.end() - 1;
                    const std::string input = std::format("x{}", it - group.inputs.begin());
                    names.push_back(in.op == Op::fesd ? input : std::format("spu::to_doubles({})", input));
                }
                const unsigned number = static_cast<unsigned>(group.body.size());
                const char* const name = in.op == Op::dfa ? "doubles_add" : in.op == Op::dfs ? "doubles_subtract" : in.op == Op::dfm ? "doubles_multiply"
                                                          : in.op == Op::fesd ? "singles_to_doubles" : "doubles_to_singles";
                group.body.push_back(two ? std::format("const auto v{} = spu::{}({}, {});", number, name, names[0], names[1]) : std::format("const auto v{} = spu::{}({});", number, name, names[0]));
                values[k] = {g, number, in.op == Op::frds};
                shape.doubles[shape.at[k]] = {first_group + g, -1};
            }
            const SpuRegisters written = spu_uses(in).written;
            for (unsigned n = 0; n < 128; ++n)
                if (written.test(n)) last[n] = static_cast<ptrdiff_t>(k);
        }
        // The results something outside their group reads, or that the block leaves in their register.
        for (const auto& [k, value] : values) {
            const unsigned t = cfg.at(shape.at[k]).rt();
            bool read = false, gone = false;
            for (size_t j = k + 1; j < to && !read && !gone; ++j) {
                const SpuUses uses = spu_uses(cfg.at(shape.at[j]));
                const auto other = values.find(j);
                read = uses.read.test(t) && !(other != values.end() && other->second.group == value.group);
                gone = uses.written.test(t);
            }
            if (gone && !read) continue;
            DoubleGroup& group = shape.groups[first_group + value.group];
            shape.doubles.at(shape.at[k]).slot = static_cast<int>(group.outputs.size());
            group.outputs.emplace_back(value.number, value.single);
        }
        for (size_t g = first_group; g < shape.groups.size(); ++g)
            for (std::string& input : shape.groups[g].inputs) {
                if (!input.starts_with("d:")) continue;
                const DoubleResult& result = shape.doubles.at(shape.at[std::stoul(input.substr(2))]);
                input = std::format("d{}[{}]", result.group, shape.groups[result.group].inputs.size() + static_cast<size_t>(result.slot));
            }
    }
}

}  // namespace

// Passes over the function for the registers to give a local for their preferred word (the code is right after any of
// them): first all that want one (those whose preferred word the function reads, and those whose word another's is made
// from), then of those only the ones that some instruction gives their word without the vector's, so that the others
// don't cost a copy at every write for nothing.
// The function's loops that have a host version. The hash settles what the code is; a head must also be a label here, and
// nothing be taken as known there of a register the host version moves on.
void find_loops(const SpuCfg& cfg, const SpuFunction& f, Shape& shape) {
    static const std::vector<SpuLoop>& all = spu_loops();
    const uint32_t count = (f.end - f.start) / 4;
    if (std::ranges::none_of(all, [&](const SpuLoop& l) { return l.words == count; })) return;
    std::vector<uint32_t> words;
    for (uint32_t a = f.start; a < f.end; a += 4) words.push_back(cfg.at(a).word);
    const uint64_t hash = spu_code_hash(words);
    for (const SpuLoop& l : all) {
        if (l.words != count || l.function != hash || !shape.labels.contains(f.start + l.head)) continue;
        const Facts& facts = shape.facts.at(f.start + l.head);
        if (std::ranges::none_of(l.carried, [&](unsigned n) { return facts.known(n) || facts.inserts[n]; })) shape.loops[f.start + l.head] = &l;
    }
}

SpuLifted spu_lift(const SpuCfg& cfg, const SpuFunction& f) {
    std::set<unsigned> scalars;
    SpuLifted lifted;
    Shape shape;
    if (!find_labels(cfg, f, shape, lifted)) return lifted;
    Ways next;
    for (size_t k = 0; k < shape.at.size(); ++k) next.push_back(goes_to(cfg, f, shape, k));
    find_facts(cfg, shape, next);
    zero_signs(cfg, f, shape, next);
    group_doubles(cfg, shape, next);
    find_loops(cfg, f, shape);
    for (int pass = 0; pass < 5; ++pass) {
        Emitter emitter(&cfg, f, shape, scalars);
        lifted = emitter.run();
        if (!lifted.ok) return lifted;
        std::set<unsigned> wanted = emitter.wanted();
        wanted.insert(scalars.begin(), scalars.end());
        if (wanted == scalars) break;
        scalars = std::move(wanted);
    }
    for (int pass = 0; pass < 5; ++pass) {
        Emitter emitter(&cfg, f, shape, scalars);
        lifted = emitter.run();
        std::set<unsigned> kept;
        std::ranges::set_intersection(scalars, emitter.given(), std::inserter(kept, kept.end()));
        if (kept == scalars) return lifted;
        scalars = std::move(kept);
    }
    return Emitter(&cfg, f, shape, scalars).run();
}

std::optional<std::string> spu_lift_one(const Insn& in, uint32_t pc) {
    if (!spu_in_slice(in) || (spu::spec(in.op).flags & spu::kBranch)) return std::nullopt;
    // (No instruction but a branch looks at the program or the function.)
    static const SpuFunction no_function;
    static const Shape no_shape;
    std::string body;
    Emitter first(nullptr, no_function, no_shape);
    if (!first.one(pc, in, body)) return std::nullopt;
    body.clear();
    if (!Emitter(nullptr, no_function, no_shape, first.wanted()).one(pc, in, body)) return std::nullopt;
    return body;
}

}  // namespace qilin
