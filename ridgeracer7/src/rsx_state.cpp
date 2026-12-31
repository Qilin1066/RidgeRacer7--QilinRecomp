#include "rsx_state.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>

#include "gcm.hpp"
#include "left_out.hpp"
#include "render_state.hpp"

namespace rr7 {

uint32_t guest_address(const GuestView& g, uint32_t location, uint32_t offset, const char* what) {
    // (Local memory's offsets were taken unchecked: past its 249 MB the RSX read uncommitted pages, and past 1 GiB the
    // address wrapped to low guest memory, read and written as the surface without a word.)
    if (location == 0) {
        if (offset >= kRsxLocalSize)
            leave_out("the RSX is to find %s at offset %08x of local memory, past its %08x bytes", what, offset, kRsxLocalSize);
        return kRsxLocal + offset;
    }
    const uint32_t address = g.io_address(offset);
    if (!address) leave_out("the RSX is to find %s at offset %08x of main memory, where nothing is mapped", what, offset);
    return address;
}

uint32_t surface_location(uint32_t object) {
    if (object == 0xFEED0000u) return 0;
    if (object == 0xFEED0001u) return 1;
    leave_out("a surface in context object %08x, which this runtime doesn't know", object);
}

ImageCopy image_copy(const RsxState& state, const GuestView& g, uint32_t place) {
    const uint32_t size = state[0xc314], width = size & 0xffff, height = size >> 16, out = state[0xc310], into = state[0x6300], format = state[0xc300];
    // (As the game's library writes them: A8R8G8B8 to it, or R5G6B5 to R5G6B5.)
    const uint32_t pixel = (into == 0xa || into == 0xb) && (format == 3 || format == 4) ? 4 : into == 4 && format == 7 ? 2 : 0;
    if (!pixel) leave_out("an image copied from format %u to a surface of format %u", format, into);
    if (state[0xc318] != 1u << 20 || state[0xc31c] != 1u << 20 || (place & 0x000f000fu))
        leave_out("an image copied with a scale (%08x by %08x, from %08x)", state[0xc318], state[0xc31c], place);
    // (The clip: the rectangle itself, in every copy the game's library makes.)
    if (state[0xc308] != out || state[0xc30c] != size) leave_out("an image copied within a clip (%08x %08x, of %08x %08x)", state[0xc308], state[0xc30c], out, size);
    ImageCopy c{};
    c.from_pitch = state[0xc404] & 0xffff, c.to_pitch = state[0x6304] >> 16, c.bytes = width * pixel, c.rows = height;
    if (!width || !height) return c;
    const uint64_t from = uint64_t{guest_address(g, surface_location(state[0xc184]), state[0xc408], "an image to copy")} +
                          uint64_t{place >> 20} * c.from_pitch + uint64_t{(place & 0xffff) >> 4} * pixel;
    const uint64_t to = uint64_t{guest_address(g, surface_location(state[0x6188]), state[0x630c], "a surface an image is copied to")} +
                        uint64_t{out >> 16} * c.to_pitch + uint64_t{out & 0xffff} * pixel;
    const auto span = [&](uint32_t pitch) { return uint64_t{height - 1} * pitch + c.bytes; };
    if (from > UINT32_MAX || to > UINT32_MAX || !rsx_can_read(static_cast<uint32_t>(from), span(c.from_pitch)) || !rsx_has(static_cast<uint32_t>(to), span(c.to_pitch)))
        leave_out("an image of %ux%u copied from %08llx to %08llx, which runs off the end of memory", width, height, static_cast<unsigned long long>(from),
                  static_cast<unsigned long long>(to));
    c.from = static_cast<uint32_t>(from), c.to = static_cast<uint32_t>(to);
    return c;
}

uint32_t surface_rows(uint32_t location, uint32_t offset, uint32_t pitch, uint32_t height) {
    if (location != 0 || !pitch || offset >= kRsxLocalSize || uint64_t{pitch} * height <= kRsxLocalSize - offset) return height;  // (nearly always: no division)
    return std::min(height, (kRsxLocalSize - offset + pitch - 1) / pitch);
}

namespace {

// A vertex program's bytes, big-endian, from its words: one vector for the same program however often the game uploads it,
// kept for good (they are the game's own, translated with it, so there are only so many), so that a draw and
// what the renderer knows of its program go by the pointer. Any thread.
const std::vector<uint8_t>* program_bytes(std::span<const uint32_t> words) {
    struct Program {
        std::vector<uint32_t> words;
        std::vector<uint8_t> bytes;
    };
    static std::mutex mutex;
    static std::unordered_multimap<uint64_t, std::unique_ptr<const Program>> programs;
    uint64_t h = words.size();
    for (const uint32_t w : words) h = (h ^ w) * 0xff51afd7ed558ccdull, h ^= h >> 32;
    const std::lock_guard lock(mutex);
    const auto [first, last] = programs.equal_range(h);
    for (auto it = first; it != last; ++it)
        if (std::ranges::equal(it->second->words, words)) return &it->second->bytes;
    auto program = std::make_unique<Program>();
    program->words.assign(words.begin(), words.end());
    program->bytes.resize(words.size() * 4);
    for (size_t i = 0; i < words.size(); ++i) {
        const uint32_t big = std::byteswap(words[i]);
        std::memcpy(program->bytes.data() + 4 * i, &big, 4);
    }
    return &programs.emplace(h, std::move(program))->second->bytes;
}

// What of a draw is kept between draws while no method changes it (DrawState).
void gather_kept_state(const RsxState& s, const GuestView& g, uint32_t at, DrawState& d) {
    const auto state = [&](uint32_t method) { return s[method]; };
    const auto state_float = [&](uint32_t method) { return s.as_float(method); };
    // The colour surface: only surface A, linear, not antialiased, in this first renderer.
    const uint32_t format = state(0x0208);
    if (((format >> 8) & 0xf) != 1) leave_out("a draw to a surface of type %u (not linear), which the renderer doesn't take yet (at offset %08x)", (format >> 8) & 0xf, at);
    if ((format >> 12) & 0xf) leave_out("a draw to an antialiased surface, which the renderer doesn't take yet (at offset %08x)", at);
    if (const uint32_t targets = state(0x0220); (targets & 0x11) == 0x11) note_left_out("the colour surfaces but A of draws to several, %#x (at offset %08x)", targets, at);
    else if (targets != 1) leave_out("a draw to colour targets %#x (only surface A is taken yet) (at offset %08x)", targets, at);
    d.color.format = format & 0x1f;
    d.color.pitch = state(0x020c);
    d.color.address = guest_address(g, surface_location(state(0x0194)), state(0x0210), "a colour surface");
    d.color.width = state(0x0200) >> 16, d.color.height = surface_rows(surface_location(state(0x0194)), state(0x0210), d.color.pitch, state(0x0204) >> 16);
    if ((state(0x0200) & 0xffff) || (state(0x0204) & 0xffff)) leave_out("a surface whose clip doesn't start at 0, 0 (at offset %08x)", at);
    // The window offset (SET_WINDOW_OFFSET: x in the low half, y in the high: *a stated reading*, as the RSX's other pairs).
    d.window_offset_x = state(0x02b8) & 0xffff, d.window_offset_y = state(0x02b8) >> 16;
    d.color_mask = state(0x0324);
    // What the first renderer doesn't take: said by name.
    d.depth_test = state(0x0a74) != 0;
    d.depth_write = d.depth_test && state(0x0a70) != 0;
    d.depth_func = d.depth_test ? state(0x0a6c) : 0;
    if (d.depth_test && (d.depth_func < 0x200 || d.depth_func > 0x207))
        leave_out("a depth test with function %#x (at offset %08x)", d.depth_func, at);
    // The depth bounds test (SET_DEPTH_BOUNDS_TEST_ENABLE, DEPTH_BOUNDS_MIN, MAX: floats) reads the depth surface too.
    d.depth_bounds = state(0x0380) != 0;
    d.bounds_min = d.depth_bounds ? state_float(0x0384) : 0.0f;
    d.bounds_max = d.depth_bounds ? state_float(0x0388) : 1.0f;
    d.stencil_test = state(0x0328) != 0;
    d.depth_surface = d.depth_test || d.stencil_test || d.depth_bounds;
    if (d.depth_surface) {
        const uint32_t depth_format = (format >> 5) & 7;  // 1 Z16, 2 Z24S8
        if (depth_format != 2) leave_out("a depth test on a depth surface of format %u, which the renderer doesn't take yet (at offset %08x)", depth_format, at);
        d.depth.format = depth_format, d.depth.pitch = state(0x022c);
        d.depth.address = guest_address(g, surface_location(state(0x0198)), state(0x0214), "a depth surface");
        d.depth.width = state(0x0200) >> 16, d.depth.height = surface_rows(surface_location(state(0x0198)), state(0x0214), d.depth.pitch, state(0x0204) >> 16);
    } else {
        d.depth = Surface{};
    }
    // Polygon offset (SET_POLY_OFFSET_POINT_ENABLE, LINE, FILL, SCALE_FACTOR, BIAS): Vulkan's depth bias, the slope factor and the
    // constant, for polygons drawn in a mode whose enable is on (render_state.hpp). The units are 2^-24 as on the RSX's 24-bit
    // depth, on D32S8 too where the GPU can force that (renderer_pipelines.hpp's DepthBiasForm).
    d.offset_point = state(0x0a60) != 0, d.offset_line = state(0x0a64) != 0, d.offset_fill = state(0x0a68) != 0;
    d.bias_factor = state_float(0x0a78), d.bias_units = state_float(0x0a7c);
    // Polygons' modes (SET_FRONT_POLYGON_MODE, BACK_POLYGON_MODE) and the edge flag (SET_EDGE_FLAG), which a polygon drawn as lines
    // needs on.
    d.front_polygon_mode = state(0x1828), d.back_polygon_mode = state(0x182c), d.edge_flag = state(0x1454) != 0;
    // The stencil test (NV30/40's: Mesa's nv30-40_3d.xml.h): 0x328 on, 0x32c write mask, 0x330 function, 0x334 reference,
    // 0x338 function mask, 0x33c/0x340/0x344 the operations on failing, the depth test failing, passing; the back faces' at
    // 0x348 on (two-sided) to 0x364.
    if (d.stencil_test) {
        const auto side = [&](uint32_t base) {
            Draw::Stencil st;
            st.write_mask = state(base + 4) & 0xff, st.func = state(base + 8), st.ref = state(base + 12) & 0xff, st.func_mask = state(base + 16) & 0xff;
            st.fail = state(base + 20), st.zfail = state(base + 24), st.zpass = state(base + 28);
            if (st.func < 0x200 || st.func > 0x207) leave_out("a stencil test with function %#x (at offset %08x)", st.func, at);
            return st;
        };
        d.stencil_front = side(0x0328);
        d.stencil_back = state(0x0348) ? side(0x0348) : d.stencil_front;
    } else {
        d.stencil_front = d.stencil_back = Draw::Stencil{};
    }
    // Flat shading (SET_SHADE_MODE: OpenGL's FLAT 0x1D00, SMOOTH 0x1D01, 0 as the system leaves it), with the provoking vertex
    // SET_FLAT_SHADE_OP gives: 0 a primitive's last, OpenGL's convention, 1 its first (*a stated reading*: NV40's FLATSHADE_FIRST,
    // as Mesa's driver names the method).
    const uint32_t shade = state(0x0368);
    d.flat = shade == 0x1d00;
    d.flat_first = false;
    if (d.flat) {
        const uint32_t op = state(0x1450);
        if (op > 1) leave_out("a draw with flat shading by %#x (SET_FLAT_SHADE_OP), which the renderer doesn't know (at offset %08x)", op, at);
        d.flat_first = op == 1;
    } else if (shade != 0 && shade != 0x1d01) {
        leave_out("a draw with shade mode %#x, which the renderer doesn't know (at offset %08x)", shade, at);
    }
    // A logic operation (SET_LOGIC_OP_ENABLE, SET_LOGIC_OP: OpenGL's), which replaces blending.
    d.logic = state(0x0374) != 0;
    d.logic_op = d.logic ? state(0x0378) : 0;
    // State this renderer doesn't take, refused by name rather than ignored: polygon stipple (Vulkan has none).
    // Two-sided colours (SET_TWO_SIDE_LIGHT_EN): on back faces the vertex program's back colours.
    d.two_sided = state(0x142c) != 0;
    // User clip planes (SET_USER_CLIP_PLANE_CONTROL: a plane's test in each of the low six nibbles, 0 off, 1 LT, 2 GE).
    d.clip_planes = state(0x1478);
    // The top two nibbles must be zero. In each other nibble, only one of bits 0 and 1 may be set.
    const uint32_t invalid_planes = (d.clip_planes & 0xffccccccu) | (d.clip_planes & (d.clip_planes << 1) & 0x00222222u);
    if (invalid_planes) {
        const unsigned plane = static_cast<unsigned>(std::countr_zero(invalid_planes)) / 4;
        const uint32_t test = (d.clip_planes >> (4 * plane)) & 0xf;
        leave_out("a draw with user clip plane %u's test %u, which the renderer doesn't know (at offset %08x)", plane, test, at);
    }
    if (state(0x147c)) leave_out("a draw with polygon stipple, which the renderer doesn't take yet (at offset %08x)", at);
    // Texture coordinates that go round a cylinder (SET_CYLINDRICAL_WRAP: four bits a coordinate; the game sets 0x10, the first
    // component of TEXCOORD1, for the courses' materials whose reflection is looked up by an angle): the RSX interpolates by the
    // short way over 1 to 0. That one is drawn so (renderer_pipelines.hpp: choose_wrap). Any other isn't, and each is said
    // once: a triangle across that seam has the whole picture squeezed into it.
    d.cylindrical_wrap = state(0x0238);
    if (const uint32_t others = d.cylindrical_wrap & ~kWrapDrawn; others) {
        static std::atomic<uint32_t> said{0};
        if (others & ~said.fetch_or(others, std::memory_order_relaxed))
            qilin::rt::log("the game asks for texture coordinates that wrap round a cylinder (%#x), of which %#x aren't drawn so: a texture may show a seam",
                           d.cylindrical_wrap, others);
    }
    // Points' size (SET_POINT_SIZE), for draws of points (renderer_pipelines.hpp: choose_points).
    d.point_size = state_float(0x1ee0);
    // Line stipple (SET_LINE_STIPPLE): refused by the renderer where lines are drawn (Vulkan 1.3 has none either).
    d.line_stipple = state(0x1db4) != 0;
    // The alpha test (SET_ALPHA_FUNC: OpenGL's NEVER 0x200 to ALWAYS 0x207, bit 0 less, bit 1 equal, bit 2 greater; SET_ALPHA_REF):
    // on 8-bit surfaces the reference's low byte against the alpha as stored. *Its reference on a float surface isn't known here.*
    if (state(0x0304)) {
        const uint32_t function = state(0x0308);
        if (function < 0x200 || function > 0x207) leave_out("an alpha test with function %#x (at offset %08x)", function, at);
        if (d.color.format != 8) leave_out("an alpha test on a surface of format %u, which the renderer doesn't take yet (at offset %08x)", d.color.format, at);
        d.alpha_test = {static_cast<float>(state(0x030c) & 0xff), 255.0f, 0, 0, float(function & 1), float((function >> 1) & 1), float((function >> 2) & 1), 0};
    } else {
        d.alpha_test = Draw::kAlphaTestOff;
    }
    if (state(0x173c)) leave_out("a draw with a base vertex index, which the renderer doesn't take yet (at offset %08x)", at);
    // The viewport and the window.
    for (unsigned i = 0; i < 4; ++i) d.viewport_offset[i] = state_float(0x0a20 + 4 * i), d.viewport_scale[i] = state_float(0x0a30 + 4 * i);
    d.clip_min = state_float(0x0394), d.clip_max = state_float(0x0398);
    d.zmin_max_control = state(0x1d78);
    d.clip_x = state(0x0a00) & 0xffff, d.clip_width = state(0x0a00) >> 16, d.clip_y = state(0x0a04) & 0xffff, d.clip_height = state(0x0a04) >> 16;
    const uint32_t window = state(0x1d88);
    d.window_height = window & 0xfff;
    // The window's origin field (bits 12 to 15): 1 has window y counting down from the top row. *A reading from evidence:
    // PSL1GHT always writes 1 with a negative y scale and its samples draw upright, and this game does the same (its logo
    // came out upside down when 1 was taken as the bottom).* What 0 does isn't known here.
    const uint32_t origin = (window >> 12) & 0xf;
    if (origin != 1) leave_out("a window with origin field %u, which the renderer doesn't take yet (at offset %08x)", origin, at);
    d.origin_bottom = false;
    if ((window >> 16) & 0xf) leave_out("a window whose pixel centres are on whole numbers, which the renderer doesn't take yet (at offset %08x)", at);
    d.scissor_x = state(0x08c0) & 0xffff, d.scissor_width = state(0x08c0) >> 16, d.scissor_y = state(0x08c4) & 0xffff, d.scissor_height = state(0x08c4) >> 16;
    d.blend = state(0x0310) != 0;
    d.blend_src = state(0x0314), d.blend_dst = state(0x0318), d.blend_equation = state(0x0320);
    d.blend_color = state(0x031c), d.blend_color2 = state(0x037c);
    d.blend_enable_mrt = state(0x036c), d.color_mask_mrt = state(0x0370);
    d.cull = state(0x183c) != 0;
    d.cull_face = state(0x1830), d.front_face = state(0x1834);
}

// The texture units of `units`, a bit each (DrawTextures).
void gather_textures(const RsxState& s, const GuestView& g, uint32_t units, DrawTextures& d) {
    // The enabled texture units and where their texels are (location 1: RSX memory, 2: main memory).
    for (; units; units &= units - 1) {
        const auto u = static_cast<uint32_t>(std::countr_zero(units));
        TextureUnit& t = d.textures[u];
        const uint32_t base = 0x1a00 + 32 * u;
        const uint32_t control = s[base + 0xc];
        if (!(control >> 31)) {
            // (Cleared already in most draws: not written again, so that a draw handed to another thread moves less.)
            if (t.control0 | t.address | t.format) t = {};
            continue;
        }
        // The eight consecutive hardware registers have the same order in TextureUnit.
        static_assert(offsetof(TextureUnit, border) - offsetof(TextureUnit, offset) == 7 * sizeof(uint32_t));
        std::memcpy(reinterpret_cast<std::byte*>(&t) + offsetof(TextureUnit, offset), &s.state[base / 4], 8 * sizeof(uint32_t));
        t.control3 = s[0x1840 + 4 * u];
        // (Units the program doesn't sample may be enabled with no texture at all: the renderer checks those it reads.)
        const uint32_t location = t.format & 3;
        t.address = (location == 1 || location == 2) ? guest_address(g, location == 1 ? 0 : 1, t.offset, "a texture") : 0;
    }
}

void gather(RsxState& s, const GuestView& g, uint32_t first, uint32_t count, bool indexed, uint32_t at, Draw& d) {
    const auto state = [&](uint32_t method) { return s[method]; };
    d.logged = false;
    // What follows from state left as it was at the draw before is left so (most of the draws of a race's frame change none
    // of it): only what the methods have changed since is gathered.
    if (const uint32_t changed = std::exchange(s.changed, 0)) {
        if (changed & kChangesState) s.state_version = next_draw_version();
        if (changed & kChangesFormats) s.formats_version = next_draw_version();
        if (changed & kChangesTextures) s.textures_before = std::exchange(s.textures_version, next_draw_version()), s.textures_since = changed & kChangesTextures;
    }
    if (d.state_version != s.state_version) d.state_version = s.state_version, gather_kept_state(s, g, at, d);
    d.textures_changed = 0;
    if (d.textures_version != s.textures_version) {
        d.textures_changed = d.textures_version == s.textures_before ? s.textures_since : kChangesTextures;
        d.textures_version = s.textures_version;
        gather_textures(s, g, d.textures_changed, d);
    }
    if (d.formats_version != s.formats_version) {
        d.formats_version = s.formats_version;
        std::memcpy(d.attribute_format.data(), &s.state[0x1740 / 4], d.attribute_format.size() * sizeof(uint32_t));
    }
    d.primitive = s.primitive, d.first = first, d.count = count, d.at = at;
    d.indexed = d.restarts = false;
    d.index_array = {}, d.index_source = {}, d.kept_indices = nullptr;
    if (indexed) {
        // The index array (SET_INDEX_ARRAY_ADDRESS, and INDEX_ARRAY_DMA: location in bit 0, type in bits 4 to 7, 0 32-bit and 1
        // 16-bit), from `first`: read in read_draw.
        const uint32_t dma = state(0x1820), type = (dma >> 4) & 0xf;
        if (type > 1 || (dma & ~0xf1u)) leave_out("an index array of format %08x, which the renderer doesn't take yet (at offset %08x)", dma, at);
        // Primitive restart (SET_RESTART_INDEX_ENABLE, RESTART_INDEX): the index that ends a primitive and starts the next,
        // marked in the list as kRestart for the renderer.
        const bool restart = state(0x1dac) != 0;
        const uint32_t size = type ? 2 : 4;
        const uint32_t array = guest_address(g, dma & 1, state(0x181c), "an index array");
        // (Inside the memory it begins in: past its end, the host read what isn't there and crashed.)
        const uint64_t last = uint64_t{state(0x181c)} + (uint64_t{first} + count) * size - 1;
        if (last > UINT32_MAX || (dma & 1 ? !g.io_address(static_cast<uint32_t>(last)) : last >= kRsxLocalSize))
            leave_out("an index array of %u indices from %u at %08x, past the end of memory (at offset %08x)", count, first, array, at);
        d.indexed = true;
        d.index_source = {array + first * size, count, size, s.primitive, restart, restart ? state(0x1db0) : 0};
    }
    const uint32_t vertex_base = state(0x1738);
    uint32_t lowest = UINT32_MAX, highest = 0;
    for (uint32_t a = 0; a < d.attribute_format.size(); ++a) {
        if ((d.attribute_format[a] >> 4) & 0xf) {
            const uint32_t offset = state(0x1680 + 4 * a);
            d.attribute_address[a] = guest_address(g, offset >> 31, (offset & 0x7fffffffu) + vertex_base, "a vertex array");
            lowest = std::min(lowest, d.attribute_address[a]), highest = std::max(highest, d.attribute_address[a]);
        } else {
            d.attribute_address[a] = 0;
        }
    }
    d.vertices_lowest = lowest, d.vertices_highest = highest;
    // The vertex program: from its start to the instruction marked last, as big-endian bytes (made again only when the
    // start or the programs' memory has changed since the last draw).
    {
        const uint32_t start = state(0x1ea0);
        if (start >= 512) leave_out("a vertex program started at slot %u, past the 512", start);
        if (start != s.made_start || s.program_version != s.made_version) {
            static_assert(std::tuple_size_v<decltype(s.made_before)> == size_t{1} << 5);
            RsxState::MadeProgram& made = s.made_before[start * 0x9e3779b1u >> 27];
            if (!made.program || made.start != start) {
                uint32_t last = start;
                while (last < 512 && !(s.program[4 * last + 3] & 1)) ++last;
                if (last == 512) leave_out("the vertex program from slot %u has no last instruction", start);
                made = {start, 4 * (last + 1), program_bytes({s.program.data() + size_t{4} * start, size_t{4} * (last + 1 - start)})};
            }
            s.made_program = made.program;
            s.made_start = start, s.made_version = s.program_version;
            s.made_end_word = made.end_word;
        }
        d.vertex_program = s.made_program;
    }
    // The fragment program's place (read in read_draw).
    {
        const uint32_t program = state(0x08e4);
        const uint32_t location = program & 3;
        if (location != 1 && location != 2) leave_out("a fragment program in location %u (at offset %08x)", location, at);
        d.fragment_address = guest_address(g, location == 1 ? 0 : 1, program & ~3u, "a fragment program");
    }
    // (Last, once nothing of the draw can be refused any more: the constants written since are handed on with a draw drawn.)
    d.vertex_constants = s.constants.data(), d.constants_version = s.constants_version;
    d.constants_before = std::exchange(s.constants_gathered, s.constants_version);
    d.constants_runs = std::exchange(s.constants_written_runs, 0);
    for (uint32_t i = 0; i < d.constants_runs; ++i) d.constants_changed[i] = s.constants_written[i];
}

}  // namespace

bool gather_state(RsxState& s, const GuestView& g, uint32_t first, uint32_t count, bool indexed, uint32_t at, Draw& d) {
    try {
        gather(s, g, first, count, indexed, at, d);
        return true;
    } catch (const LeftOut&) {
        // (What was gathered of it may be half the last draw's: the next draw gathers it all again.)
        d.state_version = d.textures_version = d.formats_version = 0;
        return false;
    }
}

uint32_t fragment_program_length(const uint8_t* memory, uint32_t address, uint32_t at) {
    for (uint32_t offset = 0;;) {
        // (Each instruction, and the constants after it, inside the 4 GiB: one running off the end was read past it.)
        if (uint64_t{address} + offset + 16 > (uint64_t{1} << 32))
            leave_out("the fragment program at %08x runs past the end of memory (at offset %08x)", address, at);
        const uint8_t* p = memory + address + offset;
        offset += fragment_has_inline_constant(p) ? 32 : 16;
        if (p[1] & 1) {
            if (uint64_t{address} + offset > (uint64_t{1} << 32))
                leave_out("the fragment program at %08x runs past the end of memory (at offset %08x)", address, at);
            return offset;
        }
        if (offset > 0x10000) leave_out("the fragment program at %08x has no end in 64 KiB", address);
    }
}

static bool read(const GuestView& g, Draw& d) {
    if (d.indexed) {
        // The indices, big-endian: the vertices fetched are the range they use, and the indices rebased to it.
        const auto& [base, count, size, primitive, restart, restart_index] = d.index_source;
        // (A list the renderer has kept, its bytes unchanged: not read again. Flat shading makes another list of them.)
        KeptIndicesFound kept;
        if (g.kept_indices && !d.flat) {
            d.index_array = d.index_source;
            g.kept_indices(d.index_array, kept);
        }
        if (kept.list) {
            d.indices.clear();
            d.kept_indices = kept.list, d.restarts = kept.restarts;
            d.first = kept.lowest, d.count = kept.vertices;
        } else {
            d.indices.resize(count);
            uint32_t* out = d.indices.data();
            // (Read, restarts marked and the range found in one pass of vector code, then rebased in a loop the compiler makes
            // vector code of. As loops with branches, a race's indices were a third of the draws' gathering.)
            const IndexRange range = read_indices(out, g.memory + base, count, size == 2, restart != 0, restart_index);
            if (range.lowest > range.highest) return false;  // (nothing but restarts)
            const uint32_t lowest = range.lowest, highest = range.highest;
            // (An index of FFFFFFFF from 0 made a count of 0 that the draw still reached past.)
            if (uint64_t{highest} - lowest + 1 > (uint64_t{1} << 24))
                leave_out("a draw whose indices span %u to %u, more vertices than the RSX draws (at offset %08x)", lowest, highest, d.at);
            d.restarts = range.restarts;
            if (lowest != 0) {
                if (!d.restarts)
                    for (uint32_t i = 0; i < count; ++i) out[i] -= lowest;
                else if (highest == kRestart)
                    rebase_indices_with_max(d.indices, g.memory + base, lowest, restart_index);
                else
                    for (uint32_t i = 0; i < count; ++i) out[i] = out[i] == kRestart ? kRestart : out[i] - lowest;
            }
            d.first = lowest, d.count = highest - lowest + 1;
        }
    } else {
        d.indices.clear();
    }
    if (g.fragment_in_place) d.fragment_program.clear();
    else {
        const uint8_t* const program = g.memory + d.fragment_address;
        d.fragment_program.assign(program, program + fragment_program_length(g.memory, d.fragment_address, d.at));
    }
    return true;
}

bool read_draw(const GuestView& g, Draw& d) {
    try {
        return read(g, d);
    } catch (const LeftOut&) {
        return false;
    }
}

bool gather_draw(RsxState& s, const GuestView& g, uint32_t first, uint32_t count, bool indexed, uint32_t at, Draw& d) {
    return gather_state(s, g, first, count, indexed, at, d) && read_draw(g, d);
}

}  // namespace rr7
