#include "render_formats.hpp"

#include <cmath>

#include "texture_simd.hpp"

namespace rr7 {

namespace {

uint32_t load_be32(const uint8_t* p) {
    uint32_t w;
    std::memcpy(&w, p, 4);
    return std::byteswap(w);
}

// One component of a vertex attribute of the RSX's type `Type` (CELL_GCM_VERTEX_...), big-endian.
template <uint32_t Type>
float component(const uint8_t* p, uint32_t c) {
    if constexpr (Type == 1) return std::max(-1.0f, static_cast<float>(static_cast<int16_t>((p[2 * c] << 8) | p[2 * c + 1])) / 32767.0f);  // S1
    if constexpr (Type == 2) return std::bit_cast<float>(load_be32(p + 4 * c));                                                         // F
    if constexpr (Type == 3) return half_float(p + 2 * c);                                                                             // SF
    if constexpr (Type == 4) return static_cast<float>(p[c]) / 255.0f;                                                                 // UB
    if constexpr (Type == 5) return static_cast<float>(static_cast<int16_t>((p[2 * c] << 8) | p[2 * c + 1]));                         // S32K
    if constexpr (Type == 7) return static_cast<float>(p[c]);                                                                          // UB256
}
// (By its size, 1 to 4, known when compiled: each vertex's four floats made in registers and stored at once.)
template <uint32_t Type, uint32_t Size>
void decode_sized(const uint8_t* p, size_t stride, uint32_t count, float* out) {
    for (uint32_t v = 0; v < count; ++v, p += stride, out += 4) {
        float f[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        for (uint32_t c = 0; c < Size; ++c) f[c] = component<Type>(p, c);
        std::memcpy(out, f, sizeof f);
    }
}
template <uint32_t Type>
void decode_attribute(const uint8_t* p, size_t stride, uint32_t size, uint32_t count, float* out) {
    switch (size) {
    case 1: return decode_sized<Type, 1>(p, stride, count, out);
    case 2: return decode_sized<Type, 2>(p, stride, count, out);
    case 3: return decode_sized<Type, 3>(p, stride, count, out);
    default: return decode_sized<Type, 4>(p, stride, count, out);
    }
}

// An attribute's vertices in its own format: `Bytes` a component, `Size` given, `One` the fourth's value where three are.
// (All known when compiled: a vertex is a few loads, swaps and a store.)
template <class Word>
Word swapped(const uint8_t* p) {
    Word w;
    std::memcpy(&w, p, sizeof w);
    if constexpr (sizeof(Word) == 1) return w;
    else return std::byteswap(w);
}
template <class Word, uint32_t Size, uint32_t Padded, uint32_t One>
void encode_vertex(const uint8_t* p, uint8_t* out) {
    if constexpr (sizeof(Word) == 1 && Size == 4) {
        std::memcpy(out, p, 4);
    } else {
        for (uint32_t c = 0; c < Size; ++c) {
            const Word w = swapped<Word>(p + sizeof(Word) * c);
            std::memcpy(out + sizeof(Word) * c, &w, sizeof(Word));
        }
        if constexpr (Padded != Size) {
            const auto one = static_cast<Word>(One);
            std::memcpy(out + sizeof(Word) * 3, &one, sizeof(Word));
        }
    }
}

// A run of components that follow one another, each turned round.
template <class Word>
void encode_packed(const uint8_t* p, size_t components, uint8_t* out) {
    static constexpr simd::Table turned = [] {
        simd::Table at{};
        for (unsigned i = 0; i < 16; ++i) at[i] = static_cast<uint8_t>(i ^ (sizeof(Word) - 1));
        return at;
    }();
    constexpr size_t step = 16 / sizeof(Word);
    const simd::Bytes order = simd::load(turned);
    for (; components >= step; components -= step, p += 16, out += 16) simd::store(out, simd::shuffle(simd::load(p), order));
    for (; components > 0; --components, p += sizeof(Word), out += sizeof(Word)) {
        const Word word = swapped<Word>(p);
        std::memcpy(out, &word, sizeof word);
    }
}

// Vertices of three or four components apart from one another, a vertex a shuffle: 6 to 16 bytes in, 8 to 16 out. Each but
// the last is read and written up to 16 (or 8) bytes on, which are the next vertex's: false if the stride is less (or the
// vertices too few), and nothing is done.
template <class Word, uint32_t Size, uint32_t Padded, uint32_t One>
bool encode_interleaved(const uint8_t* p, size_t stride, uint32_t count, uint8_t* out) {
    constexpr size_t kIn = sizeof(Word) * Size, kOut = sizeof(Word) * Padded, kWide = kIn > 8 ? 16 : 8;
    static_assert(kIn > 4 && kOut >= 8 && kOut <= 16 && kOut <= kWide);
    if (stride < kWide || count < 2) return false;
    static constexpr simd::Table turned = [] {
        simd::Table at{};
        for (unsigned i = 0; i < 16; ++i) at[i] = static_cast<uint8_t>(i < kIn ? i ^ (sizeof(Word) - 1) : 0x80);
        return at;
    }();
    static constexpr simd::Table one = [] {
        simd::Table bytes{};
        if constexpr (Padded != Size)
            for (unsigned i = 0; i < sizeof(Word); ++i) bytes[kIn + i] = static_cast<uint8_t>(One >> (8 * i));
        return bytes;
    }();
    const simd::Bytes order = simd::load(turned), fourth = simd::load(one);
    for (uint32_t v = 1; v < count; ++v, p += stride, out += kOut) {
        if constexpr (kWide == 16) simd::store(out, simd::either(simd::shuffle(simd::load(p), order), fourth));
        else simd::store_low(out, simd::either(simd::shuffle(simd::load_low(p), order), fourth));
    }
    encode_vertex<Word, Size, Padded, One>(p, out);
    return true;
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void encode_interleaved_float2(const uint8_t* p, size_t stride, uint32_t count, uint8_t* out) {
    for (uint32_t v = 0; v < count; ++v, p += stride, out += 8) {
        // Swap the pair's bytes in one word, then restore the two components' order.
        uint64_t pair;
        std::memcpy(&pair, p, sizeof pair);
        pair = std::rotl(std::byteswap(pair), 32);
        std::memcpy(out, &pair, sizeof pair);
    }
}

template <uint32_t Bytes, uint32_t Size, uint32_t One>
void encode_sized(const uint8_t* p, size_t stride, uint32_t count, uint8_t* out) {
    using Word = std::conditional_t<Bytes == 4, uint32_t, std::conditional_t<Bytes == 2, uint16_t, uint8_t>>;
    constexpr uint32_t padded = Bytes < 4 && Size == 3 ? 4 : Size;
    constexpr uint32_t out_stride = (Bytes * padded + 3) / 4 * 4;
    if constexpr (Bytes == 1 && Size == 4) {
        if (stride == 4 && count) {
            std::memcpy(out, p, size_t{count} * 4);
            return;
        }
    }
    if constexpr (Bytes > 1 && padded == Size && out_stride == Bytes * Size) {
        if (stride == out_stride) {
            encode_packed<Word>(p, size_t{count} * Size, out);
            return;
        }
    }
    if constexpr (Bytes > 1 && Size >= 3) {
        if (encode_interleaved<Word, Size, padded, One>(p, stride, count, out)) return;
    }
    if constexpr (out_stride <= 8 && out_stride == Bytes * padded) {
        if (stride == 0 && count > 1) {
            uint8_t vertex[out_stride];
            encode_vertex<Word, Size, padded, One>(p, vertex);
            for (uint32_t v = 0; v < count; ++v, out += out_stride)
                std::memcpy(out, vertex, out_stride);
            return;
        }
    }
    for (uint32_t v = 0; v < count; ++v, p += stride, out += out_stride)
        encode_vertex<Word, Size, padded, One>(p, out);
}

template <uint32_t Bytes, uint32_t One>
void encode_type(uint32_t size, const uint8_t* p, size_t stride, uint32_t count, uint8_t* out) {
    switch (size) {
    case 1: return encode_sized<Bytes, 1, One>(p, stride, count, out);
    case 2: return encode_sized<Bytes, 2, One>(p, stride, count, out);
    case 3: return encode_sized<Bytes, 3, One>(p, stride, count, out);
    default: return encode_sized<Bytes, 4, One>(p, stride, count, out);
    }
}

}  // namespace

void encode_attributes(uint8_t f, const uint8_t* p, size_t stride, uint32_t count, uint8_t* out) {
    const uint32_t size = f >> 4;
    switch (f & 0xf) {
    case 1: return encode_type<2, 0x7fff>(size, p, stride, count, out);  // S1: 1.0 is 32767
    case 2:  // F (three floats are a format of their own)
        if (size == 2 && stride != 8 && stride != 0) return encode_interleaved_float2(p, stride, count, out);
        return encode_type<4, 0>(size, p, stride, count, out);
    case 3: return encode_type<2, 0x3c00>(size, p, stride, count, out);  // SF: 1.0 as a half
    case 4: return encode_type<1, 0xff>(size, p, stride, count, out);    // UB: 1.0 is 255
    case 5: return encode_type<2, 1>(size, p, stride, count, out);       // S32K
    case 7: return encode_type<1, 1>(size, p, stride, count, out);       // UB256
    default: break;
    }
}

float half_float(const uint8_t* p) {
    const uint16_t h = static_cast<uint16_t>((p[0] << 8) | p[1]);
    const uint32_t sign = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    if (e != 0 && e != 31) return std::bit_cast<float>((sign << 31) | ((e + 112) << 23) | (m << 13));
    const float v = e == 0 ? static_cast<float>(m) * 0x1p-24f : m ? NAN : INFINITY;
    return sign ? -v : v;
}

bool decode_attributes(uint32_t format, const uint8_t* p, size_t stride, uint32_t count, float* out) {
    const uint32_t type = format & 0xf, size = (format >> 4) & 0xf;
    if (!count || !size) {
        for (uint32_t v = 0; v < count; ++v) out[4 * v] = out[4 * v + 1] = out[4 * v + 2] = 0.0f, out[4 * v + 3] = 1.0f;
        return true;
    }
    if (size > 4) return false;
    switch (type) {
    case 1: decode_attribute<1>(p, stride, size, count, out); return true;
    case 2: decode_attribute<2>(p, stride, size, count, out); return true;
    case 3: decode_attribute<3>(p, stride, size, count, out); return true;
    case 4: decode_attribute<4>(p, stride, size, count, out); return true;
    case 5: decode_attribute<5>(p, stride, size, count, out); return true;
    case 7: decode_attribute<7>(p, stride, size, count, out); return true;
    default: return false;
    }
}

}  // namespace rr7
