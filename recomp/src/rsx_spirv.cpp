#include "rsx_spirv.hpp"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "bytes.hpp"
#include "spirv.hpp"

namespace qilin::rsx {

using namespace qilin::spirv;

namespace {

struct Failure {
    std::string why;
};
[[noreturn]] void refuse(std::string why) { throw Failure{std::move(why)}; }

constexpr unsigned kVertexOutputs = 17, kNoOutput = 0x1F;  // a vertex program's outputs; the output field's "none"

constexpr unsigned kVertexConstants = 468;
constexpr uint32_t kUniformVariability = 0x1006;

// TEXCOORD1 among a vertex program's outputs (its location too) and a fragment program's inputs; and where the form round a
// cylinder has its two values more: the location no output register is at.
constexpr unsigned kTexCoord1Output = 8, kTexCoord1Input = 5, kWrapLocation = 0;

// One component of a value: a component of a vector, or a scalar.
struct Lane {
    static constexpr uint8_t kScalar = 0xff;
    uint32_t id = 0;
    uint8_t c = kScalar;
    bool loose = false;  // on the console rounded to fp16, and not yet here (FragmentTranslator::instruction)
    auto operator<=>(const Lane&) const = default;
};
using Lanes = std::array<Lane, 4>;

// Where a write is made: everywhere, nowhere, or in the components whose bool holds.
struct Condition {
    bool always = true, never = false;
    std::array<uint32_t, 4> holds{};
};

// (The same program gives the same words whatever compiler built this: C++ leaves the order of a call's arguments open, so
// no two of them write to the module; those in braces are taken in turn. ridgeracer7_shader_forms_test holds a digest.)
//
// What the two translations share: the module, its common types, and the arithmetic. A register is its four components,
// each wherever it was computed: a move, a swizzle or a masked write computes nothing, an operation is written for the
// components its mask asks for (once where several are the same), and what the driver's compiler gets is short.
struct Common {
    Module m;
    uint32_t f32 = 0, vec4 = 0, i32 = 0, b = 0;
    Lane zero, one;

    Common() {
        f32 = m.type_float();
        vec4 = m.type_vec4();
        b = m.type_bool();
        i32 = m.type_int();
        zero = number(0.0f);
        one = number(1.0f);
    }
    uint32_t floats(size_t n) { return n == 1 ? f32 : m.type_vector(f32, static_cast<uint32_t>(n)); }
    uint32_t bools(size_t n) { return n == 1 ? b : m.type_vector(b, static_cast<uint32_t>(n)); }
    Lane number(float v) {
        const uint32_t made = m.constant_float(v);
        numbers_.emplace(made, v);
        return {made};
    }
    // The same number in each of n components.
    uint32_t numbers(float v, size_t n) {
        const std::array<Lane, 4> all{number(v), number(v), number(v), number(v)};
        return gather(std::span(all).first(n));
    }
    static Lane lane(uint32_t value, size_t n, size_t i) { return n == 1 ? Lane{value} : Lane{value, static_cast<uint8_t>(i)}; }
    static Lanes lanes_of(uint32_t vector) { return {Lane{vector, 0}, Lane{vector, 1}, Lane{vector, 2}, Lane{vector, 3}}; }

    // An instruction whose result is a vector of n floats (a float for 1).
    uint32_t op(uint16_t opcode, size_t n, std::initializer_list<uint32_t> operands) { return sized(m.op(opcode, floats(n), operands), n); }
    uint32_t glsl(uint32_t instruction, size_t n, std::initializer_list<uint32_t> operands) { return sized(m.ext(floats(n), instruction, operands), n); }
    uint32_t load4(uint32_t pointer) { return sized(m.load(vec4, pointer), 4); }

    uint32_t scalar(const Lane& l) {
        if (l.c == Lane::kScalar) return l.id;
        const uint32_t r = m.op(OpCompositeExtract, f32, {l.id, l.c});
        if (halves_.contains(l.id)) halves_.insert(r);
        if (units_.contains(l.id)) units_.insert(r);
        return r;
    }
    // Rounded to fp16, half to even: eleven bits, multiples of 2^-24 below 2^-14, and infinite from 65520 on. (OpQuantizeToF16 is some
    // 25 instructions a component on some GPUs, and may make 0 of all below 2^-14, which the RSX keeps.)
    uint32_t to_half(uint32_t v, size_t n) {
        const uint32_t whole = m.type_int(false), type = n == 1 ? whole : m.type_vector(whole, static_cast<uint32_t>(n));
        const auto every = [&](uint32_t k) {
            const uint32_t c = m.constant_uint(k);
            return n == 1 ? c : n == 2 ? m.constant_composite(type, {c, c}) : n == 3 ? m.constant_composite(type, {c, c, c}) : m.constant_composite(type, {c, c, c, c});
        };
        const uint32_t bits = m.op(OpBitcast, type, {v});
        const uint32_t odd = m.op(OpBitwiseAnd, type, {m.op(OpShiftRightLogical, type, {bits, every(13)}), every(1)});
        const uint32_t up = m.op(OpIAdd, type, {m.op(OpIAdd, type, {bits, every(0xfff)}), odd});
        const uint32_t normal = op(OpBitcast, n, {m.op(OpBitwiseAnd, type, {up, every(~0x1fffu)})});
        const uint32_t small = op(OpFMul, n, {glsl(GlslRoundEven, n, {op(OpFMul, n, {v, numbers(0x1p24f, n)})}), numbers(0x1p-24f, n)});
        const uint32_t r = bounded(v, op(OpSelect, n, {below(v, 0x1p-14f, n), small, normal}), n);
        halves_.insert(r);
        return r;
    }
    // `within`, which was made from `v`; but infinite where that is past what fp16 holds (and no number where it is none).
    uint32_t bounded(uint32_t v, uint32_t within, size_t n) {
        const uint32_t holds = below(v, 65520.0f, n);
        return op(OpSelect, n, {holds, within, op(OpFMul, n, {v, numbers(0x1p127f, n)})});
    }
    uint32_t below(uint32_t v, float limit, size_t n) {
        const uint32_t size = glsl(GlslFAbs, n, {v}), most = numbers(limit, n), type = bools(n);
        return m.op(OpFOrdLessThan, type, {size, most});
    }
    // These components as one value: the vector they are already, one shuffle of it or of two, or put together.
    uint32_t gather(std::span<const Lane> lanes) {
        const size_t n = lanes.size();
        if (n == 1) return scalar(lanes[0]);
        std::vector<uint32_t> roots, constants;  // the vectors they are of, and the constants among them
        bool loose = false;                      // some are scalars computed
        for (const Lane& l : lanes) {
            auto& to = l.c != Lane::kScalar ? roots : constants;
            if (l.c == Lane::kScalar && !numbers_.contains(l.id)) loose = true;
            else if (std::ranges::find(to, l.id) == to.end()) to.push_back(l.id);
        }
        uint32_t r = 0;
        if (!loose && roots.empty()) {
            r = constant(lanes);
        } else if (!loose && roots.size() + !constants.empty() <= 2) {
            bool whole = constants.empty() && roots.size() == 1 && widths_.at(roots[0]) == n;
            for (size_t i = 0; i < n; ++i) whole = whole && lanes[i].c == i;
            if (whole) return roots[0];
            uint32_t second = roots.back();
            if (!constants.empty()) {
                std::vector<Lane> all;
                for (const uint32_t k : constants) all.push_back({k});
                if (all.size() == 1) all.push_back(all[0]);  // (a vector has two at least)
                second = constant(all);
            }
            std::vector<uint32_t> operands{roots[0], second};
            for (const Lane& l : lanes)
                operands.push_back(l.c == Lane::kScalar ? widths_.at(roots[0]) + static_cast<uint32_t>(std::ranges::find(constants, l.id) - constants.begin())
                                                        : l.id == roots[0] ? l.c : widths_.at(roots[0]) + l.c);
            r = m.op(OpVectorShuffle, floats(n), operands);
        } else {
            std::vector<uint32_t> parts;
            for (const Lane& l : lanes) parts.push_back(scalar(l));
            r = m.op(OpCompositeConstruct, floats(n), parts);
        }
        bool halves = true, units = true;
        for (const Lane& l : lanes) halves = halves && half(l), units = units && unit(l);
        if (halves) halves_.insert(r);
        if (units) units_.insert(r);
        return sized(r, n);
    }

    // What is known of a value: every component is an fp16 number already (rounding it to one changes nothing), or lies
    // in [0, 1] (saturating it changes nothing).
    bool half(const Lane& l) const {
        const auto k = numbers_.find(l.id);
        return k != numbers_.end() ? k->second == 0.0f || k->second == 1.0f : halves_.contains(l.id);
    }
    bool unit(const Lane& l) const {
        const auto k = numbers_.find(l.id);
        return k != numbers_.end() ? k->second >= 0.0f && k->second <= 1.0f : units_.contains(l.id);
    }
    template <class Known>
    static bool all(std::span<const Lane> lanes, Known known) {
        return std::ranges::all_of(lanes, known);
    }

    // An operand: a register's components through its swizzle, then its absolute value and its negation.
    struct Operand {
        Lanes lane{};
        bool abs = false, negate = false;
    };
    uint32_t value(const Operand& o, std::span<const Lane> lanes) {
        const size_t n = lanes.size();
        uint32_t v = gather(lanes);
        const bool halves = all(lanes, [&](const Lane& l) { return half(l); });
        const auto keep = [&](uint32_t r) {
            if (halves) halves_.insert(r);
            return r;
        };
        if (o.abs) v = keep(glsl(GlslFAbs, n, {v}));
        if (o.negate) v = keep(op(OpFNegate, n, {v}));
        return v;
    }
    uint32_t value(const Operand& o, size_t n) { return value(o, std::span(o.lane).first(n)); }
    // (Its operands in an array: read one after the other.)
    uint32_t dot(const std::array<Operand, 2>& o, size_t n) { return dot(o[0], o[1], n); }
    uint32_t dot(const Operand& a, const Operand& c, size_t n) { return op(OpDot, 1, {value(a, n), value(c, n)}); }

    // What an operation does to what is known of its operands: nothing is known of the result; it is one of the operands'
    // numbers (or a whole number near one); it is 0 or 1.
    enum class Result { any, among, flag };

    // An operation done component by component: `f`, given the operands' values and how many components they have, for the
    // components of `mask` (x = 8), each combination of source components computed once.
    template <class F>
    Lanes each(unsigned mask, std::span<const Operand> operands, Result kind, F f) {
        std::vector<std::array<Lane, 3>> wanted;
        std::array<size_t, 4> which{};
        for (size_t p = 0; p < 4; ++p) {
            if (!(mask & (8u >> p))) continue;
            std::array<Lane, 3> from{};
            for (size_t k = 0; k < operands.size(); ++k) from[k] = operands[k].lane[p];
            const auto at = std::ranges::find(wanted, from);
            which[p] = static_cast<size_t>(at - wanted.begin());
            if (at == wanted.end()) wanted.push_back(from);
        }
        Lanes out{};
        const size_t n = wanted.size();
        if (!n) return out;
        std::array<uint32_t, 3> values{};
        bool halves = kind != Result::any, units = kind != Result::any;
        for (size_t k = 0; k < operands.size(); ++k) {
            std::vector<Lane> lanes;
            for (const auto& from : wanted) lanes.push_back(from[k]);
            values[k] = value(operands[k], lanes);
            if (kind == Result::among) {
                halves = halves && all(lanes, [&](const Lane& l) { return half(l); });
                units = units && !operands[k].negate && all(lanes, [&](const Lane& l) { return unit(l); });
            }
        }
        const uint32_t r = f(values, n);
        if (halves) halves_.insert(r);
        if (units) units_.insert(r);
        for (size_t p = 0; p < 4; ++p)
            if (mask & (8u >> p)) {
                out[p] = lane(r, n, which[p]);
                out[p].loose = kind == Result::among && !halves && std::ranges::all_of(operands, [&](const Operand& o) { return o.lane[p].loose || half(o.lane[p]); });
            }
        return out;
    }
    // One change (scale, saturation, rounding) to the result's components of `mask` that `needs` it: each distinct one once.
    template <class Needs, class F>
    void change(Lanes& result, unsigned mask, Needs needs, F f) {
        std::vector<Lane> wanted;
        for (size_t p = 0; p < 4; ++p)
            if ((mask & (8u >> p)) && needs(result[p]) && std::ranges::find(wanted, result[p]) == wanted.end()) wanted.push_back(result[p]);
        if (wanted.empty()) return;
        const uint32_t r = f(gather(wanted), wanted.size());
        for (size_t p = 0; p < 4; ++p)
            if (const auto at = std::ranges::find(wanted, result[p]); (mask & (8u >> p)) && at != wanted.end())
                result[p] = lane(r, wanted.size(), static_cast<size_t>(at - wanted.begin()));
    }
    // An operand of an operation fp16's rounding shows in: its components of `mask` rounded, those that are still to be (Lane::loose).
    void round(Operand& o, unsigned mask) {
        change(o.lane, mask, [](const Lane& l) { return l.loose; }, [&](uint32_t v, size_t n) { return to_half(v, n); });
    }
    void saturate(Lanes& result, unsigned mask) {
        const Lanes before = result;
        change(result, mask, [&](const Lane& l) { return !unit(l); }, [&](uint32_t v, size_t n) {
            const uint32_t r = glsl(GlslFClamp, n, {v, numbers(0.0f, n), numbers(1.0f, n)});
            units_.insert(r);
            return r;
        });
        for (size_t p = 0; p < 4; ++p)
            if (mask & (8u >> p)) result[p].loose = before[p].loose || (half(before[p]) && !half(result[p]));  // (0 and 1 are fp16 numbers)
    }
    // 1.0 where the comparison holds, 0.0 elsewhere.
    uint32_t set_if(uint16_t comparison, uint32_t a, uint32_t c, size_t n) {
        return op(OpSelect, n, {m.op(comparison, bools(n), {a, c}), numbers(1.0f, n), numbers(0.0f, n)});
    }

    // A register: its components as they are known here. In a program with branches it also has a variable, written before
    // a block ends (flush) and read again in one reached from several (forget).
    struct Register {
        Lanes lane{};
        bool known = false, changed = false;
        uint32_t variable = 0;
    };
    const Lanes& read(Register& r) {
        if (!r.known) r.lane = lanes_of(sized(m.op(OpLoad, vec4, {r.variable}), 4)), r.known = true;
        return r.lane;
    }
    // `value` into the register's components of `mask`, where the condition holds.
    void write(Register& r, const Lanes& value_, unsigned mask, const Condition& where = {}) {
        if (!mask || where.never) return;
        Lanes now = mask == 0xf && where.always ? value_ : read(r);
        std::vector<size_t> at;
        for (size_t p = 0; p < 4; ++p)
            if (mask & (8u >> p)) at.push_back(p);
        if (where.always) {
            for (const size_t p : at) now[p] = value_[p];
        } else {
            std::vector<Lane> then, otherwise;
            std::vector<uint32_t> holds;
            for (const size_t p : at) then.push_back(value_[p]), otherwise.push_back(now[p]), holds.push_back(where.holds[p]);
            const uint32_t condition = holds.size() == 1 ? holds[0] : m.op(OpCompositeConstruct, bools(holds.size()), holds);
            const uint32_t r2 = op(OpSelect, at.size(), {condition, gather(then), gather(otherwise)});
            const auto both = [&](auto known) { return std::ranges::all_of(then, known) && std::ranges::all_of(otherwise, known); };
            if (both([&](const Lane& l) { return half(l); })) halves_.insert(r2);
            if (both([&](const Lane& l) { return unit(l); })) units_.insert(r2);
            const auto is_half = [&](const Lane& l) { return l.loose || half(l); };
            for (size_t i = 0; i < at.size(); ++i) {
                now[at[i]] = lane(r2, at.size(), i);
                now[at[i]].loose = !halves_.contains(r2) && is_half(then[i]) && is_half(otherwise[i]);
            }
        }
        r.lane = now, r.known = true, r.changed = true;
    }
    // The condition codes' test for a condition (0 false to 7 true) on `cc`'s components of `mask`, through the swizzle.
    Condition test(unsigned cond, const std::array<uint8_t, 4>& swizzle, unsigned mask, Register& cc) {
        static constexpr uint16_t kCompare[] = {0, OpFOrdLessThan, OpFOrdEqual, OpFOrdLessThanEqual, OpFOrdGreaterThan, OpFUnordNotEqual, OpFOrdGreaterThanEqual, 0};
        Condition c;
        if (cond == 0) c.never = true;
        if (cond == 0 || cond == 7) return c;
        c.always = false;
        const Lanes& from = read(cc);
        for (size_t p = 0; p < 4; ++p) {
            if (!(mask & (8u >> p))) continue;
            const Lane& code = from[swizzle[p]];
            const uint32_t v = scalar(code);
            if (!code.loose) {
                c.holds[p] = m.op(kCompare[cond], b, {v, zero.id});
                continue;
            }
            // (The code of an fp16 result still to be rounded (Lane::loose): what is 2^-25 or nearer to 0 is 0 there. One comparison
            // all the same, with that number.)
            static constexpr uint16_t kNear[] = {0, OpFOrdLessThan, OpFOrdLessThanEqual, OpFOrdLessThanEqual, OpFOrdGreaterThan, OpFUnordGreaterThan, OpFOrdGreaterThanEqual, 0};
            const bool either = cond == 2 || cond == 5, below_0 = cond == 1 || cond == 6;
            const uint32_t size = either ? glsl(GlslFAbs, 1, {v}) : v;
            c.holds[p] = m.op(kNear[cond], b, {size, numbers(below_0 ? -0x1p-25f : 0x1p-25f, 1)});
        }
        return c;
    }

    uint32_t sized(uint32_t value_, size_t n) {
        widths_[value_] = static_cast<uint32_t>(n);
        return value_;
    }
    std::set<uint32_t> halves_, units_;

private:
    uint32_t constant(std::span<const Lane> lanes) {
        const uint32_t type = floats(lanes.size());
        const uint32_t r = lanes.size() == 2   ? m.constant_composite(type, {lanes[0].id, lanes[1].id})
                           : lanes.size() == 3 ? m.constant_composite(type, {lanes[0].id, lanes[1].id, lanes[2].id})
                                               : m.constant_composite(type, {lanes[0].id, lanes[1].id, lanes[2].id, lanes[3].id});
        return sized(r, lanes.size());
    }
    std::map<uint32_t, uint32_t> widths_;  // how many components a value has, by its id
    std::map<uint32_t, float> numbers_;    // the constants made, by their ids
};

// ---------------------------------------------------------------- vertex programs

class VertexTranslator : Common {
public:
    VertexTranslator(const CgProgram& p, const Variant& variant) : variant_(variant) {
        for (size_t i = 0; i + 16 <= p.microcode.size(); i += 16) {
            uint32_t w[4];
            for (unsigned k = 0; k < 4; ++k) w[k] = read_be32(p.microcode.data() + i + 4 * k);
            insns_.push_back(decode_vp(std::span<const uint32_t, 4>(w, 4)));
        }
    }

    Translation run() {
        Translation out;
        // What the program uses: refused here, by name, if the translation doesn't take it.
        bool branches = false;
        for (size_t i = 0; i < insns_.size(); ++i) {
            const VpInsn& in = insns_[i];
            static const std::set<unsigned> kVector{kVecNop, kVecMov, kVecMul, kVecAdd, kVecMad, kVecDp3, kVecDph, kVecDp4, kVecMin, kVecMax,
                                                    kVecSlt, kVecSge, kVecSgt, kVecSle, kVecSeq, kVecSne, kVecArl, kVecFrc, kVecFlr};
            static const std::set<unsigned> kScalar{kScaNop, kScaMov, kScaRcp, kScaRsq, kScaEx2, kScaLg2, kScaBra};
            if (!kVector.contains(in.vec_op)) refuse(std::format("instruction {}: the vector operation {}", i, vp_vector_name(in.vec_op) ? vp_vector_name(in.vec_op) : "?"));
            if (!kScalar.contains(in.sca_op)) refuse(std::format("instruction {}: the scalar operation {}", i, vp_scalar_name(in.sca_op) ? vp_scalar_name(in.sca_op) : "?"));
            if (in.index_input) refuse(std::format("instruction {} indexes its input", i));
            if (in.sca_op == kScaBra) {
                branches = true;
                if (in.cond != 7 && in.cond != 0 && (in.cond_swizzle[1] != in.cond_swizzle[0] || in.cond_swizzle[2] != in.cond_swizzle[0] || in.cond_swizzle[3] != in.cond_swizzle[0]))
                    refuse(std::format("instruction {}: a branch on the condition codes of more than one component", i));
                if (in.branch_target >= insns_.size()) refuse(std::format("instruction {}: a branch to {}, past the program's end", i, in.branch_target));
            }
            for (unsigned k = 0; k < 3; ++k) {
                if (in.src[k].type == VpRegister::input) inputs_ |= 1u << in.input;
                // The constants it reads (for the renderer to give it only those): any, if it indexes them.
                if (in.src[k].type == VpRegister::constant) {
                    if (in.index_const) constants_indexed_ = true;
                    constants_low_ = std::min(constants_low_, in.constant), constants_high_ = std::max(constants_high_, in.constant);
                }
            }
            // (Output 0x1F is "no output": a write there is dropped. Another past the 17 outputs is no program's.)
            if ((in.vec_result || in.sca_result) && in.dest != kNoOutput && in.dest >= kVertexOutputs) refuse(std::format("instruction {}: a write to vertex output {}, which isn't one", i, in.dest));
            if (in.vec_op && in.vec_op != kVecArl && in.vec_result && in.vec_mask && in.dest != kNoOutput) outputs_ |= 1u << in.dest;
            if (in.sca_op && in.sca_op != kScaBra && in.sca_result && in.sca_mask && in.dest != kNoOutput) outputs_ |= 1u << in.dest;
            // The clip planes' distances it writes: FOGC's (5) y, z, w for planes 0 to 2, PSZ's (6) for 3 to 5 (x = 8 in a mask).
            if (in.dest == 5 || in.dest == 6) {
                unsigned mask = 0;
                if (in.vec_op && in.vec_op != kVecArl && in.vec_result) mask |= in.vec_mask;
                if (in.sca_op && in.sca_op != kScaBra && in.sca_result) mask |= in.sca_mask;
                for (unsigned c = 1; c < 4; ++c)
                    if (mask & (8u >> c)) clip_planes_ |= 1u << ((in.dest - 5) * 3 + c - 1);
            }
        }
        // The interface.
        for (unsigned a = 0; a < 16; ++a)
            if (inputs_ & (1u << a)) {
                attributes_[a] = m.variable(kStorageInput, vec4);
                m.decorate(attributes_[a], kDecorationLocation, {a});
                interface_.push_back(attributes_[a]);
            }
        {
            const uint32_t array = m.type_array(vec4, kVertexConstants);
            m.decorate(array, kDecorationArrayStride, {16});
            const uint32_t block = m.type_struct({array});
            m.decorate(block, kDecorationBlock);
            m.decorate_member(block, 0, kDecorationOffset, {0});
            constants_ = m.variable(kStorageUniform, block);
            m.decorate(constants_, kDecorationDescriptorSet, {0});
            m.decorate(constants_, kDecorationBinding, {0});
            m.name(constants_, "c");
            if (variant_.motion) {
                // (The motion form: the last frame's constants beside this frame's, binding 1.)
                constants_before_ = m.variable(kStorageUniform, block);
                m.decorate(constants_before_, kDecorationDescriptorSet, {0});
                m.decorate(constants_before_, kDecorationBinding, {1});
                m.name(constants_before_, "c_before");
            }
            const uint32_t push = m.type_struct({vec4, vec4});
            m.decorate(push, kDecorationBlock);
            m.decorate_member(push, 0, kDecorationOffset, {0});
            m.decorate_member(push, 1, kDecorationOffset, {16});
            push_ = m.variable(kStoragePushConstant, push);
        }
        position_ = m.variable(kStorageOutput, vec4);
        m.decorate(position_, kDecorationBuiltIn, {kBuiltInPosition});
        interface_.push_back(position_);
        constexpr unsigned kPointSize = 6;
        if (variant_.motion) {
            // (The motion form writes the two positions alone.)
            for (unsigned k = 0; k < 2; ++k) {
                motion_vars_[k] = m.variable(kStorageOutput, vec4);
                m.decorate(motion_vars_[k], kDecorationLocation, {k});
                interface_.push_back(motion_vars_[k]);
            }
        } else if (variant_.points || (outputs_ & (1u << kPointSize))) {
            if (variant_.points && (outputs_ & (1u << kPointSize))) refuse("a form for points of a size of a program that writes its own");
            point_size_ = m.variable(kStorageOutput, f32);
            m.decorate(point_size_, kDecorationBuiltIn, {kBuiltInPointSize});
            interface_.push_back(point_size_);
        }
        for (unsigned o = 1; o < 17; ++o)
            if (!variant_.motion && o != kPointSize && (outputs_ & (1u << o))) {
                output_vars_[o] = m.variable(kStorageOutput, vec4);
                m.decorate(output_vars_[o], kDecorationLocation, {o});
                interface_.push_back(output_vars_[o]);
            }
        if (variant_.wrap) {
            if (!output_vars_[kTexCoord1Output]) refuse("a form round a cylinder of a program that doesn't write TEXCOORD1");
            wrap_var_ = m.variable(kStorageOutput, floats(2));
            m.decorate(wrap_var_, kDecorationLocation, {kWrapLocation});
            interface_.push_back(wrap_var_);
        }
        if (variant_.clip) {
            m.capability(kCapabilityClipDistance);
            clip_distance_ = m.variable(kStorageOutput, m.type_array(f32, 6));
            m.decorate(clip_distance_, kDecorationBuiltIn, {kBuiltInClipDistance});
            interface_.push_back(clip_distance_);
            for (unsigned n = 0; n < 6; ++n) clip_modes_[n] = m.spec_constant_int(n, 0);
        }

        const uint32_t fn = m.begin_function(m.type_void(), m.type_function(m.type_void()));
        m.label(m.id());
        // Whether the picture may be wider than the game's (position): 1 unless the renderer's pipeline says it never is.
        wide_ = m.spec_constant_bool(kWideSpecialisation, true);

        // The program, and its position through the viewport's conversion; the motion form runs it again on the last
        // frame's constants, from the same start.
        const uint32_t clip = program(branches);
        if (variant_.motion) {
            m.emit(OpStore, {motion_vars_[0], clip});
            constants_ = constants_before_;
            m.emit(OpStore, {motion_vars_[1], program(branches)});
        }
        m.emit(OpStore, {position_, clip});
        if (point_size_)
            m.emit(OpStore, {point_size_, variant_.points ? m.spec_constant_float(kPointSizeSpecialisation, 1.0f) : scalar(read(out_[kPointSize])[0])});
        // The clip distances: plane n's as its test has it (kept where the distance written is 0 or more): GE the distance, LT
        // its negation (*a distance of exactly 0 is then kept: a stated difference*), off 1.
        if (clip_distance_) {
            const uint32_t ptr = m.type_pointer(kStorageOutput, f32);
            const uint32_t lt = m.constant_int(1), ge = m.constant_int(2);
            for (unsigned n = 0; n < 6; ++n) {
                const uint32_t d = scalar(read(out_[n < 3 ? 5 : 6])[n % 3 + 1]);
                const uint32_t is_ge = m.op(OpIEqual, b, {clip_modes_[n], ge}), is_lt = m.op(OpIEqual, b, {clip_modes_[n], lt});
                const uint32_t distance = m.op(OpSelect, f32, {is_ge, d, m.op(OpSelect, f32, {is_lt, m.op(OpFNegate, f32, {d}), one.id})});
                m.emit(OpStore, {m.op(OpAccessChain, ptr, {clip_distance_, m.constant_int(static_cast<int32_t>(n))}), distance});
            }
        }
        // Round a cylinder: the coordinate's fraction, and which half of the turn it is in (sample_round).
        if (wrap_var_) {
            Register& r = out_[kTexCoord1Output];
            Lanes now = read(r);
            const uint32_t u = scalar(now[0]);
            const uint32_t part = op(OpFSub, 1, {u, glsl(GlslFloor, 1, {u})});
            const uint32_t upper = set_if(OpFOrdGreaterThanEqual, part, m.constant_float(0.5f), 1);
            const std::array<Lane, 2> side{Lane{upper}, Lane{op(OpFMul, 1, {upper, part})}};
            m.emit(OpStore, {wrap_var_, gather(side)});
            now[0] = {part};
            r.lane = now;
        }
        for (unsigned o = 1; o < 17; ++o)
            if (output_vars_[o]) m.emit(OpStore, {output_vars_[o], gather(read(out_[o]))});
        m.emit(OpReturn, {});
        m.end_function();
        m.entry_point(kExecutionVertex, fn, "main", interface_);

        out.spirv = m.words();
        out.inputs = inputs_;
        out.outputs = outputs_;
        out.clip_planes = clip_planes_;
        out.wraps = (outputs_ >> kTexCoord1Output) & 1;
        if (constants_indexed_) out.constants_first = 0, out.constants_end = kVertexConstants;
        else if (constants_low_ <= constants_high_) out.constants_first = constants_low_, out.constants_end = constants_high_ + 1;
        return out;
    }

private:
    // ---- The registers where the program branches: each block starts from their variables and ends writing them.
    template <class F>
    void every_register(F f) {
        for (Register& r : temps_) f(r, false);
        for (Register& r : out_) f(r, false);
        for (Register& r : cc_) f(r, false);
        for (Register& r : address_) f(r, true);
    }
    void flush() {
        every_register([&](Register& r, bool whole_numbers) {
            if (!r.changed) return;
            r.changed = false;
            const uint32_t type = whole_numbers ? m.type_ivec4() : vec4;
            if (!r.variable) r.variable = m.local(type);
            m.emit(OpStore, {r.variable, whole_numbers ? m.op(OpCompositeConstruct, type, {r.lane[0].id, r.lane[1].id, r.lane[2].id, r.lane[3].id}) : gather(r.lane)});
        });
    }
    void forget() {
        every_register([](Register& r, bool) { r.known = false; });
    }
    const Lanes& read_address(Register& r) {
        if (!r.known) {
            const uint32_t v = m.op(OpLoad, m.type_ivec4(), {r.variable});
            for (uint32_t c = 0; c < 4; ++c) r.lane[c] = {m.op(OpCompositeExtract, i32, {v, c})};
            r.known = true;
        }
        return r.lane;
    }

    // The program's instructions (every register at its start first), then its position as the renderer's viewport takes
    // it: the clip position.
    uint32_t program(bool branches) {
        const Lane izero{m.constant_int(0)};
        every_register([&](Register& r, bool whole_numbers) {
            r.lane = whole_numbers ? Lanes{izero, izero, izero, izero} : Lanes{zero, zero, zero, zero};
            r.known = true, r.changed = branches;
        });
        for (Register& r : out_) r.lane[3] = one;  // (an output component not written: (0, 0, 0, 1)'s)
        if (!branches) {
            for (const VpInsn& in : insns_) instruction(in);
        } else if (blocks_nest()) {
            if (!loops_.empty()) count_steps();
            region(0, insns_.size(), {}, false);
        } else {
            as_switch();
        }
        return position();
    }

    // Whether an instruction may branch, and whether it always does: by its condition alone (rsx_program.hpp: `cond`).
    static bool may_branch(const VpInsn& in) { return in.sca_op == kScaBra && in.cond != 0; }
    static bool always_branches(const VpInsn& in) { return may_branch(in) && in.cond == 7; }
    // The condition of a branch, once its instruction has run: a bool.
    uint32_t taken(const VpInsn& in) { return test(in.cond, in.cond_swizzle, 8, cc_[in.cond_reg1 ? 1 : 0]).holds[0]; }

    // A loop ends by the program's own test, which turns on numbers the game sends (a bone's index, a constant). The RSX stops
    // a vertex program after so many instructions, whatever its test says. Vulkan promises no such end: one vertex with a
    // number that is none there held the GPU until the driver reset it, and the device was lost. So each turn is counted.
    static constexpr int32_t kMostSteps = 65535;
    void count_steps() {
        steps_ = m.local(i32);
        m.emit(OpStore, {steps_, m.constant_int(0)});
    }
    // At a loop's turn, `length` instructions after the last: whether the program may run on (a bool).
    uint32_t steps_left(size_t length) {
        const uint32_t steps = m.op(OpIAdd, i32, {m.op(OpLoad, i32, {steps_}), m.constant_int(static_cast<int32_t>(length))});
        m.emit(OpStore, {steps_, steps});
        return m.op(OpSLessThan, b, {steps, m.constant_int(kMostSteps)});
    }

    // A program whose branches are ifs and loops, one in another (as a compiler makes them), is written as those: a branch
    // forward skips what lies between, one back closes a loop, one to just past the loop it is in leaves it.
    struct Loop {
        size_t start = SIZE_MAX, end = SIZE_MAX;  // its first instruction, and the one past its branch back
        uint32_t exit = 0;                        // the block after it
    };
    bool blocks_nest() {
        loops_.clear();
        for (size_t i = 0; i < insns_.size(); ++i) {
            if (insns_[i].last != (i + 1 == insns_.size())) return false;
            if (may_branch(insns_[i]) && insns_[i].branch_target <= i && !loops_.emplace(insns_[i].branch_target, i).second) return false;
        }
        return !may_branch(insns_.back()) && region(0, insns_.size(), {}, true);
    }
    // Instructions [from, to) in `loop` (none by default); `only_look`: whether they can be written so, nothing written.
    bool region(size_t from, size_t to, const Loop& loop, bool only_look) {
        for (size_t i = from; i < to;) {
            const VpInsn& in = insns_[i];
            if (const auto l = loops_.find(i); l != loops_.end() && loop.start != i) {
                const size_t back = l->second;
                if (back >= to) return false;
                Loop inner{i, back + 1, 0};
                if (only_look) {
                    if (!region(i, back, inner, true)) return false;
                } else {
                    inner.exit = m.id();
                    const uint32_t header = m.id(), body = m.id(), again = m.id();
                    flush();
                    const Module::Memo before = m.memo();
                    m.emit(OpBranch, {header});
                    m.label(header);
                    m.emit(OpLoopMerge, {inner.exit, again, kLoopControlNone});
                    m.emit(OpBranch, {body});
                    m.label(body);
                    forget();
                    region(i, back, inner, false);
                    instruction(insns_[back]);
                    const uint32_t repeats = always_branches(insns_[back]) ? 0 : taken(insns_[back]);
                    flush();
                    m.emit(OpBranch, {again});
                    m.label(again);
                    const uint32_t may = steps_left(back + 1 - i);
                    m.emit(OpBranchConditional, {repeats ? m.op(OpLogicalAnd, b, {repeats, may}) : may, header, inner.exit});
                    m.label(inner.exit);
                    m.set_memo(before);
                    forget();
                }
                i = back + 1;
                continue;
            }
            if (!may_branch(in)) {
                if (!only_look) instruction(in);
                ++i;
                continue;
            }
            const size_t target = in.branch_target;
            if (always_branches(in) || target <= i) return false;
            const bool leaves = target == loop.end;
            if (!leaves && target > to) return false;
            if (only_look) {
                if (!leaves && !region(i + 1, target, loop, true)) return false;
                i = leaves ? i + 1 : target;
                continue;
            }
            instruction(in);
            const uint32_t skips = taken(in), after = m.id(), inside = m.id();
            flush();
            m.emit(OpSelectionMerge, {after, kSelectionControlNone});
            if (leaves) {
                m.emit(OpBranchConditional, {skips, inside, after});
                m.label(inside);
                m.emit(OpBranch, {loop.exit});
                m.label(after);  // (reached from this block alone: what is known stays so)
                ++i;
            } else {
                const Module::Memo before = m.memo();
                m.emit(OpBranchConditional, {skips, after, inside});
                m.label(inside);
                region(i + 1, target, loop, false);
                flush();
                m.emit(OpBranch, {after});
                m.label(after);
                m.set_memo(before);
                forget();
                i = target;
            }
        }
        return true;
    }

    // Any other program with branches runs as a loop round a switch on its instruction's number.
    void as_switch() {
        const uint32_t pc = m.local(i32), done = m.local(b);
        flush();
        m.emit(OpStore, {pc, m.constant_int(0)});
        m.emit(OpStore, {done, m.constant_bool(false)});
        count_steps();
        const Module::Memo before = m.memo();
        const uint32_t header = m.id(), body = m.id(), select_merge = m.id(), continue_block = m.id(), merge = m.id();
        m.emit(OpBranch, {header});
        m.label(header);
        m.emit(OpLoopMerge, {merge, continue_block, kLoopControlNone});
        m.emit(OpBranch, {body});
        m.label(body);
        const uint32_t pc_now = m.op(OpLoad, i32, {pc});
        std::vector<uint32_t> cases;
        std::vector<uint32_t> switch_operands{pc_now, select_merge};
        for (size_t i = 0; i < insns_.size(); ++i) {
            cases.push_back(m.id());
            switch_operands.push_back(static_cast<uint32_t>(i));
            switch_operands.push_back(cases.back());
        }
        m.emit(OpSelectionMerge, {select_merge, kSelectionControlNone});
        m.emit(OpSwitch, switch_operands);
        for (size_t i = 0; i < insns_.size(); ++i) {
            m.label(cases[i]);
            m.set_memo(before);
            forget();
            const VpInsn& in = insns_[i];
            instruction(in);
            const uint32_t next = m.constant_int(static_cast<int32_t>(i + 1));
            uint32_t target = next;
            if (may_branch(in)) {
                const uint32_t jump = m.constant_int(static_cast<int32_t>(in.branch_target));
                target = always_branches(in) ? jump : m.op(OpSelect, i32, {taken(in), jump, next});
            }
            flush();
            m.emit(OpStore, {pc, target});
            if (in.last && in.sca_op != kScaBra) m.emit(OpStore, {done, m.constant_bool(true)});
            m.emit(OpBranch, {select_merge});
        }
        m.label(select_merge);
        m.emit(OpBranch, {continue_block});
        m.label(continue_block);
        const uint32_t finished = m.op(OpLoad, b, {done}), may = steps_left(1);
        m.emit(OpBranchConditional, {m.op(OpLogicalAnd, b, {m.op(OpLogicalNot, b, {finished}), may}), header, merge});
        m.label(merge);
        m.set_memo(before);
        forget();
    }

    // The position, through the viewport's conversion.
    uint32_t position() {
        const Lanes p = read(out_[0]);
        const uint32_t ptr = m.type_pointer(kStoragePushConstant, vec4);
        const Lanes xy = lanes_of(load4(m.op(OpAccessChain, ptr, {push_, m.constant_int(0)})));
        const Lanes z = lanes_of(load4(m.op(OpAccessChain, ptr, {push_, m.constant_int(1)})));
        const uint32_t pw = scalar(p[3]);
        const auto part = [&](const Lane& v, const Lane& scale, const Lane& offset) {
            return op(OpFAdd, 1, {op(OpFMul, 1, {scalar(v), scalar(scale)}), op(OpFMul, 1, {pw, scalar(offset)})});
        };
        // A wider picture than the game's (the renderer's widescreen): the game's 3D is drawn wider by its own
        // projection, its 2D narrowed back by clip_z.z (1 less the factor: 0 leaves it) into the middle. 2D: w 1
        // (within 0.001), or every vertex where clip_z.w is 2 or more (the renderer's word for the draw); but a corner of
        // the picture stays one where clip_z.w is 1 or 3 (a quad over the whole picture, stretched to the edges). Where the
        // pipeline says the picture is never wider (wide_), all of it goes.
        uint32_t cx = part(p[0], xy[0], xy[2]);
        const uint32_t cy = part(p[1], xy[1], xy[3]);
        {
            const uint32_t less = scalar(z[2]), corners = scalar(z[3]);
            const uint32_t edge = m.constant_float(0.999f);
            const uint32_t at_corner = m.op(OpLogicalAnd, b, {m.op(OpFOrdGreaterThanEqual, b, {m.ext(f32, GlslFAbs, {cx}), edge}),
                                                              m.op(OpFOrdGreaterThanEqual, b, {m.ext(f32, GlslFAbs, {cy}), edge})});
            const uint32_t flat = m.op(OpFOrdGreaterThan, b, {corners, m.constant_float(1.5f)});
            const uint32_t stretch = m.op(OpLogicalOr, b, {m.op(OpLogicalAnd, b, {m.op(OpFOrdGreaterThan, b, {corners, m.constant_float(0.5f)}),
                                                                                m.op(OpFOrdLessThan, b, {corners, m.constant_float(1.5f)})}),
                                                           m.op(OpFOrdGreaterThan, b, {corners, m.constant_float(2.5f)})});
            const uint32_t three_d = m.op(OpLogicalAnd, b, {m.op(OpFOrdGreaterThan, b, {m.ext(f32, GlslFAbs, {m.op(OpFSub, f32, {pw, one.id})}), m.constant_float(1e-3f)}),
                                                            m.op(OpLogicalNot, b, {flat})});
            const uint32_t kept = m.op(OpLogicalOr, b, {three_d, m.op(OpLogicalAnd, b, {at_corner, stretch})});
            cx = op(OpSelect, 1, {m.op(OpLogicalOr, b, {m.op(OpLogicalNot, b, {wide_}), kept}), cx, m.op(OpFSub, f32, {cx, m.op(OpFMul, f32, {cx, less})})});
        }
        return m.op(OpCompositeConstruct, vec4, {cx, cy, part(p[2], z[0], z[1]), pw});
    }

    Operand source(const VpInsn& in, unsigned k) {
        const VpSource& s = in.src[k];
        Lanes from{};
        switch (s.type) {
        case VpRegister::temp: from = read(temps_[s.temp & 31]); break;
        case VpRegister::input: from = lanes_of(load4(attributes_[in.input])); break;
        case VpRegister::constant: {
            uint32_t index = m.constant_int(static_cast<int32_t>(in.constant));
            if (in.index_const) {
                const uint32_t offset = read_address(address_[in.addr_reg1 ? 1 : 0])[in.addr_swizzle].id;
                // Held to the 468 constants, as the RSX's own fetch is: past them, Vulkan without robust access reads
                // whatever lies there (or faults the device).
                index = m.ext(i32, GlslSClamp, {m.op(OpIAdd, i32, {index, offset}), m.constant_int(0), m.constant_int(static_cast<int32_t>(kVertexConstants) - 1)});
            }
            const uint32_t ptr = m.type_pointer(kStorageUniform, vec4);
            from = lanes_of(load4(m.op(OpAccessChain, ptr, {constants_, m.constant_int(0), index})));
            break;
        }
        default: refuse("a source of register type 0");
        }
        Operand o{{}, s.abs, s.negate};
        for (size_t p = 0; p < 4; ++p) o.lane[p] = from[s.swizzle[p]];
        return o;
    }

    // The vector unit's result, for the components of its mask.
    Lanes vector_unit(const VpInsn& in) {
        const auto same = [](uint32_t value_) { const Lane l{value_}; return Lanes{l, l, l, l}; };
        const auto two = [&](unsigned first, unsigned second, Result kind, auto f) {
            const std::array<Operand, 2> o{source(in, first), source(in, second)};
            return each(in.vec_mask, o, kind, [&](const std::array<uint32_t, 3>& v, size_t n) { return f(v[0], v[1], n); });
        };
        const auto alone = [&](Result kind, auto f) {
            const std::array<Operand, 1> o{source(in, 0)};
            return each(in.vec_mask, o, kind, [&](const std::array<uint32_t, 3>& v, size_t n) { return f(v[0], n); });
        };
        const auto comparison = [&](uint16_t compare) {
            return two(0, 1, Result::flag, [&](uint32_t a, uint32_t c, size_t n) { return set_if(compare, a, c, n); });
        };
        switch (in.vec_op) {
        case kVecMov: {
            const Operand a = source(in, 0);
            if (!a.abs && !a.negate) return a.lane;
            return alone(Result::among, [](uint32_t v, size_t) { return v; });
        }
        case kVecMul: return two(0, 1, Result::any, [&](uint32_t a, uint32_t c, size_t n) { return op(OpFMul, n, {a, c}); });
        case kVecAdd: return two(0, 2, Result::any, [&](uint32_t a, uint32_t c, size_t n) { return op(OpFAdd, n, {a, c}); });  // (its second source is in slot 2)
        case kVecMad: {
            const std::array<Operand, 3> o{source(in, 0), source(in, 1), source(in, 2)};
            return each(in.vec_mask, o, Result::any, [&](const std::array<uint32_t, 3>& v, size_t n) { return op(OpFAdd, n, {op(OpFMul, n, {v[0], v[1]}), v[2]}); });
        }
        case kVecDp3: return same(dot({source(in, 0), source(in, 1)}, 3));
        case kVecDp4: return same(dot({source(in, 0), source(in, 1)}, 4));
        case kVecDph: {
            const Operand a = source(in, 0), c = source(in, 1);
            return same(op(OpFAdd, 1, {dot(a, c, 3), value(c, std::span(c.lane).subspan(3))}));
        }
        case kVecMin: return two(0, 1, Result::among, [&](uint32_t a, uint32_t c, size_t n) { return glsl(GlslFMin, n, {a, c}); });
        case kVecMax: return two(0, 1, Result::among, [&](uint32_t a, uint32_t c, size_t n) { return glsl(GlslFMax, n, {a, c}); });
        case kVecSlt: return comparison(OpFOrdLessThan);
        case kVecSge: return comparison(OpFOrdGreaterThanEqual);
        case kVecSgt: return comparison(OpFOrdGreaterThan);
        case kVecSle: return comparison(OpFOrdLessThanEqual);
        case kVecSeq: return comparison(OpFOrdEqual);
        case kVecSne: return comparison(OpFUnordNotEqual);
        case kVecFlr:
        case kVecArl: return alone(Result::among, [&](uint32_t a, size_t n) { return glsl(GlslFloor, n, {a}); });
        case kVecFrc: return alone(Result::any, [&](uint32_t a, size_t n) { return op(OpFSub, n, {a, glsl(GlslFloor, n, {a})}); });
        default: refuse("an unexpected vector operation");
        }
    }

    void instruction(const VpInsn& in) {
        // Both units read their sources before either writes.
        const bool vec = in.vec_op != kVecNop, sca = in.sca_op != kScaNop && in.sca_op != kScaBra;
        Lanes vector{}, repeated{};
        if (vec) {
            vector = vector_unit(in);
            if (in.saturate) saturate(vector, in.vec_mask);
        }
        if (sca) {
            const Operand o = source(in, 2);
            const uint32_t s = value(o, 1);
            uint32_t r = 0;
            switch (in.sca_op) {
            case kScaMov: r = s; break;
            case kScaRcp: r = op(OpFDiv, 1, {one.id, s}); break;
            case kScaRsq: r = glsl(GlslInverseSqrt, 1, {glsl(GlslFAbs, 1, {s})}); break;
            case kScaEx2: r = glsl(GlslExp2, 1, {s}); break;
            case kScaLg2: r = glsl(GlslLog2, 1, {glsl(GlslFAbs, 1, {s})}); break;
            default: refuse("an unexpected scalar operation");
            }
            repeated = {Lane{r}, Lane{r}, Lane{r}, Lane{r}};
            if (in.saturate) saturate(repeated, in.sca_mask);
        }
        // The condition codes' test on the writes, and their update. *Stated choice: with both units at work the vector unit's
        // result sets them (in the game's two such instructions the vector half writes nothing else).*
        Condition where;
        if (in.cond_test) where = test(in.cond, in.cond_swizzle, (vec ? in.vec_mask : 0) | (sca ? in.sca_mask : 0), cc_[in.cond_reg1 ? 1 : 0]);
        if (vec) {
            if (in.vec_op == kVecArl) {
                // The address register: whole numbers, in the components of the mask.
                Register& r = address_[in.addr_reg1 ? 1 : 0];
                Lanes now = read_address(r);
                for (size_t p = 0; p < 4; ++p)
                    if (in.vec_mask & (8u >> p)) now[p] = {m.op(OpConvertFToS, i32, {scalar(vector[p])})};
                r.lane = now, r.changed = true;
            } else {
                if (in.vec_result && in.dest != kNoOutput) write(out_[in.dest], vector, in.vec_mask, where);
                if (in.vec_temp != 0x3F) write(temps_[in.vec_temp & 31], vector, in.vec_mask, where);
            }
        }
        if (sca) {
            if (in.sca_result) {
                if (in.dest != kNoOutput) write(out_[in.dest], repeated, in.sca_mask, where);
            } else {
                write(temps_[in.sca_temp & 31], repeated, in.sca_mask, where);
            }
        }
        if (in.cond_update && (vec || sca)) write(cc_[in.cond_reg1 ? 1 : 0], vec ? vector : repeated, vec ? in.vec_mask : in.sca_mask);
    }

    Variant variant_;
    std::vector<VpInsn> insns_;
    std::map<size_t, size_t> loops_;  // each loop's first instruction, and its branch back
    uint32_t steps_ = 0;              // the instructions its loops have run (kMostSteps)
    uint32_t inputs_ = 0, outputs_ = 0, clip_planes_ = 0;
    unsigned constants_low_ = ~0u, constants_high_ = 0;
    bool constants_indexed_ = false;
    uint32_t clip_distance_ = 0, wide_ = 0, wrap_var_ = 0;
    std::array<uint32_t, 6> clip_modes_{};  // the clip form's specialisation constants, one a plane
    std::array<uint32_t, 16> attributes_{};
    std::array<uint32_t, 17> output_vars_{};
    std::array<Register, 32> temps_{};
    std::array<Register, 17> out_{};
    std::array<Register, 2> cc_{}, address_{};
    uint32_t constants_ = 0, push_ = 0, position_ = 0, point_size_ = 0;
    uint32_t constants_before_ = 0;            // the motion form's: the last frame's constants
    std::array<uint32_t, 2> motion_vars_{};    // ...and its two positions, this frame's and the last's
    std::vector<uint32_t> interface_;
};

// ---------------------------------------------------------------- fragment programs

class FragmentTranslator : Common {
public:
    FragmentTranslator(const CgProgram& p, const Variant& variant) : p_(p), variant_(variant), insns_(decode_fp(p.microcode)) {}

    Translation run() {
        Translation out;
        // The header: the colour from H0 rather than R0; a depth written; a kill.
        const bool from_h0 = (p_.header[4] & 0xff) != 0;
        if (p_.header[5] != 0) refuse(std::format("its header asks for a depth written or a pixel killed ({:#x})", p_.header[5]));
        const uint32_t centroid = p_.header[4] >> 16;
        if (centroid) refuse(std::format("its header asks for centroid sampling of texture coordinates {:#x}", centroid));
        // Its texture units' kinds, from its parameters.
        std::map<unsigned, uint32_t> sampler_type;
        for (const CgParameter& c : p_.parameters)
            if (c.variability == kUniformVariability && c.resource >= 0x800 && c.resource <= 0x80f) sampler_type[c.resource - 0x800] = c.type;

        // What the program uses, checked; and the registers it writes in each view, to refuse a value crossing between them.
        uint32_t no_perspective = 0, perspective = 0;
        for (size_t i = 0; i < insns_.size(); ++i) {
            const FpInsn& in = insns_[i];
            if (in.branch) refuse(std::format("instruction {}: flow control", i));
            static const std::set<unsigned> kOps{kFpNop, kFpMov, kFpMul, kFpAdd, kFpMad, kFpDp3, kFpDp4, kFpMin, kFpMax, kFpFrc, kFpFlr, kFpRcp, kFpRsq,
                                                 kFpEx2, kFpLg2, kFpTex, kFpDiv, kFpDivsq, kFpNrm, kFpFenct, kFpFencb, kFpSlt, kFpSge, kFpSgt, kFpSle, kFpSeq, kFpSne};
            if (!kOps.contains(in.op)) refuse(std::format("instruction {}: the operation {}", i, fp_name(in.op) ? fp_name(in.op) : "?"));
            if (in.precision == 3) refuse(std::format("instruction {}: the precision s0.8", i));
            if (in.scale == 4) refuse(std::format("instruction {}: result scale 4", i));
            if (in.op == kFpNrm && (in.mask & 1)) refuse(std::format("instruction {}: NRM writing w", i));
            const unsigned reads = sources(in.op);
            for (unsigned k = 0; k < reads; ++k)
                if (in.src[k].type == FpRegister::input) {
                    if (in.input == 0 || in.input > 13) refuse(std::format("instruction {}: input register {}", i, in.input));
                    inputs_ |= 1u << in.input;
                    (in.no_perspective ? no_perspective : perspective) |= 1u << in.input;
                } else if (in.src[k].type == FpRegister::unknown) {
                    refuse(std::format("instruction {}: a source of register type 3", i));
                }
            if (in.op == kFpTex) {
                const auto it = sampler_type.find(in.tex_unit);
                if (it == sampler_type.end()) refuse(std::format("instruction {}: texture unit {}, which no parameter names", i, in.tex_unit));
                if (it->second != 0x42a && it->second != 0x42d) refuse(std::format("texture unit {} is of Cg type {:#x}", in.tex_unit, it->second));
                textures_ |= 1u << in.tex_unit;
                if (it->second == 0x42d) cubes_ |= 1u << in.tex_unit;
            }
        }
        if (variant_.cube_textures) cubes_ = *variant_.cube_textures & textures_;
        if (no_perspective & perspective) refuse(std::format("inputs {:#x} are read with and without perspective", no_perspective & perspective));
        check_views();
        const bool wraps = goes_round();
        if (variant_.wrap && !wraps) refuse("a form round a cylinder of a program that doesn't just look a 2D texture up by TEXCOORD1");

        // The interface.
        static constexpr unsigned kLocation[14] = {0, 1, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        for (unsigned n = 1; n < 14; ++n)
            if (inputs_ & (1u << n)) {
                input_vars_[n] = m.variable(kStorageInput, vec4);
                m.decorate(input_vars_[n], kDecorationLocation, {kLocation[n]});
                // (Flat, a colour isn't interpolated at all: with or without perspective is moot.)
                const auto interpolation = [&](uint32_t var) {
                    if (variant_.flat && (n == 1 || n == 2)) m.decorate(var, kDecorationFlat);
                    else if (no_perspective & (1u << n)) m.decorate(var, kDecorationNoPerspective);
                };
                interpolation(input_vars_[n]);
                interface_.push_back(input_vars_[n]);
                // Two-sided: the back colour, BFC0 or BFC1 (the vertex program's outputs 3 and 4), read on back faces.
                if (variant_.two_sided && (n == 1 || n == 2)) {
                    back_vars_[n] = m.variable(kStorageInput, vec4);
                    m.decorate(back_vars_[n], kDecorationLocation, {n + 2});
                    interpolation(back_vars_[n]);
                    interface_.push_back(back_vars_[n]);
                }
            }
        if (variant_.wrap) {
            wrap_var_ = m.variable(kStorageInput, floats(2));
            m.decorate(wrap_var_, kDecorationLocation, {kWrapLocation});
            if (no_perspective & (1u << kTexCoord1Input)) m.decorate(wrap_var_, kDecorationNoPerspective);
            interface_.push_back(wrap_var_);
        }
        if (variant_.two_sided && (inputs_ & 6)) {
            front_facing_ = m.variable(kStorageInput, b);
            m.decorate(front_facing_, kDecorationBuiltIn, {kBuiltInFrontFacing});
            interface_.push_back(front_facing_);
        }
        size_t slots = 0;
        for (const FpInsn& in : insns_) slots += in.has_constant;
        if (slots) {
            const uint32_t array = m.type_array(vec4, static_cast<uint32_t>(slots));
            m.decorate(array, kDecorationArrayStride, {16});
            const uint32_t block = m.type_struct({array});
            m.decorate(block, kDecorationBlock);
            m.decorate_member(block, 0, kDecorationOffset, {0});
            constants_ = m.variable(kStorageUniform, block);
            m.decorate(constants_, kDecorationDescriptorSet, {0});
            m.decorate(constants_, kDecorationBinding, {1});
        }
        for (unsigned u = 0; u < 16; ++u)
            if (textures_ & (1u << u)) {
                const uint32_t type = m.type_sampled_image(m.type_image((cubes_ & (1u << u)) ? kDimCube : kDim2D));
                samplers_[u] = m.variable(kStorageUniformConstant, type);
                sampler_types_[u] = type;
                m.decorate(samplers_[u], kDecorationDescriptorSet, {1});
                m.decorate(samplers_[u], kDecorationBinding, {u});
            }
        // The alpha test's push constants, after the vertex program's 32 bytes.
        {
            const uint32_t push = m.type_struct({vec4, vec4});
            m.decorate(push, kDecorationBlock);
            m.decorate_member(push, 0, kDecorationOffset, {32});
            m.decorate_member(push, 1, kDecorationOffset, {48});
            push_ = m.variable(kStoragePushConstant, push);
        }
        // The colour targets its registers are (location 0 always; 1 to 3 where R2, R3, R4, or H4, H6, H8, are written), and
        // the output: target 0's alone, the only one the renderer draws to (it stops at a draw to others). The game's
        // programs use those registers as temporaries, whose values were given out as three more colours.
        outputs_ = 1;
        for (unsigned t = 1; t < 4; ++t)
            if (from_h0 ? written_h_.contains(2 * t + 2) : written_r_.contains(t + 1)) outputs_ |= 1u << t;
        colour_var_ = m.variable(kStorageOutput, vec4);
        m.decorate(colour_var_, kDecorationLocation, {0});
        interface_.push_back(colour_var_);

        const uint32_t fn = m.begin_function(m.type_void(), m.type_function(m.type_void()));
        m.label(m.id());
        const Lanes nothing{zero, zero, zero, zero};
        for (Register* r : {&cc_, &r_[0], &h_[0]}) r->lane = nothing, r->known = true;
        for (auto* file : {&r_, &h_})
            for (auto& [number_, r] : *file) r.lane = nothing, r.known = true;
        // The colours it reads: two-sided, COL0 and COL1 as the face drawn has them, chosen once.
        for (unsigned n = 1; n < 14; ++n)
            if (input_vars_[n]) inputs_read_[n] = lanes_of(load4(input_vars_[n]));
        if (front_facing_) {
            const uint32_t front = m.load(b, front_facing_);
            const uint32_t where = m.op(OpCompositeConstruct, bools(4), {front, front, front, front});
            for (unsigned n = 1; n <= 2; ++n)
                if (back_vars_[n]) inputs_read_[n] = lanes_of(op(OpSelect, 4, {where, load4(input_vars_[n]), load4(back_vars_[n])}));
        }
        size_t slot = 0, at = 0;
        for (const FpInsn& in : insns_) {
            at += 16;
            if (in.has_constant) {
                out.constant_slots.push_back(static_cast<uint32_t>(at));
                at += 16;
            }
            instruction(in, in.has_constant ? slot++ : 0);
        }
        // The colour: R0, or H0 when the header says.
        const Lanes colour = from_h0 ? read(h_[0]) : read(r_[0]);
        Operand alpha{colour};
        round(alpha, 1);
        alpha_test(scalar(alpha.lane[3]));
        m.emit(OpStore, {colour_var_, gather(colour)});
        m.emit(OpReturn, {});
        m.end_function();
        m.entry_point(kExecutionFragment, fn, "main", interface_);
        m.execution_mode(fn, kModeOriginUpperLeft);

        out.spirv = m.words();
        out.inputs = inputs_;
        out.outputs = outputs_;
        out.textures = textures_;
        out.cube_textures = cubes_;
        out.wraps = wraps;
        return out;
    }

private:
    static unsigned sources(unsigned op) {
        switch (op) {
        case kFpNop: case kFpFenct: case kFpFencb: return 0;
        case kFpMov: case kFpFrc: case kFpFlr: case kFpRcp: case kFpRsq: case kFpEx2: case kFpLg2: case kFpTex: case kFpNrm: return 1;
        case kFpMad: return 3;
        default: return 2;
        }
    }
    static bool self_move(const FpInsn& in) {
        const FpSource& s = in.src[0];
        return in.op == kFpMov && s.type == FpRegister::temp && s.half == in.out_half && s.index == in.out && !s.abs && !s.negate &&
               s.swizzle == std::array<uint8_t, 4>{0, 1, 2, 3} && !in.saturate && in.scale == 0 && !in.cond_write && in.cond == 7 && in.precision == 0;
    }
    // The positions of source k the result's written components depend on (bit 0 for x).
    unsigned positions(const FpInsn& in, unsigned k) const {
        const unsigned written = in.no_dest && !in.cond_write ? 0 : in.mask;  // x = 8
        if (!written) return 0;
        switch (in.op) {
        case kFpDp3: case kFpNrm: return 0x7;
        case kFpDp4: return 0xf;
        case kFpRcp: case kFpRsq: case kFpEx2: case kFpLg2: return 0x1;
        case kFpTex: return (cubes_ & (1u << in.tex_unit)) ? 0x7 : 0x3;
        case kFpDiv: case kFpDivsq:
            if (k == 1) return 0x1;
            break;
        default: break;
        }
        unsigned all = 0;
        for (unsigned c = 0; c < 4; ++c)
            if (written & (8u >> c)) all |= 1u << c;
        return all;
    }
    // Whether TEXCOORD1's first component is used, and only as a 2D texture's first coordinate, as it is.
    bool goes_round() const {
        bool found = false;
        for (const FpInsn& in : insns_)
            for (unsigned k = 0; k < sources(in.op); ++k) {
                const FpSource& s = in.src[k];
                if (s.type != FpRegister::input || in.input != kTexCoord1Input) continue;
                for (unsigned position = 0; position < 4; ++position) {
                    if (!(positions(in, k) & (1u << position)) || s.swizzle[position] != 0) continue;
                    if (in.op != kFpTex || (cubes_ & (1u << in.tex_unit)) || position != 0 || s.abs || s.negate) return false;
                    found = true;
                }
            }
        return found;
    }
    // The shared register file, as the two views see it: Rn's components x, y, z, w are its four quarters; H2n's x and y share
    // the first quarter and its z and w the second, H2n+1's the third and fourth. For each quarter, which view wrote it last;
    // a read of a quarter the other view wrote last is a value crossing between them, and refused. (A register moved to
    // itself in place is the same bits in either view, and is no crossing.)
    void check_views() {
        std::map<unsigned, std::array<char, 4>> last;  // by R register: 'R', 'H' or 0 for each quarter
        const auto quarters_r = [](unsigned component) { return component; };
        const auto quarters_h = [](unsigned h, unsigned component) { return (h % 2) * 2 + component / 2; };
        for (size_t i = 0; i < insns_.size(); ++i) {
            const FpInsn& in = insns_[i];
            if (self_move(in)) continue;
            for (unsigned k = 0; k < sources(in.op); ++k) {
                const FpSource& s = in.src[k];
                if (s.type != FpRegister::temp) continue;
                const unsigned reg = s.half ? s.index / 2 : s.index;
                (s.half ? h_ : r_).try_emplace(s.index);
                const unsigned needed = positions(in, k);
                for (unsigned position = 0; position < 4; ++position) {
                    if (!(needed & (1u << position))) continue;
                    const uint8_t c = s.swizzle[position];
                    const unsigned q = s.half ? quarters_h(s.index, c) : quarters_r(c);
                    const char writer = last[reg][q];
                    if (writer && writer != (s.half ? 'H' : 'R'))
                        refuse(std::format("instruction {} reads {}{}.{}, last written as {}", i, s.half ? "H" : "R", s.index, "xyzw"[c], writer == 'H' ? "H" : "R"));
                }
            }
            if (!in.no_dest) {
                const unsigned reg = in.out_half ? in.out / 2 : in.out;
                (in.out_half ? h_ : r_).try_emplace(in.out);
                (in.out_half ? written_h_ : written_r_).insert(in.out);
                for (unsigned c = 0; c < 4; ++c)
                    if (in.mask & (8u >> c)) last[reg][in.out_half ? quarters_h(in.out, c) : quarters_r(c)] = in.out_half ? 'H' : 'R';
            }
        }
    }

    Register& temp(bool half_view, unsigned index) { return (half_view ? h_ : r_).at(index); }

    Operand source(const FpInsn& in, unsigned k, size_t slot) {
        const FpSource& s = in.src[k];
        Lanes from{};
        switch (s.type) {
        case FpRegister::temp: from = read(temp(s.half, s.index)); break;
        case FpRegister::input: from = inputs_read_[in.input]; break;
        case FpRegister::constant: {
            const uint32_t ptr = m.type_pointer(kStorageUniform, vec4);
            from = lanes_of(load4(m.op(OpAccessChain, ptr, {constants_, m.constant_int(0), m.constant_int(static_cast<int32_t>(slot))})));
            break;
        }
        default: refuse("a source of register type 3");
        }
        Operand o{{}, s.abs, s.negate};
        for (size_t p = 0; p < 4; ++p) o.lane[p] = from[s.swizzle[p]];
        return o;
    }

    void instruction(const FpInsn& in, size_t slot) {
        if (in.op == kFpNop || in.op == kFpFenct || in.op == kFpFencb) return;  // *the fences order the RSX's work, and have no value: a stated reading*
        if (self_move(in)) return;
        const unsigned mask = in.mask;
        if (!mask || (in.no_dest && !in.cond_write)) return;  // (it writes nothing)
        const auto same = [](uint32_t value_) { const Lane l{value_}; return Lanes{l, l, l, l}; };
        const auto two = [&](Result kind, auto f) {
            const std::array<Operand, 2> o{source(in, 0, slot), source(in, 1, slot)};
            return each(mask, o, kind, [&](const std::array<uint32_t, 3>& v, size_t n) { return f(v[0], v[1], n); });
        };
        const auto alone = [&](Result kind, auto f) {
            const std::array<Operand, 1> o{source(in, 0, slot)};
            return each(mask, o, kind, [&](const std::array<uint32_t, 3>& v, size_t n) { return f(v[0], n); });
        };
        // A source of an operation that makes a small difference a large one: fp16's rounding shows there, and is made there
        // (FLR and FRC step, a comparison turns, 1/x, 1/sqrt(x) and log2(x) run off at 0, a texture's place may be a step
        // of a curve). Everywhere else it is left out: one part in 2048 of a colour, of which an 8-bit surface keeps one in 255.
        const auto rounded = [&](unsigned k, unsigned which) {
            Operand o = source(in, k, slot);
            round(o, which);
            return o;
        };
        const auto comparison = [&](uint16_t compare) {
            const std::array<Operand, 2> o{rounded(0, mask), rounded(1, mask)};
            return each(mask, o, Result::flag, [&](const std::array<uint32_t, 3>& v, size_t n) { return set_if(compare, v[0], v[1], n); });
        };
        const auto stepped = [&](Result kind, auto f) {
            const std::array<Operand, 1> o{rounded(0, mask)};
            return each(mask, o, kind, [&](const std::array<uint32_t, 3>& v, size_t n) { return f(v[0], n); });
        };
        const auto first = [&](unsigned k) { return value(source(in, k, slot), 1); };  // (a source's first component)
        const auto first_rounded = [&](unsigned k) { return value(rounded(k, 8), 1); };
        Lanes r{};
        switch (in.op) {
        case kFpMov: {
            const Operand a = source(in, 0, slot);
            r = a.abs || a.negate ? alone(Result::among, [](uint32_t v, size_t) { return v; }) : a.lane;
            break;
        }
        case kFpMul: r = two(Result::any, [&](uint32_t a, uint32_t c, size_t n) { return op(OpFMul, n, {a, c}); }); break;
        case kFpAdd: r = two(Result::any, [&](uint32_t a, uint32_t c, size_t n) { return op(OpFAdd, n, {a, c}); }); break;
        case kFpMad: {
            const std::array<Operand, 3> o{source(in, 0, slot), source(in, 1, slot), source(in, 2, slot)};
            r = each(mask, o, Result::any, [&](const std::array<uint32_t, 3>& v, size_t n) { return op(OpFAdd, n, {op(OpFMul, n, {v[0], v[1]}), v[2]}); });
            break;
        }
        case kFpDp3: r = same(dot({source(in, 0, slot), source(in, 1, slot)}, 3)); break;
        case kFpDp4: r = same(dot({source(in, 0, slot), source(in, 1, slot)}, 4)); break;
        case kFpMin: r = two(Result::among, [&](uint32_t a, uint32_t c, size_t n) { return glsl(GlslFMin, n, {a, c}); }); break;
        case kFpMax: r = two(Result::among, [&](uint32_t a, uint32_t c, size_t n) { return glsl(GlslFMax, n, {a, c}); }); break;
        case kFpSlt: r = comparison(OpFOrdLessThan); break;
        case kFpSge: r = comparison(OpFOrdGreaterThanEqual); break;
        case kFpSgt: r = comparison(OpFOrdGreaterThan); break;
        case kFpSle: r = comparison(OpFOrdLessThanEqual); break;
        case kFpSeq: r = comparison(OpFOrdEqual); break;
        case kFpSne: r = comparison(OpFUnordNotEqual); break;
        case kFpFrc: r = stepped(Result::any, [&](uint32_t a, size_t n) { return op(OpFSub, n, {a, glsl(GlslFloor, n, {a})}); }); break;
        case kFpFlr: r = stepped(Result::among, [&](uint32_t a, size_t n) { return glsl(GlslFloor, n, {a}); }); break;
        case kFpRcp: r = same(op(OpFDiv, 1, {one.id, first_rounded(0)})); break;
        case kFpRsq: r = same(glsl(GlslInverseSqrt, 1, {glsl(GlslFAbs, 1, {first_rounded(0)})})); break;
        case kFpEx2: r = same(glsl(GlslExp2, 1, {first(0)})); break;
        case kFpLg2: r = same(glsl(GlslLog2, 1, {glsl(GlslFAbs, 1, {first_rounded(0)})})); break;  // (of |x|, as the vertex unit's)
        // DIV and DIVSQ divide by their second source's first component (or its square root), as a scalar: the game computes
        // a length with DP3 into one component and then divides a vector by it (DP3R R1.x, R2, R2; DIVSQR R3.xyz, R2, R1).
        case kFpDiv:
        case kFpDivsq: {
            const Operand a = source(in, 0, slot);
            // (By the reciprocal square root, a multiplication: what a GPU makes a square root and a division from, with two
            // reciprocals more, each rounding again.)
            const bool root = in.op == kFpDivsq;
            const uint32_t divisor = root ? glsl(GlslInverseSqrt, 1, {glsl(GlslFAbs, 1, {first_rounded(1)})}) : first_rounded(1);
            r = each(mask, std::span(&a, 1), Result::any, [&](const std::array<uint32_t, 3>& v, size_t n) {
                const std::array<Lane, 4> repeated{Lane{divisor}, Lane{divisor}, Lane{divisor}, Lane{divisor}};
                return op(root ? OpFMul : OpFDiv, n, {v[0], gather(std::span(repeated).first(n))});
            });
            break;
        }
        case kFpNrm: r = lanes_of(glsl(GlslNormalize, 3, {value(source(in, 0, slot), 3)})), r[3] = zero; break;
        case kFpTex: {
            const uint32_t sampler = m.load(sampler_types_[in.tex_unit], samplers_[in.tex_unit]);
            const bool cube = cubes_ & (1u << in.tex_unit);
            const FpSource& place = in.src[0];
            if (variant_.wrap && place.type == FpRegister::input && in.input == kTexCoord1Input && place.swizzle[0] == 0) {
                r = lanes_of(sample_round(sampler, source(in, 0, slot)));
                break;
            }
            r = lanes_of(op(OpImageSampleImplicitLod, 4, {sampler, value(rounded(0, cube ? 14 : 12), cube ? 3 : 2)}));
            break;
        }
        default: refuse("an unexpected operation");
        }
        // The result's scale, its saturation, then its precision. *Fixed point (s1.10) is taken as a clamp to [-2, 2 - 1/1024]
        // and a rounding to 1/1024: a stated reading, to be compared with the console's picture.*
        static constexpr float kScale[] = {1, 2, 4, 8, 1, 0.5f, 0.25f, 0.125f};
        const auto every = [](const Lane&) { return true; };
        if (in.scale) change(r, mask, every, [&](uint32_t v, size_t n) { return op(OpFMul, n, {v, numbers(kScale[in.scale], n)}); });
        if (in.saturate) saturate(r, mask);
        if (in.precision == 2) {
            change(r, mask, [&](const Lane& l) { return !unit(l); },
                   [&](uint32_t v, size_t n) { return glsl(GlslFClamp, n, {v, numbers(-2.0f, n), numbers(2.0f - 1.0f / 1024.0f, n)}); });
            change(r, mask, every, [&](uint32_t v, size_t n) {
                const uint32_t fixed = op(OpFMul, n, {glsl(GlslRound, n, {op(OpFMul, n, {v, numbers(1024.0f, n)})}), numbers(1.0f / 1024, n)});
                halves_.insert(fixed);  // (at most eleven bits of whole 1024ths: an fp16 number as it is)
                return fixed;
            });
        }
        // fp16: noted, and rounded where it shows (above, and the alpha test). What can grow past 65504 from small numbers is
        // infinite from there on, as on the console.
        if (in.precision == 1 || in.out_half) {
            const bool grows = in.op == kFpRcp || in.op == kFpRsq || in.op == kFpEx2 || in.op == kFpDiv || in.op == kFpDivsq;
            if (grows) change(r, mask, [&](const Lane& l) { return !half(l) && !unit(l); }, [&](uint32_t v, size_t n) { return bounded(v, v, n); });
            for (size_t p = 0; p < 4; ++p)
                if (mask & (8u >> p)) r[p].loose = !half(r[p]);
        }
        // (`write` tests the condition codes as they were: its test is made before they are written below.)
        if (!in.no_dest) write(temp(in.out_half, in.out), r, mask, test(in.cond, in.cond_swizzle, mask, cc_));
        if (in.cond_write) write(cc_, r, mask);
    }

    // A 2D texture looked up by a first coordinate that goes round a cylinder: 0 and 1 are one place, and a triangle takes
    // the short way between its vertices, over that place or not. The vertices give the coordinate's fraction a, k (1 where a
    // is in the upper half, 0 where it isn't) and k * a. Interpolated, a is right for a triangle that doesn't go over 0, and
    // a - k, the upper half's vertices put below 0, for one that does: a triangle spanning less than half a turn never needs
    // more, as it can't go over both 0 and 1/2. Which it is follows from the vertices alone: the upper ones' mean fraction
    // less the lower ones', weighted as the pixel is, is under 1/2 where every pair's is and over 1/2 where every pair's is.
    // That is (k * a) / k - (a - k * a) / (1 - k) < 1/2, here multiplied out. So every pixel of a triangle says the same,
    // whatever its shape on the screen or its perspective (a choice by the smaller derivative doesn't: a long thin
    // triangle's wrong way can be the flatter one). With all vertices in one half, k is 0 or 1 and the ways are the same.
    // The gradients are taken before the choice, of values that are smooth over the whole triangle, and are the chosen way's.
    // The coordinate is given as its fraction again: what lies past the texture's edge is its other side, whatever the
    // sampler does there.
    uint32_t sample_round(uint32_t sampler, const Operand& place) {
        const uint32_t side = sized(m.load(floats(2), wrap_var_), 2);
        const uint32_t a = scalar(place.lane[0]), k = scalar(Lane{side, 0}), ka = scalar(Lane{side, 1});
        const uint32_t apart = op(OpFSub, 1, {ka, op(OpFMul, 1, {a, k})});
        const uint32_t half_turn = op(OpFMul, 1, {op(OpFMul, 1, {k, op(OpFSub, 1, {one.id, k})}), m.constant_float(0.5f)});
        const uint32_t straight = m.op(OpFOrdLessThan, b, {apart, half_turn});
        const uint32_t u = op(OpFSub, 1, {a, op(OpSelect, 1, {straight, zero.id, k})});
        const uint32_t part = op(OpFSub, 1, {u, glsl(GlslFloor, 1, {u})});
        const std::array<Lane, 2> at{Lane{part}, place.lane[1]};
        const std::array<Lane, 3> smooth{place.lane[0], Lane{side, 0}, place.lane[1]};
        const uint32_t moving = gather(smooth);
        const auto gradient = [&](uint16_t direction) {
            const uint32_t d = op(direction, 3, {moving});
            const uint32_t da = scalar(Lane{d, 0}), dk = scalar(Lane{d, 1});
            const std::array<Lane, 2> both{Lane{op(OpFSub, 1, {da, op(OpSelect, 1, {straight, zero.id, dk})})}, Lane{d, 2}};
            return gather(both);
        };
        const uint32_t coordinates = gather(at), dx = gradient(OpDPdx), dy = gradient(OpDPdy);
        return op(OpImageSampleExplicitLod, 4, {sampler, coordinates, kImageOperandsGrad, dx, dy});
    }

    // The alpha test, on colour 0's alpha (the RSX's is fixed function; here the renderer's push constants describe it, so
    // one translation serves with the test on and off): {reference, scale, -, -} and {less, equal, greater, -}, each 1 if
    // a value on that side of the reference passes. With a scale, the alpha is first clamped to [0, 1] and rounded to that
    // many steps, as an 8-bit surface would hold it (*a stated choice: the test on the value as stored*). A failing
    // fragment is discarded. With the test off, all three pass; and a pipeline made for draws with it off says so by the
    // specialisation constant, when nothing of it is left: a program that may discard keeps a GPU from testing and
    // writing depth before it runs.
    void alpha_test(uint32_t a) {
        const uint32_t ptr = m.type_pointer(kStoragePushConstant, vec4);
        const uint32_t tested = m.spec_constant_bool(kAlphaTestSpecialisation, true);
        const uint32_t test_block = m.id(), kill = m.id(), passed = m.id(), merge = m.id();
        const Module::Memo before = m.memo();
        m.emit(OpSelectionMerge, {merge, kSelectionControlNone});
        m.emit(OpBranchConditional, {tested, test_block, merge});
        m.label(test_block);
        const Lanes p0 = lanes_of(load4(m.op(OpAccessChain, ptr, {push_, m.constant_int(0)})));
        const Lanes p1 = lanes_of(load4(m.op(OpAccessChain, ptr, {push_, m.constant_int(1)})));
        const uint32_t reference = scalar(p0[0]), scale = scalar(p0[1]);
        const uint32_t stored = m.ext(f32, GlslRound, {m.op(OpFMul, f32, {m.ext(f32, GlslFClamp, {a, zero.id, one.id}), scale})});
        const uint32_t compared = m.op(OpSelect, f32, {m.op(OpFOrdGreaterThan, b, {scale, zero.id}), stored, a});
        const uint32_t middle = m.constant_float(0.5f);
        const auto fails = [&](Op compare, unsigned i) {
            return m.op(OpLogicalAnd, b, {m.op(compare, b, {compared, reference}), m.op(OpFOrdLessThan, b, {scalar(p1[i]), middle})});
        };
        const uint32_t killed = m.op(OpLogicalOr, b, {m.op(OpLogicalOr, b, {fails(OpFOrdLessThan, 0), fails(OpFOrdEqual, 1)}), fails(OpFOrdGreaterThan, 2)});
        m.emit(OpSelectionMerge, {passed, kSelectionControlNone});
        m.emit(OpBranchConditional, {killed, kill, passed});
        m.label(kill);
        m.emit(OpKill, {});
        m.label(passed);
        m.emit(OpBranch, {merge});
        m.label(merge);
        m.set_memo(before);
    }

    const CgProgram& p_;
    Variant variant_;
    std::vector<FpInsn> insns_;
    uint32_t inputs_ = 0, outputs_ = 0, textures_ = 0, cubes_ = 0, constants_ = 0, push_ = 0;
    std::set<unsigned> written_r_, written_h_;
    std::map<unsigned, Register> r_, h_;  // those the program uses
    Register cc_;
    std::array<uint32_t, 16> input_vars_{}, samplers_{}, sampler_types_{};
    std::array<uint32_t, 3> back_vars_{};  // the two-sided form's: BFC0 and BFC1
    std::array<Lanes, 16> inputs_read_{};
    uint32_t front_facing_ = 0, colour_var_ = 0, wrap_var_ = 0;
    std::vector<uint32_t> interface_;
};

}  // namespace

std::expected<Translation, std::string> translate(const CgProgram& program, const Variant& variant) {
    try {
        if (variant.wrap && (variant.flat || variant.two_sided || variant.clip || variant.motion)) refuse("a form round a cylinder that is another one too");
        if (program.vertex) {
            if (variant.flat || variant.two_sided) refuse("a flat or two-sided form of a vertex program");
            if (variant.cube_textures) refuse("a texture dimension override of a vertex program");
            if (variant.points && (variant.clip || variant.motion || variant.wrap)) refuse("a form for points that is another one too");
            if (variant.motion && variant.clip) refuse("a motion form of a vertex program with clip distances");
            return VertexTranslator(program, variant).run();
        }
        if (variant.clip || variant.motion || variant.points) refuse("a clip, motion or points form of a fragment program");
        return FragmentTranslator(program, variant).run();
    } catch (const Failure& f) {
        return std::unexpected(std::format("the {} program at {:#x}: {}", program.vertex ? "vertex" : "fragment", program.address, f.why));
    }
}

uint64_t program_key(const CgProgram& program) {
    std::vector<uint8_t> bytes = program.microcode;
    if (!program.vertex) {
        size_t at = 0;
        for (const FpInsn& in : decode_fp(program.microcode)) {
            at += 16;
            if (in.has_constant) {
                std::fill(bytes.begin() + static_cast<ptrdiff_t>(at), bytes.begin() + static_cast<ptrdiff_t>(at + 16), uint8_t{0});
                at += 16;
            }
        }
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (const uint8_t c : bytes) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

}  // namespace qilin::rsx
