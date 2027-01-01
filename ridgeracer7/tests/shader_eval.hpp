// Running the RSX's programs on the CPU, two ways, for tests: the SPIR-V the translation writes (run_spirv, which knows
// the instructions spirv.hpp writes and refuses any other), and the microcode itself as the translation reads it
// (run_vertex, run_fragment: written apart from the translation, a whole vec4 at a time in the program's own order, with
// nothing left out). The same inputs must give the same bits. Never part of the game.
#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#include "rsx_program.hpp"
#include "spirv.hpp"

// (Each operation rounded as written: ARM64's compilers would join a product and a sum in one.)
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace shader_eval {

using Vec4 = std::array<float, 4>;

struct Inputs {
    std::array<Vec4, 32> at{};                    // a stage's inputs, by location
    bool front = true;                            // the face
    std::array<std::vector<Vec4>, 2> constants{};  // set 0's uniform blocks, by binding
    std::array<float, 16> push{};
    std::map<uint32_t, uint32_t> specialisation{};
    const Inputs *right = nullptr, *below = nullptr;  // the pixels beside it, for derivatives
};
struct Outputs {
    std::map<uint32_t, Vec4> at{};  // by location
    Vec4 position{};
    std::array<float, 6> clip{};
    float point_size = 0;
    bool killed = false;
    // Each lookup of a texture with its gradients given: the unit, the place, how it changes to the right and down.
    struct Lookup {
        uint32_t unit = 0;
        std::array<float, 2> at{}, dx{}, dy{};
    };
    std::vector<Lookup> lookups{};
    std::array<uint32_t, 4> watched{};
};

inline float to_half_and_back(float v) {
    const uint32_t bits = std::bit_cast<uint32_t>(v), sign = bits & 0x80000000u;
    if (std::isnan(v)) return v;
    const float a = std::fabs(v);
    if (a >= 65520.0f) return std::bit_cast<float>(sign | 0x7f800000u);
    // (Rounded to a multiple of its last place, to even: 2^-24 below 2^-14, else ten bits under its own first.)
    const int exponent = a < 0x1p-14f ? -24 : std::ilogb(a) - 10;
    const float r = std::ldexp(std::nearbyint(std::ldexp(a, -exponent)), exponent);
    return std::bit_cast<float>(std::bit_cast<uint32_t>(r) | sign);
}
// Texels: a smooth function of the place, another for each unit and for a cube.
inline Vec4 sample(uint32_t unit, bool cube, float x, float y, float z) {
    Vec4 t{};
    for (uint32_t c = 0; c < 4; ++c) {
        const float k = 0.7f + 0.31f * static_cast<float>(c) + 0.13f * static_cast<float>(unit);
        t[c] = 0.5f + 0.5f * std::sin(k * x + 1.7f * y * k + (cube ? 0.9f * z : 0.25f));
    }
    return t;
}
inline float inverse_root(float v) { return 1.0f / std::sqrt(v); }
inline float root_of_dot(const Vec4& v) { return inverse_root(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

// ---- The module

// (`watch`: an instruction's result, given back in `watched` as soon as it is known: what a derivative asks the pixel beside.)
inline Outputs run_spirv(const std::vector<uint32_t>& words, const Inputs& in, uint32_t watch = 0) {
    using namespace qilin::spirv;
    struct Type {
        uint16_t op = 0;
        uint32_t of = 0, count = 1, storage = 0;
    };
    struct Value {
        std::array<uint32_t, 4> w{};
        uint32_t variable = 0;               // a pointer's variable,
        std::array<uint32_t, 2> index{};     // the indices into it,
        uint32_t depth = 0;                  // and how many
    };
    const auto stop = [](const char* why, uint32_t what) {
        std::fprintf(stderr, "the SPIR-V evaluator: %s %u\n", why, what);
        std::exit(1);
    };
    std::vector<Type> types(words[3]);
    std::vector<Value> values(words[3]);
    std::vector<uint32_t> type_of(words[3]), storage_of(words[3]);
    std::map<uint32_t, std::map<uint32_t, uint32_t>> decorations;          // by id: a decoration's first operand
    std::map<uint32_t, std::map<uint32_t, uint32_t>> member_offsets;       // by struct
    std::map<uint32_t, std::array<uint32_t, 6 * 4>> memory;                 // function variables and outputs
    std::map<uint32_t, size_t> labels;
    size_t entry = 0;
    const auto f = [](uint32_t w) { return std::bit_cast<float>(w); };
    const auto u = [](float v) { return std::bit_cast<uint32_t>(v); };
    for (size_t at = 5; at < words.size(); at += words[at] >> 16) {
        const uint32_t* i = &words[at];
        const uint32_t n = i[0] >> 16;
        if (!n || at + n > words.size()) stop("a broken instruction at", static_cast<uint32_t>(at));
        switch (i[0] & 0xffff) {
        case OpDecorate: decorations[i[1]][i[2]] = n > 3 ? i[3] : 1; break;
        case OpMemberDecorate:
            if (i[3] == kDecorationOffset) member_offsets[i[1]][i[2]] = i[4];
            break;
        case OpTypeVoid: case OpTypeBool: case OpTypeFloat: case OpTypeInt: case OpTypeFunction: case OpTypeStruct: types[i[1]] = {static_cast<uint16_t>(i[0] & 0xffff), 0, 1, 0}; break;
        case OpTypeVector: types[i[1]] = {OpTypeVector, i[2], i[3], 0}; break;
        case OpTypeArray: types[i[1]] = {OpTypeArray, i[2], values[i[3]].w[0], 0}; break;
        case OpTypeImage: types[i[1]] = {OpTypeImage, i[3], 1, 0}; break;
        case OpTypeSampledImage: types[i[1]] = {OpTypeSampledImage, i[2], 1, 0}; break;
        case OpTypePointer: types[i[1]] = {OpTypePointer, i[3], 1, i[2]}; break;
        case OpConstantTrue: values[i[2]].w[0] = 1, type_of[i[2]] = i[1]; break;
        case OpConstantFalse: values[i[2]].w[0] = 0, type_of[i[2]] = i[1]; break;
        case OpConstant: values[i[2]].w[0] = i[3], type_of[i[2]] = i[1]; break;
        case OpSpecConstantTrue: case OpSpecConstantFalse: case OpSpecConstant: {
            const uint32_t id = decorations[i[2]][kDecorationSpecId];
            const auto given = in.specialisation.find(id);
            values[i[2]].w[0] = given != in.specialisation.end() ? given->second : (i[0] & 0xffff) == OpSpecConstant ? i[3] : (i[0] & 0xffff) == OpSpecConstantTrue;
            type_of[i[2]] = i[1];
            break;
        }
        case OpConstantComposite:
            for (uint32_t k = 3; k < n; ++k) values[i[2]].w[k - 3] = values[i[k]].w[0];
            type_of[i[2]] = i[1];
            break;
        case OpVariable: values[i[2]].variable = i[2], type_of[i[2]] = i[1], storage_of[i[2]] = i[3]; break;
        case OpLabel:
            labels[i[1]] = at;
            if (!entry) entry = at;
            break;
        default: break;
        }
    }
    const auto width = [&](uint32_t id) { return types[type_of[id]].op == OpTypeVector ? types[type_of[id]].count : 1; };
    Outputs out;
    uint64_t steps = 0;
    for (size_t at = entry;;) {
        if (++steps > 20'000'000) stop("a program without an end, at", static_cast<uint32_t>(at));
        const uint32_t* i = &words[at];
        const uint32_t n = i[0] >> 16, op = i[0] & 0xffff;
        size_t next = at + n;
        const auto store = [&](uint32_t pointer, const Value& v, uint32_t count) {
            const Value& p = values[pointer];
            for (uint32_t c = 0; c < count; ++c) memory[p.variable][(p.depth ? p.index[0] : 0) + c] = v.w[c];
        };
        if (op == OpLabel || op == OpVariable || op == OpSelectionMerge || op == OpLoopMerge) {
        } else if (op == OpStore) {
            store(i[1], values[i[2]], width(i[2]));
        } else if (op == OpBranch) {
            next = labels.at(i[1]);
        } else if (op == OpBranchConditional) {
            next = labels.at(values[i[1]].w[0] ? i[2] : i[3]);
        } else if (op == OpSwitch) {
            uint32_t to = i[2];
            for (uint32_t k = 3; k + 1 < n; k += 2)
                if (i[k] == values[i[1]].w[0]) to = i[k + 1];
            next = labels.at(to);
        } else if (op == OpKill) {
            out.killed = true;
            return out;
        } else if (op == OpReturn) {
            break;
        } else {
            Value r;
            const uint32_t count = types[i[1]].op == OpTypeVector ? types[i[1]].count : 1;
            const auto a = [&](uint32_t operand, uint32_t c) { return values[i[operand]].w[c]; };
            const auto fa = [&](uint32_t operand, uint32_t c) { return f(values[i[operand]].w[c]); };
            const auto each = [&](auto g) {
                for (uint32_t c = 0; c < count; ++c) r.w[c] = g(c);
            };
            switch (op) {
            case OpLoad: {
                const Value& p = values[i[3]];
                const uint32_t v = p.variable;
                const auto binding = [&] { return decorations[v][kDecorationBinding]; };
                switch (storage_of[v]) {
                case kStorageInput:
                    if (decorations[v].contains(kDecorationBuiltIn)) r.w[0] = in.front;
                    else each([&](uint32_t c) { return u(in.at[decorations[v][kDecorationLocation]][c]); });
                    break;
                case kStorageUniform: {
                    const auto& block = in.constants[binding()];
                    if (p.index[1] >= block.size()) stop("a constant past its block:", p.index[1]);
                    each([&](uint32_t c) { return u(block[p.index[1]][c]); });
                    break;
                }
                case kStoragePushConstant: {
                    const uint32_t offset = member_offsets[types[type_of[v]].of][p.index[0]] / 4;
                    each([&](uint32_t c) { return u(in.push[offset + c]); });
                    break;
                }
                case kStorageUniformConstant: r.w = {binding(), types[types[i[1]].of].of == kDimCube, 0, 0}; break;
                default: each([&](uint32_t c) { return memory[v][c]; });
                }
                break;
            }
            case OpAccessChain:
                r = values[i[3]];
                for (uint32_t k = 4; k < n; ++k) r.index[r.depth++] = a(k, 0);
                break;
            case OpVectorShuffle: {
                const uint32_t w = width(i[3]);
                each([&](uint32_t c) { return i[5 + c] < w ? a(3, i[5 + c]) : a(4, i[5 + c] - w); });
                break;
            }
            case OpCompositeConstruct: {
                if (n - 3 != count) stop("a construction from other than scalars, at", static_cast<uint32_t>(at));
                each([&](uint32_t c) { return a(3 + c, 0); });
                break;
            }
            case OpCompositeExtract: r.w[0] = a(3, i[4]); break;
            case OpImageSampleImplicitLod: {
                const Vec4 t = sample(a(3, 0), a(3, 1) != 0, fa(4, 0), fa(4, 1), fa(4, 2));
                each([&](uint32_t c) { return u(t[c]); });
                break;
            }
            case OpImageSampleExplicitLod: {
                if (n != 8 || i[5] != kImageOperandsGrad) stop("a lookup with operands", n > 5 ? i[5] : 0);
                out.lookups.push_back({a(3, 0), {fa(4, 0), fa(4, 1)}, {fa(6, 0), fa(6, 1)}, {fa(7, 0), fa(7, 1)}});
                const Vec4 t = sample(a(3, 0), a(3, 1) != 0, fa(4, 0), fa(4, 1), 0);
                each([&](uint32_t c) { return u(t[c]); });
                break;
            }
            case OpDPdx: case OpDPdy: {
                const Inputs* const beside = op == OpDPdx ? in.right : in.below;
                if (!beside) stop("a derivative with no pixel beside it, at", static_cast<uint32_t>(at));
                const std::array<uint32_t, 4> there = run_spirv(words, *beside, i[3]).watched;
                each([&](uint32_t c) { return u(f(there[c]) - fa(3, c)); });
                break;
            }
            case OpConvertFToS: each([&](uint32_t c) { return static_cast<uint32_t>(static_cast<int32_t>(fa(3, c))); }); break;
            case OpBitcast: each([&](uint32_t c) { return a(3, c); }); break;
            case OpShiftRightLogical: each([&](uint32_t c) { return a(3, c) >> a(4, c); }); break;
            case OpBitwiseAnd: each([&](uint32_t c) { return a(3, c) & a(4, c); }); break;
            case OpFNegate: each([&](uint32_t c) { return u(-fa(3, c)); }); break;
            case OpIAdd: each([&](uint32_t c) { return a(3, c) + a(4, c); }); break;
            case OpFAdd: each([&](uint32_t c) { return u(fa(3, c) + fa(4, c)); }); break;
            case OpFSub: each([&](uint32_t c) { return u(fa(3, c) - fa(4, c)); }); break;
            case OpFMul: each([&](uint32_t c) { return u(fa(3, c) * fa(4, c)); }); break;
            case OpFDiv: each([&](uint32_t c) { return u(fa(3, c) / fa(4, c)); }); break;
            case OpVectorTimesScalar: each([&](uint32_t c) { return u(fa(3, c) * fa(4, 0)); }); break;
            case OpDot: {
                float sum = fa(3, 0) * fa(4, 0);
                for (uint32_t c = 1; c < width(i[3]); ++c) sum += fa(3, c) * fa(4, c);
                r.w[0] = u(sum);
                break;
            }
            case OpLogicalOr: each([&](uint32_t c) { return a(3, c) | a(4, c); }); break;
            case OpLogicalAnd: each([&](uint32_t c) { return a(3, c) & a(4, c); }); break;
            case OpLogicalNot: each([&](uint32_t c) { return a(3, c) ^ 1u; }); break;
            case OpSelect: each([&](uint32_t c) { return a(3, c) ? a(4, c) : a(5, c); }); break;
            case OpIEqual: each([&](uint32_t c) { return uint32_t{a(3, c) == a(4, c)}; }); break;
            case OpSLessThan: each([&](uint32_t c) { return uint32_t{static_cast<int32_t>(a(3, c)) < static_cast<int32_t>(a(4, c))}; }); break;
            case OpFOrdEqual: each([&](uint32_t c) { return uint32_t{fa(3, c) == fa(4, c)}; }); break;
            case OpFUnordNotEqual: each([&](uint32_t c) { return uint32_t{fa(3, c) != fa(4, c)}; }); break;
            case OpFOrdLessThan: each([&](uint32_t c) { return uint32_t{fa(3, c) < fa(4, c)}; }); break;
            case OpFUnordGreaterThan: each([&](uint32_t c) { return uint32_t{!(fa(3, c) <= fa(4, c))}; }); break;
            case OpFOrdGreaterThan: each([&](uint32_t c) { return uint32_t{fa(3, c) > fa(4, c)}; }); break;
            case OpFOrdLessThanEqual: each([&](uint32_t c) { return uint32_t{fa(3, c) <= fa(4, c)}; }); break;
            case OpFOrdGreaterThanEqual: each([&](uint32_t c) { return uint32_t{fa(3, c) >= fa(4, c)}; }); break;
            case OpExtInst:
                switch (i[4]) {
                case GlslRound: case GlslRoundEven: each([&](uint32_t c) { return u(std::nearbyint(fa(5, c))); }); break;
                case GlslFAbs: each([&](uint32_t c) { return u(std::fabs(fa(5, c))); }); break;
                case GlslFloor: each([&](uint32_t c) { return u(std::floor(fa(5, c))); }); break;
                case GlslExp2: each([&](uint32_t c) { return u(std::exp2(fa(5, c))); }); break;
                case GlslLog2: each([&](uint32_t c) { return u(std::log2(fa(5, c))); }); break;
                case GlslSqrt: each([&](uint32_t c) { return u(std::sqrt(fa(5, c))); }); break;
                case GlslInverseSqrt: each([&](uint32_t c) { return u(inverse_root(fa(5, c))); }); break;
                case GlslFMin: each([&](uint32_t c) { return u(std::fmin(fa(5, c), fa(6, c))); }); break;
                case GlslFMax: each([&](uint32_t c) { return u(std::fmax(fa(5, c), fa(6, c))); }); break;
                case GlslFClamp: each([&](uint32_t c) { return u(std::fmin(std::fmax(fa(5, c), fa(6, c)), fa(7, c))); }); break;
                case GlslSClamp: {
                    const auto v = static_cast<int32_t>(a(5, 0)), low = static_cast<int32_t>(a(6, 0)), high = static_cast<int32_t>(a(7, 0));
                    r.w[0] = static_cast<uint32_t>(v < low ? low : v > high ? high : v);
                    break;
                }
                case GlslNormalize: {
                    const float k = root_of_dot({fa(5, 0), fa(5, 1), fa(5, 2), 0});
                    each([&](uint32_t c) { return u(fa(5, c) * k); });
                    break;
                }
                default: stop("GLSL.std.450's instruction", i[4]);
                }
                break;
            default: stop("the instruction", op);
            }
            values[i[2]] = r, type_of[i[2]] = i[1];
            if (watch && i[2] == watch) {
                out.watched = r.w;
                return out;
            }
        }
        at = next;
    }
    for (const auto& [variable, w] : memory) {
        if (storage_of[variable] != kStorageOutput) continue;
        const auto& said = decorations[variable];
        if (const auto location = said.find(kDecorationLocation); location != said.end()) out.at[location->second] = {f(w[0]), f(w[1]), f(w[2]), f(w[3])};
        else if (said.at(kDecorationBuiltIn) == kBuiltInPosition) out.position = {f(w[0]), f(w[1]), f(w[2]), f(w[3])};
        else if (said.at(kDecorationBuiltIn) == kBuiltInPointSize) out.point_size = f(w[0]);
        else
            for (uint32_t c = 0; c < 6; ++c) out.clip[c] = f(w[c]);
    }
    return out;
}

// ---- The microcode

// A condition (0 false to 7 true) on a value.
inline bool holds(unsigned condition, float v) {
    switch (condition) {
    case 0: return false;
    case 1: return v < 0;
    case 2: return v == 0;
    case 3: return v <= 0;
    case 4: return v > 0;
    case 5: return v != 0;
    case 6: return v >= 0;
    default: return true;
    }
}
template <class F>
Vec4 per_component(F f) {
    return {f(0u), f(1u), f(2u), f(3u)};
}
inline float saturated(float v) { return std::fmin(std::fmax(v, 0.0f), 1.0f); }
template <class Source>
Vec4 fetched(const Source& s, const Vec4& from) {
    return per_component([&](unsigned c) {
        float v = from[s.swizzle[c]];
        if (s.abs) v = std::fabs(v);
        return s.negate ? -v : v;
    });
}

// The outputs' registers after a vertex program, before the renderer's viewport (positions are o[0]).
inline std::array<Vec4, 17> run_vertex(const std::vector<qilin::rsx::VpInsn>& program, const Inputs& in, unsigned block = 0) {
    using namespace qilin::rsx;
    std::array<Vec4, 32> temps{};
    std::array<Vec4, 17> out;
    out.fill({0, 0, 0, 1});
    std::array<Vec4, 2> cc{};
    std::array<std::array<int32_t, 4>, 2> address{};
    uint64_t steps = 0;
    for (size_t pc = 0; ++steps < 100'000;) {
        const VpInsn& i = program[pc];
        const auto source = [&](unsigned k) {
            const VpSource& s = i.src[k];
            if (s.type == VpRegister::temp) return fetched(s, temps[s.temp & 31]);
            if (s.type == VpRegister::input) return fetched(s, in.at[i.input]);
            int64_t index = i.constant;
            if (i.index_const) index = std::min<int64_t>(std::max<int64_t>(index + address[i.addr_reg1][i.addr_swizzle], 0), 467);
            return fetched(s, in.constants[block][static_cast<size_t>(index)]);
        };
        Vec4 v{}, s{};
        const bool vec = i.vec_op != kVecNop, sca = i.sca_op != kScaNop && i.sca_op != kScaBra;
        if (vec) {
            const Vec4 a = source(0);
            const bool one = i.vec_op == kVecMov || i.vec_op == kVecArl || i.vec_op == kVecFlr || i.vec_op == kVecFrc;
            const Vec4 b = one ? Vec4{} : source(i.vec_op == kVecAdd ? 2 : 1);
            const float three = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
            const Vec4 c = i.vec_op == kVecMad ? source(2) : Vec4{};
            v = per_component([&](unsigned k) -> float {
                switch (i.vec_op) {
                case kVecMov: return a[k];
                case kVecMul: return a[k] * b[k];
                case kVecAdd: return a[k] + b[k];
                case kVecMad: { const float product = a[k] * b[k]; return product + c[k]; }
                case kVecDp3: return three;
                case kVecDph: return three + b[3];
                case kVecDp4: return three + a[3] * b[3];
                case kVecMin: return std::fmin(a[k], b[k]);
                case kVecMax: return std::fmax(a[k], b[k]);
                case kVecSlt: return a[k] < b[k];
                case kVecSge: return a[k] >= b[k];
                case kVecSgt: return a[k] > b[k];
                case kVecSle: return a[k] <= b[k];
                case kVecSeq: return a[k] == b[k];
                case kVecSne: return a[k] != b[k];
                case kVecFrc: return a[k] - std::floor(a[k]);
                default: return std::floor(a[k]);
                }
            });
            if (i.saturate) v = per_component([&](unsigned k) { return saturated(v[k]); });
        }
        if (sca) {
            const float x = source(2)[0];
            float r = x;
            if (i.sca_op == kScaRcp) r = 1.0f / x;
            else if (i.sca_op == kScaRsq) r = inverse_root(std::fabs(x));
            else if (i.sca_op == kScaEx2) r = std::exp2(x);
            else if (i.sca_op == kScaLg2) r = std::log2(std::fabs(x));
            if (i.saturate) r = saturated(r);
            s = {r, r, r, r};
        }
        const Vec4 codes = cc[i.cond_reg1];
        const auto write = [&](Vec4& to, const Vec4& value, unsigned mask, bool tested) {
            for (unsigned k = 0; k < 4; ++k)
                if ((mask & (8u >> k)) && (!tested || !i.cond_test || holds(i.cond, codes[i.cond_swizzle[k]]))) to[k] = value[k];
        };
        if (vec && i.vec_op == kVecArl) {
            for (unsigned k = 0; k < 4; ++k)
                if (i.vec_mask & (8u >> k)) address[i.addr_reg1][k] = static_cast<int32_t>(v[k]);
        } else if (vec) {
            if (i.vec_result && i.dest != 0x1f) write(out[i.dest], v, i.vec_mask, true);
            if (i.vec_temp != 0x3f) write(temps[i.vec_temp & 31], v, i.vec_mask, true);
        }
        if (sca && !i.sca_result) write(temps[i.sca_temp & 31], s, i.sca_mask, true);
        if (sca && i.sca_result && i.dest != 0x1f) write(out[i.dest], s, i.sca_mask, true);
        if (i.cond_update && (vec || sca)) write(cc[i.cond_reg1], vec ? v : s, vec ? i.vec_mask : i.sca_mask, false);
        if (i.sca_op == kScaBra && holds(i.cond, cc[i.cond_reg1][i.cond_swizzle[0]])) pc = i.branch_target;
        else if (i.last) return out;
        else ++pc;
    }
    std::fprintf(stderr, "the vertex evaluator: a program without an end\n");
    std::exit(1);
}

// The colour of a fragment program: R0, or H0 (`from_half`). `cubes`: the units that are cube maps. `tested`: the alpha the alpha test sees.
// The RSX rounds every result it keeps in fp16. Here, as in the translation, a number that it would have rounded is noted (`late`) and
// rounded where that shows: read by FLR, FRC, a comparison, a condition, RCP, RSQ, LG2 or a division as its divisor, a texture's place, and the alpha
// test. RCP, RSQ, EX2 and the divisions are infinite from 65520 on at once.
inline Vec4 run_fragment(const std::vector<qilin::rsx::FpInsn>& program, const Inputs& in, bool from_half, uint32_t cubes, float* tested = nullptr) {
    using namespace qilin::rsx;
    static constexpr unsigned kLocation[14] = {0, 1, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    using Late = std::array<bool, 4>;
    std::array<Vec4, 64> full{}, half{};
    std::array<Late, 64> full_late{}, half_late{};
    for (size_t k = 0; k < 64; ++k) full_late[k].fill(true), half_late[k].fill(true);  // (0 is an fp16 number)
    Vec4 cc{};
    Late cc_late{};
    size_t constant = 0;
    for (const FpInsn& i : program) {
        const size_t slot = constant;
        constant += i.has_constant;
        if (i.op == kFpNop || i.op == kFpFenct || i.op == kFpFencb) continue;
        const auto source = [&](unsigned k) {
            const FpSource& s = i.src[k];
            if (s.type == FpRegister::temp) return fetched(s, (s.half ? half : full)[s.index]);
            if (s.type == FpRegister::constant) return fetched(s, in.constants[1][slot]);
            const bool back = !in.front && i.input <= 2 && i.input >= 1;
            return fetched(s, in.at[kLocation[i.input] + (back ? 2 : 0)]);
        };
        const auto late = [&](unsigned k) {
            const FpSource& s = i.src[k];
            Late l{};
            if (s.type == FpRegister::temp)
                for (unsigned p = 0; p < 4; ++p) l[p] = (s.half ? half_late : full_late)[s.index][s.swizzle[p]];
            return l;
        };
        const bool compares = i.op == kFpSlt || i.op == kFpSge || i.op == kFpSgt || i.op == kFpSle || i.op == kFpSeq || i.op == kFpSne;
        const bool divides = i.op == kFpDiv || i.op == kFpDivsq, steps = i.op == kFpFlr || i.op == kFpFrc;
        const auto shown = [&](Vec4 v, unsigned k, bool rounds) {
            const Late l = rounds ? late(k) : Late{};
            for (unsigned p = 0; p < 4; ++p)
                if (l[p]) v[p] = to_half_and_back(v[p]);
            return v;
        };
        const Vec4 a = shown(source(0), 0, compares || steps || i.op == kFpRcp || i.op == kFpRsq || i.op == kFpLg2 || i.op == kFpTex);
        const bool one = i.op == kFpMov || i.op == kFpFrc || i.op == kFpFlr || i.op == kFpRcp || i.op == kFpRsq || i.op == kFpEx2 || i.op == kFpLg2 ||
                         i.op == kFpTex || i.op == kFpNrm;
        const Vec4 b = one ? Vec4{} : shown(source(1), 1, compares || divides);
        const Vec4 c = i.op == kFpMad ? source(2) : Vec4{};
        const float three = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        const Vec4 texel = i.op == kFpTex ? sample(i.tex_unit, (cubes >> i.tex_unit) & 1, a[0], a[1], (cubes >> i.tex_unit) & 1 ? a[2] : 0.0f) : Vec4{};
        Vec4 r = per_component([&](unsigned k) -> float {
            switch (i.op) {
            case kFpMov: return a[k];
            case kFpMul: return a[k] * b[k];
            case kFpAdd: return a[k] + b[k];
            case kFpMad: { const float product = a[k] * b[k]; return product + c[k]; }
            case kFpDp3: return three;
            case kFpDp4: return three + a[3] * b[3];
            case kFpMin: return std::fmin(a[k], b[k]);
            case kFpMax: return std::fmax(a[k], b[k]);
            case kFpSlt: return a[k] < b[k];
            case kFpSge: return a[k] >= b[k];
            case kFpSgt: return a[k] > b[k];
            case kFpSle: return a[k] <= b[k];
            case kFpSeq: return a[k] == b[k];
            case kFpSne: return a[k] != b[k];
            case kFpFrc: return a[k] - std::floor(a[k]);
            case kFpFlr: return std::floor(a[k]);
            case kFpRcp: return 1.0f / a[0];
            case kFpRsq: return inverse_root(std::fabs(a[0]));
            case kFpEx2: return std::exp2(a[0]);
            case kFpLg2: return std::log2(std::fabs(a[0]));
            case kFpDiv: return a[k] / b[0];
            case kFpDivsq: return a[k] * inverse_root(std::fabs(b[0]));
            case kFpNrm: return k < 3 ? a[k] * root_of_dot(a) : 0.0f;
            case kFpTex: return texel[k];
            default: std::fprintf(stderr, "the fragment evaluator: operation %#x\n", i.op); std::exit(1);
            }
        });
        static constexpr float kScale[] = {1, 2, 4, 8, 1, 0.5f, 0.25f, 0.125f};
        r = per_component([&](unsigned k) {
            float v = r[k] * kScale[i.scale];
            if (i.saturate) v = saturated(v);
            if (i.precision == 2) v = std::nearbyint(std::fmin(std::fmax(v, -2.0f), 2.0f - 1.0f / 1024.0f) * 1024.0f) * (1.0f / 1024.0f);
            const bool grows = divides || i.op == kFpRcp || i.op == kFpRsq || i.op == kFpEx2;
            return (i.precision == 1 || i.out_half) && grows && std::fabs(v) >= 65520.0f ? std::copysign(INFINITY, v) : v;
        });
        Late r_late{};
        if (i.precision || i.out_half || (compares && i.scale == 0)) r_late.fill(true);
        else if (i.scale == 0 && (i.op == kFpMov || i.op == kFpFlr)) r_late = late(0);
        else if (i.scale == 0 && (i.op == kFpMin || i.op == kFpMax))
            for (unsigned k = 0; k < 4; ++k) r_late[k] = late(0)[k] && late(1)[k];
        Vec4& to = (i.out_half ? half : full)[i.out];
        Late& to_late = (i.out_half ? half_late : full_late)[i.out];
        Vec4 codes = cc;
        for (unsigned k = 0; k < 4; ++k)
            if (cc_late[k]) codes[k] = to_half_and_back(codes[k]);
        for (unsigned k = 0; k < 4; ++k) {
            if (!(i.mask & (8u >> k))) continue;
            if (!i.no_dest && holds(i.cond, codes[i.cond_swizzle[k]])) to[k] = r[k];
            if (!i.no_dest && i.cond != 0) to_late[k] = r_late[k] && (i.cond == 7 || to_late[k]);
            if (i.cond_write) cc[k] = r[k], cc_late[k] = r_late[k];
        }
    }
    const Vec4& colour = (from_half ? half : full)[0];
    if (tested) *tested = (from_half ? half_late : full_late)[0][3] ? to_half_and_back(colour[3]) : colour[3];
    return colour;
}

// The same number, any NaN being any other's (and, with `ulps`, within that many units in the last place).
inline bool same(float a, float b, uint32_t ulps = 0) {
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
    if (a == b) return true;  // (0 and -0 too)
    if (!ulps || std::signbit(a) != std::signbit(b)) return false;
    const int64_t apart = int64_t{std::bit_cast<uint32_t>(a)} - int64_t{std::bit_cast<uint32_t>(b)};
    return apart <= int64_t{ulps} && apart >= -int64_t{ulps};
}

}  // namespace shader_eval
