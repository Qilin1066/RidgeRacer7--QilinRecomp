// qilin_spu_difftest_gen: writes the SPU lifter's output for random
// encodings of every instruction in its slice that is not a branch, each as
// a function of its own, for qilin_spu_difftest to run against the
// reference (ref.cpp); and 200 small random programs of two functions and a third (a
// loop, branches over code, a call, a read of the program counter (`brsl` to the next instruction), a conditional return, a constant split
// by a label, a pointer followed twice), lifted whole, for what the lifter
// does around branches and calls (its registers in locals, and their
// preferred words' own). (The switch is tested by the game's own programs
// running.)
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <print>
#include <random>
#include <string>
#include <vector>

#include "spu.hpp"
#include "spu_cfg.hpp"
#include "spu_image.hpp"
#include "spu_lift.hpp"

using namespace qilin;

namespace {

// ---------------------------------------------------------------- programs

// An SPU program's ELF file around `code` (at 0x3000, the entry point), as the SPU's linker lays one out.
std::vector<uint8_t> spu_elf(const std::vector<uint32_t>& code) {
    const uint32_t code_at = 0x100, code_bytes = static_cast<uint32_t>(4 * code.size()), note_at = code_at + code_bytes, names_at = note_at + 0x40,
                   sections_at = names_at + 0x40;
    const std::string_view names("\0.text\0.note.spu_name\0.shstrtab\0", 31);
    std::vector<uint8_t> b(sections_at + 4 * 40);
    const auto put16 = [&](size_t at, uint32_t v) { b[at] = static_cast<uint8_t>(v >> 8), b[at + 1] = static_cast<uint8_t>(v); };
    const auto put32 = [&](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i) b[at + static_cast<size_t>(i)] = static_cast<uint8_t>(v >> (24 - 8 * i));
    };
    const uint8_t ident[7] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    std::memcpy(b.data(), ident, 7);
    put16(16, 2), put16(18, 23), put32(20, 1), put32(24, 0x3000), put32(28, 52), put32(32, sections_at);
    put16(40, 52), put16(42, 32), put16(44, 2), put16(46, 40), put16(48, 4), put16(50, 3);
    const auto segment = [&](size_t i, uint32_t type, uint32_t offset, uint32_t address, uint32_t file, uint32_t memory, uint32_t flags) {
        const size_t at = 52 + i * 32;
        put32(at, type), put32(at + 4, offset), put32(at + 8, address), put32(at + 16, file), put32(at + 20, memory), put32(at + 24, flags);
    };
    segment(0, 1, code_at, 0x3000, code_bytes, code_bytes, 5);
    segment(1, 4, note_at, 0, 0x20, 0, 4);
    put32(note_at, 8), put32(note_at + 4, 0x20), put32(note_at + 8, 1);
    std::memcpy(b.data() + note_at + 12, "SPUNAME", 7);
    std::memcpy(b.data() + note_at + 20, "Test_r.elf", 10);
    std::memcpy(b.data() + names_at, names.data(), names.size());
    const auto section = [&](size_t i, uint32_t name_at, uint32_t type, uint32_t flags, uint32_t address, uint32_t offset, uint32_t size) {
        const size_t at = sections_at + i * 40;
        put32(at, name_at), put32(at + 4, type), put32(at + 8, flags), put32(at + 12, address), put32(at + 16, offset), put32(at + 20, size);
    };
    section(1, 1, 1, 6, 0x3000, code_at, code_bytes);
    section(2, 7, 7, 0, 0, note_at, 0x34);
    section(3, 22, 3, 0, 0, names_at, static_cast<uint32_t>(names.size()));
    for (size_t i = 0; i < code.size(); ++i) put32(code_at + 4 * i, code[i]);
    return b;
}

// The encodings the programs are built of (checked by decoding them back).
uint32_t ri16(uint32_t opcode, unsigned rt, uint32_t i16) { return (opcode << 23) | ((i16 & 0xffffu) << 7) | rt; }
uint32_t ri10(uint32_t opcode, unsigned rt, unsigned ra, uint32_t i10) { return (opcode << 24) | ((i10 & 0x3ffu) << 14) | (ra << 7) | rt; }
uint32_t branch_rt(uint32_t opcode, unsigned rt, uint32_t pc, uint32_t target) { return ri16(opcode, rt, (target - pc) >> 2); }
uint32_t indirect(uint32_t opcode, unsigned rt, unsigned ra) { return (opcode << 21) | (ra << 7) | rt; }
uint32_t rr(uint32_t opcode, unsigned rt, unsigned ra, unsigned rb) { return (opcode << 21) | (rb << 14) | (ra << 7) | rt; }

// How many float runs' programs (make_float_run).
constexpr int kFloatRuns = 200;
// How many programs that fill memory (make_fill), and those that nearly do.
constexpr int kFills = 40;
// How many that are a memset or a memcpy by quadwords (make_block), and those that nearly are.
constexpr int kBlocks = 60;

// Registers the programs keep for themselves: the link register, the stack pointer, the loop's counter.
constexpr unsigned kCounter = 127;
bool kept(unsigned r) { return r == 0 || r == 1 || r == kCounter; }

// A random instruction that is no branch, stop or hint and writes none of the kept registers.
uint32_t random_insn(std::mt19937& rng) {
    const auto all = spu::specs();
    for (;;) {
        const spu::Spec& s = all[rng() % all.size()];
        if (s.flags & (spu::kBranch | spu::kStop | spu::kHint)) continue;
        const uint32_t opcode = static_cast<uint32_t>(s.opcode) << (32 - s.bits), opcode_mask = ~uint32_t{0} << (32 - s.bits);
        const uint32_t word = opcode | (rng() & s.defined & ~opcode_mask);
        const spu::Insn in = spu::decode(word);
        if (in.op != s.op || !spu_in_slice(in)) continue;
        if (kept(in.rt()) || (s.form == spu::Form::rrr && kept(in.rt4()))) continue;
        return word;
    }
}

// A program of two functions, made to exercise what the lifter does around branches and calls: the first loops a few
// times over a block that branches over code and calls the second; the second reads its own address halfway (`brsl`
// to the next instruction, which makes the rest a third function to the control-flow pass) and returns early on a
// condition. Constants
// are set before a label and completed after it (an `ilhu` the branch may skip, then an `iohl`).
struct Made {
    std::vector<uint32_t> words;
};
Made make_program(std::mt19937& rng) {
    std::vector<uint32_t> w;
    const auto pc = [&] { return 0x3000u + 4 * static_cast<uint32_t>(w.size()); };
    const auto block = [&](unsigned n) {
        for (unsigned i = 0; i < n; ++i) w.push_back(random_insn(rng));
    };
    const auto any = [&] { return 2 + static_cast<unsigned>(rng() % 125); };  // (not a kept register)
    // Double-precision instructions among a few registers, so that each other's results feed them and are overwritten, with
    // other instructions between: the lifter puts them into groups (DoubleGroup).
    const auto doubles = [&](unsigned n) {
        const auto few = [&] { return 10u + static_cast<unsigned>(rng() % 6); };
        static constexpr spu::Op kOps[] = {spu::Op::dfa, spu::Op::dfs, spu::Op::dfm, spu::Op::dfm, spu::Op::fesd, spu::Op::frds};
        for (unsigned i = 0; i < n; ++i) {
            const spu::Spec& s = spu::spec(kOps[rng() % 6]);
            const bool two = s.form == spu::Form::rr;
            w.push_back((static_cast<uint32_t>(s.opcode) << (32 - s.bits)) | (two ? few() << 14 : 0u) | (few() << 7) | few());
            if (rng() % 3 == 0) w.push_back(random_insn(rng));
            if (rng() % 6 == 0) w.push_back(rr(0x0c0, few(), few(), few()));  // a
        }
    };
    // An element put into a quadword by a mask of its place (cbd and its like, then shufb), and a shuffle by a constant.
    const auto shuffles = [&] {
        const unsigned mask = any(), copy = any(), control = any();
        w.push_back(rr(0x1f4 + rng() % 4, mask, any(), rng() % 128));                    // cbd, chd, cwd, cdd
        if (rng() % 2) w.push_back(random_insn(rng));
        w.push_back(ri10(0x04, copy, mask, 0));                                             // ori copy, mask, 0
        w.push_back((0xbu << 28) | (any() << 21) | (any() << 14) | (any() << 7) | copy);  // shufb
        w.push_back(ri16(0x082, control, rng() & (rng() % 3 ? 0x1f1fu : 0xffffu)));       // ilhu
        w.push_back(ri16(0x0c1, control, rng() & (rng() % 3 ? 0x1f1fu : 0xffffu)));       // iohl
        if (rng() % 2) w.push_back(ri10(0x1c, control, control, rng() % 5));                // ai
        w.push_back((0xbu << 28) | (any() << 21) | (any() << 14) | (any() << 7) | control);
    };
    static constexpr uint32_t kConditional[] = {0x040, 0x042, 0x044, 0x046};  // brz brnz brhz brhnz
    static constexpr uint32_t kReturns[] = {0x128, 0x129, 0x12a, 0x12b};      // biz binz bihz bihnz
    w.push_back(ri16(0x081, kCounter, 1 + rng() % 3));  // il $127, 1..3
    const uint32_t loop = pc();
    block(4 + rng() % 6);
    // A pointer followed twice (lqd, then rotqby by the same address: the lifter has the word from one load), and a
    // compare of what it found; the branch below tests one of them, half the time.
    const unsigned base = any(), quad = any(), word = any(), next = any(), found = any(), compared = any();
    w.push_back(ri10(0x34, quad, base, rng() % 4 ? 0 : rng()));  // lqd quad, k(base)
    w.push_back(rr(0x1dc, word, quad, base));                     // rotqby word, quad, base
    w.push_back(ri10(0x1c, next, word, rng() % 4 ? 4 : rng()));   // ai next, word, 4
    w.push_back(ri10(0x34, quad, next, 0));                       // lqd quad, 0(next)
    w.push_back(rr(0x1dc, found, quad, next));                    // rotqby found, quad, next
    w.push_back(rr(rng() % 2 ? 0x2c0 : 0x3c0, compared, found, any()));  // clgt or ceq
    const unsigned tested = rng() % 2 ? (rng() % 2 ? found : compared) : any();
    const unsigned constant = any();
    w.push_back(ri16(0x082, constant, rng()));  // ilhu (before the skip: its value is known on one way in only)
    const size_t skip_at = w.size();
    w.push_back(0);  // the conditional branch over the next block, filled in below
    w.push_back(ri16(0x082, constant, rng()));  // ilhu again, on the way that doesn't skip
    block(2 + rng() % 6);
    const uint32_t skip = pc();
    w[skip_at] = branch_rt(kConditional[rng() % 4], tested, 0x3000u + 4 * static_cast<uint32_t>(skip_at), skip);
    w.push_back(ri16(0x0c1, constant, rng()));  // iohl, after the label
    doubles(3 + rng() % 8);
    shuffles();
    const size_t call_at = w.size();
    w.push_back(0);  // brsl $0 to the second function, filled in below
    block(2 + rng() % 6);
    w.push_back(ri10(0x1c, kCounter, kCounter, 0x3ff));                               // ai $127,$127,-1
    w.push_back(branch_rt(0x042, kCounter, pc(), loop));                               // brnz $127, loop
    // (Most registers then set, so that what the call left in them is read by nothing: the lifter shares less around it.)
    for (unsigned r = 2; r < kCounter; ++r)
        if (rng() % 3) w.push_back(ri16(0x081, r, rng()));                               // il
    w.push_back(indirect(0x1a8, 0, 0));                                                // bi $0
    const uint32_t second = pc();
    w[call_at] = branch_rt(0x066, 0, 0x3000u + 4 * static_cast<uint32_t>(call_at), second);
    block(1 + rng() % 3);
    doubles(2 + rng() % 5);
    // The way SPU code reads its own address: a branch and link to the next instruction (which starts a function of its
    // own to the control-flow pass), run on into once, not called.
    w.push_back(branch_rt(0x066, 126, pc(), pc() + 4));  // brsl $126, .+4
    block(2 + rng() % 6);
    w.push_back(indirect(kReturns[rng() % 4], any(), 0));  // a conditional return
    block(2 + rng() % 6);
    w.push_back(indirect(0x1a8, 0, 0));  // bi $0
    return {w};
}

// A straight program of float instructions, for the lifter's checked runs (spu_lift.cpp, spu_fp.hpp's RunCheck): a
// burst of three to six adds, subtracts and multiplies (and, if `fused`, fused forms) among $2 to $9, so that each
// result feeds the next, then random instructions with more of them among (stores and the like, which end a run, as
// well), another burst, and a return.
Made make_float_run(std::mt19937& rng, bool fused) {
    std::vector<uint32_t> w;
    const auto reg = [&] { return 2u + static_cast<unsigned>(rng() % 8); };
    const auto float_op = [&]() -> uint32_t {
        static constexpr spu::Op kTwo[] = {spu::Op::fa, spu::Op::fs, spu::Op::fm}, kThree[] = {spu::Op::fma, spu::Op::fms, spu::Op::fnms};
        const bool three = fused && rng() % 2;
        const spu::Spec& s = spu::spec(three ? kThree[rng() % 3] : kTwo[rng() % 3]);
        uint32_t word = static_cast<uint32_t>(s.opcode) << (32 - s.bits);
        word |= three ? (reg() << 21) | (reg() << 14) | (reg() << 7) | reg() : (reg() << 14) | (reg() << 7) | reg();
        return word;
    };
    const auto burst = [&] {
        for (unsigned i = 0, n = 3 + static_cast<unsigned>(rng() % 4); i < n; ++i) w.push_back(float_op());
    };
    burst();
    // (Without fused forms among the random ones either, when `fused` is off: the relaxed way's are within two units on
    // x86-64, not the same, and those programs are held to the same.)
    // (Half the others read the burst's registers as bits, not floats: adds and logic, compares of words, shuffles and
    // selects, so that a float result's zero sign is seen where it must be +0.)
    const auto bits_op = [&]() -> uint32_t {
        static constexpr spu::Op kTwo[] = {spu::Op::a, spu::Op::and_, spu::Op::xor_, spu::Op::ceq, spu::Op::cgt}, kThree[] = {spu::Op::shufb, spu::Op::selb};
        const bool three = rng() % 3 == 0;
        const spu::Spec& s = spu::spec(three ? kThree[rng() % 2] : kTwo[rng() % 5]);
        uint32_t word = static_cast<uint32_t>(s.opcode) << (32 - s.bits);
        word |= three ? (reg() << 21) | (reg() << 14) | (reg() << 7) | reg() : (reg() << 14) | (reg() << 7) | reg();
        return word;
    };
    const auto other = [&] {
        if (rng() % 2) return bits_op();
        for (;;) {
            const uint32_t word = random_insn(rng);
            const spu::Op op = spu::decode(word).op;
            if (fused || (op != spu::Op::fma && op != spu::Op::fms && op != spu::Op::fnms)) return word;
        }
    };
    for (unsigned i = 0, n = 4 + static_cast<unsigned>(rng() % 7); i < n; ++i) w.push_back(rng() % 2 ? float_op() : other());
    burst();
    w.push_back(indirect(0x1a8, 0, 0));  // bi $0
    return {w};
}

// A program that fills memory with one quadword, as the effects' do, which the lifter gives a host's fill (spu_lift.cpp,
// fill_loop): in any registers, the count at an address of its own or an immediate from one, now and then in the memory
// filled. `other`: a loop that is not quite one, which must stay as it is.
Made make_fill(std::mt19937& rng, bool other) {
    std::vector<uint32_t> w;
    const auto pc = [&] { return 0x3000u + 4 * static_cast<uint32_t>(w.size()); };
    std::array<unsigned, 9> r{};
    for (size_t i = 0; i < r.size(); ++i)
        do r[i] = 2 + static_cast<unsigned>(rng() % 125);
        while (std::find(r.begin(), r.begin() + static_cast<std::ptrdiff_t>(i), r[i]) != r.begin() + static_cast<std::ptrdiff_t>(i));
    const auto [to, i, value, base, turn, offset, count, low, mask] = r;
    const uint32_t first = rng() % 4, wrong = other ? rng() % 3 : 3, at = 0x4000 + 2 * (rng() % 8), immediate = rng() % 4;
    const uint32_t from = rng() % 4 ? 0x5000 + (rng() % 0x100) * 16 : 0x4000 + 16 * immediate - 16 * (rng() % 40), limit = rng() % 8 ? rng() % 400 : rng() % 4;
    w.push_back(ri16(0x081, value, rng() % 2 ? 0xffff : rng() % 500));  // il (its halfwords end the loop if they become the count)
    w.push_back(ri16(0x081, base, at));
    w.push_back(ri16(0x083, count, limit));                               // ilh: the count in every halfword
    w.push_back(ri10(0x24, count, base, immediate));                      // stqd count, k(base)
    w.push_back(ri16(0x083, i, first)), w.push_back(ri16(0x081, to, from)), w.push_back((0x21u << 25) | (0xffffu << 7) | mask);  // ilh, il, ila
    const bool within = rng() % 2;
    if (!within) w.push_back(ri10(0x1c, turn, base, 14));                 // ai turn, base, 14
    const uint32_t loop = pc();
    if (within) w.push_back(ri10(0x1c, turn, base, 14));
    w.push_back(rr(0x0c1, low, i, mask));                                 // and low, i, mask
    const bool early = rng() % 2;
    if (early) w.push_back(ri10(0x1d, i, i, wrong == 0 ? 2 : 1));         // ahi i, i, 1
    w.push_back(rr(0x07b, offset, low, wrong == 1 ? 5 : 4));              // shli offset, low, 4
    if (rng() % 2) w.push_back(0x40200000u);                              // nop
    w.push_back(rng() % 2 ? rr(0x144, value, offset, to) : rr(0x144, value, to, offset));  // stqx
    if (!early) w.push_back(ri10(0x1d, i, i, wrong == 0 ? 2 : 1));
    w.push_back(ri10(0x34, count, base, immediate));                      // lqd count, k(base)
    w.push_back(rr(0x1dc, count, count, turn));                           // rotqby
    if (wrong == 2) w.push_back(ri10(0x1d, count, count, 0x3ff));         // ahi count, count, -1
    w.push_back(rr(0x2c8, count, count, i));                              // clgth
    w.push_back(branch_rt(0x046, count, pc(), loop));                     // brhnz
    w.push_back(indirect(0x1a8, 0, 0));                                   // bi $0
    return {w};
}

// A program that fills or copies memory by quadwords with a counter that goes down, as the programs' compiler makes of memset
// and memcpy (spu_lift.cpp, block_loop): aligned or by a shuffle of two neighbours, one place now and then over the other.
// `other`: a loop that is not quite one, which must stay as it is.
Made make_block(std::mt19937& rng, bool other) {
    std::vector<uint32_t> w;
    std::array<unsigned, 8> r{};
    for (size_t i = 0; i < r.size(); ++i)
        do r[i] = 2 + static_cast<unsigned>(rng() % 125);
        while (std::find(r.begin(), r.begin() + static_cast<std::ptrdiff_t>(i), r[i]) != r.begin() + static_cast<std::ptrdiff_t>(i));
    const auto [to, from, value, second, control, n, more, unused] = r;
    const unsigned kind = rng() % 3;  // a fill, a copy, a copy of what lies askew
    const uint32_t wrong = other ? rng() % 4 : 4;
    const bool to_zero = rng() % 2 != 0, by_one = to_zero && rng() % 3 == 0;
    const uint32_t rounds = 1 + rng() % (rng() % 4 ? 12 : 200), step = by_one ? 1 : 16, first = 0x4000 + rng() % 0x1000;
    w.push_back(ri16(0x081, to, first));                                                            // il
    w.push_back(ri16(0x081, from, rng() % 4 ? 0x6000 + rng() % 0x1000 : first + 16 * (rng() % 24) - 160));
    w.push_back(ri16(0x081, n, rounds * step + (to_zero ? 0 : rng() % 16)));
    if (kind == 2 && rng() % 4) w.push_back(ri16(0x082, control, 0x0405)), w.push_back(ri16(0x0c1, control, 0x0607));  // ilhu, iohl
    const uint32_t loop = 0x3000u + 4 * static_cast<uint32_t>(w.size());
    const uint32_t less = (0u - step) & 0x3ffu;
    const bool early = rng() % 2, ahead = rng() % 2;
    if (early) w.push_back(ri10(0x1c, n, n, less));                                                 // ai n, n, -16
    if (kind) w.push_back(ri10(0x34, value, from, 0));                                              // lqd
    if (kind && ahead) w.push_back(ri10(0x1c, from, from, 16));
    if (kind == 2) w.push_back(ri10(0x34, second, from, ahead ? 0 : 1));
    if (kind == 2) w.push_back((0xbu << 28) | (value << 21) | (second << 14) | (value << 7) | control);  // shufb
    if (kind && !ahead) w.push_back(ri10(0x1c, from, from, 16));
    if (wrong == 0) w.push_back(ri10(0x1c, value, value, 1));                                       // the value changed on the way
    if (rng() % 2) w.push_back(0x40200000u);                                                        // nop
    const uint32_t on = wrong == 1 ? 32 : 16;
    if (rng() % 2) w.push_back(ri10(0x24, value, to, 0)), w.push_back(ri10(0x1c, to, to, on));      // stqd, ai
    else w.push_back(ri10(0x1c, to, to, on)), w.push_back(ri10(0x24, value, to, 0x3ff));
    if (wrong == 2) w.push_back(ri10(0x1c, unused, unused, 1));                                     // a register more that goes on
    if (!early) w.push_back(ri10(0x1c, n, n, less));
    if (!to_zero || wrong == 3) w.push_back(ri10(0x5c, more, n, wrong == 3 ? 16 + step : step - 1));   // clgti: an end elsewhere
    w.push_back(branch_rt(0x042, !to_zero || wrong == 3 ? more : n, 0x3000u + 4 * static_cast<uint32_t>(w.size()), loop));  // brnz
    w.push_back(indirect(0x1a8, 0, 0));                                                             // bi $0
    return {w};
}

// Lifts one program: its code (in a namespace of its own, `name`) and its table entry; it must have `functions` functions.
bool lift_program(const Made& made, const std::string& name, size_t functions, std::string& code, std::string& table) {
    const std::vector<uint8_t> file = spu_elf(made.words);
    const auto image = parse_spu_image(file, 0x10000000u);
    if (!image) {
        std::println(stderr, "spu_difftest_gen: {}: {}", name, image.error());
        return false;
    }
    const auto cfg = SpuCfg::build(*image, file);
    if (!cfg) {
        std::println(stderr, "spu_difftest_gen: {}: {}", name, cfg.error());
        return false;
    }
    if (cfg->functions().size() != functions || !cfg->functions().contains(0x3000)) {
        std::println(stderr, "spu_difftest_gen: {} has {} functions, not the {} it was made with", name, cfg->functions().size(), functions);
        return false;
    }
    std::string declarations, definitions;
    for (const auto& [start, f] : cfg->functions()) {
        const SpuLifted lifted = spu_lift(*cfg, f);
        if (!lifted.ok) {
            std::println(stderr, "spu_difftest_gen: {} doesn't lift: {} at {:05x}", name, lifted.why, lifted.why_at);
            return false;
        }
        declarations += std::format("void {}(Spu& s);\n", spu_fn_name(start));
        definitions += lifted.code;
    }
    std::string words;
    for (const uint32_t word : made.words) words += std::format("0x{:08x}u, ", word);
    code += std::format("namespace {0} {{\nvoid call(Spu& s, uint32_t, uint32_t pc) {{ s.hooks->halt(s, pc, \"a call through a register\"); }}\n{1}{2}"
                        "const uint32_t kWords[] = {{{3}}};\n}}  // namespace {0}\n",
                        name, declarations, definitions, words);
    table += std::format("    {{&{0}::fn_03000, {0}::kWords, {1}}},\n", name, made.words.size());
    return true;
}

// Lifts `count` such programs: the code (each in a namespace of its own) and the table.
bool lift_programs(std::mt19937& rng, int count, std::string& code, std::string& table) {
    for (int k = 0; k < count; ++k) {
        const Made made = make_program(rng);
        const std::vector<uint8_t> file = spu_elf(made.words);
        const auto image = parse_spu_image(file, 0x10000000u);
        if (!image) {
            std::println(stderr, "spu_difftest_gen: program {}: {}", k, image.error());
            return false;
        }
        const auto cfg = SpuCfg::build(*image, file);
        if (!cfg) {
            std::println(stderr, "spu_difftest_gen: program {}: {}", k, cfg.error());
            return false;
        }
        if (cfg->functions().size() != 3 || !cfg->functions().contains(0x3000)) {
            std::println(stderr, "spu_difftest_gen: program {} has {} functions, not the three it was made with", k, cfg->functions().size());
            return false;
        }
        std::string declarations, definitions;
        for (const auto& [start, f] : cfg->functions()) {
            const SpuLifted lifted = spu_lift(*cfg, f);
            if (!lifted.ok) {
                std::println(stderr, "spu_difftest_gen: program {} doesn't lift: {} at {:05x}", k, lifted.why, lifted.why_at);
                return false;
            }
            declarations += std::format("void {}(Spu& s);\n", spu_fn_name(start));
            definitions += lifted.code;
        }
        std::string words;
        for (const uint32_t word : made.words) words += std::format("0x{:08x}u, ", word);
        code += std::format("namespace program_{0} {{\nvoid call(Spu& s, uint32_t, uint32_t pc) {{ s.hooks->halt(s, pc, \"a call through a register\"); }}\n{1}{2}"
                            "const uint32_t kWords[] = {{{3}}};\n}}  // namespace program_{0}\n",
                            k, declarations, definitions, words);
        table += std::format("    {{&program_{0}::fn_03000, program_{0}::kWords, {1}}},\n", k, made.words.size());
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println(stderr, "usage: qilin_spu_difftest_gen <out.cpp> [cases-per-instruction]");
        return 2;
    }
    const int per = argc > 2 ? std::atoi(argv[2]) : 24;
    std::mt19937 rng(20061111);  // fixed: the cases are the same on every host
    std::string functions, table;
    size_t count = 0, covered = 0;
    for (const spu::Spec& s : spu::specs()) {
        if (s.flags & spu::kBranch) continue;
        const uint32_t opcode = static_cast<uint32_t>(s.opcode) << (32 - s.bits), opcode_mask = ~uint32_t{0} << (32 - s.bits);
        int made = 0;
        for (int tries = 0; tries < 4000 && made < per; ++tries) {
            uint32_t word = opcode | (rng() & s.defined & ~opcode_mask);
            // Exercise both the shared-source and the general shuffle lowering.
            if (s.op == spu::Op::shufb && made < per / 2)
                word = (word & ~(0x7fu << 14)) | ((word >> 7) & 0x7fu) << 14;
            const spu::Insn in = spu::decode(word);
            if (in.op != s.op || !spu_in_slice(in)) continue;
            const uint32_t pc = 0x3000u + 4 * (rng() & 0xfffu);
            const auto line = spu_lift_one(in, pc);
            if (!line) {
                std::println(stderr, "spu_difftest_gen: {:08x} ({}) didn't lift", word, spu::disasm(in, pc));
                return 1;
            }
            functions += std::format("static void case_{}(Spu& s) {{\n{}}}\n", count, *line);
            table += std::format("    {{0x{:08x}u, 0x{:05x}u, &case_{}}},  // {}\n", word, pc, count, spu::disasm(in, pc));
            ++count;
            ++made;
        }
        covered += made > 0;
    }
    std::string programs, program_table;
    if (!lift_programs(rng, 200, programs, program_table)) return 1;
    // Loops that fill memory, and as many again that don't quite.
    size_t fills = 0;
    for (int k = 0; k < 2 * kFills; ++k) {
        const size_t had = programs.size();
        if (!lift_program(make_fill(rng, k >= kFills), std::format("fill_{}", k), 1, programs, program_table)) return 1;
        const bool found = programs.find("fill_ahead(", had) != std::string::npos;
        if (found != (k < kFills)) {
            std::println(stderr, "spu_difftest_gen: fill_{} {} the host's fill", k, found ? "has" : "hasn't");
            return 1;
        }
        fills += found;
    }
    size_t blocks = 0;
    for (int k = 0; k < 2 * kBlocks; ++k) {
        const size_t had = programs.size();
        if (!lift_program(make_block(rng, k >= kBlocks), std::format("block_{}", k), 1, programs, program_table)) return 1;
        const bool found = programs.find("rounds_down(", had) != std::string::npos;
        if (found != (k < kBlocks)) {
            std::println(stderr, "spu_difftest_gen: block_{} {} the host's fill or copy", k, found ? "has" : "hasn't");
            return 1;
        }
        blocks += found;
    }
    // The float runs: half with fused forms. (Their lifted code has checked runs, which the generator checks it made.)
    std::string runs, run_table, run_fused;
    size_t checked_runs = 0;
    for (int k = 0; k < kFloatRuns; ++k) {
        const bool fused = k % 2 == 1;
        const size_t had = runs.size();
        if (!lift_program(make_float_run(rng, fused), std::format("float_run_{}", k), 1, runs, run_table)) return 1;
        for (size_t at = runs.find("a checked run", had); at != std::string::npos; at = runs.find("a checked run", at + 1)) ++checked_runs;
        run_fused += fused ? "true, " : "false, ";
    }
    if (checked_runs < kFloatRuns) {
        std::println(stderr, "spu_difftest_gen: the float runs' programs have {} checked runs, fewer than one each", checked_runs);
        return 1;
    }
    std::ofstream f(argv[1], std::ios::binary);
    f << "// Written by qilin_spu_difftest_gen: the SPU lifter's output for the differential test's cases.\n"
         "#include \"qilin/rt/spu_fp.hpp\"\n#include \"ref.hpp\"\n\nusing namespace qilin::rt;\n\n"
      << functions << "\nnamespace spu_difftest {\nconst Case kCases[] = {\n"
      << table << "};\nconst size_t kCaseCount = " << count << ";\n}  // namespace spu_difftest\n\n"
      << programs << "\nnamespace spu_difftest {\nconst Program kPrograms[] = {\n" << program_table << "};\nconst size_t kProgramCount = " << 200 + 2 * kFills + 2 * kBlocks << ";\n}  // namespace spu_difftest\n"
      << runs << "\nnamespace spu_difftest {\nconst Program kFloatRuns[] = {\n" << run_table << "};\nconst bool kFloatRunFused[] = {" << run_fused
      << "};\nconst size_t kFloatRunCount = " << kFloatRuns << ";\n}  // namespace spu_difftest\n";
    f.close();
    if (!f) {
        std::println(stderr, "spu_difftest_gen: cannot write {}", argv[1]);
        return 1;
    }
    std::println("spu_difftest_gen: {} cases; {} instructions covered; {} programs ({} of them fill or copy memory); {} float runs' programs ({} checked runs)", count, covered, 200 + 2 * kFills + 2 * kBlocks, fills + blocks, kFloatRuns, checked_runs);
    return 0;
}
