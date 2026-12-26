// The RSX's textures, read from guest memory: their fields and their texels.
//
// A texture unit is nine words of state (0x1A00 + 32 * unit for eight of
// them, 0x1840 + 4 * unit for the ninth). Their fields are as PSL1GHT's
// public headers give them (`docs/runtime.md`); what isn't taken yet stops
// the game by name.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>
#include <vector>

namespace rr7 {

struct TextureUnit {
    uint32_t address = 0;  // the texels' address in guest memory (from the offset and the format word's location)
    uint32_t offset = 0, format = 0, wrap = 0, control0 = 0, remap = 0, filter = 0, rect = 0, border = 0, control3 = 0;
    bool enabled() const { return control0 >> 31; }
    bool cube() const { return (format >> 2) & 1; }
};

// A texture's texels as RGBA8, or native-endian scalar float32 for X32_FLOAT (the image view applies its remap),
// every level one after the other, and what each level is.
struct Texels {
    uint32_t width = 0, height = 0, levels = 0;
    uint32_t faces = 1;  // 6 for a cube map: level_offset is then by face, then level
    std::vector<uint8_t> rgba;
    std::vector<size_t> level_offset;
    size_t guest_bytes = 0;  // how much of guest memory the texture covers
};

// Checks a texture's fields and finds how many bytes of guest memory it covers, without reading it; or what isn't taken.
std::expected<size_t, std::string> texture_extent(const TextureUnit& t);

// Whether a texture's texels are a colour surface's pixels as the renderer's image holds them: 2D, linear A8R8G8B8, one
// level, its channels as stored (the renderer then copies the surface's image on the GPU instead of reading guest memory).
bool texture_is_plain_argb(const TextureUnit& t);
// The same for a cube map: 6 if each of its faces is such a surface's pixels (linear A8R8G8B8, one level, the remap as
// stored), the faces `face_bytes` apart in guest memory; 1 for a 2D texture texture_is_plain_argb takes; else 0.
uint32_t texture_surface_faces(const TextureUnit& t, size_t* face_bytes = nullptr);
// For a descriptor that has already passed texture_extent.
uint32_t texture_surface_faces_validated(const TextureUnit& t, size_t* face_bytes);

// Reads a texture's texels from `memory` (guest memory); or what isn't taken, and the texture is not read.
std::expected<Texels, std::string> decode_texture(const TextureUnit& t, const uint8_t* memory);
// RGBA8 preview, including clamped scalar float textures.
std::expected<Texels, std::string> decode_texture_preview(const TextureUnit& t, const uint8_t* memory);

// The same in two steps, for decoding into memory of the caller's (the renderer's arena, on a worker thread): the layout,
// which checks the texture and places its levels without reading it, and the texels, written at `out` (layout.bytes of
// them), which can't fail. The layout holds all the decode needs of the unit.
// X32_FLOAT uploads native float words, with its channel remap applied by the image view; other formats upload RGBA8.
inline constexpr uint32_t kMostTextureLevels = 16;
inline constexpr uint32_t kTextureX32Float = 28;
// How the texels go to the GPU: RGBA8 (decoded on the CPU), native-endian float32 (X32_FLOAT), or as guest memory holds
// them, where the GPU samples that itself: B8's one byte a texel (as R8), DXT1/3/5's blocks (as BC1 with its 1-bit alpha, BC2,
// BC3), linear A8R8G8B8's bytes as they are (argb8: the image's R, G, B, A hold the texel's A, R, G, B, in a B8G8R8A8 image
// so that its format tells it from a decoded RGBA8 one). For those the channel remap is the image view's
// (texture_components), not applied to the texels.
enum class TexelForm : uint8_t { rgba8, float32, r8, bc1, bc2, bc3, argb8 };
// The native forms the GPU takes, for texture_layout_validated: B8 as R8, DXT as BC (textureCompressionBC), linear
// A8R8G8B8 copied (rows put together) rather than each texel's bytes turned round.
// A GPU may take some of the block formats and not all of textureCompressionBC (a Raspberry Pi's takes BC1 to BC3): each
// has its own bit.
inline constexpr uint32_t kNativeR8 = 1, kNativeBc1 = 2, kNativeArgb = 4, kNativeBc2 = 8, kNativeBc3 = 16;
inline constexpr uint32_t kNativeBc = kNativeBc1 | kNativeBc2 | kNativeBc3;

// Where each level begins, by face then level, in bytes from the layout's start: one face's levels held, the other faces
// the same a face's bytes on. (A layout is made, cleared and copied for every texture of every draw: with each of the 96
// places kept as a size_t it was 850 bytes.) Set with one face, then `faces_apart` gives the rest their distance.
class LevelOffsets {
public:
    class Place {
    public:
        operator size_t() const { return std::as_const(offsets_)[index_]; }
        Place& operator=(size_t offset) { return offsets_.first_[index_] = static_cast<uint32_t>(offset), *this; }

    private:
        friend class LevelOffsets;
        Place(LevelOffsets& offsets, size_t index) : offsets_(offsets), index_(index) {}
        LevelOffsets& offsets_;
        size_t index_;
    };
    size_t operator[](size_t index) const {
        return index < levels_ ? first_[index] : size_t{face_bytes_} * (index / levels_) + first_[index % levels_];
    }
    Place operator[](size_t index) { return Place(*this, index); }
    void faces_apart(size_t face_bytes, uint32_t levels) { face_bytes_ = static_cast<uint32_t>(face_bytes), levels_ = levels; }

private:
    std::array<uint32_t, kMostTextureLevels> first_{};
    uint32_t face_bytes_ = 0, levels_ = kMostTextureLevels;
};

struct TextureLayout {
    uint32_t width = 0, height = 0, levels = 0;
    uint32_t faces = 1;  // 6 for a cube map: level_offset is then by face, then level
    bool scalar_float() const { return format == 28; }  // RSX X32_FLOAT
    TexelForm form = TexelForm::rgba8;
    bool native() const { return form != TexelForm::rgba8 && form != TexelForm::float32; }
    size_t bytes = 0;    // in `form`, every level one after the other
    LevelOffsets level_offset;
    size_t guest_bytes = 0;  // how much of guest memory the texture covers
    // What decode_texels reads: the texels' address, format, pitch, and each channel out (R, G, B, A) as an index into
    // {A, R, G, B, 0, 255}.
    uint32_t address = 0, format = 0, pitch = 0;
    bool linear = false;
    bool float32 = false;
    std::array<uint8_t, 4> pick{};
};
std::expected<TextureLayout, std::string> texture_layout(const TextureUnit& t);
// Reuse a successful texture_extent result for the same descriptor. Still validates the channel remap. `native`: the
// native forms (kNativeR8, kNativeBc1...) the texels may be laid out in instead of RGBA8.
std::expected<TextureLayout, std::string> texture_layout_validated(const TextureUnit& t, size_t guest_bytes, uint32_t native = 0);
// For a native form: the image view's output R, G, B, A, each the image's channel (0 R, 1 G, 2 B, 3 A), 4 for zero or 5 for
// one, so that sampling it gives what the RGBA8 decode's texels would.
std::array<uint8_t, 4> texture_components(const TextureLayout& layout);
void decode_texels(const TextureLayout& layout, const uint8_t* memory, uint8_t* out);

// The sampler's fields, decoded: filters (0 nearest, 1 linear), the mip mode (0 none, 1 nearest, 2 linear), the three wrap
// modes (the RSX's numbers), the LOD bias and range, the anisotropy (1 to 16) and the border colour (A, R, G, B in bytes).
struct SamplerFields {
    uint32_t mag = 0, min = 0, mip = 0;
    std::array<uint32_t, 3> wrap{};
    float bias = 0, min_lod = 0, max_lod = 0;
    uint32_t anisotropy = 1;
    uint32_t border = 0;
};
std::expected<SamplerFields, std::string> decode_sampler(const TextureUnit& t);

}  // namespace rr7
