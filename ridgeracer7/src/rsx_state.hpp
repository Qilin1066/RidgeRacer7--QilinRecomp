// The RSX's state as its commands leave it, and a draw gathered from it (rsx_state.cpp): the part of the RSX's thread
// (rsx.cpp) that needs no game, so that ridgeracer7_rsx_bench can run it on a synthetic command stream.
//
// A command is a header and its arguments: the header names a method (a register of the RSX, by its offset) and how many
// arguments follow; each goes to the next method along, or all to the same one. Most methods only set state, kept here in
// a table by method; the vertex programs' words and constants are kept as they are uploaded, and SET_BEGIN_END's ranges
// until its end. Everything else is the caller's (`Acts`).
//
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "left_out.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

namespace rr7 {

// The RSX's state: methods that only set something, which is kept until a method that acts reads it.
// Each entry is a run of methods (4 apart) by the name the graphics chip's public documentation gives
// the first. A method in none of these runs, and not one of those that act, is skipped and said in the log.
struct StateMethods {
    uint16_t first, count;
    const char* name;
};
inline constexpr StateMethods kState[] = {
    {0x0180, 1, "SET_CONTEXT_DMA_NOTIFIES"},
    {0x0184, 14, "SET_CONTEXT_DMA_A"},  // ... B, COLOR_B, STATE, COLOR_A, ZETA, VERTEX_A, VERTEX_B, SEMAPHORE, REPORT, CLIP_ID, CULL_DATA, COLOR_C, COLOR_D
    {0x0200, 9, "SET_SURFACE_CLIP_HORIZONTAL"},  // ... CLIP_VERTICAL, FORMAT, PITCH_A, COLOR_AOFFSET, ZETA_OFFSET, COLOR_BOFFSET, PITCH_B, COLOR_TARGET
    {0x022c, 1, "SET_SURFACE_PITCH_Z"},
    {0x0238, 2, "SET_CYLINDRICAL_WRAP"},
    {0x0280, 4, "SET_SURFACE_PITCH_C"},  // ... PITCH_D, COLOR_COFFSET, COLOR_DOFFSET
    {0x02b8, 2, "SET_WINDOW_OFFSET"},    // ... WINDOW_CLIP_TYPE
    {0x02c0, 16, "SET_WINDOW_CLIP_HORIZONTAL"},
    {0x0300, 1, "SET_DITHER_ENABLE"},
    {0x0304, 26, "SET_ALPHA_TEST_ENABLE"},  // alpha, blend, colour mask, stencil front and back, shade mode
    {0x036c, 8, "SET_BLEND_ENABLE_MRT"},    // ... COLOR_MASK_MRT, LOGIC_OP_ENABLE, LOGIC_OP, BLEND_COLOR2, DEPTH_BOUNDS_TEST_ENABLE, DEPTH_BOUNDS_MIN, MAX
    {0x0394, 2, "SET_CLIP_MIN"},
    {0x03b0, 1, "SET_CONTROL0"},
    {0x03b8, 2, "SET_LINE_WIDTH"},  // ... LINE_SMOOTH_ENABLE
    {0x03c0, 16, "SET_ANISO_SPREAD"},
    {0x08c0, 2, "SET_SCISSOR_HORIZONTAL"},
    {0x08cc, 3, "SET_FOG_MODE"},  // ... FOG_PARAMS (2)
    {0x08e4, 1, "SET_SHADER_PROGRAM"},
    {0x0900, 32, "SET_VERTEX_TEXTURE_OFFSET"},  // four vertex textures of eight methods
    {0x0a00, 2, "SET_VIEWPORT_HORIZONTAL"},
    {0x0a0c, 1, "SET_POINT_CENTER_MODE"},
    {0x0a1c, 1, "ZCULL_SYNC"},
    {0x0a20, 8, "SET_VIEWPORT_OFFSET"},  // ... (4), VIEWPORT_SCALE (4)
    {0x0a60, 8, "SET_POLY_OFFSET_POINT_ENABLE"},  // ... LINE, FILL, DEPTH_FUNC, DEPTH_MASK, DEPTH_TEST_ENABLE, POLYGON_OFFSET_SCALE_FACTOR, BIAS
    {0x0b00, 16, "SET_TEXTURE_CONTROL2"},
    {0x0b40, 10, "SET_TEX_COORD_CONTROL"},
    {0x1428, 2, "SET_SPECULAR_ENABLE"},  // ... TWO_SIDE_LIGHT_EN
    {0x143c, 1, "SET_PERFORMANCE_PARAMS"},
    {0x1450, 2, "SET_FLAT_SHADE_OP"},  // ... EDGE_FLAG
    {0x1478, 2, "SET_USER_CLIP_PLANE_CONTROL"},  // ... POLYGON_STIPPLE
    {0x1480, 32, "SET_POLYGON_STIPPLE_PATTERN"},
    {0x1680, 16, "SET_VERTEX_DATA_ARRAY_OFFSET"},
    {0x1738, 2, "SET_VERTEX_DATA_BASE_OFFSET"},  // ... BASE_INDEX
    {0x1740, 16, "SET_VERTEX_DATA_ARRAY_FORMAT"},
    {0x17cc, 1, "SET_ZPASS_PIXEL_COUNT_ENABLE"},
    {0x1804, 1, "SET_ZCULL_STATS_ENABLE"},
    {0x181c, 2, "SET_INDEX_ARRAY_ADDRESS"},  // ... INDEX_ARRAY_DMA
    {0x1828, 6, "SET_FRONT_POLYGON_MODE"},   // ... BACK_POLYGON_MODE, CULL_FACE, FRONT_FACE, POLY_SMOOTH_ENABLE, CULL_FACE_ENABLE
    {0x1840, 16, "SET_TEXTURE_CONTROL3"},
    {0x1a00, 128, "SET_TEXTURE_OFFSET"},  // sixteen textures of eight methods
    {0x1d00, 16, "SET_COLOR_KEY_COLOR"},
    {0x1d60, 2, "SET_SHADER_CONTROL"},  // ... INDEXED_CONSTANT_READ_LIMITS
    {0x1d6c, 1, "SET_SEMAPHORE_OFFSET"},
    {0x1d78, 7, "SET_ZMIN_MAX_CONTROL"},  // ... ANTI_ALIASING_CONTROL, SURFACE_COMPRESSION, ZCULL_EN, SHADER_WINDOW, ZSTENCIL_CLEAR_VALUE, COLOR_CLEAR_VALUE
    {0x1d98, 2, "SET_CLEAR_RECT_HORIZONTAL"},
    {0x1da4, 1, "SET_CLIP_ID_TEST_ENABLE"},
    {0x1dac, 4, "SET_RESTART_INDEX_ENABLE"},  // ... RESTART_INDEX, LINE_STIPPLE, LINE_STIPPLE_PATTERN
    {0x1e94, 2, "SET_TRANSFORM_EXECUTION_MODE"},  // ... RENDER_ENABLE
    {0x1ea0, 4, "SET_TRANSFORM_PROGRAM_START"},   // ... ZCULL_CONTROL0, ZCULL_CONTROL1, SCULL_CONTROL
    {0x1ee0, 3, "SET_POINT_SIZE"},                // ... POINT_PARAMS_ENABLE, POINT_SPRITE_CONTROL
    {0x1ef8, 1, "SET_TRANSFORM_TIMEOUT"},
    {0x1fc0, 6, "SET_FREQUENCY_DIVIDER_OPERATION"},  // ... ATTRIB_COLOR, ATTRIB_TEX_COORD, ATTRIB_TEX_COORD_EX, ATTRIB_UCLIP0, ATTRIB_UCLIP1
    {0x1fe0, 1, "SET_REDUCE_DST_COLOR"},
    {0x1fe8, 5, "SET_NO_PARANOID_TEXTURE_FETCHES"},  // ... SHADER_PACKER, VERTEX_ATTRIB_INPUT_MASK, VERTEX_ATTRIB_OUTPUT_MASK, TRANSFORM_BRANCH_BITS
    // The 2D objects the game's library puts on subchannels 3 and 5 (its command headers say so: 0x6xxx and 0xaxxx), as
    // PSL1GHT's headers name their methods. Subchannel 3: the 2D surface (NV3062) a blit writes to.
    {0x6000, 1, "NV3062 SET_OBJECT"},
    {0x6180, 3, "NV3062 SET_CONTEXT_DMA_NOTIFIES"},  // ... IMAGE_SOURCE, IMAGE_DESTIN
    {0x6300, 4, "NV3062 SET_COLOR_FORMAT"},          // ... SET_PITCH (destination << 16 | source), SET_OFFSET_SOURCE, SET_OFFSET_DESTIN
    // Subchannel 5: the image from the CPU (NV308A), whose COLOR words (0xa400 on) are written to the 2D surface.
    {0xa000, 1, "NV308A SET_OBJECT"},
    {0xa180, 8, "NV308A SET_CONTEXT_DMA_NOTIFIES"},  // ... COLOR_KEY, CLIP_RECTANGLE, PATTERN, ROP, BETA1, BETA4, SURFACE
    {0xa2fc, 4, "NV308A SET_OPERATION"},             // ... SET_COLOR_FORMAT, POINT, SIZE_OUT
    {0xa30c, 1, "NV308A SIZE_IN"},
    // Subchannel 6: the image from memory (NV3089), copied to the 2D surface (image_copy; its last method, 0xc40c, acts).
    {0xc000, 1, "NV3089 SET_OBJECT"},
    {0xc180, 7, "NV3089 SET_CONTEXT_DMA_NOTIFIES"},  // ... CONTEXT_DMA_IMAGE, PATTERN, ROP, BETA1, BETA4, CONTEXT_SURFACE
    {0xc2fc, 9, "NV3089 SET_COLOR_CONVERSION"},      // ... COLOR_FORMAT, OPERATION, CLIP_POINT, CLIP_SIZE, IMAGE_OUT_POINT, IMAGE_OUT_SIZE, DS_DX, DT_DY
    {0xc400, 3, "NV3089 IMAGE_IN_SIZE"},             // ... IMAGE_IN_FORMAT, IMAGE_IN_OFFSET
};

// The table as a bit a method, made when the program is compiled: every command word asks.
inline constexpr auto kStateBits = [] {
    std::array<uint64_t, 0x10000 / 4 / 64> bits{};
    for (const StateMethods& m : kState)
        for (uint32_t i = 0; i < m.count; ++i) {
            const uint32_t word = (m.first + 4u * i) / 4;
            bits[word / 64] |= uint64_t{1} << (word % 64);
        }
    return bits;
}();
constexpr bool is_state(uint32_t method) { return method < 0x10000 && ((kStateBits[method / 4 / 64] >> (method / 4 % 64)) & 1) != 0; }
// How many state methods in a row from each method on (0 for one that isn't state): a command's arguments to them are
// stored in one pass.
inline constexpr auto kStateRun = [] {
    std::array<uint8_t, 0x10000 / 4> run{};
    uint32_t length = 0;
    for (uint32_t word = 0x10000 / 4; word-- > 0;) {
        // Longer runs can be copied in successive groups.
        length = is_state(word * 4) ? std::min(length + 1, 255u) : 0;
        run[word] = static_cast<uint8_t>(length);
    }
    return run;
}();
static_assert(kStateRun[0x1a00 / 4] == 128 && kStateRun[0x1a04 / 4] == 127 && kStateRun[0x1a00 / 4 + 128] == 0 && kStateRun[0x0100 / 4] == 0);
// (Every run's ends are in, and methods that act are not.)
static_assert([] {
    for (const StateMethods& m : kState)
        if (!is_state(m.first) || !is_state(m.first + 4u * (m.count - 1u))) return false;
    for (const uint32_t acting : {0x0050u, 0x0064u, 0x0068u, 0x006cu, 0x0100u, 0x1808u, 0x1814u, 0x1824u, 0x1d70u, 0x1d74u, 0x1d94u, 0x1e9cu, 0x1efcu, 0xa400u, 0xc40cu, 0x10000u})
        if (is_state(acting)) return false;
    return true;
}());

// What of a draw a state method's new value changes: some texture unit's (a bit each), the attributes' formats, or the rest
// of what gather_state keeps between draws (renderer.hpp: DrawState). A method no draw follows from, or read afresh for each
// draw, changes nothing here; any other counts as DrawState's, read there or not.
inline constexpr uint32_t kChangesTextures = 0xffffu, kChangesFormats = 1u << 16, kChangesState = 1u << 17;
inline constexpr auto kChanges = [] {
    std::array<uint32_t, 0x2000 / 4> changes{};
    for (uint32_t word = 0; word < changes.size(); ++word) changes[word] = is_state(word * 4) ? kChangesState : 0;
    const auto run = [&](uint32_t first, uint32_t count, uint32_t change) {
        for (uint32_t i = 0; i < count; ++i) changes[first / 4 + i] = change;
    };
    for (uint32_t u = 0; u < 16; ++u) run(0x1a00 + 32 * u, 8, 1u << u), run(0x1840 + 4 * u, 1, 1u << u);
    run(0x1740, 16, kChangesFormats);
    // Read for each draw: the vertex arrays, the index array and its restart index, the programs' places.
    run(0x1680, 16, 0), run(0x1738, 1, 0), run(0x181c, 2, 0), run(0x1dac, 2, 0), run(0x1ea0, 1, 0), run(0x08e4, 1, 0);
    // Not read for a draw: SET_SHADER_CONTROL, INDEXED_CONSTANT_READ_LIMITS and the attributes' masks, which the game sends
    // with its programs; textures' CONTROL2 and coordinates' controls; the semaphore's place; what clears are given.
    run(0x1d60, 2, 0), run(0x1fc0, 6, 0), run(0x1fe8, 5, 0), run(0x0b00, 16, 0), run(0x0b40, 10, 0), run(0x1d6c, 1, 0), run(0x1d8c, 2, 0), run(0x1d98, 2, 0);
    return changes;
}();
// A number no draw's state, textures or formats have had: the renderer takes the same number for the same contents.
inline uint64_t next_draw_version() {
    static std::atomic<uint64_t> last{0};
    return last.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline uint32_t load_be32(const uint8_t* p) {
    uint32_t w;
    std::memcpy(&w, p, 4);
    return std::byteswap(w);
}
// `count` big-endian words to host words, in one pass (the compiler makes it a run of vector shuffles); whether any of them
// is another than was there.
inline bool load_be32s(uint32_t* to, const uint8_t* from, uint32_t count) {
    uint32_t differ = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t word = load_be32(from + 4 * i);
        differ |= to[i] ^ word;
        to[i] = word;
    }
    return differ != 0;
}

// Vertex constants are IEEE words. Swapping in integer lanes preserves all their bits. Whether any bit of them changed.
inline bool load_be32_floats(float* to, const uint8_t* from, uint32_t count) {
    uint32_t i = 0, differ = 0;
#if defined(__SSE2__) || defined(_M_X64)
    __m128i changed = _mm_setzero_si128();
    for (; count - i >= 4; i += 4) {
        const auto big = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + 4 * i));
        const auto halves = _mm_or_si128(_mm_slli_epi16(big, 8), _mm_srli_epi16(big, 8));
        const auto native = _mm_or_si128(_mm_slli_epi32(halves, 16), _mm_srli_epi32(halves, 16));
        changed = _mm_or_si128(changed, _mm_xor_si128(native, _mm_castps_si128(_mm_loadu_ps(to + i))));
        _mm_storeu_ps(to + i, _mm_castsi128_ps(native));
    }
    differ = _mm_movemask_epi8(_mm_cmpeq_epi8(changed, _mm_setzero_si128())) != 0xffff;
#endif
    for (; i < count; ++i) {
        // (As words: a float moved about on its own could lose a signalling NaN's bit.)
        uint32_t had;
        std::memcpy(&had, to + i, 4);
        const uint32_t word = load_be32(from + 4 * i);
        differ |= had ^ word;
        std::memcpy(to + i, &word, 4);
    }
    return differ != 0;
}

struct RsxState {
    std::array<uint32_t, 0x10000 / 4> state{};  // the last argument given to each method
    // The vertex programs' memory (512 instructions of four words) and their constants (468 vec4), and where the next
    // word written to each goes.
    std::array<uint32_t, 512 * 4> program{};
    uint32_t program_at = 0;
    uint64_t program_version = 0;  // changes when an upload touches the cached program
    std::array<float, 468 * 4> constants{};
    uint32_t constant_at = 0;
    uint64_t constants_version = 0;  // counts the words written to them, but for writes that change none: the renderer reuses its copy while this is unchanged
    // The words of them changed since the last draw gathered (which has them: DrawOwn::constants_changed), and the version it
    // was given: a few runs, all in one once there are more.
    std::array<ConstantWords, 8> constants_written{};
    uint32_t constants_written_runs = 0;
    uint64_t constants_gathered = 0;
    void note_constants(uint32_t first, uint32_t count) {
        const uint32_t end = first + count;
        if (constants_written_runs) {
            ConstantWords& last = constants_written[constants_written_runs - 1];
            if (first <= last.end && end >= last.first) {
                last.first = std::min(last.first, first), last.end = std::max(last.end, end);
                return;
            }
        }
        if (constants_written_runs == constants_written.size()) {
            ConstantWords all{first, end};
            for (const ConstantWords& w : constants_written) all.first = std::min(all.first, w.first), all.end = std::max(all.end, w.end);
            constants_written[0] = all, constants_written_runs = 1;
            return;
        }
        constants_written[constants_written_runs++] = {first, end};
    }
    // What the state methods have changed since it was last gathered (kChanges; at first, everything), and the versions of
    // what a draw is then gathered with. A method given the value it had changes nothing: the game sends most of a draw's state
    // again with the next.
    uint32_t changed = kChangesTextures | kChangesFormats | kChangesState;
    uint64_t state_version = 0, textures_version = 0, formats_version = 0;
    uint64_t textures_before = 0;     // the textures' version before this one, and
    uint32_t textures_since = 0;      // the units that differ between the two
    void set(uint32_t method, uint32_t argument) {
        uint32_t& word = state[method / 4];
        if (method < 0x2000 && word != argument) changed |= kChanges[method / 4];
        word = argument;
    }
    // `count` of them from `method` on (below 0x2000), big-endian: without a branch, as vector code.
    void set_run(uint32_t method, const uint8_t* from, uint32_t count) {
        uint32_t* const words = &state[method / 4];
        const uint32_t* const changes = &kChanges[method / 4];
        uint32_t what = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t argument = load_be32(from + 4 * i);
            what |= words[i] != argument ? changes[i] : 0;
            words[i] = argument;
        }
        changed |= what;
    }
    // Between SET_BEGIN_END's begin and its end: the primitive, and the ranges of vertices drawn.
    uint32_t primitive = 0;
    struct Range {
        uint32_t first, count;
        bool indexed;  // DRAW_INDEX_ARRAY's: first and count are of the index array
    };
    std::vector<Range> ranges;
    // The vertex program as the last draw had it (gather_draw): from slot `made_start`, at `made_version`, as bytes; and
    // those of the draws before still in the memory as they were, by their starts (`program` null: none).
    uint32_t made_start = UINT32_MAX;
    uint32_t made_end_word = 0;  // exclusive end of the cached instruction span, in words
    uint64_t made_version = 0;
    const std::vector<uint8_t>* made_program = nullptr;
    struct MadeProgram {
        uint32_t start = 0, end_word = 0;
        const std::vector<uint8_t>* program = nullptr;
    };
    std::array<MadeProgram, 32> made_before{};

    // `differs`: whether the words written there are others than were there.
    void finish_program_upload(uint32_t words, bool differs = true) {
        const uint32_t end = program_at + words;
        if (differs) {
            if (program_at < made_end_word && end > made_start * 4) ++program_version;
            for (MadeProgram& made : made_before)
                if (program_at < made.end_word && end > made.start * 4) made = {};
        }
        program_at = end;
    }

    uint32_t operator[](uint32_t method) const { return state[method / 4]; }
    float as_float(uint32_t method) const { return std::bit_cast<float>(state[method / 4]); }
};

// A range of DRAW_INDEX_ARRAY or DRAW_ARRAYS within SET_BEGIN_END. A method's range holds at most 256 (its count is a
// byte), so a longer primitive comes as several ranges in a row, each beginning where the one before ended, and the RSX
// goes on with the one primitive across them: a strip's or a fan's triangles span the joins. Such a range is the one
// before made longer, so that the draw is the whole primitive (#14: drawn a range at a time, every 256 indices of a strip
// lost the two triangles across the join, holes through walls, cliffs and tunnels to the sky behind; a fan's second
// range was fanned about the wrong vertex). Ranges that don't follow on are drawn as they are, each a primitive of its
// own, as RPCS3 has them (the game's, counted over a race, all follow on: millions joined, none apart).
inline void add_range(RsxState& s, uint32_t first, uint32_t count, bool indexed) {
    if (!s.ranges.empty()) {
        RsxState::Range& last = s.ranges.back();
        if (last.indexed == indexed && uint64_t{last.first} + last.count == first) {
            last.count += count;
            return;
        }
    }
    s.ranges.push_back({first, count, indexed});
}

// One non-state method with one argument. `Acts` has what the RSX's thread does itself: draw(first, count, indexed, at) for each
// range at SET_BEGIN_END's end, inline_word(index, word, at) for NV308A's COLOR words, method(method, argument, at) for
// every other method.
template <class Acts>
void run_non_state_method(RsxState& s, uint32_t method, uint32_t argument, uint32_t at, Acts& acts) {
    // (What the chip has no place for goes nowhere: a program's or a constant's word past the end of their memory, a range of
    // vertices of no primitive. The game went on from each on a console, and ended here.)
    if (method >= 0xa400 && method < 0xa600) {  // NV308A COLOR: an inline transfer's words
        acts.inline_word((method - 0xa400) / 4, argument, at);
        return;
    }
    if (method >= 0x0b80 && method < 0x0c00) {  // SET_TRANSFORM_PROGRAM: a word of a vertex program
        if (s.program_at >= s.program.size()) {
            note_left_out("a word of a vertex program past the 512 instructions (at offset %08x)", at);
            return;
        }
        const bool differs = std::exchange(s.program[s.program_at], argument) != argument;
        s.finish_program_upload(1, differs);
        return;
    }
    if (method >= 0x1f00 && method < 0x1f80) {  // SET_TRANSFORM_CONSTANT: a word of the constants
        if (s.constant_at >= s.constants.size()) {
            note_left_out("a word of the vertex constants past the 468 (at offset %08x)", at);
            return;
        }
        if (std::bit_cast<uint32_t>(s.constants[s.constant_at]) != argument) {
            s.note_constants(s.constant_at, 1);
            s.constants[s.constant_at] = std::bit_cast<float>(argument);
            ++s.constants_version;
        }
        ++s.constant_at;
        return;
    }
    switch (method) {
    // Vertex programs and their constants: uploaded a word at a time from where the load methods point.
    case 0x1e9c:  // SET_TRANSFORM_PROGRAM_LOAD: the instruction slot the next words go to
        if (argument >= 512) note_left_out("a vertex program loaded at slot %u, past the 512 (at offset %08x)", argument, at);
        s.program_at = std::min<uint32_t>(argument, 512) * 4;
        return;
    case 0x1efc:  // SET_TRANSFORM_CONSTANT_LOAD: the constant the next words go to
        if (argument >= 468) note_left_out("vertex constants loaded at %u, past the 468 (at offset %08x)", argument, at);
        s.constant_at = std::min<uint32_t>(argument, 468) * 4;
        return;
    case 0x1808:  // SET_BEGIN_END: a primitive's start (its kind), or 0 for its end, when the ranges since are drawn
        if (argument) {
            s.primitive = argument;
            s.ranges.clear();
        } else {
            for (const RsxState::Range& range : s.ranges) acts.draw(range.first, range.count, range.indexed, at);
            s.primitive = 0;
            s.ranges.clear();
        }
        return;
    case 0x1824:  // DRAW_INDEX_ARRAY: indices [first, first + count) of the index array, count - 1 in the top byte
        if (!s.primitive) {
            note_left_out("DRAW_INDEX_ARRAY outside SET_BEGIN_END (at offset %08x)", at);
            return;
        }
        add_range(s, argument & 0xffffffu, (argument >> 24) + 1, true);
        return;
    case 0x1814:  // DRAW_ARRAYS: vertices [first, first + count) of the arrays, count - 1 in the top byte
        if (!s.primitive) {
            note_left_out("DRAW_ARRAYS outside SET_BEGIN_END (at offset %08x)", at);
            return;
        }
        add_range(s, argument & 0xffffffu, (argument >> 24) + 1, false);
        return;
    default:
        acts.method(method, argument, at);
    }
}

template <class Acts>
void run_method(RsxState& s, uint32_t method, uint32_t argument, uint32_t at, Acts& acts) {
    if (is_state(method)) s.set(method, argument);
    else run_non_state_method(s, method, argument, at, acts);
}

// A command's methods: `count` arguments (big-endian, at `args`) from `method` on, or all to `method` (`same`), as
// run_method would run them one by one. Runs of state methods are stored in one pass (all to the one method: its last
// argument), as are words of the vertex programs and their constants; the rest go one at a time.
template <class Acts>
void run_command(RsxState& s, uint32_t method, uint32_t count, bool same, const uint8_t* args, uint32_t at, Acts& acts) {
    if (acts.trace) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t m = same ? method : method + 4 * i, argument = load_be32(args + 4 * i);
            qilin::rt::log("(rsx) %08x: %04x = %08x", at, m, argument);
            run_method(s, m, argument, at, acts);
        }
        return;
    }
    if (count == 1) {
        run_method(s, method, load_be32(args), at, acts);
        return;
    }
    for (uint32_t i = 0; i < count;) {
        const uint32_t m = same ? method : method + 4 * i, left = count - i;
        if (const uint32_t run = m < 0x10000 ? kStateRun[m / 4] : 0) {
            if (same) {  // (every argument left to this one method: the last is what stays)
                s.set(m, load_be32(args + 4 * (count - 1)));
                return;
            }
            const uint32_t n = std::min(run, left);
            if (m < 0x2000) s.set_run(m, args + 4 * i, n);
            else load_be32s(&s.state[m / 4], args + 4 * i, n);
            i += n;
            continue;
        }
        if (m >= 0x1f00 && m < 0x1f80) {  // SET_TRANSFORM_CONSTANT: words of the constants
            const uint32_t given = same ? left : std::min(left, (0x1f80 - m) / 4), n = std::min(given, static_cast<uint32_t>(s.constants.size()) - s.constant_at);
            if (n < given) note_left_out("%u words of the vertex constants past the 468 (at offset %08x)", given - n, at);
            // (Many of the game's writes of them change none: a matrix sent again for the next piece of the same thing.)
            if (load_be32_floats(s.constants.data() + s.constant_at, args + 4 * i, n)) s.note_constants(s.constant_at, n), s.constants_version += n;
            s.constant_at += n, i += given;
            continue;
        }
        if (m >= 0x0b80 && m < 0x0c00) {  // SET_TRANSFORM_PROGRAM: words of a vertex program
            const uint32_t given = same ? left : std::min(left, (0x0c00 - m) / 4), n = std::min(given, static_cast<uint32_t>(s.program.size()) - s.program_at);
            if (n < given) note_left_out("%u words of a vertex program past the 512 instructions (at offset %08x)", given - n, at);
            const bool differs = load_be32s(s.program.data() + s.program_at, args + 4 * i, n);
            s.finish_program_upload(n, differs);
            i += given;
            continue;
        }
        if (same && s.primitive && (m == 0x1814 || m == 0x1824)) {
            // Repeated DRAW_ARRAYS or DRAW_INDEX_ARRAY in a single primitive.
            const bool indexed = m == 0x1824;
            for (; i < count; ++i) {
                const uint32_t argument = load_be32(args + 4 * i);
                add_range(s, argument & 0xffffffu, (argument >> 24) + 1, indexed);
            }
            return;
        }
        run_non_state_method(s, m, load_be32(args + 4 * i), at, acts);
        ++i;
    }
}

// Whether a command may hold the RSX (gcm.hpp's rsx_hold_word), so that its header isn't yet reading on past a report before
// it: a jump to itself, or a header whose methods reach NV406E_SEMAPHORE_ACQUIRE or the SEMAPHORE_OFFSET given just before
// it. (The game's frames end with a label, an offset and an acquire: with the offset taken for reading on, the game could
// let the RSX go and write over the acquire before it was read.)
constexpr bool may_hold(uint32_t header, uint32_t at) {
    if ((header & 0xe0000003u) == 0x20000000u) return (header & 0x1ffffffcu) == at;
    if (header & 0xa0030003u) return false;  // (another jump, a call or return, or no command)
    const uint32_t method = header & 0x1ffc, count = (header >> 18) & 0x7ff;
    if (header & 0x40000000u) return method == 0x0064 || method == 0x0068;  // (all to the one method)
    return method <= 0x0068 && 0x0064 < method + 4 * count;
}
static_assert(may_hold(1u << 18 | 0x0064, 0) && may_hold(1u << 18 | 0x0068, 0) && may_hold(0x20000100u, 0x100) && !may_hold(0x20000100u, 0) &&
              !may_hold(1u << 18 | 0x006c, 0) && !may_hold(1u << 18 | 0x0050, 0) && !may_hold(0, 0));

// Where the RSX finds what a draw reads: guest memory, and the mapping of its main memory (rsx_io_address: 0 where nothing
// is mapped).
struct GuestView {
    const uint8_t* memory = nullptr;
    uint32_t (*io_address)(uint32_t offset) = nullptr;
    // The renderer's kept list for an index array (renderer_kept_indices), where the draw goes straight to it; else none.
    bool (*kept_indices)(const IndexArray& array, KeptIndicesFound& found) = nullptr;
    // The fragment program isn't copied: the renderer reads it where it is, at the draw, which must then come before
    // anything else writes there.
    bool fragment_in_place = false;
};

// An address in guest memory from an offset and the RSX's location for it: 0 its own memory, 1 the mapped main memory.
// (This and surface_location throw LeftOut where there is none.)
uint32_t guest_address(const GuestView& g, uint32_t location, uint32_t offset, const char* what);
// A surface's memory, by its context object: SET_CONTEXT_DMA_COLOR_A's 0xFEED0000 is the RSX's memory, 0xFEED0001 the mapped main memory.
uint32_t surface_location(uint32_t object);
// A picture copied from memory to memory as the NV3089's state has it: rows of `bytes`, from one address to the other.
struct ImageCopy {
    uint32_t from, from_pitch, to, to_pitch, bytes, rows;
};
// What the image's last method (0xc40c, the place in the image: x, and y in the high half, in sixteenths) starts. LeftOut for one
// that scales, converts or runs off memory.
ImageCopy image_copy(const RsxState& state, const GuestView& g, uint32_t place);
// The rows of a surface `height` high that begin in the RSX's memory: one that runs off its end has no more. (Written back
// whole, the rest was written where there is no memory, and the game ended.)
uint32_t surface_rows(uint32_t location, uint32_t offset, uint32_t pitch, uint32_t height);

// One draw of vertices [first, first + count) (of the index array, when `indexed`), with the state the methods have left,
// into `d`; false if there is nothing to draw (indices that are all restarts), or if the draw is left out: it asks for what the
// renderer doesn't take, or names memory that isn't there, which the log says (left_out.hpp).
// (`s` keeps the vertex program last made into bytes, for the next draw with the same one. `d` may be the last draw's: what of
// it has the versions of what the methods' state would give is left as it is.)
bool gather_draw(RsxState& s, const GuestView& g, uint32_t first, uint32_t count, bool indexed, uint32_t at, Draw& d);
// The same in its two halves, for the RSX in two threads (rsx_render_thread.hpp): what follows from the methods' state alone,
// with nothing read of guest memory; then what is read there (the indices, the fragment program), into the same draw,
// when everything before it in the commands has been done. False from the first if the draw is left out, from the second also
// if there is nothing to draw.
bool gather_state(RsxState& s, const GuestView& g, uint32_t first, uint32_t count, bool indexed, uint32_t at, Draw& d);
bool read_draw(const GuestView& g, Draw& d);
// (Throws LeftOut for one with no end.) The length of the fragment program at `address`, to the instruction marked as its end, with its inline constants.
uint32_t fragment_program_length(const uint8_t* memory, uint32_t address, uint32_t at);

}  // namespace rr7
