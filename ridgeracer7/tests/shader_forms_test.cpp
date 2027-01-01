// The translated programs' other forms for draw state (rsx_spirv.hpp's Variant), on synthetic programs built field by
// field from the documented layout: what each form declares that the plain one doesn't. No game files; the modules are
// given to spirv-val where the game is (tools/check/validate_shaders.py) and here only read back. Then what they compute:
// programs made at random, run on the CPU (shader_eval.hpp), must give what their microcode does. With
// RR7_FORMS_OUT=<folder> set, each module is also written there as a .spv file, for spirv-val by hand.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <utility>
#include <string>
#include <vector>

#include "rsx_program.hpp"
#include "rsx_spirv.hpp"
#include "shader_eval.hpp"
#include "texture_forms.hpp"

namespace {

using namespace qilin::rsx;

int failures = 0;
#define CHECK(x)                                                                 \
    do {                                                                         \
        if (!(x)) {                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(v >> s));
}

// A module's instructions: each as its words (opcode and count first).
std::vector<std::vector<uint32_t>> instructions(const std::vector<uint32_t>& spirv) {
    std::vector<std::vector<uint32_t>> out;
    for (size_t at = 5; at < spirv.size();) {
        const uint32_t count = spirv[at] >> 16;
        if (count == 0 || at + count > spirv.size()) break;
        out.emplace_back(spirv.begin() + static_cast<std::ptrdiff_t>(at), spirv.begin() + static_cast<std::ptrdiff_t>(at + count));
        at += count;
    }
    return out;
}
// The ids decorated with `decoration` (OpDecorate, 71), and those given a location (30) of `location`.
std::vector<uint32_t> decorated(const std::vector<uint32_t>& spirv, uint32_t decoration) {
    std::vector<uint32_t> ids;
    for (const auto& in : instructions(spirv))
        if ((in[0] & 0xffff) == 71 && in.size() >= 3 && in[2] == decoration) ids.push_back(in[1]);
    return ids;
}
uint32_t at_location(const std::vector<uint32_t>& spirv, uint32_t location) {
    for (const auto& in : instructions(spirv))
        if ((in[0] & 0xffff) == 71 && in.size() >= 4 && in[2] == 30 && in[3] == location) return in[1];
    return 0;
}
bool has(const std::vector<uint32_t>& ids, uint32_t id) {
    for (const uint32_t i : ids)
        if (i == id) return true;
    return false;
}

void write_out(const char* name, const std::vector<uint32_t>& spirv) {
    const char* folder = std::getenv("RR7_FORMS_OUT");
    if (!folder) return;
    const std::string path = std::string(folder) + "/" + name + ".spv";
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(spirv.data(), 4, spirv.size(), f);
        std::fclose(f);
    }
}

// MOV R0, f[COL0] (or COL1, or TEX0), the end: a fragment program that reads one input.
CgProgram fragment_reading(uint32_t input, uint32_t op = kFpMov, uint32_t unit = 0) {
    const auto source = [](uint32_t type, uint32_t index, uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
        return type | (index << 2) | (x << 9) | (y << 11) | (z << 13) | (w << 15);
    };
    CgProgram fp;
    fp.header = {2, 0, 0, 1u << input, 0, 0, 0};
    const uint32_t words[] = {(op << 24) | (unit << 17) | (input << 13) | (0xfu << 9) | 1u, source(1, 0, 0, 1, 2, 3) | (7u << 18) | (0xe4u << 21), 0, 0};
    for (const uint32_t v : words) put_be32(fp.microcode, (v << 16) | (v >> 16));
    return fp;
}

void test_texture_dimensions() {
    CgProgram fp = fragment_reading(4, kFpTex, 1);
    fp.parameters.emplace_back().type = 0x42a;  // Cg sampler2D
    fp.parameters.back().resource = 0x801;      // texture unit 1
    fp.parameters.back().variability = 0x1006;  // uniform
    const auto plain = translate(fp);
    const auto cube = translate(fp, Variant{.cube_textures = 2});
    CHECK(plain && cube);
    if (!plain || !cube) return;
    CHECK(plain->textures == 2 && plain->cube_textures == 0);
    CHECK(cube->textures == 2 && cube->cube_textures == 2);
    const auto sample_dimension = [](const Translation& shader) {
        for (const auto& in : instructions(shader.spirv))
            if ((in[0] & 0xffff) == 25 && in.size() >= 5) return in[3];  // OpTypeImage's Dim operand
        return 0u;
    };
    CHECK(sample_dimension(*plain) == 1);  // 2D
    CHECK(sample_dimension(*cube) == 3);   // Cube
    write_out("fs_texture_2d", plain->spirv);
    write_out("fs_texture_cube", cube->spirv);
    fp.parameters.back().type = 0x42d;  // Cg samplerCube
    const auto back_to_2d = translate(fp, Variant{.cube_textures = 0});
    CHECK(back_to_2d && back_to_2d->cube_textures == 0 && sample_dimension(*back_to_2d) == 1);
}

// The form a draw takes for the kinds of its textures (texture_forms.hpp), whatever they are: issue 43 for one unit changed,
// and the draws no single change serves.
void test_texture_form_taken() {
    const uint32_t sampled = 0x1f, own = 0x4;
    std::vector<uint32_t> made;
    for (uint32_t u = 1; u < 0x20; u <<= 1) made.push_back(own ^ u);
    const auto has = [&](uint32_t cubes) { return std::ranges::find(made, cubes) != made.end(); };
    for (uint32_t bound = 0; bound < 0x20; ++bound) {
        const auto taken = rr7::texture_form(sampled, own, bound, has);
        CHECK(taken.has_value());
        if (!taken) continue;
        CHECK((*taken & ~bound) == 0);             // no 2D texture is sampled as a cube map
        CHECK(*taken == own || has(*taken));       // and the form is one there is
        if (bound == own || has(bound)) CHECK(*taken == bound);
    }
    CHECK(rr7::texture_form(sampled, own, 0x3, has) == 0u);  // (its own cube bound as 2D and two others as cubes)
    CHECK(rr7::texture_form(sampled, own, 0xc, has) == 0xcu);
    CHECK(rr7::texture_form(sampled, own, 0x1c, has) == 0xcu);
    // A program that can't sample the unit as a cube map (its form was refused): its own.
    CHECK(rr7::texture_form(1, 0, 1, [](uint32_t) { return false; }) == 0u);
    CHECK(!rr7::texture_form(3, 3, 0, [](uint32_t) { return false; }));
}

void test_flat() {
    // The flat form: COL0 (location 1) decorated Flat, and not without perspective; the plain form neither.
    const CgProgram fp = fragment_reading(1);
    const auto plain = translate(fp);
    const auto flat = translate(fp, Variant{.flat = true});
    CHECK(plain && flat);
    if (!plain || !flat) return;
    write_out("fs_col0", plain->spirv);
    write_out("fs_col0_flat", flat->spirv);
    CHECK(plain->inputs == 2 && flat->inputs == 2);
    CHECK(decorated(plain->spirv, 14).empty());
    const uint32_t col0 = at_location(flat->spirv, 1);
    CHECK(col0 != 0 && has(decorated(flat->spirv, 14), col0) && !has(decorated(flat->spirv, 13), col0));
    // A texture coordinate is never made flat.
    const auto tex = translate(fragment_reading(4), Variant{.flat = true});
    CHECK(tex && decorated(tex->spirv, 14).empty());
    // The form's number, for the shader table.
    CHECK(variant_number(Variant{.flat = true}) == 1 && variant_of(false, 1).flat && !variant_of(true, 1).flat);
}

// Whether the module has a built-in input of this number (OpDecorate BuiltIn, 11).
bool has_built_in(const std::vector<uint32_t>& spirv, uint32_t built_in) {
    for (const auto& in : instructions(spirv))
        if ((in[0] & 0xffff) == 71 && in.size() >= 4 && in[2] == 11 && in[3] == built_in) return true;
    return false;
}

// A vertex program of MOVs from v[0], one an instruction: to each output register given, with its mask (x = 8).
CgProgram vertex_writing(std::initializer_list<std::pair<uint32_t, uint32_t>> writes) {
    const uint32_t s0 = 2u | (0x1bu << 8);  // v[...], swizzle xyzw
    CgProgram vp;
    vp.vertex = true;
    vp.header = {2, 0, 1, 1, 0, 0};
    size_t i = 0;
    for (const auto& [dest, mask] : writes) {
        const bool last = ++i == writes.size();
        const uint32_t w[4] = {(1u << 30) | (0x3fu << 15) | (7u << 10) | (0x1bu << 2), (uint32_t{kVecMov} << 22) | (s0 >> 9), (s0 & 0x1ff) << 23,
                               (mask << 13) | (dest << 2) | (last ? 1u : 0u)};
        for (const uint32_t v : w) put_be32(vp.microcode, v);
    }
    return vp;
}

// MOV o[0], c[k] (c[A0.x + k] where `indexed`) for each read given, the last one the end: a vertex program reading constants.
CgProgram vertex_reading_constants(std::initializer_list<std::pair<uint32_t, bool>> reads) {
    const uint32_t s0 = 3u | (0x1bu << 8);  // c[...], swizzle xyzw
    CgProgram vp;
    vp.vertex = true;
    vp.header = {2, 0, 1, 1, 0, 0};
    size_t i = 0;
    for (const auto& [constant, indexed] : reads) {
        const bool last = ++i == reads.size();
        const uint32_t w[4] = {(1u << 30) | (0x3fu << 15) | (7u << 10) | (0x1bu << 2), (uint32_t{kVecMov} << 22) | (constant << 12) | (s0 >> 9), (s0 & 0x1ff) << 23,
                               (0xfu << 13) | (indexed ? 2u : 0u) | (last ? 1u : 0u)};
        for (const uint32_t v : w) put_be32(vp.microcode, v);
    }
    return vp;
}

void test_constants_read() {
    // The constants a vertex program reads, for the renderer to give it only those: [first, end), all 468 if any is indexed.
    const auto some = translate(vertex_reading_constants({{7, false}, {3, false}, {12, false}}));
    CHECK(some && some->constants_first == 3 && some->constants_end == 13);
    const auto last = translate(vertex_reading_constants({{467, false}}));
    CHECK(last && last->constants_first == 467 && last->constants_end == 468);
    const auto indexed = translate(vertex_reading_constants({{5, false}, {8, true}}));
    CHECK(indexed && indexed->constants_first == 0 && indexed->constants_end == 468);
    const auto none = translate(vertex_writing({{0, 0xf}}));
    CHECK(none && none->constants_first == 0 && none->constants_end == 0);
}

void test_two_sided() {
    // The two-sided form: the back colour at location 3 (BFC0) for COL0, 4 (BFC1) for COL1, and FrontFacing to choose.
    const auto plain = translate(fragment_reading(1));
    const auto two = translate(fragment_reading(1), Variant{.two_sided = true});
    const auto two1 = translate(fragment_reading(2), Variant{.two_sided = true});
    const auto both = translate(fragment_reading(1), Variant{.flat = true, .two_sided = true});
    CHECK(plain && two && two1 && both);
    if (!plain || !two || !two1 || !both) return;
    write_out("fs_col0_two_sided", two->spirv);
    write_out("fs_col0_flat_two_sided", both->spirv);
    CHECK(!has_built_in(plain->spirv, 17) && at_location(plain->spirv, 3) == 0);
    CHECK(has_built_in(two->spirv, 17) && at_location(two->spirv, 1) != 0 && at_location(two->spirv, 3) != 0 && at_location(two->spirv, 4) == 0);
    CHECK(has_built_in(two1->spirv, 17) && at_location(two1->spirv, 4) != 0 && at_location(two1->spirv, 3) == 0);
    // Both: front and back colours flat.
    const std::vector<uint32_t> flat = decorated(both->spirv, 14);
    CHECK(has(flat, at_location(both->spirv, 1)) && has(flat, at_location(both->spirv, 3)));
    // A program reading no colour: nothing to choose.
    const auto tex = translate(fragment_reading(4), Variant{.two_sided = true});
    CHECK(tex && !has_built_in(tex->spirv, 17));
    // A vertex program writing a colour and its back colour: outputs 1 and 3 (for a pipeline with the two-sided forms).
    const auto back = translate(vertex_writing({{0, 0xf}, {1, 0xf}, {3, 0xf}}));
    CHECK(back && back->outputs == 0xbu);
    if (back) write_out("vs_back", back->spirv);
    if (const auto tex0 = translate(fragment_reading(4))) write_out("fs_tex0", tex0->spirv);
    CHECK(variant_number(Variant{.flat = true, .two_sided = true}) == 3 && variant_of(false, 2).two_sided && !variant_of(false, 2).flat);
}

bool has_capability(const std::vector<uint32_t>& spirv, uint32_t capability) {
    for (const auto& in : instructions(spirv))
        if ((in[0] & 0xffff) == 17 && in.size() == 2 && in[1] == capability) return true;
    return false;
}

void test_clip() {
    // Plane 0's distance is FOGC's y, plane 5's PSZ's w: what the program writes of them is its clip planes.
    const CgProgram vp = vertex_writing({{0, 0xf}, {5, 0x4}, {6, 0x1}, {7, 0xf}});
    const auto plain = translate(vp);
    const auto clip = translate(vp, Variant{.clip = true});
    CHECK(plain && clip);
    if (!plain || !clip) return;
    write_out("vs_clip_plain", plain->spirv);
    write_out("vs_clip", clip->spirv);
    CHECK(plain->clip_planes == ((1u << 0) | (1u << 5)) && clip->clip_planes == plain->clip_planes);
    CHECK(translate(vertex_writing({{0, 0xf}, {5, 0x8}}))->clip_planes == 0);  // FOGC's x is the fog, no plane's
    CHECK(translate(vertex_writing({{0, 0xf}, {5, 0x3}}))->clip_planes == 0x6);
    // The clip form: ClipDistance (its capability and built-in), and a test for each plane as specialisation constants 0 to 5
    // (6, in every vertex program, says whether the picture may be wider than the game's).
    CHECK(!has_capability(plain->spirv, 32) && !has_built_in(plain->spirv, 3) && decorated(plain->spirv, 1).size() == 1);
    CHECK(has_capability(clip->spirv, 32) && has_built_in(clip->spirv, 3) && decorated(clip->spirv, 1).size() == 7);
    // Forms that don't apply are refused.
    CHECK(!translate(vp, Variant{.flat = true}) && !translate(fragment_reading(1), Variant{.clip = true}));
    CHECK(variant_number(Variant{.clip = true}) == 1 && variant_of(true, 1).clip && !variant_of(true, 2).clip && !variant_of(false, 1).clip);
}

void test_motion() {
    // The motion form (FSR 3's motion vectors): the program run on two blocks of constants, set 0 bindings 0 and 1, and both
    // positions at locations 0 and 1, the position built in too; no other output.
    const CgProgram vp = vertex_reading_constants({{3, false}, {7, false}});
    const auto plain = translate(vp);
    const auto motion = translate(vp, Variant{.motion = true});
    CHECK(plain && motion);
    if (!plain || !motion) return;
    write_out("vs_motion", motion->spirv);
    const std::vector<uint32_t> bindings = decorated(motion->spirv, 33);  // Binding
    CHECK(decorated(plain->spirv, 33).size() == 1 && bindings.size() == 2);
    CHECK(at_location(motion->spirv, 0) != 0 && at_location(motion->spirv, 1) != 0 && has_built_in(motion->spirv, 0));
    CHECK(motion->constants_first == plain->constants_first && motion->constants_end == plain->constants_end);
    // Not with clip distances, nor for a fragment program.
    CHECK(!translate(vp, Variant{.clip = true, .motion = true}) && !translate(fragment_reading(1), Variant{.motion = true}));
    CHECK(variant_number(Variant{.motion = true}) == 2 && variant_of(true, 2).motion && !variant_of(true, 1).motion && !variant_of(false, 2).motion);
}

// ---- What the programs compute

// Numbers that are the same everywhere.
struct Random {
    uint32_t state = 1;
    uint32_t below(uint32_t n) {
        state ^= state << 13, state ^= state >> 17, state ^= state << 5;
        return state % n;
    }
    bool one_in(uint32_t n) { return below(n) == 0; }
    // Small numbers, whole ones and zeros among them (what comparisons and branches turn on).
    float number() { return one_in(3) ? static_cast<float>(static_cast<int>(below(5)) - 2) : (static_cast<float>(below(4001)) - 2000.0f) / 1000.0f; }
};

// Every module the random programs below translate to, in one number: the compilers this is built with must agree on it.
uint64_t digest = 0xcbf29ce484222325ull;
void digest_module(const std::vector<uint32_t>& spirv) {
    for (const uint32_t word : spirv) digest = (digest ^ word) * 0x100000001b3ull;
}

// An instruction's words, from the fields decode_vp reads.
void encode(std::vector<uint8_t>& code, const VpInsn& in) {
    const auto raw = [](const VpSource& s) {
        return static_cast<uint32_t>(s.type) | s.temp << 2 | uint32_t{s.swizzle[0]} << 14 | uint32_t{s.swizzle[1]} << 12 | uint32_t{s.swizzle[2]} << 10 |
               uint32_t{s.swizzle[3]} << 8 | uint32_t{s.negate} << 16;
    };
    const uint32_t s0 = raw(in.src[0]), s1 = raw(in.src[1]), s2 = raw(in.src[2]);
    uint32_t w[4]{};
    w[0] = in.addr_swizzle | uint32_t{in.cond_swizzle[0]} << 8 | uint32_t{in.cond_swizzle[1]} << 6 | uint32_t{in.cond_swizzle[2]} << 4 | uint32_t{in.cond_swizzle[3]} << 2 |
           in.cond << 10 | uint32_t{in.cond_test} << 13 | uint32_t{in.cond_update} << 14 | in.vec_temp << 15 | uint32_t{in.src[0].abs} << 21 | uint32_t{in.src[1].abs} << 22 |
           uint32_t{in.src[2].abs} << 23 | uint32_t{in.addr_reg1} << 24 | uint32_t{in.cond_reg1} << 25 | uint32_t{in.saturate} << 26 | uint32_t{in.vec_result} << 30;
    w[1] = s0 >> 9 | in.input << 8 | in.constant << 12 | in.vec_op << 22 | in.sca_op << 27;
    w[2] = (s0 & 0x1ff) << 23 | s1 << 6;
    w[3] = uint32_t{in.last} | uint32_t{in.index_const} << 1 | in.dest << 2 | in.sca_temp << 7 | uint32_t{in.sca_result} << 12 | in.vec_mask << 13 | in.sca_mask << 17;
    if (in.sca_op == kScaBra) w[2] |= in.branch_target >> 3, w[3] |= (in.branch_target & 7) << 29;
    else w[2] |= s2 >> 11, w[3] |= (s2 & 0x7ff) << 21;
    for (const uint32_t v : w) put_be32(code, v);
}
void encode(std::vector<uint8_t>& code, const FpInsn& in) {
    const auto raw = [](const FpSource& s) {
        return static_cast<uint32_t>(s.type) | s.index << 2 | uint32_t{s.half} << 8 | uint32_t{s.swizzle[0]} << 9 | uint32_t{s.swizzle[1]} << 11 | uint32_t{s.swizzle[2]} << 13 |
               uint32_t{s.swizzle[3]} << 15 | uint32_t{s.negate} << 17;
    };
    const uint32_t mask = (in.mask & 8) >> 3 | (in.mask & 4) >> 1 | (in.mask & 2) << 1 | (in.mask & 1) << 3;
    const uint32_t w[4] = {uint32_t{in.end} | in.out << 1 | uint32_t{in.out_half} << 7 | uint32_t{in.cond_write} << 8 | mask << 9 | in.input << 13 | in.tex_unit << 17 |
                               in.precision << 22 | in.op << 24 | uint32_t{in.no_dest} << 30 | uint32_t{in.saturate} << 31,
                           raw(in.src[0]) | in.cond << 18 | uint32_t{in.cond_swizzle[0]} << 21 | uint32_t{in.cond_swizzle[1]} << 23 | uint32_t{in.cond_swizzle[2]} << 25 |
                               uint32_t{in.cond_swizzle[3]} << 27 | uint32_t{in.src[0].abs} << 29,
                           raw(in.src[1]) | uint32_t{in.src[1].abs} << 18 | in.scale << 28, raw(in.src[2]) | uint32_t{in.src[2].abs} << 18};
    for (const uint32_t v : w) put_be32(code, v << 16 | v >> 16);
    if (in.has_constant)
        for (const uint32_t v : in.constant) put_be32(code, v << 16 | v >> 16);
}
template <class Swizzle>
void any_swizzle(Random& random, Swizzle& swizzle) {
    const bool plain = random.one_in(2);
    for (uint32_t c = 0; c < 4; ++c) swizzle[c] = static_cast<uint8_t>(plain ? c : random.below(4));
}

// A vertex instruction at random: four registers, inputs 0 to 3, constants 0 to 7 (those the address register finds
// among 8 to 15 too), any output. `counter` and the second condition code are left alone, for the loops below.
constexpr uint32_t kCounter = 9;
VpInsn any_vertex(Random& random) {
    static constexpr uint32_t kVec[] = {kVecMov, kVecMul, kVecAdd, kVecMad, kVecDp3, kVecDph, kVecDp4, kVecMin, kVecMax, kVecSlt, kVecSge, kVecArl, kVecFrc,
                                        kVecFlr, kVecSeq, kVecSgt, kVecSle, kVecSne, kVecNop};
    static constexpr uint32_t kSca[] = {kScaMov, kScaRcp, kScaRsq, kScaEx2, kScaLg2, kScaNop, kScaNop, kScaNop};
    VpInsn in;
    in.vec_op = kVec[random.below(std::size(kVec))], in.sca_op = kSca[random.below(std::size(kSca))];
    in.input = random.below(4), in.constant = random.below(8), in.index_const = random.one_in(3), in.addr_swizzle = random.below(4);
    for (VpSource& s : in.src) {
        s.type = static_cast<VpRegister>(1 + random.below(3));
        s.temp = s.type == VpRegister::temp ? random.below(4) : 0;
        any_swizzle(random, s.swizzle);
        s.abs = random.one_in(5), s.negate = random.one_in(4);
    }
    in.cond = random.below(8), in.cond_test = random.one_in(3), in.cond_update = random.one_in(3) && in.vec_op != kVecArl;
    any_swizzle(random, in.cond_swizzle);
    in.saturate = random.one_in(6);
    in.vec_mask = random.below(16), in.sca_mask = random.below(16);
    in.vec_temp = random.one_in(4) ? 0x3f : random.below(4), in.vec_result = random.one_in(3);
    in.sca_temp = random.below(4), in.sca_result = random.one_in(4);
    in.dest = in.vec_result || in.sca_result ? random.below(12) : 0x1f;
    return in;
}

shader_eval::Inputs any_inputs(Random& random) {
    shader_eval::Inputs in;
    for (auto& a : in.at)
        for (float& v : a) v = random.number();
    for (auto& block : in.constants) {
        block.resize(468);
        for (auto& c : block)
            for (float& v : c) v = random.number();
        block[8] = {0, 1, 3, 0};  // (the loops': from, step and end)
    }
    return in;
}

// The position the renderer's viewport makes of the program's, as rsx_spirv.hpp has it.
shader_eval::Vec4 viewed(const shader_eval::Vec4& p, const std::array<float, 16>& push, bool may_be_wide) {
    const auto part = [&](float v, float scale, float offset) {
        const float scaled = v * scale, moved = p[3] * offset;
        return scaled + moved;
    };
    float x = part(p[0], push[0], push[2]);
    const float y = part(p[1], push[1], push[3]), less = push[6], how = push[7];
    const bool corner = std::fabs(x) >= 0.999f && std::fabs(y) >= 0.999f, stretched = how == 1 || how == 3;
    const bool three_d = std::fabs(p[3] - 1.0f) > 1e-3f && how < 2;
    if (may_be_wide && !three_d && !(corner && stretched)) {
        const float off = x * less;
        x = x - off;
    }
    return {x, y, part(p[2], push[4], push[5]), p[3]};
}

bool same(const shader_eval::Vec4& a, const shader_eval::Vec4& b) {
    for (size_t c = 0; c < 4; ++c)
        if (!shader_eval::same(a[c], b[c])) return false;
    return true;
}

void check_vertex(Random& random, const std::vector<uint8_t>& code, const char* what, uint32_t number) {
    CgProgram vp;
    vp.vertex = true;
    vp.header = {static_cast<uint32_t>(code.size() / 16), 0, 10, 0xf, 0, 0};
    vp.microcode = code;
    std::vector<VpInsn> insns;
    for (size_t at = 0; at < code.size(); at += 16) {
        std::array<uint32_t, 4> w{};
        for (size_t k = 0; k < 4; ++k) w[k] = uint32_t{code[at + 4 * k]} << 24 | uint32_t{code[at + 4 * k + 1]} << 16 | uint32_t{code[at + 4 * k + 2]} << 8 | code[at + 4 * k + 3];
        insns.push_back(decode_vp(w));
    }
    bool as_said = true;
    for (unsigned form = 0; form < 3; ++form) {
        const auto t = translate(vp, variant_of(true, form));
        if (!t) {
            std::fprintf(stderr, "%s %u, form %u: %s\n", what, number, form, t.error().c_str());
            as_said = false;
            break;
        }
        digest_module(t->spirv);
        for (uint32_t run = 0; run < 6 && as_said; ++run) {
            shader_eval::Inputs in = any_inputs(random);
            in.push = {0.75f, -1.25f, 0.125f, 0.5f, 0.5f, 0.25f, run % 3 ? 0.25f : 0.0f, static_cast<float>(run % 4)};
            const bool wide = run % 2 != 0;
            if (!wide) in.specialisation[kWideSpecialisation] = 0;
            for (uint32_t n = 0; n < 6; ++n) in.specialisation[n] = random.below(3);
            const auto got = shader_eval::run_spirv(t->spirv, in);
            const auto expected = shader_eval::run_vertex(insns, in);
            as_said &= same(got.position, viewed(expected[0], in.push, wide));
            if (form == 2) {
                const auto before = shader_eval::run_vertex(insns, in, 1);
                as_said &= same(got.at.at(0), got.position) && same(got.at.at(1), viewed(before[0], in.push, wide));
                continue;
            }
            for (const auto& [location, value] : got.at) as_said &= same(value, expected[location]);
            for (uint32_t n = 0; form == 1 && n < 6; ++n) {
                const float d = expected[n < 3 ? 5 : 6][n % 3 + 1];
                const uint32_t test = in.specialisation[n];
                as_said &= shader_eval::same(got.clip[n], test == 2 ? d : test == 1 ? -d : 1.0f);
            }
        }
    }
    if (!as_said) {
        std::fprintf(stderr, "%s %u computes something else:\n", what, number);
        for (const VpInsn& in : insns) std::fprintf(stderr, "    %s\n", disasm(in).c_str());
    }
    CHECK(as_said);
}

void test_vertex_results() {
    Random random{0x7a55};
    // (A branch on one of the condition codes: x of the second, any of the first.)
    const auto branch = [&random](uint32_t to, uint32_t cond, bool second_code) {
        VpInsn in;
        in.cond_swizzle.fill(static_cast<uint8_t>(second_code ? 0 : random.below(4)));
        in.vec_op = kVecNop, in.sca_op = kScaBra, in.vec_temp = 0x3f, in.dest = 0x1f, in.branch_target = to;
        in.cond_test = random.one_in(2), in.cond = cond, in.cond_reg1 = second_code;  // (the test's bit is for writes: no part of a branch)
        return in;
    };
    const auto finish = [](std::vector<VpInsn>& program) {
        std::vector<uint8_t> code;
        for (size_t i = 0; i < program.size(); ++i) program[i].last = i + 1 == program.size(), encode(code, program[i]);
        return code;
    };
    // Straight programs.
    for (uint32_t n = 0; n < 300 && failures < 5; ++n) {
        std::vector<VpInsn> program(1 + random.below(20));
        for (VpInsn& in : program) in = any_vertex(random);
        check_vertex(random, finish(program), "a straight vertex program", n);
    }
    // Branches forward to anywhere: ifs in ifs, and ones that cross.
    for (uint32_t n = 0; n < 200 && failures < 5; ++n) {
        std::vector<VpInsn> program(8 + random.below(12));
        const auto size = static_cast<uint32_t>(program.size());
        for (uint32_t i = 0; i < size; ++i) {
            if (i + 1 < size && random.one_in(4)) {
                const uint32_t to = i + 1 + random.below(size - i - 1), cond = random.below(8);
                program[i] = branch(to, cond, false);
            } else {
                program[i] = any_vertex(random);
            }
        }
        check_vertex(random, finish(program), "a vertex program with ifs", n);
    }
    // A loop of three turns (its counter R9.x, its test in the second condition code), an if in it and a way out.
    for (uint32_t n = 0; n < 100 && failures < 5; ++n) {
        std::vector<VpInsn> program;
        const auto some = [&](uint32_t most) {
            for (uint32_t k = random.below(most + 1); k > 0; --k) program.push_back(any_vertex(random));
        };
        const auto counting = [](uint32_t op, uint32_t component) {
            VpInsn in;
            in.vec_op = op, in.sca_op = kScaNop, in.vec_mask = 8, in.vec_temp = kCounter, in.dest = 0x1f, in.constant = 8;
            in.cond = 7, in.cond_swizzle = {0, 1, 2, 3};
            const auto c = static_cast<uint8_t>(component);
            const VpSource constant{VpRegister::constant, 0, {c, c, c, c}}, counter{VpRegister::temp, kCounter, {0, 0, 0, 0}};
            in.src[0] = op == kVecMov ? constant : counter, in.src[1] = in.src[2] = constant;
            return in;
        };
        some(3);
        const bool around = random.one_in(2);
        const size_t skip = program.size();
        if (around) program.push_back(branch(0, random.below(8) % 7, false));
        program.push_back(counting(kVecMov, 0));
        const auto start = static_cast<uint32_t>(program.size());
        some(3);
        const size_t leave = program.size();
        program.push_back(branch(0, 1 + random.below(6), false));
        some(2);
        const size_t inner = program.size();
        program.push_back(branch(0, 1 + random.below(6), false));
        some(3);
        program.push_back(counting(kVecAdd, 1));
        program[inner].branch_target = static_cast<uint32_t>(program.size()) - 1;
        VpInsn test = counting(kVecSlt, 2);  // (as the game's skinning has it, whose loop this is)
        test.vec_temp = 0x3f, test.cond_update = true, test.cond_reg1 = true;
        program.push_back(test);
        program.push_back(branch(start, 5, true));
        program[leave].branch_target = static_cast<uint32_t>(program.size());
        if (around) program[skip].branch_target = static_cast<uint32_t>(program.size());
        some(3);
        program.push_back(any_vertex(random));
        check_vertex(random, finish(program), "a vertex program with a loop", n);
    }
    // Loops nothing ends, written as a loop and (a branch into its middle) as a switch: the program comes to its end all the
    // same, or the GPU would hang on it.
    for (const bool crossed : {false, true}) {
        std::vector<VpInsn> program;
        if (crossed) program.push_back(branch(2, 1, false));
        program.push_back(any_vertex(random)), program.push_back(any_vertex(random));
        program.push_back(branch(crossed ? 1 : 0, 7, false));
        program.push_back(any_vertex(random));
        CgProgram vp;
        vp.vertex = true, vp.microcode = finish(program);
        vp.header = {static_cast<uint32_t>(program.size()), 0, 10, 0xf, 0, 0};
        const auto t = translate(vp, variant_of(true, 0));
        CHECK(t.has_value());
        if (t) (void)shader_eval::run_spirv(t->spirv, any_inputs(random));  // (it ends the test itself after twenty million steps)
    }
}

void test_fragment_results() {
    static constexpr uint32_t kOps[] = {kFpMov, kFpMul, kFpAdd, kFpMad, kFpDp3, kFpDp4, kFpMin, kFpMax, kFpSlt, kFpSge, kFpSgt, kFpSle, kFpSeq, kFpSne,
                                        kFpFrc, kFpFlr, kFpRcp, kFpRsq, kFpEx2, kFpLg2, kFpDiv, kFpDivsq, kFpNrm, kFpTex, kFpTex, kFpMad, kFpMul, kFpMov};
    static constexpr uint32_t kInputs[] = {1, 2, 4, 5}, kScales[] = {1, 2, 3, 5, 6, 7};
    Random random{0x3c1};
    for (uint32_t n = 0; n < 500 && failures < 5; ++n) {
        CgProgram fp;
        const bool from_half = random.one_in(2);
        std::vector<FpInsn> program(1 + random.below(20));
        for (size_t i = 0; i < program.size(); ++i) {
            FpInsn& in = program[i];
            in.op = kOps[random.below(std::size(kOps))];
            in.end = i + 1 == program.size();
            in.mask = in.op == kFpNrm ? random.below(8) << 1 : random.below(16);
            in.out_half = random.one_in(2), in.out = in.out_half ? 2 * random.below(3) : 6 + random.below(3);  // (the two views of a register kept apart)
            if (!from_half && random.one_in(3)) in.out_half = false, in.out = 0;
            if (!from_half && in.out_half && in.out == 0) in.out = 2;
            in.input = kInputs[random.below(std::size(kInputs))], in.tex_unit = random.below(2);
            for (size_t k = 0; k < 3; ++k) {
                FpSource& s = in.src[k];
                s.type = k < 3 && (k == 0 || (in.op == kFpMad || k == 1)) ? static_cast<FpRegister>(random.below(3)) : FpRegister::temp;
                const bool reads = k == 0 || (k == 1 && !(in.op == kFpMov || in.op == kFpFrc || in.op == kFpFlr || in.op == kFpRcp || in.op == kFpRsq || in.op == kFpEx2 ||
                                                         in.op == kFpLg2 || in.op == kFpNrm || in.op == kFpTex)) || in.op == kFpMad;
                if (!reads) {
                    s = FpSource{};
                    s.type = FpRegister::temp;
                    continue;
                }
                if (s.type == FpRegister::temp) s.half = random.one_in(2), s.index = s.half ? (from_half ? 2 * random.below(3) : 2 + 2 * random.below(2)) : 6 + random.below(3);
                if (s.type == FpRegister::constant) in.has_constant = true;
                any_swizzle(random, s.swizzle);
                s.abs = random.one_in(5), s.negate = random.one_in(4);
            }
            in.cond = random.one_in(3) ? random.below(8) : 7, in.cond_write = random.one_in(4), in.no_dest = in.cond_write && random.one_in(3);
            any_swizzle(random, in.cond_swizzle);
            in.precision = random.below(3), in.saturate = random.one_in(3);
            in.scale = random.one_in(4) ? kScales[random.below(std::size(kScales))] : 0;
            encode(fp.microcode, in);
        }
        fp.header = {static_cast<uint32_t>(fp.microcode.size() / 16), 0, 0, 0, from_half ? 1u : 0u, 0, 0};
        for (uint32_t unit = 0; unit < 2; ++unit) {
            CgParameter& c = fp.parameters.emplace_back();
            c.type = unit ? 0x42d : 0x42a, c.resource = 0x800 + unit, c.variability = 0x1006;
        }
        const std::vector<FpInsn> insns = decode_fp(fp.microcode);
        bool as_said = true;
        for (unsigned form = 0; form < 4 && as_said; ++form) {
            const auto t = translate(fp, variant_of(false, form));
            if (!t) {
                std::fprintf(stderr, "fragment program %u: %s\n", n, t.error().c_str());
                as_said = false;
                break;
            }
            digest_module(t->spirv);
            // (OpQuantizeToF16 after every fp16 result took nine tenths of such a program's time: rounding is done where it shows.)
            for (const auto& in : instructions(t->spirv)) as_said &= (in[0] & 0xffff) != 116;
            if (!as_said) std::fprintf(stderr, "fragment program %u rounds with OpQuantizeToF16\n", n);
            for (uint32_t run = 0; run < 8 && as_said; ++run) {
                shader_eval::Inputs in = any_inputs(random);
                in.front = run % 2 == 0 || form < 2;
                float alpha = 0;
                const shader_eval::Vec4 expected = shader_eval::run_fragment(insns, in, from_half, t->cube_textures, &alpha);
                // The alpha test: off by its constants, on, and off by the pipeline's specialisation, whatever the constants say.
                const uint32_t passes = run < 2 ? 7 : random.below(8);
                const bool as_stored = random.one_in(2);
                const float reference = as_stored ? static_cast<float>(random.below(256)) : random.number();
                in.push = {};
                in.push[8] = reference, in.push[9] = as_stored ? 255.0f : 0.0f;
                for (uint32_t k = 0; k < 3; ++k) in.push[12 + k] = (passes >> k) & 1 ? 1.0f : 0.0f;
                const float a = as_stored ? std::nearbyint(std::fmin(std::fmax(alpha, 0.0f), 1.0f) * 255.0f) : alpha;
                const bool killed = (a < reference && !(passes & 1)) || (a == reference && !(passes & 2)) || (a > reference && !(passes & 4));
                const auto got = shader_eval::run_spirv(t->spirv, in);
                as_said &= got.killed == killed && (killed || (got.at.size() == 1 && same(got.at.at(0), expected)));
                in.specialisation[kAlphaTestSpecialisation] = 0;
                const auto untested = shader_eval::run_spirv(t->spirv, in);
                as_said &= !untested.killed && same(untested.at.at(0), expected);
            }
        }
        if (!as_said) {
            std::fprintf(stderr, "fragment program %u computes something else:\n", n);
            for (const FpInsn& in : insns) std::fprintf(stderr, "    %s\n", disasm(in).c_str());
        }
        CHECK(as_said);
    }
}

// The form round a cylinder: what it declares, and that it takes the short way at every pixel of a triangle.
void test_round_a_cylinder() {
    CgProgram fp = fragment_reading(5, kFpTex, 1);  // TEX R0, f[TEX1], TEX1
    fp.parameters.emplace_back().type = 0x42a;
    fp.parameters.back().resource = 0x801;
    fp.parameters.back().variability = 0x1006;
    const CgProgram vp = vertex_writing({{0, 0xf}, {8, 0xf}});  // o[POS] and o[TC1], both v[0]
    const auto vs = translate(vp), fs = translate(fp);
    const auto round_vs = translate(vp, Variant{.wrap = true}), round_fs = translate(fp, Variant{.wrap = true});
    CHECK(vs && fs && round_vs && round_fs);
    if (!vs || !fs || !round_vs || !round_fs) return;
    write_out("vs_round", round_vs->spirv);
    write_out("fs_round", round_fs->spirv);
    // (The two values more at location 0, where the vertex program has an input and the fragment program its output too:
    // each of these is numbered apart.)
    const auto at_0 = [](const Translation& t) {
        unsigned n = 0;
        for (const auto& in : instructions(t.spirv)) n += (in[0] & 0xffff) == 71 && in.size() >= 4 && in[2] == 30 && in[3] == 0;
        return n;
    };
    CHECK(vs->wraps && fs->wraps && at_0(*vs) == 1 && at_0(*fs) == 1 && at_0(*round_vs) == 2 && at_0(*round_fs) == 2);
    CHECK(round_vs->outputs == vs->outputs && round_fs->inputs == fs->inputs && round_fs->textures == fs->textures);
    CHECK(variant_number(Variant{.wrap = true}) == 4 && variant_of(true, 4).wrap && variant_of(false, 4).wrap && !variant_of(true, 3).wrap && !variant_of(false, 3).wrap);
    // Not where the coordinate is used for something else, a cube is looked up, or it isn't written; nor with another form.
    const auto moved = translate(fragment_reading(5));
    CHECK(moved && !moved->wraps && !translate(fragment_reading(5), Variant{.wrap = true}));
    const auto cube = translate(fp, Variant{.cube_textures = 2});
    CHECK(cube && !cube->wraps && !translate(fp, Variant{.wrap = true, .cube_textures = 2}));
    CHECK(!translate(vertex_writing({{0, 0xf}, {7, 0xf}}), Variant{.wrap = true}));
    CHECK(!translate(vp, Variant{.clip = true, .wrap = true}) && !translate(fp, Variant{.flat = true, .wrap = true}));

    // Triangles: vertices at angles (in turns) within `span` of each other, given as the game's programs give them, in
    // [p, p + 1) for some p; of any shape on the screen, and at any distances. At points inside, the place looked up must be
    // the angle interpolated without a seam, but for whole turns, and so must its gradients.
    Random random;
    const auto unit = [&] { return (random.below(1u << 20) + 0.5) / (1u << 20); };
    unsigned over_0 = 0, over_half = 0, over_neither = 0, flatter_is_wrong = 0;
    bool places = true, gradients = true;
    for (unsigned n = 0; n < 4000; ++n) {
        const double p = n % 4 == 0 ? 0.5 : n % 4 == 1 ? 0.0 : unit() * 4 - 2;
        const double span = n % 3 == 0 ? 0.499 : unit() * 0.49, start = n % 5 == 0 ? 1 - span / 2 : unit();
        std::array<double, 3> turn{0, 1, unit()}, w{}, x{}, y{}, v{};
        if (n & 1) std::swap(turn[0], turn[1]);
        if (n & 2) std::swap(turn[1], turn[2]);
        std::array<shader_eval::Outputs, 3> vertex;
        for (unsigned k = 0; k < 3; ++k) {
            turn[k] = start + span * turn[k];
            w[k] = n % 7 == 0 ? 1.0 : std::exp2(unit() * 6 - 3), v[k] = unit();
            x[k] = unit(), y[k] = n % 2 ? unit() : unit() * 0.02;  // (half of them long and thin)
            shader_eval::Inputs in;
            in.push = {1, 1, 0, 0, 1, 0, 0, 0};
            in.at[0] = {static_cast<float>(p + (turn[k] - p - std::floor(turn[k] - p))), static_cast<float>(v[k]), 0.25f, 1};
            vertex[k] = shader_eval::run_spirv(round_vs->spirv, in);
        }
        const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (std::fabs(area) < 1e-4) continue;
        // Which half each vertex is in, and what the triangle goes over.
        const float sides = vertex[0].at.at(0)[0] + vertex[1].at.at(0)[0] + vertex[2].at.at(0)[0];
        const bool mixed = sides > 0.5f && sides < 2.5f, zero = std::floor(start) != std::floor(start + span);
        ++(!mixed ? over_neither : zero ? over_0 : over_half);
        // The inputs at a point, with perspective; `angle`: the turns there, with no seam.
        const auto at = [&](double px, double py, double& angle) {
            std::array<double, 3> b{};
            b[1] = ((px - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (py - y[0])) / area;
            b[2] = ((x[1] - x[0]) * (py - y[0]) - (px - x[0]) * (y[1] - y[0])) / area;
            b[0] = 1 - b[1] - b[2];
            double sum = 0;
            for (unsigned k = 0; k < 3; ++k) b[k] /= w[k], sum += b[k];
            shader_eval::Inputs in;
            angle = 0;
            std::array<double, 4> coordinate{}, side{};
            for (unsigned k = 0; k < 3; ++k) {
                angle += b[k] / sum * turn[k];
                for (unsigned c = 0; c < 4; ++c) coordinate[c] += b[k] / sum * vertex[k].at.at(8)[c], side[c] += b[k] / sum * vertex[k].at.at(0)[c];
            }
            for (unsigned c = 0; c < 4; ++c) in.at[8][c] = static_cast<float>(coordinate[c]), in.at[0][c] = static_cast<float>(side[c]);
            in.push[12] = in.push[13] = in.push[14] = 1;
            return in;
        };
        for (unsigned point = 0; point < 3; ++point) {
            const double b1 = 0.02 + 0.9 * unit(), b2 = (0.96 - b1) * unit() + 0.01, step = 1e-3 * std::fabs(area);
            const double px = x[0] + b1 * (x[1] - x[0]) + b2 * (x[2] - x[0]), py = y[0] + b1 * (y[1] - y[0]) + b2 * (y[2] - y[0]);
            double here = 0, right = 0, below = 0;
            shader_eval::Inputs in = at(px, py, here);
            const shader_eval::Inputs beside = at(px + step, py, right), under = at(px, py + step, below);
            in.right = &beside, in.below = &under;
            const auto got = shader_eval::run_spirv(round_fs->spirv, in);
            if (got.lookups.size() != 1) {
                places = false;
                break;
            }
            const auto& l = got.lookups[0];
            const double off = l.at[0] - here;
            places &= l.unit == 1 && l.at[0] >= 0 && l.at[0] <= 1 && std::fabs(off - std::nearbyint(off)) < 1e-5 && l.at[1] == in.at[8][1];
            gradients &= std::fabs(l.dx[0] - (right - here)) < 2e-6 && std::fabs(l.dy[0] - (below - here)) < 2e-6 &&
                         l.dx[1] == beside.at[8][1] - in.at[8][1] && l.dy[1] == under.at[8][1] - in.at[8][1];
            // The simpler rule this one stands in for: of a and a - k, the one that changes less.
            const float ax = beside.at[8][0] - in.at[8][0], ay = under.at[8][0] - in.at[8][0];
            const float bx = ax - (beside.at[0][0] - in.at[0][0]), by = ay - (under.at[0][0] - in.at[0][0]);
            if (mixed && (std::fabs(ax) + std::fabs(ay) < std::fabs(bx) + std::fabs(by)) == zero) ++flatter_is_wrong;
        }
    }
    CHECK(places);
    CHECK(gradients);
    // (All three kinds were there, and triangles for which the simpler rule goes the long way round.)
    CHECK(over_0 > 500 && over_half > 500 && over_neither > 500 && flatter_is_wrong > 50);
    std::printf("round a cylinder: %u triangles over 0, %u over a half, %u over neither; the smaller derivative is wrong at %u points\n", over_0, over_half, over_neither, flatter_is_wrong);
}

// Points of a size: the form writes the specialisation constant as the point size and is the plain program otherwise.
void test_points() {
    const CgProgram vp = vertex_writing({{0, 0xf}});
    const auto plain = translate(vp), points = translate(vp, Variant{.points = true});
    CHECK(plain && points);
    if (!plain || !points) return;
    write_out("vs_points", points->spirv);
    CHECK(!has_built_in(plain->spirv, 1) && has_built_in(points->spirv, 1) && points->outputs == plain->outputs && points->inputs == plain->inputs);
    shader_eval::Inputs in;
    in.push = {0.75f, -1.25f, 0.125f, 0.5f, 0.5f, 0.25f, 0.0f, 0.0f};
    in.at.fill({0.25f, -0.5f, 0.75f, 1.0f});
    const auto before = shader_eval::run_spirv(plain->spirv, in), at_one = shader_eval::run_spirv(points->spirv, in);
    in.specialisation[kPointSizeSpecialisation] = std::bit_cast<uint32_t>(3.0f);
    const auto at_three = shader_eval::run_spirv(points->spirv, in);
    CHECK(at_one.point_size == 1.0f && at_three.point_size == 3.0f && at_one.position == before.position && at_three.position == before.position);
    CHECK(variant_number(Variant{.points = true}) == 5 && variant_of(true, 5).points && !variant_of(false, 5).points && !variant_of(true, 4).points);
    // Not of a program that writes a size, a fragment program, or in another form too.
    CHECK(!translate(vertex_writing({{0, 0xf}, {6, 0x8}}), Variant{.points = true}) && !translate(fragment_reading(1), Variant{.points = true}));
    CHECK(!translate(vp, Variant{.clip = true, .points = true}) && !translate(vp, Variant{.motion = true, .points = true}));
}
}  // namespace

int main() {
    test_texture_dimensions();
    test_texture_form_taken();
    test_flat();
    test_two_sided();
    test_clip();
    test_constants_read();
    test_motion();
    test_round_a_cylinder();
    test_points();
    test_vertex_results();
    test_fragment_results();
    // (A change to the translation changes it: write the new one here once the programs above pass. Two compilers that give
    // different ones have found two calls writing to a module in one call's arguments.)
    constexpr uint64_t kDigest = 0x4f04c052e34640a4ull;
    if (digest != kDigest) std::fprintf(stderr, "the modules' digest is %016llx\n", static_cast<unsigned long long>(digest));
    CHECK(digest == kDigest);
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("shader form tests passed");
    return 0;
}
