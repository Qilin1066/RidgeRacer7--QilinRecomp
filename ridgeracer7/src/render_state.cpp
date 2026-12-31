#include "render_state.hpp"

#include <algorithm>
#include <cmath>
#include <bit>
#include <cstdio>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define RR7_INDICES_SSE2 1
#elif defined(__ARM_NEON) && defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define RR7_INDICES_NEON 1
#endif

#if defined(__SSE4_1__) || (defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64))
#include <smmintrin.h>
#define RR7_INDICES_SSE41 1
#if !defined(__SSE4_1__)
#include <intrin.h>
#endif
#endif

namespace rr7 {

template <class Index>
static Index load_guest_index(const uint8_t* from) {
    Index value;
    std::memcpy(&value, from, sizeof value);
    if constexpr (std::endian::native == std::endian::little) return std::byteswap(value);
    return value;
}

IndexRange read_indices_plain(uint32_t* out, const uint8_t* from, uint32_t count, bool sixteen, bool restart, uint32_t restart_index) {
    static_assert(kRestart == UINT32_MAX);
    IndexRange r;
    uint32_t restarts = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = sixteen ? load_guest_index<uint16_t>(from + 2 * size_t{i})
                                   : load_guest_index<uint32_t>(from + 4 * size_t{i});
        const uint32_t is = restart && v == restart_index ? UINT32_MAX : 0;  // (all ones where it is a restart: kRestart)
        out[i] = v | is;
        r.lowest = std::min(r.lowest, v | is), r.highest = std::max(r.highest, v & ~is), restarts |= is;
    }
    r.restarts = restarts != 0;
    return r;
}

#if RR7_INDICES_SSE2
template <bool Restart>
static IndexRange read_indices16(uint32_t* out, const uint8_t* from, uint32_t count, uint32_t restart_index) {
    if (count < 8) return read_indices_plain(out, from, count, true, Restart, restart_index);
    const __m128i flip = _mm_set1_epi16(INT16_MIN);
    const __m128i restart_value = _mm_set1_epi16(std::bit_cast<int16_t>(static_cast<uint16_t>(restart_index)));
    const __m128i zero = _mm_setzero_si128();
    __m128i low = _mm_set1_epi16(INT16_MAX), high = flip, restarts = zero;
    uint32_t i = 0;
    for (; count - i >= 8; i += 8) {
        const __m128i packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + 2 * size_t{i}));
        const __m128i words = _mm_or_si128(_mm_slli_epi16(packed, 8), _mm_srli_epi16(packed, 8));
        const __m128i is = Restart ? _mm_cmpeq_epi16(words, restart_value) : zero;
        const __m128i marked = _mm_or_si128(words, is);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_unpacklo_epi16(marked, is));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 4), _mm_unpackhi_epi16(marked, is));
        // Flipping the sign bit lets signed 16-bit min/max keep the original unsigned order.
        low = _mm_min_epi16(low, _mm_xor_si128(marked, flip));
        high = _mm_max_epi16(high, _mm_xor_si128(_mm_andnot_si128(is, words), flip));
        restarts = _mm_or_si128(restarts, is);
    }
    IndexRange range = read_indices_plain(out + i, from + 2 * size_t{i}, count - i, true, Restart, restart_index);
    low = _mm_min_epi16(low, _mm_srli_si128(low, 8));
    low = _mm_min_epi16(low, _mm_srli_si128(low, 4));
    low = _mm_min_epi16(low, _mm_srli_si128(low, 2));
    high = _mm_max_epi16(high, _mm_srli_si128(high, 8));
    high = _mm_max_epi16(high, _mm_srli_si128(high, 4));
    high = _mm_max_epi16(high, _mm_srli_si128(high, 2));
    const uint32_t lowest = static_cast<uint32_t>(_mm_extract_epi16(_mm_xor_si128(low, flip), 0));
    const uint32_t highest = static_cast<uint32_t>(_mm_extract_epi16(_mm_xor_si128(high, flip), 0));
    if constexpr (Restart) {
        // UINT16_MAX also serves as the lowest lane's sentinel. A valid index of that value appears in the maximum.
        if (lowest != UINT16_MAX || highest == UINT16_MAX) range.lowest = std::min(range.lowest, lowest);
    } else {
        range.lowest = std::min(range.lowest, lowest);
    }
    range.highest = std::max(range.highest, highest);
    range.restarts = range.restarts || _mm_movemask_epi8(restarts) != 0;
    return range;
}
#endif

#if defined(RR7_INDICES_SSE41)
static bool can_use_unsigned_index_minmax() {
#if defined(__SSE4_1__)
    return true;
#else
    static const bool supported = [] {
        int features[4]{};
        __cpuid(features, 1);
        constexpr int required = (1 << 19) | (1 << 9);  // SSE4.1 min/max and SSSE3 byte shuffle
        return (features[2] & required) == required;
    }();
    return supported;
#endif
}

template <bool Restart>
static IndexRange read_indices16_sse41(uint32_t* out, const uint8_t* from, uint32_t count, uint32_t restart_index) {
    const auto swap = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    const auto marker = _mm_set1_epi16(std::bit_cast<int16_t>(static_cast<uint16_t>(restart_index)));
    const auto zero = _mm_setzero_si128(), ones = _mm_set1_epi16(-1);
    __m128i low = ones, high = zero, found = zero;
    uint32_t i = 0;
    for (; count - i >= 8; i += 8) {
        const auto packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + size_t{i} * 2));
        const auto v = _mm_shuffle_epi8(packed, swap);
        const auto is = Restart ? _mm_cmpeq_epi16(v, marker) : zero;
        const auto marked = _mm_or_si128(v, is);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_unpacklo_epi16(marked, is));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i + 4), _mm_unpackhi_epi16(marked, is));
        low = _mm_min_epu16(low, marked);
        high = _mm_max_epu16(high, _mm_andnot_si128(is, v));
        found = _mm_or_si128(found, is);
    }
    const uint32_t lowest = _mm_extract_epi16(_mm_minpos_epu16(low), 0);
    const uint32_t highest = UINT16_MAX - _mm_extract_epi16(_mm_minpos_epu16(_mm_xor_si128(high, ones)), 0);
    IndexRange range = read_indices_plain(out + i, from + size_t{i} * 2, count - i, true, Restart, restart_index);
    if constexpr (Restart) {
        // The all-marker minimum and a genuine 0xffff coincide, so consult the maximum too.
        if (lowest != UINT16_MAX || highest == UINT16_MAX) range.lowest = std::min(range.lowest, lowest);
    } else {
        range.lowest = std::min(range.lowest, lowest);
    }
    range.highest = std::max(range.highest, highest);
    range.restarts = range.restarts || _mm_movemask_epi8(found) != 0;
    return range;
}

static IndexRange read_indices32_sse41(uint32_t* out, const uint8_t* from, uint32_t count, bool restart,
                                       uint32_t restart_index) {
    const auto swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const auto marker = _mm_set1_epi32(std::bit_cast<int32_t>(restart_index));
    const auto restart_on = _mm_set1_epi32(restart ? -1 : 0);
    __m128i low = _mm_set1_epi32(-1), high = _mm_setzero_si128(), found = _mm_setzero_si128();
    uint32_t i = 0;
    for (; count - i >= 4; i += 4) {
        const auto packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + size_t{i} * 4));
        const auto v = _mm_shuffle_epi8(packed, swap);
        const auto is = _mm_and_si128(_mm_cmpeq_epi32(v, marker), restart_on);
        const auto marked = _mm_or_si128(v, is);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), marked);
        low = _mm_min_epu32(low, marked);
        high = _mm_max_epu32(high, _mm_andnot_si128(is, v));
        found = _mm_or_si128(found, is);
    }
    low = _mm_min_epu32(low, _mm_shuffle_epi32(low, 0x4e));
    low = _mm_min_epu32(low, _mm_shuffle_epi32(low, 0xb1));
    high = _mm_max_epu32(high, _mm_shuffle_epi32(high, 0x4e));
    high = _mm_max_epu32(high, _mm_shuffle_epi32(high, 0xb1));
    IndexRange range = read_indices_plain(out + i, from + size_t{i} * 4, count - i, false, restart, restart_index);
    range.lowest = std::min(range.lowest, static_cast<uint32_t>(_mm_cvtsi128_si32(low)));
    range.highest = std::max(range.highest, static_cast<uint32_t>(_mm_cvtsi128_si32(high)));
    range.restarts = range.restarts || _mm_movemask_epi8(found) != 0;
    return range;
}
#endif

void narrow_indices(uint8_t* out, std::span<const uint32_t> indices) {
    size_t i = 0;
#if RR7_INDICES_SSE2
    // (Sign-extended from their low halves first, so that the pack, which saturates signed values, leaves them alone.)
    const auto half = [&](size_t at) {
        return _mm_srai_epi32(_mm_slli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(indices.data() + at)), 16), 16);
    };
    for (; indices.size() - i >= 8; i += 8) _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * i), _mm_packs_epi32(half(i), half(i + 4)));
#endif
    for (; i < indices.size(); ++i) {
        const auto narrow = static_cast<uint16_t>(indices[i]);
        std::memcpy(out + 2 * i, &narrow, 2);
    }
}

IndexRange read_indices(uint32_t* out, const uint8_t* from, uint32_t count, bool sixteen, bool restart, uint32_t restart_index) {
    // (Four indices at a time: read, swapped to the host's order, a restart made all ones, and the range kept in four
    // lanes; the rest, under four or eight, by the loop. A race's frame reads about half a million.)
    uint32_t i = 0;
    IndexRange r;
#if RR7_INDICES_SSE2
    if (sixteen) {
#if defined(RR7_INDICES_SSE41)
        if (count >= 64 && can_use_unsigned_index_minmax()) {
            if (restart && restart_index <= UINT16_MAX) return read_indices16_sse41<true>(out, from, count, restart_index);
            return read_indices16_sse41<false>(out, from, count, restart_index);
        }
#endif
        if (restart && restart_index <= UINT16_MAX) return read_indices16<true>(out, from, count, restart_index);
        return read_indices16<false>(out, from, count, restart_index);
    }
#if defined(RR7_INDICES_SSE41)
    if (count >= 16 && can_use_unsigned_index_minmax())
        return read_indices32_sse41(out, from, count, restart, restart_index);
#endif
    // (SSE2 has no unsigned 32-bit minimum or maximum: the lanes are compared as signed with their top bits flipped.)
    const __m128i flip = _mm_set1_epi32(INT32_MIN), restart_value = _mm_set1_epi32(static_cast<int32_t>(restart_index));
    const __m128i restart_on = restart ? _mm_set1_epi32(-1) : _mm_setzero_si128();
    __m128i low = _mm_set1_epi32(INT32_MAX), high = _mm_set1_epi32(INT32_MIN), restarts = _mm_setzero_si128();  // (flipped)
    const auto four = [&](__m128i v) {
        const __m128i is = _mm_and_si128(_mm_cmpeq_epi32(v, restart_value), restart_on);
        const __m128i marked = _mm_or_si128(v, is);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), marked);
        const __m128i lo = _mm_xor_si128(marked, flip), hi = _mm_xor_si128(_mm_andnot_si128(is, v), flip);
        const __m128i lower = _mm_cmplt_epi32(lo, low), higher = _mm_cmpgt_epi32(hi, high);
        low = _mm_or_si128(_mm_and_si128(lower, lo), _mm_andnot_si128(lower, low));
        high = _mm_or_si128(_mm_and_si128(higher, hi), _mm_andnot_si128(higher, high));
        restarts = _mm_or_si128(restarts, is);
        i += 4;
    };
    while (count - i >= 4) {
        __m128i w = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + 4 * size_t{i}));
        w = _mm_or_si128(_mm_slli_epi16(w, 8), _mm_srli_epi16(w, 8));
        four(_mm_shufflehi_epi16(_mm_shufflelo_epi16(w, 0xb1), 0xb1));
    }
    alignas(16) uint32_t lows[4], highs[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(lows), low), _mm_store_si128(reinterpret_cast<__m128i*>(highs), high);
    for (unsigned k = 0; k < 4; ++k) {
        r.lowest = std::min(r.lowest, lows[k] ^ 0x80000000u);
        r.highest = std::max(r.highest, highs[k] ^ 0x80000000u);
    }
    r.restarts = _mm_movemask_epi8(restarts) != 0;
#elif RR7_INDICES_NEON
    const uint32x4_t restart_value = vdupq_n_u32(restart_index), restart_on = vdupq_n_u32(restart ? UINT32_MAX : 0);
    uint32x4_t low = vdupq_n_u32(UINT32_MAX), high = vdupq_n_u32(0), restarts = vdupq_n_u32(0);
    const auto four = [&](uint32x4_t v) {
        const uint32x4_t is = vandq_u32(vceqq_u32(v, restart_value), restart_on);
        const uint32x4_t marked = vorrq_u32(v, is);
        vst1q_u32(out + i, marked);
        low = vminq_u32(low, marked), high = vmaxq_u32(high, vbicq_u32(v, is)), restarts = vorrq_u32(restarts, is);
        i += 4;
    };
    if (sixteen) {
        while (i + 8 <= count) {
            const uint16x8_t w = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(from + 2 * size_t{i})));
            four(vmovl_u16(vget_low_u16(w)));
            four(vmovl_u16(vget_high_u16(w)));
        }
    } else {
        while (i + 4 <= count) four(vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(from + 4 * size_t{i}))));
    }
    r.lowest = vminvq_u32(low), r.highest = vmaxvq_u32(high), r.restarts = vmaxvq_u32(restarts) != 0;
#endif
    const IndexRange rest = read_indices_plain(out + i, from + (sixteen ? 2 : 4) * size_t{i}, count - i, sixteen, restart, restart_index);
    r.lowest = std::min(r.lowest, rest.lowest), r.highest = std::max(r.highest, rest.highest), r.restarts = r.restarts || rest.restarts;
    return r;
}

void rebase_indices_with_max(std::span<uint32_t> indices, const uint8_t* from, uint32_t lowest, uint32_t restart_index) {
    for (uint32_t& index : indices) {
        if (index == kRestart) {
            const uint32_t original = uint32_t{from[0]} << 24 | uint32_t{from[1]} << 16 | uint32_t{from[2]} << 8 | from[3];
            if (original != restart_index) index = original - lowest;
        } else {
            index -= lowest;
        }
        from += 4;
    }
}

uint64_t shader_program_key(std::span<const uint8_t> microcode, bool vertex) {
    constexpr uint64_t prime = 0x100000001b3ull;
    constexpr uint64_t zero_block = [] {
        uint64_t factor = 1;
        for (unsigned i = 0; i < 16; ++i) factor *= prime;
        return factor;
    }();
    uint64_t key = 0xcbf29ce484222325ull;
    if (!vertex) {
        while (microcode.size() >= 16) {
            const bool constant = fragment_has_inline_constant(microcode.data());
            for (const uint8_t byte : microcode.first<16>()) key = (key ^ byte) * prime;
            microcode = microcode.subspan(16);
            // A constant is hashed as 16 zero bytes, each of which multiplies the key by the prime.
            if (constant && microcode.size() >= 16) {
                key *= zero_block;
                microcode = microcode.subspan(16);
            }
        }
    }
    for (const uint8_t byte : microcode) key = (key ^ byte) * prime;
    return key;
}

namespace {

std::string what(const char* format, uint32_t value) {
    char text[200];
    std::snprintf(text, sizeof text, format, value);
    return text;
}

// One piece of a primitive (between restarts), as a list (points, lines or triangles) into `out`, its provoking vertex
// first where `provoking` names one. (A fan's and a polygon's provoking vertex differ: OpenGL's last-vertex convention
// takes a fan triangle's last, its first-vertex convention the triangle's second; a polygon's is always its first.)
void list_of(uint32_t primitive, std::span<const uint32_t> s, Provoking provoking, std::vector<uint32_t>& out) {
    const size_t m = s.size();
    if (primitive == 1) {
        out.insert(out.end(), s.begin(), s.end());
        return;
    }

    size_t count;
    switch (primitive) {
    case 2: count = m / 2 * 2; break;
    case 3: count = m >= 2 ? m * 2 : 0; break;
    case 4: count = m >= 2 ? (m - 1) * 2 : 0; break;
    case 5: count = m / 3 * 3; break;
    case 6:
    case 7:
    case 10: count = m >= 3 ? (m - 2) * 3 : 0; break;
    case 8: count = m / 4 * 6; break;
    case 9: count = m >= 4 ? (m / 2 - 1) * 6 : 0; break;
    default: return;
    }
    if (!count) return;

    const size_t begin = out.size();
    out.resize(begin + count);
    uint32_t* next = out.data() + begin;
    const auto line = [&](uint32_t a, uint32_t b) { *next++ = a; *next++ = b; };
    const bool last = provoking == Provoking::last, first = provoking == Provoking::first;
    const auto tri = [&](uint32_t a, uint32_t b, uint32_t c) { *next++ = a; *next++ = b; *next++ = c; };
    switch (primitive) {
    case 2:
        for (size_t v = 0; v + 2 <= m; v += 2) last ? line(s[v + 1], s[v]) : line(s[v], s[v + 1]);
        break;
    case 3:  // Line loop: the strip plus a segment from the last vertex back to the first.
    case 4:
        for (size_t v = 1; v < m; ++v) last ? line(s[v], s[v - 1]) : line(s[v - 1], s[v]);
        if (primitive == 3 && m >= 2) last ? line(s.front(), s.back()) : line(s.back(), s.front());
        break;
    case 5:
        for (size_t v = 0; v + 3 <= m; v += 3) last ? tri(s[v + 2], s[v], s[v + 1]) : tri(s[v], s[v + 1], s[v + 2]);
        break;
    case 6:  // triangle v: (v - 2, v - 1, v), every other one wound the other way
        for (size_t v = 2; v < m; ++v) {
            const bool even = v % 2 == 0;
            if (last) even ? tri(s[v], s[v - 2], s[v - 1]) : tri(s[v], s[v - 1], s[v - 2]);
            else if (first && !even) tri(s[v - 2], s[v], s[v - 1]);
            else even ? tri(s[v - 2], s[v - 1], s[v]) : tri(s[v - 1], s[v - 2], s[v]);
        }
        break;
    case 7:
        for (size_t v = 2; v < m; ++v) last ? tri(s[v], s[0], s[v - 1]) : first ? tri(s[v - 1], s[v], s[0]) : tri(s[0], s[v - 1], s[v]);
        break;
    case 10:
        for (size_t v = 2; v < m; ++v) tri(s[0], s[v - 1], s[v]);
        break;
    case 8:  // quads (a, b, c, d); the provoking vertex is the last, d, or the first, a
        for (size_t v = 0; v + 4 <= m; v += 4) {
            if (last) tri(s[v + 3], s[v], s[v + 1]), tri(s[v + 3], s[v + 1], s[v + 2]);
            else tri(s[v], s[v + 1], s[v + 2]), tri(s[v], s[v + 2], s[v + 3]);
        }
        break;
    case 9:  // quad strip: quads (v, v + 1, v + 3, v + 2); the provoking vertex is v + 3, or v
        for (size_t v = 0; v + 4 <= m; v += 2) {
            if (last) tri(s[v + 3], s[v + 2], s[v]), tri(s[v + 3], s[v], s[v + 1]);
            else tri(s[v], s[v + 1], s[v + 3]), tri(s[v], s[v + 3], s[v + 2]);
        }
        break;
    default: break;
    }
}

Topology list_topology(uint32_t primitive) { return primitive == 1 ? Topology::points : primitive < 5 ? Topology::lines : Topology::triangles; }

}  // namespace

std::expected<Assembly, std::string> assemble(uint32_t primitive, std::span<const uint32_t> order, bool given_indexed, Provoking provoking,
                                              std::vector<uint32_t>& indices, std::optional<bool> has_restart) {
    indices.clear();
    if (primitive < 1 || primitive > 10) return std::unexpected(what("a draw of primitive %u, which the renderer doesn't take yet", primitive));
    const bool restart = given_indexed && (has_restart ? *has_restart : std::ranges::find(order, kRestart) != order.end());
    if (!restart && provoking == Provoking::any) {
        switch (primitive) {
        case 1: return Assembly{Topology::points, given_indexed, false};
        case 2: return Assembly{Topology::lines, given_indexed, false};
        case 4: return Assembly{Topology::line_strip, given_indexed, false};
        case 5: return Assembly{Topology::triangles, given_indexed, false};
        case 6: return Assembly{Topology::triangle_strip, given_indexed, false};
        default: break;  // loops, fans, quads, quad strips and polygons: expanded into lists
        }
    }
    // (Strips restart in Vulkan as on the RSX: most of the game's scenery is drawn so, and made into lists it was a tenth of
    // the RSX's thread's time.)
    if (restart && provoking == Provoking::any && (primitive == 4 || primitive == 6))
        return Assembly{primitive == 4 ? Topology::line_strip : Topology::triangle_strip, true, false, true};
    if (!restart) {
        list_of(primitive, order, provoking, indices);
        return Assembly{list_topology(primitive), true, true};
    }
    for (size_t a = 0; a <= order.size();) {
        size_t b = a;
        while (b < order.size() && order[b] != kRestart) ++b;
        list_of(primitive, order.subspan(a, b - a), provoking, indices);
        a = b + 1;
    }
    return Assembly{list_topology(primitive), true, true};
}

std::expected<Rasterisation, std::string> rasterisation(uint32_t primitive, const PolygonState& s) {
    if (primitive < 5) return Rasterisation{};  // points and lines: no polygon mode, no polygon offset
    const auto mode_of = [](uint32_t gl) -> std::optional<PolygonMode> {
        switch (gl) {
        case 0: case 0x1b02: return PolygonMode::fill;
        case 0x1b01: return PolygonMode::line;
        case 0x1b00: return PolygonMode::point;
        default: return std::nullopt;
        }
    };
    const std::optional<PolygonMode> front = mode_of(s.front_mode), back = mode_of(s.back_mode);
    if (!front) return std::unexpected(what("a front polygon mode of %#x", s.front_mode));
    if (!back) return std::unexpected(what("a back polygon mode of %#x", s.back_mode));
    if (s.cull && s.cull_face != 0x404 && s.cull_face != 0x405 && s.cull_face != 0x408) return std::unexpected(what("culling of face %#x", s.cull_face));
    const bool front_drawn = !(s.cull && (s.cull_face == 0x404 || s.cull_face == 0x408));
    const bool back_drawn = !(s.cull && (s.cull_face == 0x405 || s.cull_face == 0x408));
    if (front_drawn && back_drawn && *front != *back)
        return std::unexpected(std::string("polygons whose front and back faces are drawn in different modes, which Vulkan's one polygon mode can't"));
    const PolygonMode mode = front_drawn ? *front : back_drawn ? *back : PolygonMode::fill;  // (both culled: nothing is drawn)
    if (mode != PolygonMode::fill && primitive >= 8)
        return std::unexpected(what("primitive %u drawn as lines or points: made into triangles, it would show a diagonal's edge or points twice", primitive));
    if (mode == PolygonMode::line && !s.edge_flag) return std::unexpected(std::string("polygons drawn as lines with the edge flag off"));
    const bool bias = mode == PolygonMode::fill ? s.offset_fill : mode == PolygonMode::line ? s.offset_line : s.offset_point;
    return Rasterisation{mode, bias};
}

std::optional<uint32_t> logic_op(uint32_t gl) {
    if (gl < 0x1500 || gl > 0x150f) return std::nullopt;
    return gl - 0x1500;
}

std::optional<std::string> refused_state(const Draw& d, BlendTaken& taken) {
    const auto refuse = [](const char* what, uint32_t value) {
        char text[96];
        std::snprintf(text, sizeof text, "%s %#x", what, value);
        return std::optional<std::string>(text);
    };
    // (renderer.cpp's surface_format, renderer_pipelines.cpp's blend_factor, blend_equation_op and stencil_op take these.)
    if (d.color.format != 8 && d.color.format != 13) return refuse("a colour surface of format", d.color.format);
    if (d.blend && d.color.format != 13 && !(taken.any && taken.source == d.blend_src && taken.destination == d.blend_dst && taken.equation == d.blend_equation)) {
        const auto factor = [](uint32_t f) { return f <= 1 || (f >= 0x300 && f <= 0x308) || (f >= 0x8001 && f <= 0x8004); };
        const auto equation = [](uint32_t e) { return (e >= 0x8006 && e <= 0x8008) || e == 0x800a || e == 0x800b || (e >= 0xf005 && e <= 0xf007); };
        for (const uint32_t f : {d.blend_src & 0xffff, d.blend_src >> 16, d.blend_dst & 0xffff, d.blend_dst >> 16})
            if (!factor(f)) return refuse("blend factor", f);
        for (const uint32_t e : {d.blend_equation & 0xffff, d.blend_equation >> 16})
            if (!equation(e)) return refuse("blend equation", e);
        taken = {true, d.blend_src, d.blend_dst, d.blend_equation};
    }
    if (d.logic && !logic_op(d.logic_op)) return refuse("logic operation", d.logic_op);
    if (d.cull && (d.cull_face != 0x404 && d.cull_face != 0x405 && d.cull_face != 0x408)) return refuse("the culling of face", d.cull_face);
    if (d.cull && d.front_face != 0x900 && d.front_face != 0x901) return refuse("a front face of", d.front_face);
    if (d.stencil_test) {
        const auto operation = [](uint32_t op) { return op == 0 || (op >= 0x1e00 && op <= 0x1e03) || op == 0x150a || op == 0x8507 || op == 0x8508; };
        for (const Draw::Stencil* side : {&d.stencil_front, &d.stencil_back})
            for (const uint32_t op : {side->fail, side->zfail, side->zpass})
                if (!operation(op)) return refuse("stencil operation", op);
    }
    return std::nullopt;
}

WindowMapping window_mapping(const Draw& d) {
    WindowMapping w;
    const float width = static_cast<float>(d.color.width), height = static_cast<float>(d.color.height);
    const float ox = static_cast<float>(d.window_offset_x), oy = static_cast<float>(d.window_offset_y);
    w.push[0] = d.viewport_scale[0] * 2.0f / width;
    w.push[2] = (d.viewport_offset[0] + ox) * 2.0f / width - 1.0f;
    if (d.origin_bottom) {
        // The RSX's window y counts up from the bottom of a window `window_height` high; Vulkan's down from the top.
        w.push[1] = -d.viewport_scale[1] * 2.0f / height;
        w.push[3] = (static_cast<float>(d.window_height) - d.viewport_offset[1] + oy) * 2.0f / height - 1.0f;
    } else {
        w.push[1] = d.viewport_scale[1] * 2.0f / height;
        w.push[3] = (d.viewport_offset[1] + oy) * 2.0f / height - 1.0f;
    }
    w.push[4] = d.viewport_scale[2], w.push[5] = d.viewport_offset[2];
    const float near_z = std::clamp(d.clip_min, 0.0f, 1.0f), far_z = std::clamp(d.clip_max, 0.0f, 1.0f);  // (NaN stays NaN)
    if (std::isfinite(near_z) && std::isfinite(far_z) && std::fabs(far_z - near_z) > 1e-6f && (near_z != 0.0f || far_z != 1.0f)) {
        const float span = far_z - near_z;
        w.push[4] = d.viewport_scale[2] / span, w.push[5] = (d.viewport_offset[2] - near_z) / span;
        w.depth_min = near_z, w.depth_max = far_z;
    }
    // The scissor, in the same window coordinates, moved by the offset and clipped to the surface.
    int64_t x0 = d.scissor_x, y0 = d.scissor_y;
    if (d.origin_bottom) y0 = int64_t{d.window_height} - (int64_t{d.scissor_y} + d.scissor_height);
    x0 += d.window_offset_x, y0 += d.window_offset_y;
    const int64_t x1 = std::min<int64_t>(d.color.width, x0 + d.scissor_width), y1 = std::min<int64_t>(d.color.height, y0 + d.scissor_height);
    x0 = std::max<int64_t>(0, x0), y0 = std::max<int64_t>(0, y0);
    w.x0 = static_cast<uint32_t>(x0), w.y0 = static_cast<uint32_t>(y0);
    w.x1 = static_cast<uint32_t>(std::max(x0, x1)), w.y1 = static_cast<uint32_t>(std::max(y0, y1));
    return w;
}

}  // namespace rr7
