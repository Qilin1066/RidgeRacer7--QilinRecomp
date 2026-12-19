#include "spu_lift.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <map>
#include <set>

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

// The registers a function uses are locals (`r3`), read from the Spu at its start and after every call, and the ones it
// writes written back before every call and return: the placeholders, filled in when the function's uses are known.
constexpr std::string_view kOut = "@OUT@", kIn = "@IN@";

class Emitter {
public:
    Emitter(const SpuCfg* cfg, const SpuFunction& f, std::set<unsigned> scalars = {}) : cfg_(cfg), f_(f), scalars_(std::move(scalars)) {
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
        out = finish(line + std::format("   {}\n", kOut));
        return true;
    }

    SpuLifted run() {
        SpuLifted out;
        // The function's instructions: the code words from its start to its end.
        std::vector<uint32_t> at;
        for (uint32_t a = f_.start; a < f_.end; a += 4)
            if (cfg_->is_code(a)) at.push_back(a), present_.insert(a);
        for (const uint32_t a : at) {
            std::string why;
            if (!spu_in_slice(cfg_->at(a), &why)) {
                out.why = why;
                out.why_at = a;
                return out;
            }
        }
        // Labels: every branch target inside the function, and every switch target.
        for (const uint32_t a : at) {
            const Insn in = cfg_->at(a);
            if (const uint32_t t = direct_target(in, a); t != kNoTarget && present_.contains(t) && !(spu::spec(in.op).flags & spu::kCall)) labels_.insert(t);
            if (const auto it = tables_.find(a); it != tables_.end())
                for (const uint32_t t : it->second->targets) labels_.insert(t);
        }
        std::string body;
        for (size_t k = 0; k < at.size(); ++k) {
            uint32_t a = at[k];
            Insn in = cfg_->at(a);
            if (labels_.contains(a)) {
                body += std::format("L_{:05X}: ;\n", a);
                known_.clear();  // (another way in: what this block knew is not known there)
                loaded_.clear();
            }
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
            if (cfg_->functions().contains(a + 4)) {
                body += std::format("   {} {}(s); return;\n", kOut, spu_fn_name(a + 4));
            } else if (in.op == Op::stop || in.op == Op::stopd) {
                body += std::format("    s.hooks->halt(s, {}, \"the program went on after a stop that ends it\");\n", hex(a));
            } else {
                out.why = std::format("execution runs on to {:05X}, which is not code", a + 4);
                out.why_at = a;
                return out;
            }
        }
        out.code = std::format("void {}(Spu& s) {{\n{}}}\n", spu_fn_name(f_.start), finish(body));
        out.ok = true;
        return out;
    }

private:
    static constexpr uint32_t kNoTarget = 0xffffffffu;

    // A register read, and one written (whose constant, if it held one, is no longer known).
    std::string R(unsigned n) {
        used_.insert(n);
        read_now_.insert(n);
        return std::format("r{}", n);
    }
    std::string D(unsigned n) {
        written_.insert(n);
        written_now_.insert(n);
        known_.erase(n);
        loaded_.erase(n);
        std::erase_if(loaded_, [n](const auto& entry) { return entry.second.base == n; });
        used_.insert(n);
        return std::format("r{}", n);
    }
    // A register's preferred word as an expression, if it has one that doesn't read the register: a constant known
    // here, or its local.
    std::optional<std::string> scalar(unsigned n) {
        if (const auto it = known_.find(n); it != known_.end()) return hex(it->second[0]);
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
        if (!insn(pc, in, line)) return false;
        for (const unsigned n : written_now_)
            if (scalars_.contains(n) && !scalar_now_.contains(n))
                extra_ += any_zero_ ? std::format(" p{0} = spu::word0_plus_zero(r{0});", n) : std::format(" p{0} = r{0}.w[0];", n);
        if (!extra_.empty() && !line.empty() && line.back() == '\n') line.insert(line.size() - 1, extra_);
        return true;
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
        const auto known = known_;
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
        // The checked results whose zero may stay -0 (spu_fp.hpp, AnyZero): those that only zero-blind instructions read
        // before the run itself overwrites them. (One the run leaves in its register, or that anything else reads, is
        // made +0.)
        std::vector<bool> any_zero(end - k, false);
        for (size_t i = 0; i < end - k; ++i) {
            if (!run_checked(cfg_->at(at[k + i]).op) || writes[i].size() != 1) continue;
            const unsigned t = *writes[i].begin();
            bool blind = true, overwritten = false;
            for (size_t j = i + 1; j < end - k && blind && !overwritten; ++j) {
                if (reads[j].contains(t) && !zero_blind(cfg_->at(at[k + j]).op)) blind = false;
                overwritten = writes[j].contains(t);
            }
            any_zero[i] = blind && overwritten;
        }
        known_ = known, loaded_ = loaded;
        for (size_t j = k; j < end; ++j) {
            std::string line;
            any_zero_ = any_zero[j - k];
            if (!instruction(at[j], cfg_->at(at[j]), line)) return run_check_ = any_zero_ = false;
            fast += "    " + line;
        }
        run_check_ = any_zero_ = false;
        known_ = known, loaded_ = loaded;
        for (size_t j = k; j < end; ++j) {
            std::string line;
            if (!instruction(at[j], cfg_->at(at[j]), line)) return false;
            exact += "    " + line;
        }
        std::string save, restore;
        for (const unsigned n : inputs) {
            if (!written.contains(n)) continue;
            save += std::format(" const SpuReg q{0} = r{0};", n), restore += std::format(" r{0} = q{0};", n);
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
        std::string head, out_s, in_s;
        for (const unsigned n : used_) {
            head += std::format("    SpuReg r{0} = s.r[{0}];\n", n);
            in_s += std::format(" r{0} = s.r[{0}];", n);
        }
        for (const unsigned n : scalars_)
            if (used_.contains(n)) {
                head += std::format("    uint32_t p{0} = r{0}.w[0];\n", n);
                in_s += std::format(" p{0} = r{0}.w[0];", n);
            }
        for (const unsigned n : written_) out_s += std::format(" s.r[{0}] = r{0};", n);
        if (uses_ls_) head += "    uint8_t* const ls = s.ls;\n";
        std::string r = head + body;
        for (const auto& [placeholder, with] : {std::pair{kOut, out_s}, std::pair{kIn, in_s}})
            for (size_t p; (p = r.find(placeholder)) != std::string::npos;) r.replace(p, placeholder.size(), with);
        return r;
    }

    // The target of a branch whose target is in the instruction.
    static uint32_t direct_target(const Insn& in, uint32_t pc) {
        switch (in.op) {
        case Op::br: case Op::brsl: case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz: return in.relative(pc);
        case Op::bra: case Op::brasl: return in.absolute();
        default: return kNoTarget;
        }
    }
    // Nothing runs on past it.
    bool ends(const Insn& in, uint32_t) const { return in.op == Op::br || in.op == Op::bra || in.op == Op::bi; }

    bool fail(std::string why) {
        error_ = std::move(why);
        return false;
    }

    // "goto L;" for a target in the function, or a tail call and a return for another function's start.
    bool jump(uint32_t target, std::string& out) {
        if (present_.contains(target)) {
            out = std::format("goto L_{:05X};", target);
            return true;
        }
        if (cfg_->functions().contains(target)) {
            out = std::format("{{{} {}(s); return; }}", kOut, spu_fn_name(target));
            return true;
        }
        return fail(std::format("a branch to {:05X}, which is neither in the function nor a function", target));
    }
    static std::string ret() { return std::format("{{{} return; }}", kOut); }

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
        // rt = a constant, known after it in the block.
        const auto set = [&](const Words& w) {
            line(std::format("{} = {};", D(t), constant(w)));
            known_[t] = w;
            set_scalar(t, hex(w[0]), true);
        };
        // (A preferred word read: its local, or a constant known here.)
        const auto preferred = [&](unsigned n) {
            preferred_read_.insert(n);
            if (const auto k = scalar(n)) return *k;
            return std::format("{}.w[0]", R(n));
        };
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
            line(std::format("{} = {};", D(t), x));
            if (p) set_scalar(t, *p);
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
            line(std::format("{} = spu::insertion_mask({} + {}, {});", D(t), x, hex(i7), size));
            return true;
        }
        case Op::cbx: case Op::chx: case Op::cwx: case Op::cdx: {
            const unsigned size = in.op == Op::cbx ? 1 : in.op == Op::chx ? 2 : in.op == Op::cwx ? 4 : 8;
            const std::string x = preferred(a), y = preferred(b);
            line(std::format("{} = spu::insertion_mask({} + {}, {});", D(t), x, y, size));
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
            if (const auto it = known_.find(t); it != known_.end()) {
                Words w = it->second;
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
            if (a == b) {
                const std::string x = R(a), control = R(t);
                line(std::format("{} = spu::shufb_same({}, {});", D(in.rt4()), x, control));
            } else rrr("shufb");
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
        case Op::fma: run_check_ ? rrr_checked("fma") : rrr("fma"); return true;
        case Op::fms: run_check_ ? rrr_checked("fms") : rrr("fms"); return true;
        case Op::fnms: run_check_ ? rrr_checked("fnms") : rrr("fnms"); return true;
        case Op::csflt: case Op::cuflt: case Op::cflts: case Op::cfltu: {
            const bool to_float = in.op == Op::csflt || in.op == Op::cuflt;
            const std::string x = R(a);
            line(std::format("{} = spu::{}({}, {});", D(t), spu::spec(in.op).name, x, (to_float ? 155 : 173) - static_cast<int>(in.u8())));
            return true;
        }

        // ---------------------------------------------------------------- channels and stops
        // (The hooks but native_call don't see the registers: nothing is written back for them.)
        case Op::rdch: hook(), line(std::format("{} = spu::scalar(s.hooks->read_channel(s, {}u, {}));", D(t), a, hex(pc))); return true;
        case Op::rchcnt: hook(), line(std::format("{} = spu::scalar(s.hooks->channel_count(s, {}u, {}));", D(t), a, hex(pc))); return true;
        case Op::wrch: hook(), line(std::format("s.hooks->write_channel(s, {}u, {}, {});", a, preferred(t), hex(pc))); return true;
        case Op::stop: hook(), line(std::format("s.hooks->stop(s, {}, {});", hex(in.u14()), hex(pc))); return true;
        case Op::stopd: hook(), line(std::format("s.hooks->stop(s, 0x00003FFFu, {});", hex(pc))); return true;
        case Op::nop: case Op::lnop: case Op::sync: case Op::dsync: case Op::hbr: case Op::hbra: case Op::hbrr:
            out = std::format("    // {}\n", spu::spec(in.op).name);
            return true;

        // ---------------------------------------------------------------- branches
        case Op::br: case Op::bra: {
            std::string go;
            if (!jump(direct_target(in, pc), go)) return false;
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
            line(std::format("{} = {};{} {}(s);{}", D(t), link, kOut, spu_fn_name(target), kIn));
            known_.clear();  // (the callee may change any register, and the local store)
            hook();
            return true;
        }
        case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz: {
            std::string go;
            if (!jump(direct_target(in, pc), go)) return false;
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
            if (a == 0) line(ret());
            else line(std::format("{{ const uint32_t target = {} & 0x3FFFCu;{} call(s, target, {}); return; }}", preferred(a), kOut, hex(pc)));
            return true;
        }
        case Op::bisl: {
            const std::string target = preferred(a);
            line(std::format("{{ const uint32_t target = {} & 0x3FFFCu; {} = {};{} call(s, target, {});{} }}", target, D(t), link, kOut, hex(pc), kIn));
            known_.clear();
            hook();
            return true;
        }
        case Op::biz: case Op::binz: case Op::bihz: case Op::bihnz: {
            const bool half = in.op == Op::bihz || in.op == Op::bihnz, zero = in.op == Op::biz || in.op == Op::bihz;
            const std::string go = a == 0 ? ret() : std::format("{{ const uint32_t target = {} & 0x3FFFCu;{} call(s, target, {}); return; }}", preferred(a), kOut, hex(pc));
            line(std::format("if (({}{}) {} 0u) {}", preferred(t), half ? " & 0xFFFFu" : "", zero ? "==" : "!=", go));
            return true;
        }
        default: return fail(std::format("the lifter has no case for {}", spu::spec(in.op).name));
        }
    }

    const SpuCfg* cfg_;  // null for spu_lift_one: only branches and run() read it
    const SpuFunction& f_;
    std::map<uint32_t, const SpuJumpTable*> tables_;
    std::set<uint32_t> present_, labels_;
    std::set<unsigned> used_, written_;  // the registers the function reads or writes, and those it writes
    std::map<unsigned, Words> known_;    // registers holding a known constant here, within a block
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
    bool uses_ls_ = false;
    std::string error_;
};

}  // namespace

// Passes over the function for the registers to give a local for their preferred word (the code is right after any of
// them): first all that want one (those whose preferred word the function reads, and those whose word another's is made
// from), then of those only the ones that some instruction gives their word without the vector's, so that the others
// don't cost a copy at every write for nothing.
SpuLifted spu_lift(const SpuCfg& cfg, const SpuFunction& f) {
    std::set<unsigned> scalars;
    SpuLifted lifted;
    for (int pass = 0; pass < 5; ++pass) {
        Emitter emitter(&cfg, f, scalars);
        lifted = emitter.run();
        if (!lifted.ok) return lifted;
        std::set<unsigned> wanted = emitter.wanted();
        wanted.insert(scalars.begin(), scalars.end());
        if (wanted == scalars) break;
        scalars = std::move(wanted);
    }
    for (int pass = 0; pass < 5; ++pass) {
        Emitter emitter(&cfg, f, scalars);
        lifted = emitter.run();
        std::set<unsigned> kept;
        std::ranges::set_intersection(scalars, emitter.given(), std::inserter(kept, kept.end()));
        if (kept == scalars) return lifted;
        scalars = std::move(kept);
    }
    return Emitter(&cfg, f, scalars).run();
}

std::optional<std::string> spu_lift_one(const Insn& in, uint32_t pc) {
    if (!spu_in_slice(in) || (spu::spec(in.op).flags & spu::kBranch)) return std::nullopt;
    // (No instruction but a branch looks at the program or the function.)
    static const SpuFunction no_function;
    std::string body;
    Emitter first(nullptr, no_function);
    if (!first.one(pc, in, body)) return std::nullopt;
    body.clear();
    if (!Emitter(nullptr, no_function, first.wanted()).one(pc, in, body)) return std::nullopt;
    return body;
}

}  // namespace qilin
