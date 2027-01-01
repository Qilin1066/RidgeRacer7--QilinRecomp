// png_read.hpp: inflate (RFC 1951) by tables and 64 bits at a time, and PNG's filters a pixel at a time.
#include "png_read.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define QILIN_PNG_SSE2 1
#elif defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#define QILIN_PNG_NEON 1
#endif

namespace qilin::host {

namespace {

uint64_t load64(const uint8_t* p) {
    if constexpr (std::endian::native == std::endian::little) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    } else {
        uint64_t v = 0;
        for (int i = 7; i >= 0; --i) v = v << 8 | p[i];
        return v;
    }
}
uint32_t be32(const uint8_t* p) { return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]; }

// A code's entry: the bits it takes, the extra bits after it, what it is and its value.
struct Entry {
    uint8_t bits = 0, extra = 0, kind = 0;
    uint16_t value = 0;
};
enum : uint8_t { kNothing, kLiteral, kCopy, kEnd, kMore };  // kMore: `value` is where the longer codes with this start are, `extra` their index's bits

template <unsigned Main, size_t Room>
struct Table {
    std::array<Entry, Room> entries;

    // From the codes' lengths, 1 to 15 (0: unused). False: no such set of codes.
    template <typename What>
    bool make(std::span<const uint8_t> lengths, What what) {
        std::array<uint32_t, 16> count{}, next{};
        for (const uint8_t l : lengths) ++count[l];
        count[0] = 0;
        unsigned longest = 15;
        while (longest && !count[longest]) --longest;
        uint32_t code = 0, used = 0;
        for (unsigned l = 1; l <= 15; ++l) {
            code = (code + count[l - 1]) << 1;
            next[l] = code;
            used += count[l] << (15 - l);
        }
        // Every bit pattern must mean something, but for one code alone (or none: no distances at all).
        const bool whole = used == 1u << 15, alone = longest == 0 || (longest == 1 && count[1] == 1);
        if (!whole && !alone) return false;
        if (!whole) std::fill(entries.begin(), entries.begin() + (size_t{1} << Main), Entry{});
        size_t free = size_t{1} << Main;
        const unsigned more = longest > Main ? longest - Main : 0;
        std::array<uint16_t, size_t{1} << Main> long_at;
        if (more) long_at.fill(0);
        for (size_t s = 0; s < lengths.size(); ++s) {
            const unsigned l = lengths[s];
            if (!l) continue;
            uint32_t c = next[l]++, reversed = 0;
            for (unsigned b = 0; b < l; ++b) reversed = reversed << 1 | (c & 1), c >>= 1;
            Entry e = what(s);
            e.bits = uint8_t(l);
            if (l <= Main) {
                for (size_t i = reversed; i < size_t{1} << Main; i += size_t{1} << l) entries[i] = e;
                continue;
            }
            const size_t start = reversed & ((1u << Main) - 1);
            if (!long_at[start]) {
                if (free + (size_t{1} << more) > Room) return false;
                long_at[start] = uint16_t(free);
                Entry to;
                to.kind = kMore, to.extra = uint8_t(more), to.value = uint16_t(free);
                entries[start] = to;
                free += size_t{1} << more;
            }
            for (size_t i = reversed >> Main; i < size_t{1} << more; i += size_t{1} << (l - Main)) entries[long_at[start] + i] = e;
        }
        return true;
    }
    Entry find(uint64_t bits) const {
        const Entry e = entries[bits & ((1u << Main) - 1)];
        if (e.kind != kMore) return e;
        return entries[e.value + ((bits >> Main) & ((1u << e.extra) - 1))];
    }
};
using Literals = Table<11, 2048 + 286 * 16>;
using Distances = Table<8, 256 + 30 * 128>;

Entry literal_entry(size_t s) {
    Entry e;
    if (s < 256) e.kind = kLiteral, e.value = uint16_t(s);
    else if (s == 256) e.kind = kEnd;
    else if (s < 265) e.kind = kCopy, e.value = uint16_t(s - 254);
    else if (s < 285) {
        const unsigned extra = unsigned(s - 261) / 4;
        e.kind = kCopy, e.extra = uint8_t(extra), e.value = uint16_t(((4 + ((s - 265) & 3)) << extra) + 3);
    } else if (s == 285) e.kind = kCopy, e.value = 258;
    return e;  // (286 and 287 mean nothing)
}
Entry distance_entry(size_t s) {
    Entry e;
    if (s < 4) e.kind = kCopy, e.value = uint16_t(s + 1);
    else if (s < 30) {
        const unsigned extra = unsigned(s) / 2 - 1;
        e.kind = kCopy, e.extra = uint8_t(extra), e.value = uint16_t(((2 + (s & 1)) << extra) + 1);
    }
    return e;
}

// `in`, with kPngPadding bytes after it, into exactly `size` bytes at `out`, which has kSlack more.
constexpr size_t kSlack = 258 + 32;
bool inflate(std::span<const uint8_t> in, uint8_t* const out, size_t size) {
    const uint8_t *p = in.data(), *const end = p + in.size();
    uint8_t *to = out, *const out_end = out + size;
    uint64_t hold = 0;
    unsigned held = 0;
    // At least 56 bits. (Read past the end, they are the padding's; how far is looked at in `beyond`.)
    const auto fill = [&] {
        hold |= load64(p) << held;
        p += (63 - held) >> 3;
        held |= 56;
    };
    const auto beyond = [&] { return p > end + 8; };
    const auto take = [&](unsigned n) {
        const uint32_t v = uint32_t(hold & ((uint64_t{1} << n) - 1));
        hold >>= n, held -= n;
        return v;
    };
    static const Literals fixed_literals = [] {
        std::array<uint8_t, 288> l;
        for (size_t i = 0; i < l.size(); ++i) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        Literals t;
        t.make(l, literal_entry);
        return t;
    }();
    static const Distances fixed_distances = [] {
        std::array<uint8_t, 32> l;
        l.fill(5);
        Distances t;
        t.make(l, distance_entry);
        return t;
    }();
    Literals own_literals;
    Distances own_distances;
    for (bool last = false; !last;) {
        fill();
        if (beyond()) return false;
        last = take(1) != 0;
        const uint32_t kind = take(2);
        if (kind == 3) return false;
        if (kind == 0) {  // stored: from the next whole byte on
            take(held & 7);
            p -= held / 8;
            hold = 0, held = 0;
            if (p > end || end - p < 4) return false;
            const uint32_t n = p[0] | uint32_t{p[1]} << 8, not_n = p[2] | uint32_t{p[3]} << 8;
            p += 4;
            if ((n ^ not_n) != 0xFFFF || size_t(end - p) < n || size_t(out_end - to) < n) return false;
            std::memcpy(to, p, n);
            to += n, p += n;
            continue;
        }
        const Literals* literals = &fixed_literals;
        const Distances* distances = &fixed_distances;
        if (kind == 2) {
            const size_t nl = take(5) + 257, nd = take(5) + 1, nm = take(4) + 4;
            if (nl > 286 || nd > 30) return false;
            constexpr std::array<uint8_t, 19> order{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            std::array<uint8_t, 19> meta{};
            for (size_t i = 0; i < nm; ++i) {
                if (held < 3) fill();
                meta[order[i]] = uint8_t(take(3));
            }
            Table<7, 128> metas;
            if (!metas.make(meta, [](size_t s) {
                    Entry e;
                    e.kind = kLiteral, e.value = uint16_t(s);
                    return e;
                })) return false;
            std::array<uint8_t, 286 + 30 + 138> lengths{};
            size_t n = 0;
            while (n < nl + nd) {
                fill();
                if (beyond()) return false;
                const Entry e = metas.find(hold);
                if (e.kind != kLiteral) return false;
                take(e.bits);
                if (e.value < 16) {
                    lengths[n++] = uint8_t(e.value);
                    continue;
                }
                if (e.value == 16 && n == 0) return false;
                const uint8_t what = e.value == 16 ? lengths[n - 1] : uint8_t{0};
                size_t times = e.value == 16 ? 3 + take(2) : e.value == 17 ? 3 + take(3) : 11 + take(7);
                while (times--) lengths[n++] = what;
            }
            if (n != nl + nd || !lengths[256]) return false;
            if (!own_literals.make(std::span(lengths).first(nl), literal_entry) || !own_distances.make(std::span(lengths).subspan(nl, nd), distance_entry))
                return false;
            literals = &own_literals, distances = &own_distances;
        }
        for (;;) {
            fill();
            Entry e = literals->find(hold);
            if (e.kind == kLiteral) {  // (three at most from one fill)
                *to++ = uint8_t(e.value);
                take(e.bits);
                e = literals->find(hold);
                if (e.kind == kLiteral) {
                    *to++ = uint8_t(e.value);
                    take(e.bits);
                    e = literals->find(hold);
                    if (e.kind == kLiteral) {
                        *to++ = uint8_t(e.value);
                        take(e.bits);
                        if (to > out_end || beyond()) return false;
                        continue;
                    }
                }
                fill();
            }
            if (e.kind == kEnd) {
                take(e.bits);
                break;
            }
            if (e.kind != kCopy) return false;
            take(e.bits);
            const size_t length = e.value + take(e.extra);
            fill();
            const Entry d = distances->find(hold);
            if (d.kind != kCopy) return false;
            take(d.bits);
            const size_t distance = d.value + take(d.extra);
            if (beyond() || to > out_end || size_t(to - out) < distance || size_t(out_end - to) < length) return false;
            const uint8_t* from = to - distance;
            uint8_t* const stop = to + length;
            if (distance >= 16) {
                do {
                    std::memcpy(to, from, 16);
                    to += 16, from += 16;
                } while (to < stop);
            } else if (distance == 1) {
                std::memset(to, *from, length);
            } else {
                // Double the repeated bytes until a 16-byte copy is safe. Advance by a whole
                // number of repetitions so the next copy can start at the same pattern offset.
                std::array<uint8_t, 32> pattern;
                std::memcpy(pattern.data(), from, distance);
                size_t filled = distance;
                while (filled < 16) {
                    std::memcpy(pattern.data() + filled, pattern.data(), filled);
                    filled *= 2;
                }
                const size_t step = filled == 16 ? 16 : filled / 2;
                do {
                    std::memcpy(to, pattern.data(), 16);
                    to += step;
                } while (to < stop);
            }
            to = stop;
        }
        if (to > out_end || beyond()) return false;
    }
    return to == out_end;
}

// Four bytes added without carrying from one to the next, and their averages.
uint32_t add4(uint32_t a, uint32_t b) { return ((a & 0x7F7F7F7Fu) + (b & 0x7F7F7F7Fu)) ^ ((a ^ b) & 0x80808080u); }
uint32_t average4(uint32_t a, uint32_t b) { return (a & b) + (((a ^ b) & 0xFEFEFEFEu) >> 1); }

// One row's filter undone into RGBA pixels, `above` the row before it (null: all zeros). `Size`: a pixel's bytes
// in the file, 3 or 4; `row` may be read a byte further. The channels never mix, so an alpha the file hasn't is
// only written over at the end.
template <size_t Size>
bool unfilter(uint8_t type, const uint8_t* row, uint8_t* to, const uint8_t* above, size_t width) {
    constexpr uint32_t kOpaque = Size == 3 ? (std::endian::native == std::endian::little ? 0xFF000000u : 0x000000FFu) : 0;
    const auto pixels = [&](auto undo) {
        uint32_t left = 0, corner = 0;
        for (size_t x = 0; x < width; ++x) {
            uint32_t v, up = 0;
            std::memcpy(&v, row + x * Size, 4);
            if (above) std::memcpy(&up, above + 4 * x, 4);
            left = undo(v, left, up, corner);
            corner = up;
            const uint32_t shown = left | kOpaque;
            std::memcpy(to + 4 * x, &shown, 4);
        }
    };
    switch (type) {
    case 0:
        if constexpr (Size == 4) std::memcpy(to, row, width * 4);
        else pixels([](uint32_t v, uint32_t, uint32_t, uint32_t) { return v; });
        return true;
    case 1: pixels([](uint32_t v, uint32_t left, uint32_t, uint32_t) { return add4(v, left); }); return true;
    case 2:
        if constexpr (Size == 4)
            if (above) {
                for (size_t i = 0; i < width * 4; ++i) to[i] = uint8_t(row[i] + above[i]);
                return true;
            }
        pixels([](uint32_t v, uint32_t, uint32_t up, uint32_t) { return add4(v, up); });
        return true;
    case 3: pixels([](uint32_t v, uint32_t left, uint32_t up, uint32_t) { return add4(v, average4(left, up)); }); return true;
    case 4: break;
    default: return false;
    }
    if (!above) {  // (the nearest of left, 0 and 0 to left is left)
        pixels([](uint32_t v, uint32_t left, uint32_t, uint32_t) { return add4(v, left); });
        return true;
    }
#if defined(QILIN_PNG_SSE2)
    const __m128i zero = _mm_setzero_si128(), low = _mm_set1_epi16(0xFF);
    const __m128i opaque = _mm_cvtsi32_si128(int(kOpaque));
    const auto load = [&](const uint8_t* p) {
        int v;
        std::memcpy(&v, p, 4);
        return _mm_unpacklo_epi8(_mm_cvtsi32_si128(v), zero);
    };
    __m128i a = zero, c = zero;
    for (size_t x = 0; x < width; ++x) {
        const __m128i b = load(above + 4 * x);
        const __m128i to_a = _mm_sub_epi16(b, c), to_b = _mm_sub_epi16(a, c), to_c = _mm_add_epi16(to_a, to_b);
        const auto size = [&](__m128i v) { return _mm_max_epi16(v, _mm_sub_epi16(zero, v)); };
        const __m128i pa = size(to_a), pb = size(to_b), pc = size(to_c);
        const __m128i least = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
        const auto choose = [](__m128i which, __m128i yes, __m128i no) { return _mm_or_si128(_mm_and_si128(which, yes), _mm_andnot_si128(which, no)); };
        const __m128i nearest = choose(_mm_cmpeq_epi16(least, pa), a, choose(_mm_cmpeq_epi16(least, pb), b, c));
        a = _mm_and_si128(_mm_add_epi16(load(row + Size * x), nearest), low);
        c = b;
        const int shown = _mm_cvtsi128_si32(_mm_or_si128(_mm_packus_epi16(a, a), opaque));
        std::memcpy(to + 4 * x, &shown, 4);
    }
#elif defined(QILIN_PNG_NEON)
    const auto load = [](const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return vcreate_u8(v);
    };
    const uint8x8_t opaque = vcreate_u8(kOpaque);
    uint8x8_t a = vdup_n_u8(0), c = vdup_n_u8(0);
    for (size_t x = 0; x < width; ++x) {
        const uint8x8_t b = load(above + 4 * x);
        const uint16x8_t pa = vabdl_u8(b, c), pb = vabdl_u8(a, c), pc = vabdq_u16(vaddl_u8(a, b), vshll_n_u8(c, 1));
        const uint16x8_t take_a = vandq_u16(vcleq_u16(pa, pb), vcleq_u16(pa, pc)), take_b = vcleq_u16(pb, pc);
        a = vadd_u8(load(row + Size * x), vbsl_u8(vmovn_u16(take_a), a, vbsl_u8(vmovn_u16(take_b), b, c)));
        c = b;
        const uint32_t shown = vget_lane_u32(vreinterpret_u32_u8(vorr_u8(a, opaque)), 0);
        std::memcpy(to + 4 * x, &shown, 4);
    }
#else
    for (size_t i = 0; i < width * 4; ++i) {
        if (Size == 3 && i % 4 == 3) {
            to[i] = 255;
            continue;
        }
        const int a = i >= 4 ? to[i - 4] : 0, b = above[i], c = i >= 4 ? above[i - 4] : 0;
        const int pa = b > c ? b - c : c - b, pb = a > c ? a - c : c - a, s = a + b - 2 * c, pc = s < 0 ? -s : s;
        to[i] = uint8_t(row[i / 4 * Size + i % 4] + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c));
    }
#endif
    return true;
}

}  // namespace

bool png_pixels(std::span<const uint8_t> file, uint32_t width, uint32_t height, std::vector<uint32_t>& rgba) {
    // The signature, then IHDR: 13 bytes, 8 bits a channel, RGB or RGBA, deflate, the one filter set, not interlaced.
    if (file.size() < 8 + 25 + 12 || be32(&file[8]) != 13 || std::memcmp(&file[12], "IHDR", 4) != 0) return false;
    if (be32(&file[16]) != width || be32(&file[20]) != height || !width || !height) return false;
    if (file[24] != 8 || (file[25] != 2 && file[25] != 6) || file[26] || file[27] || file[28]) return false;
    const size_t pixel = file[25] == 6 ? 4 : 3;
    // Its data, in one piece or many.
    std::span<const uint8_t> z;
    std::vector<uint8_t> joined;
    bool ended = false;
    for (size_t at = 33; !ended; ) {
        if (file.size() - at < 12) return false;
        const size_t length = be32(&file[at]);
        if (length > file.size() - at - 12) return false;
        const uint8_t* const type = &file[at + 4];
        if (std::memcmp(type, "IDAT", 4) == 0) {
            const auto piece = file.subspan(at + 8, length);
            if (z.empty() && joined.empty()) z = piece;
            else {
                if (joined.empty()) {
                    joined.reserve(file.size());
                    joined.assign(z.begin(), z.end());
                }
                joined.insert(joined.end(), piece.begin(), piece.end());
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            ended = true;
        } else if (!(type[0] & 0x20) || std::memcmp(type, "tRNS", 4) == 0) {
            return false;  // (a palette, one colour that is clear, or a chunk a reader must know)
        }
        at += 12 + length;
    }
    if (!joined.empty()) {
        const size_t whole = joined.size();
        joined.resize(whole + kPngPadding);
        z = std::span(joined).first(whole);
    }
    // zlib's two bytes: deflate, a window of 32K at most, no dictionary.
    if (z.size() < 6 || (z[0] & 0x0F) != 8 || z[0] >> 4 > 7 || (z[1] & 0x20) || (z[0] * 256u + z[1]) % 31) return false;
    const size_t stride = size_t{width} * pixel + 1, raw_size = stride * height;
    // (Deflate makes at most 1032 bytes of one: a small file that claims a huge picture asks for no memory.)
    if (raw_size / 1032 > z.size()) return false;
    std::vector<uint8_t> raw(raw_size + kSlack);
    if (!inflate(z.subspan(2), raw.data(), raw_size)) return false;
    const size_t line = size_t{width} * 4;
    rgba.resize(size_t{width} * height);
    const uint8_t* above = nullptr;
    for (size_t y = 0; y < height; ++y) {
        const uint8_t* const row = raw.data() + y * stride;
        uint8_t* const to = reinterpret_cast<uint8_t*>(rgba.data()) + y * line;
        if (!(pixel == 4 ? unfilter<4>(row[0], row + 1, to, above, width) : unfilter<3>(row[0], row + 1, to, above, width))) return false;
        above = to;
    }
    return true;
}

bool inflate_raw(std::span<const uint8_t> packed, std::string& out, size_t size) {
    out.resize(size + kSlack);
    const bool whole = inflate(packed, reinterpret_cast<uint8_t*>(out.data()), size);
    out.resize(whole ? size : 0);
    return whole;
}

}  // namespace qilin::host
