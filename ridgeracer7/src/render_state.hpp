// The RSX's drawing state as the renderer gives it to Vulkan: how primitives are assembled, how polygons are rasterised,
// the window's place on the surface, the logic operations. Pure functions, tested without a GPU (ridgeracer7/tests/render_test.cpp); what Vulkan can't do the same way is refused
// by name, never approximated.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "renderer.hpp"

namespace rr7 {

// What Vulkan draws a draw's vertices as.
enum class Topology : uint8_t { points, lines, line_strip, triangles, triangle_strip };
// Which vertex of a primitive gives its colour when shading is flat: `any` with smooth shading (the order is kept as it is),
// or the RSX's choice (SET_FLAT_SHADE_OP), which assemble() turns into Vulkan's (the first vertex of each primitive).
enum class Provoking : uint8_t { any, first, last };

struct Assembly {
    Topology topology = Topology::triangles;
    bool indexed = false;  // drawn through indices
    bool made = false;     // ...those assemble() made (in its `indices`), not the order it was given
    bool restart = false;  // ...the order given, kRestart in it, drawn with Vulkan's primitive restart (strips: kRestart is its index)
};

// The RSX's primitive (OpenGL's numbers plus one: 1 points, 2 lines, 4 a line strip, 5 triangles, 6 a triangle strip, 7 a fan,
// 8 quads, 9 a quad strip, 10 a polygon) over the vertices in `order` (kRestart ends one primitive and begins the next;
// `given_indexed`: the order is the game's indices, not 0, 1, 2...), as Vulkan draws it. Those Vulkan lacks, or may lack
// (fans, on portability devices), become lists of triangles: a quad (a, b, c, d) as (a, b, c) and (a, c, d), a fan's or
// polygon's triangles about its first vertex (*the diagonals are a stated choice*), a strip's keeping their alternate
// windings. With primitive restart a strip is drawn as it is, with Vulkan's (whose restart index for 32-bit indices is
// kRestart), and every piece of anything else made into a list. With flat shading every primitive is made into a list
// whose first vertex is the RSX's provoking one, its winding kept (a quad's diagonal then runs from the provoking vertex).
// `has_restart`: when the caller counted restart markers while reading the indices, reuse that result.
std::expected<Assembly, std::string> assemble(uint32_t primitive, std::span<const uint32_t> order, bool given_indexed, Provoking provoking,
                                              std::vector<uint32_t>& indices, std::optional<bool> has_restart = std::nullopt);

// A draw's indices read from guest memory (`count` of them, big-endian, 16-bit if `sixteen` else 32-bit) into `out`, with
// those equal to `restart_index` made kRestart where `restart` is on; and the range of the others, [lowest, highest]
// (lowest > highest: there are none). Vector code on x86-64 (SSE2) and ARM64 (NEON), else a loop: the same answer.
struct IndexRange {
    uint32_t lowest = UINT32_MAX, highest = 0;
    bool restarts = false;  // some kRestart was made
};
IndexRange read_indices(uint32_t* out, const uint8_t* from, uint32_t count, bool sixteen, bool restart, uint32_t restart_index);
// ...the loop alone (what the vector code is tested against).
IndexRange read_indices_plain(uint32_t* out, const uint8_t* from, uint32_t count, bool sixteen, bool restart, uint32_t restart_index);
// The list as 16-bit indices in the host's order at `out`, each index's low half: for a list whose indices are all under
// 65,535 (kRestart then the 16-bit restart index).
void narrow_indices(uint8_t* out, std::span<const uint32_t> indices);
// When the original 32-bit range includes UINT32_MAX, it shares the temporary marker used by read_indices.
// Recover those entries from the original words as the indices are rebased into the GPU's local range.
void rebase_indices_with_max(std::span<uint32_t> indices, const uint8_t* from, uint32_t lowest, uint32_t restart_index);

// Fragment words exchange their 16-bit halves in guest memory. Only these bytes describe the source kinds and branch bit.
inline bool fragment_has_inline_constant(const uint8_t* instruction) {
    return !(instruction[10] & 0x80) &&
           ((instruction[5] & 3) == 2 || (instruction[9] & 3) == 2 || (instruction[13] & 3) == 2);
}
// The translated shader's lookup key, using zero bytes in place of fragment inline constants.
uint64_t shader_program_key(std::span<const uint8_t> microcode, bool vertex);

// How polygons are rasterised: their faces' polygon mode (SET_FRONT_POLYGON_MODE, SET_BACK_POLYGON_MODE: OpenGL's POINT 0x1B00,
// LINE 0x1B01, FILL 0x1B02, and 0, as the system leaves it, taken as FILL) and whether polygon offset applies (the
// enable for the mode drawn in: SET_POLY_OFFSET_POINT_ENABLE, LINE, FILL). Vulkan has one polygon mode for both faces: faces
// drawn in different modes are refused, as are quads and polygons drawn as lines or points (made into triangles, they would
// show a diagonal's edge or points twice) and lines with the edge flag off. Points and lines aren't polygons: neither
// applies to them.
enum class PolygonMode : uint8_t { fill, line, point };
struct Rasterisation {
    PolygonMode mode = PolygonMode::fill;
    bool depth_bias = false;
};
struct PolygonState {
    uint32_t front_mode = 0, back_mode = 0;
    bool cull = false;
    uint32_t cull_face = 0;  // OpenGL's FRONT 0x404, BACK 0x405, FRONT_AND_BACK 0x408
    bool offset_point = false, offset_line = false, offset_fill = false;
    bool edge_flag = true;
};
std::expected<Rasterisation, std::string> rasterisation(uint32_t primitive, const PolygonState& s);

// A logic operation (SET_LOGIC_OP: OpenGL's CLEAR 0x1500 to SET 0x150F) as Vulkan's VkLogicOp, which lists them in the same
// order; none for any other value.
std::optional<uint32_t> logic_op(uint32_t gl);

// What of a draw's state the RSX has no such thing for, or the renderer doesn't take (a surface's format, a blend factor or
// equation, a stencil or logic operation, a face), by name: such a draw is left out before anything of it is done.
// (`taken`: the blending last looked at and taken, not looked at again while it stays: a race changes some state for most draws.)
struct BlendTaken {
    bool any = false;
    uint32_t source = 0, destination = 0, equation = 0;
};
std::optional<std::string> refused_state(const Draw& d, BlendTaken& taken);

// The window's place on the surface: the viewport as the translated vertex programs take it (rsx_spirv.hpp: clip_xy,
// clip_z, for a Vulkan viewport covering the surface) and the scissor, in the surface's pixels, clipped to it. The RSX's
// window coordinates (its scale and offset; y down from the top, or up from the bottom of a window `window_height` high)
// are the surface's less the window offset (SET_WINDOW_OFFSET: *a stated reading, as on NVIDIA's chips, of the window's
// origin on the surface: it moves the viewport and the scissor alike*).
struct WindowMapping {
    std::array<float, 8> push{};  // clip_xy, then clip_z
    // The Vulkan viewport's depth range: the RSX's clip range (SET_CLIP_MIN, CLIP_MAX), within [0, 1]. Vulkan clips z to
    // [0, 1] before its viewport maps it to this range, so clip_z maps the window z the game's scale and offset give into
    // [0, 1] over the range: what reaches the depth test is the same window z, and what lies past the range is clipped
    // there, as on the RSX, not at 0 and 1. An empty range (or one never set: both 0) is taken as [0, 1].
    float depth_min = 0.0f, depth_max = 1.0f;
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // the scissor: [x0, x1) by [y0, y1)
};
WindowMapping window_mapping(const Draw& d);

}  // namespace rr7
