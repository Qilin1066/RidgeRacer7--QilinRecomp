// The RSX's drawing, on Vulkan (renderer.cpp). The RSX thread (rsx.cpp)
// reads the commands and gathers each draw's state; this draws it.
//
// Guest memory is the truth wherever the game can look: draws are recorded
// into batches, surfaces stay on the GPU between the points where the game
// can look, and what was drawn goes back to guest memory when something
// first touches it (docs/runtime.md). The pure parts are render_formats
// (guest memory to the GPU and back), render_state (primitives, polygons, the
// window) and textures; renderer_pipelines makes the Vulkan objects.
//
// Runtime code: no std::format.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "textures.hpp"

namespace qilin::host {
struct Gpu;
}
// (Vulkan's handles, as vulkan_core.h declares them on a 64-bit host, so that this header needn't include it.)
typedef struct VkImage_T* VkImage;
typedef struct VkImageView_T* VkImageView;
typedef struct VkPipelineCache_T* VkPipelineCache;

namespace rr7 {

// A colour surface: where it is, how it is laid out.
struct Surface {
    uint32_t address = 0;  // in guest memory
    uint32_t pitch = 0, format = 0, width = 0, height = 0;
    bool operator==(const Surface&) const = default;
};

inline constexpr uint32_t kRestart = 0xffffffffu;

// A draw's index array in guest memory as the RSX reads it, and what the list given to the GPU follows from besides.
struct IndexArray {
    uint32_t address = 0, count = 0, size = 0;  // `count` indices of `size` bytes (2 or 4) from `address`
    uint32_t primitive = 0;
    uint32_t restart = 0, restart_index = 0;  // whether restart_index ends a primitive (else 0)
    bool operator==(const IndexArray&) const = default;
};
// Such a list as the renderer keeps it between draws (renderer.cpp), and what gathering a draw needs of it.
struct KeptList;
struct KeptIndicesFound {
    const KeptList* list = nullptr;
    uint32_t lowest = 0, vertices = 0;  // the lowest index, and how many vertices from it the list reaches
    bool restarts = false;              // some primitive is ended by the restart index
};

// The wraps of SET_CYLINDRICAL_WRAP that are drawn (renderer_pipelines.hpp: choose_wrap): TEXCOORD1's first component, the
// only one the game asks for.
inline constexpr uint32_t kWrapDrawn = 0x10;

// What of a draw follows from state the game changes only now and then: two draws gathered with the same `state_version`
// (never 0 for one the methods' state gave: rsx_state.hpp) have all of it the same, so that the renderer works out
// nothing of it again, nor a second thread is handed it again (rsx_render_thread.hpp).
struct DrawState {
    uint64_t state_version = 0;
    Surface color;
    uint32_t color_mask = 0;  // the RSX's: blue bit 0, green 8, red 16, alpha 24
    // The viewport: the RSX's scale and offset, its clip rectangle, the window's height and origin.
    std::array<float, 4> viewport_scale{}, viewport_offset{};
    // The depth range primitives are clipped to, in window z (SET_CLIP_MIN, CLIP_MAX: cellGcmSetViewport's min and max).
    float clip_min = 0.0f, clip_max = 1.0f;
    // SET_ZMIN_MAX_CONTROL (cellGcmSetZMinMaxControl): bits 0-3 cull at the near and far planes, 4-7 clamp the depth, 8-11
    // ignore w in that cull. Primitives are clipped at the depth range only where the first is on and the second off; else
    // their depth is clamped to it (Vulkan's depth clamp).
    uint32_t zmin_max_control = 1;
    bool depth_clipped() const { return (zmin_max_control & 0xf) != 0 && (zmin_max_control & 0xf0) == 0; }
    uint32_t clip_x = 0, clip_y = 0, clip_width = 0, clip_height = 0, window_height = 0;
    bool origin_bottom = false;
    uint32_t window_offset_x = 0, window_offset_y = 0;  // the window's origin on the surface (SET_WINDOW_OFFSET)
    uint32_t scissor_x = 0, scissor_y = 0, scissor_width = 0, scissor_height = 0;
    bool blend = false;
    uint32_t blend_src = 0, blend_dst = 0, blend_equation = 0;
    uint32_t blend_color = 0;  // SET_BLEND_COLOR: the constant colour's A, R, G, B bytes, high to low (for 8-bit surfaces)
    // SET_BLEND_COLOR2: on a 16-bit float surface (F_W16Z16Y16X16) the constant's blue (low half) and alpha (high half) as
    // halves, SET_BLEND_COLOR then holding red (low) and green (high). Read for that format alone (blend_constant_colour).
    uint32_t blend_color2 = 0;
    // The other colour targets' state: SET_BLEND_ENABLE_MRT (bits 1-3: blending on surfaces B, C, D) and SET_COLOR_MASK_MRT
    // (a nibble a target from bit 4: alpha bit 0, red 1, green 2, blue 3). Only surface A is drawn (a draw to others
    // stops the game by name), whose blending and mask are SET_BLEND_ENABLE and SET_COLOR_MASK, so these are kept only for
    // the renderer's census of state the game uses (renderer_report).
    uint32_t blend_enable_mrt = 0, color_mask_mrt = 0;
    bool logic = false;      // a logic operation in place of blending (SET_LOGIC_OP_ENABLE)
    uint32_t logic_op = 0;   // OpenGL's CLEAR 0x1500 to SET 0x150F (SET_LOGIC_OP)
    bool cull = false;
    uint32_t cull_face = 0, front_face = 0;
    // Flat shading (SET_SHADE_MODE), and whether a primitive's first vertex gives its colour rather than its last
    // (SET_FLAT_SHADE_OP).
    bool flat = false, flat_first = false;
    bool two_sided = false;  // back faces take the vertex program's back colours (SET_TWO_SIDE_LIGHT_EN)
    // The user clip planes (SET_USER_CLIP_PLANE_CONTROL): plane n's test in bits 4n to 4n + 3, 0 off, 1 LT, 2 GE.
    uint32_t clip_planes = 0;
    // Texture coordinates that go round a cylinder (SET_CYLINDRICAL_WRAP): four bits a coordinate, a bit a component.
    uint32_t cylindrical_wrap = 0;
    float point_size = 1.0f;  // points' sides in pixels (SET_POINT_SIZE)
    bool line_stipple = false;  // SET_LINE_STIPPLE: lines are drawn solid
    // The alpha test, for the fragment program (rsx_spirv.cpp): {reference, scale, -, -}, {less, equal, greater, -} passing.
    static constexpr std::array<float, 8> kAlphaTestOff{0, 0, 0, 0, 1, 1, 1, 0};
    std::array<float, 8> alpha_test = kAlphaTestOff;
    // The depth test: on or off, its function (OpenGL's NEVER 0x200 to ALWAYS 0x207), whether depth is written, and the
    // depth-stencil surface (format 2: Z24S8, a big-endian word of depth in the top 24 bits and stencil in the low 8).
    bool depth_test = false, depth_write = false;
    bool depth_surface = false;  // the depth-stencil surface is attached (for the depth test, the stencil test, or both)
    // The stencil test (OpenGL's functions and operations), the front faces' and the back faces' (the front's when it isn't
    // two-sided): function, reference, function mask, write mask, and the operations on failing, on the depth test failing,
    // on passing.
    struct Stencil {
        uint32_t func = 0x207, ref = 0, func_mask = 0xff, write_mask = 0xff, fail = 0x1e00, zfail = 0x1e00, zpass = 0x1e00;
        bool operator==(const Stencil&) const = default;
    };
    bool stencil_test = false;
    Stencil stencil_front, stencil_back;
    // Polygons (render_state.hpp: rasterisation): their faces' modes (OpenGL's POINT 0x1B00, LINE 0x1B01, FILL 0x1B02), polygon
    // offset's enable for each mode and its factor and units, the edge flag.
    uint32_t front_polygon_mode = 0, back_polygon_mode = 0;
    bool offset_point = false, offset_line = false, offset_fill = false;
    float bias_factor = 0, bias_units = 0;
    bool edge_flag = true;
    // The depth bounds test: the depth already stored at the pixel against [min, max], as Vulkan's.
    bool depth_bounds = false;
    float bounds_min = 0, bounds_max = 1;
    uint32_t depth_func = 0;
    Surface depth;
    bool operator==(const DrawState&) const = default;
};
using TextureUnits = std::array<TextureUnit, 16>;
// Its texture units, likewise.
struct DrawTextures {
    uint64_t textures_version = 0;
    uint32_t textures_changed = 0;  // the units written as this draw was gathered, a bit each
    TextureUnits textures{};
};
// Its vertex attributes' raw format words (SET_VERTEX_DATA_ARRAY_FORMAT), likewise.
struct DrawFormats {
    uint64_t formats_version = 0;
    std::array<uint32_t, 16> attribute_format{};
};
// Words of the vertex constants, [first, end).
struct ConstantWords {
    uint32_t first, end;
};
// And what is each draw's own.
struct DrawOwn {
    uint32_t primitive = 0, first = 0, count = 0;  // the vertices fetched: [first, first + count)
    uint32_t at = 0;  // the command's offset, for a stop's message
    bool indexed = false;
    bool restarts = false;  // some kRestart is among the indices
    bool logged = false;    // RR7_DRAWLOG: the renderer logs the fragment program's inline constants too
    // Where the fragment program is in guest memory. With `fragment_program` empty the renderer reads it there, at the draw
    // (GuestView::fragment_in_place, rsx_state.hpp).
    uint32_t fragment_address = 0;
    // The index array as the methods gave it, for what is read of guest memory after the state is gathered (read_draw).
    IndexArray index_source;
    const std::vector<uint8_t>* vertex_program = nullptr;  // big-endian microcode, one for the same bytes, kept for good (rsx_state.cpp)
    const float* vertex_constants = nullptr;  // 468 vec4
    uint64_t constants_version = 0;           // changes whenever any of them does
    // Their version at the draw gathered before, and the words of them that changed since: a few runs.
    uint64_t constants_before = 0;
    uint32_t constants_runs = 0;
    std::array<uint32_t, 16> attribute_address{};  // each vertex attribute's first vertex's
    uint32_t vertices_lowest = 0, vertices_highest = UINT32_MAX;  // the lowest and highest of those that have an array
    std::array<ConstantWords, 8> constants_changed{};
    // (To another thread's draw: the runs of the constants past constants_runs aren't copied.)
    void copy_from(const DrawOwn& d) {
        std::memcpy(static_cast<void*>(this), &d, offsetof(DrawOwn, constants_changed));
        for (uint32_t i = 0; i < d.constants_runs; ++i) constants_changed[i] = d.constants_changed[i];
    }
};
static_assert(std::is_trivially_copyable_v<DrawOwn> && std::is_standard_layout_v<DrawOwn>);

// One draw, as the RSX's methods left it.
struct Draw : DrawState, DrawTextures, DrawFormats, DrawOwn {
    std::vector<uint32_t> indices;  // when indexed: the order the vertices are drawn in, from 0 for `first`; kRestart ends a primitive
    // Where the indices are, if the renderer may keep their list (count 0: it may not); and its list, if it holds one of
    // these very bytes: `indices` is then empty, never read (renderer_kept_indices).
    IndexArray index_array;
    const KeptList* kept_indices = nullptr;
    size_t index_count() const { return kept_indices ? index_array.count : indices.size(); }
    std::vector<uint8_t> fragment_program;  // big-endian microcode, as the RSX reads it (halves exchanged), with its constants
};

// The device to draw with, and the lock every use of its queue takes (the window's presentation uses the queue too).
// `pipeline_folder`: where the pipelines made are recorded, with the driver's pipeline cache, for the next start to make
// them ahead (renderer_pipelines.hpp; the data folder; empty: nowhere).
// `recovering`: after a lost device: drawn more carefully (host::Gpu::care, and a step of it whatever the device was made with),
// and without the driver's pipeline cache on disk.
void renderer_start(qilin::host::Gpu& gpu, std::mutex& queue, const std::filesystem::path& pipeline_folder = {}, bool recovering = false);
// Anisotropic filtering at least this (1, 2, 4, 8 or 16; the settings' `anisotropy`) for the game's mipmapped, filtered
// textures, where the GPU has it: the game's own asks are kept where higher. Any thread; from the next draw.
void renderer_set_anisotropy(uint32_t at_least);
// Interpolated frames (the settings' interpolate): draw between the game's frames at the requested display cadence. The game's
// draws again, with their vertex constants (the matrices that place things) halfway; roughly twice the GPU's work. Any
// thread; from the next flip.
void renderer_set_interpolation(bool on, double refresh_hz = 120.0);
// AMD FSR 3 (fsr3/, AMD FidelityFX SDK v2.4.0) on the race's 3D scene, before its 2D (docs/runtime.md, "FSR 3"): `ratio`
// 0 off, 1 anti-aliasing at the render resolution, 1.5 to 2 the scene drawn that many times smaller each way and upscaled
// (the settings' fsr3: fsr3_ratio); `sharpness` RCAS's, 0 to 1; `frame_generation`, FSR 3's frame between each two of the
// game's (Frame::between, in place of renderer_set_interpolation's). Any thread; from the next flip.
void renderer_set_fsr3(float ratio, float sharpness, bool frame_generation);
// Whether this GPU can run FSR 3 (storage images without a format); false before renderer_start.
bool renderer_fsr3_available();
// Whether FSR 3 was given up for the run since this was last asked: it failed twice, the second time some seconds after the first.
bool renderer_take_fsr3_given_up();
// The render resolution, a whole multiple of the game's (1 to 4; the settings' render_resolution): the surfaces are drawn
// that many times larger in each direction. Any thread; from the next flip, at the most that fits where the GPU's images or its
// memory can't be that large.
void renderer_set_render_scale(uint32_t scale);
uint32_t renderer_render_scale();  // as it is drawn now
// What the graphics card takes of that many times: its images' size, and its memory as far as it tells. The window's thread.
uint32_t renderer_scale_for(uint32_t scale);
// The player chose a render resolution, the same as before perhaps: looked at anew at the next flip, where the last one asked for wasn't had.
void renderer_try_scale_again();
// How many pictures a second between the game's and with them the settings ask for (0: none), for what they take of the graphics memory.
void renderer_expect_interpolation(double hz);
// The render resolution the renderer went down to since this was last asked, as the graphics memory didn't hold more; else 0.
uint32_t renderer_take_lowered_scale();
// Whether the wide picture was given up for 16:9 since this was last asked, as the graphics memory didn't hold it at the game's own resolution.
bool renderer_take_lowered_width();
// The one drawn at where what was asked for wasn't begun with, as the graphics memory wouldn't hold it, since this was last asked; else 0.
uint32_t renderer_take_refused_scale();
// Whether the game's window is in front: behind another the system gives a program less graphics memory, for as long.
void renderer_set_in_front(bool in_front);
void renderer_set_original_display(bool original);
// The game's own motion blur (settings' motion_blur): false leaves its passes out. Any thread; from the next draw.
void renderer_set_motion_blur(bool on);
// A development aid, to compare pictures: textures that are a surface's picture copied from it rather than sampled from the
// surface itself. (RR7_COPY_SURFACES=1 at renderer_start.) The RSX's thread, between batches.
void renderer_set_copy_surfaces(bool copy);
// Widescreen: pictures `wide` times as wide as the game's (1: none; any thread, from the next flip), its display buffers'
// size (cellGcmSetDisplayBuffer: the surfaces that size are made wider). The game's 3D is widened by its own projection
// (machine.hpp: set_aspect_patch); its 2D, drawn with w 1, is narrowed back into the middle of the picture, except a quad
// over the whole picture drawn from surfaces or with no texture (an effect or a fade), which is stretched to the edges.
void renderer_set_widescreen(float wide);
// How much wider than 16:9 it is drawn now, and would be of `wide` (1 where the GPU's images aren't that large).
float renderer_widescreen();
float renderer_widescreen_for(float wide);
// Where the 2D goes on the display-sized surfaces (any thread, from the next draw). `mode` 0: a group of 2D draws wholly
// to one side of the picture (outside its middle fifth: the race's HUD, in its corners) is moved out to that edge of a
// wider picture; 1: all of it in the middle, the game's 16:9; 2: stretched over the whole width, as the game draws it.
// And such a group moved in from the picture's edges by `inset_x` of its width, and (if wholly in its top or bottom
// part too) from the top or bottom by `inset_y` of its height (0 to 0.25 each). The groups are the last frame's 2D draws
// that touch, by way of each other (a menu on its backdrop is one, in the middle); a draw's place is read from its
// vertices where its program has no matrix (fewer than four constants) and its first attribute is the position as
// floats in the clip space the viewport takes: anything else stays where it is.
void renderer_set_hud(unsigned mode, float inset_x, float inset_y);
void renderer_set_display_size(uint32_t width, uint32_t height);
// Texture packs (texture_packs.hpp): replacements read from `load`, every texture decoded saved to `dump` (either empty:
// none); or the load folder read again. Any thread, after renderer_start; taken up at the next batch.
void renderer_set_texture_packs(const std::filesystem::path& load, const std::filesystem::path& dump);
void renderer_reload_texture_packs();
bool renderer_started();
// The graphics device lost (host::device_lost). From the window's thread: waits until nobody draws, then lets go of the
// renderer whole, leaving guest memory touchable as it stands; renderer_start then makes another, on the device made again.
// What draws waits meanwhile, inside its next call, until host::device_made_again.
void renderer_let_go();
// The system runs out of memory: half the textures kept, those long unused, are let go at the next flushes. Any thread.
void renderer_low_memory();
// Says in the log what is known of the loss, before that: the driver's own report (VK_EXT_device_fault), and with care the
// rendering instance the GPU was in. From the window's thread; waits a second at most for who draws to come out.
void renderer_note_loss();
// For a wait inside the present sink (the game held at a flip): nothing of the renderer's is used while it lasts.
void renderer_while_away(const std::function<void()>& wait);
// Draws it, into a batch: surfaces stay on the GPU until the batch is flushed. Then what was drawn is written back to guest
// memory: when something first touches it (its pages are unreadable until then: renderer_fault), or at once where faults
// aren't handled or RR7_EAGER_WRITEBACK is set. The RSX's thread flushes at every point where the game may look (rsx.cpp); the renderer itself when a
// draw would read a surface drawn in the batch (a texture, or the same memory as another surface), or its batch is full.
void renderer_draw(const Draw& d);
// A clear (CLEAR_SURFACE) of whole pixels in a rectangle: the colour surface's four channels, the depth, the stencil.
struct Clear {
    bool color = false;  // all four channels (a clear of only some is done on guest memory: rsx.cpp)
    Surface color_surface;
    uint32_t color_value = 0;  // A8R8G8B8
    bool depth = false, stencil = false;
    Surface depth_surface;     // Z24S8
    uint32_t depth_value = 0;  // depth in the top 24 bits, stencil in the low 8
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // [x0, x1) by [y0, y1), within the surfaces
};
// Records it into the batch, on the surfaces kept on the GPU, as a draw would be.
void renderer_clear(const Clear& c);
// `why`: what asked for it, a short phrase (a timed run's report counts flushes by it).
void renderer_flush(const char* why);
// Every draw's vertices and new textures' texels so far read from guest memory (some are converted off the RSX's thread,
// renderer.cpp): before the RSX's get moves past a jump, call or return, or it runs out of commands (flushes see to it
// themselves).
void renderer_vertices_read();
// Whether something read since then would be missed if the game wrote over it now (its pages aren't read-only yet): get isn't to
// be shown to have moved before renderer_vertices_read. The RSX's drawing thread.
bool renderer_reads_unwatched();
// The first half of that alone, the vertices converted (the bench's stubs, which look at them in the middle of a batch).
void renderer_vertices_converted();
// The RSX is about to write these guest bytes itself (an inline transfer): the batch is flushed first only if a surface
// drawn in it overlaps them (so the bytes land after what was drawn); otherwise textures the batch has read from them
// are read again at their next use.
void renderer_guest_written(uint32_t address, uint64_t bytes, const char* why);
// The RSX has copied a picture of `rows` rows of `bytes` from one place in guest memory to another: one copied off the screen,
// all its width, is a screen's in a wider picture too, not one of the game's files (hud_groups.hpp's ScreenCopies). As the draws.
void renderer_screen_copied(uint32_t from, uint32_t from_pitch, uint32_t to, uint32_t to_pitch, uint32_t bytes, uint32_t rows);
// Such a copy of one player's half of a split screen made on the GPU, at the picture's own resolution and width: true where it was,
// and nothing is left to do in guest memory, which is given it only when something touches it there (as what is drawn: see
// renderer_flush). Else the caller copies in guest memory.
bool renderer_copy_screen(uint32_t from, uint32_t from_pitch, uint32_t to, uint32_t to_pitch, uint32_t bytes, uint32_t rows);
// The film decoder has written a picture to these guest bytes (after its RendererGuestWrite has ended): a texture wholly
// inside them is decoded at its next use without its bytes being hashed to see that they changed, and watched from then
// (its pages read-only) so that any other write to it is still seen. Any thread.
void renderer_film_picture_written(uint32_t address, uint64_t bytes);
uint64_t renderer_film_pictures();  // how many so far. Any thread.
// Host code is about to read or write these guest bytes through the host's system (a file read or write): any surface
// still to be written back there is written back first, since the system can't take a fault for it as code can.
void renderer_guest_access(uint32_t address, uint64_t bytes);
// A native writer that cannot retry a guest page fault. Pending GPU writes are
// resolved first; the renderer cannot protect or write back pages again until
// this guard is destroyed. Keep it only around the native memory write, outside
// decoder/object locks, and do not call back into the renderer while holding it.
class RendererGuestWrite {
public:
    RendererGuestWrite(uint32_t address, uint64_t bytes);
    ~RendererGuestWrite();
    RendererGuestWrite(const RendererGuestWrite&) = delete;
    RendererGuestWrite& operator=(const RendererGuestWrite&) = delete;

private:
    std::unique_lock<std::mutex> lock_;
};
// A fault at this guest address (fault.cpp): true if it was on a page of a surface still to be written back, which
// now has been, or a write to a page kept read-only for the textures on it (renderer.cpp), now writable, so the access
// can be made again.
bool renderer_fault(uint32_t address);
// Where the renderer's time has gone (a development aid: logged when a timed run ends).
void renderer_report();
// What the renderer has done so far, counted (for the bench).
struct RendererCounters {
    uint64_t draws = 0;
    uint64_t pipelines_ahead = 0, pipelines_drawing = 0, pipeline_waits = 0;  // made ahead, made for a draw, draws that waited
    uint64_t arena_bytes = 0;   // written by the CPU into the arenas: vertices, indices, constants, texels
    uint64_t copied_bytes = 0;  // copied by the GPU between buffers and images
    uint64_t kept_lists = 0;    // draws whose index list was kept from an earlier one
};
RendererCounters renderer_counters();
// The list the renderer keeps for this index array, if its guest bytes are still those it was made from; the draw then
// needs none of them read (GuestView::kept_indices, rsx_state.hpp). On the renderer's thread, just before that draw.
bool renderer_kept_indices(const IndexArray& array, KeptIndicesFound& found);
// The renderer's time so far, by part, in nanoseconds (a development aid: RR7_FRAME_TIMES, rsx.cpp, reports it a flip at
// a time). Write-backs when touched are counted by whether the RSX's thread touched (renderer_on_rsx_thread) or another.
// A draw's steps, timed with RR7_FRAME_TIMES besides the programs, textures, vertices and constants: what comes before the
// surfaces (the forms, the primitive's assembly, the rasterisation), the surfaces' entries and overlaps, room in the batch
// (a flush if full), the textures' uploads and copies, their descriptor set, the rendering instance opened, the pipeline
// found, the commands recorded.
enum class DrawStep : uint8_t { setup, surfaces, room, uploads, texture_sets, rendering, pipeline, commands, count };
inline constexpr size_t kDrawSteps = static_cast<size_t>(DrawStep::count);
struct RendererTimes {
    uint64_t draws = 0, draw_ns = 0, texture_ns = 0;  // renderer_draw, and its textures' part (hashing, decoding, waiting for write-backs)
    uint64_t hash_ns = 0, hash_bytes = 0, decode_ns = 0, decode_bytes = 0, surface_textures = 0;
    uint64_t upload_ns = 0;  // surfaces from guest memory
    uint64_t flushes = 0, flush_ns = 0, gpu_wait_ns = 0;
    uint64_t writebacks_rsx = 0, writeback_rsx_ns = 0, writebacks_other = 0, writeback_other_ns = 0;
    uint64_t gpu_draw_ns = 0;  // the GPU's own time on the batches finished
    uint64_t program_ns = 0, vertex_ns = 0, constant_ns = 0;  // parts of draw_ns: the programs found, the vertices and indices, the constants
    uint64_t watched_bytes = 0, watch_faults = 0;  // textures' bytes not hashed (their pages read-only), and writes to such pages
    uint64_t kept_vertex_bytes = 0;  // vertices' bytes drawn from a run kept between draws, not converted again
    // What a batch had read and hashed again as it used it once more, the game told in between that it may write there (get): runs
    // of vertices, index lists and textures, each those never watched, of them found changed, those that lost their watch to a
    // write there or beside, of them found changed (where a hash was there to tell); their bytes; how often the game was told.
    std::array<uint64_t, 12> read_again{};
    uint64_t read_again_bytes = 0, reads_told = 0;
    uint64_t pipeline_ns = 0;  // pipelines made when a draw needed them (part of draw_ns)
    uint64_t arena_bytes = 0;  // written by the CPU into the arenas (vertices, indices, constants, texels)
    std::array<uint64_t, 4> arena_kinds{};  // ...of which vertices, indices, constants, texels
    uint64_t evicted = 0, evict_ns = 0;  // textures let go at flushes (a few a flush, once the cache is past its size), and the time
    uint64_t images = 0, image_ns = 0;  // new textures' images made (vkCreateImage, its memory and view), and the time (part of draw_ns)
    // Surfaces' images made (the image, a smaller one at a larger render scale, the staging buffer), and the time, of which
    // the staging buffers'; surfaces grown (the batch flushed and the GPU waited for); flushes for a surface that overlaps
    // one drawn in the batch: the draw step "surfaces"'s parts.
    uint64_t surface_images = 0, surface_image_ns = 0, surface_staging_ns = 0, surface_grows = 0, surface_grow_ns = 0, overlap_flushes = 0, overlap_flush_ns = 0;
    // Staging buffers made (when first needed: a read from guest memory or a write-back); surfaces read in from guest memory
    // at a batch's first use, and the time, of which those read into a new image; first uses that replace every pixel
    // (nothing read); reads of guest memory of one colour, made a clear of the image.
    uint64_t surface_stagings = 0, surface_reads = 0, surface_read_ns = 0, fresh_reads = 0, fresh_read_ns = 0, surface_discards = 0, one_colour_reads = 0;
    std::array<uint64_t, kDrawSteps> step_ns{};  // a draw's steps (DrawStep), parts of draw_ns
};
RendererTimes renderer_times();
// Writes to the textures' read-only pages, surfaces written back when touched and the time that took (ns), all so far:
// cheap to read at every flip, for RR7_PROFILE_HITCH's report of a hitch (any thread).
struct RendererFaults {
    uint64_t watch_faults = 0, writebacks = 0, writeback_ns = 0;
};
RendererFaults renderer_faults();
// The Vulkan recording calls made since the last time asked, each's count a flip over `flips` flips, most first (counted
// only with RR7_FRAME_TIMES).
std::string renderer_vulkan_calls(double flips);
// The calling thread is the RSX's (for renderer_times).
void renderer_on_rsx_thread();
// Waits until the pipelines recorded by an earlier run are made (a development aid, for the bench); writes the pipelines
// to disk now (exit_process, as the program ends; any thread, after a save the cache's worker has begun). keep: the same on
// the cache's own thread, for while the game waits (the menu open, the window in the background): never in a race, whose
// pictures shared the processor and the disk with it. `begun`: the first time in such a wait (the driver is asked then whether
// its cache has grown by the window's pipelines and FSR 3's).
void renderer_pipelines_wait();
void renderer_pipelines_save();
void renderer_pipelines_keep(bool begun);
// The driver's cache the renderer's pipelines are made with, for the window's own; null without a renderer.
VkPipelineCache renderer_pipeline_cache();
// How long the game's drawing has waited for the graphics card so far, in nanoseconds (any thread).
uint64_t renderer_gpu_wait_ns();

// A flip's picture: RGBA8 pixels, `width` by `height`, rows packed; or (rgba null) one the renderer keeps on the GPU,
// numbered `gpu_frame` (renderer_frame_image).
// `between`: an interpolated frame at `phase` (0 to 1) between the previous and following native flips.
struct Frame {
    const uint8_t* rgba = nullptr;
    int gpu_frame = -1;
    uint32_t width = 0, height = 0;
    bool between = false;
    float phase = 0.5f;
    // `paced`: this flip and the pictures between that came with it are shown by their phases (picture_schedule.hpp), this
    // one at 1, `lead` less for each; `between_samples`: it lies between two of the display's samples, and isn't shown.
    float lead = 0.5f;
    bool paced = false, between_samples = false;
};
// Where a flip's picture goes (main.cpp: the window).
void set_present_sink(std::function<void(const Frame&)> sink);
void present_frame(const Frame& frame);
// The flip of the display buffer at `address`: true if it is a surface the renderer holds on the GPU, newer than guest
// memory, which is then copied to a picture of the renderer's own on the GPU and given to the present sink without
// passing through guest memory; false if guest memory holds it (the caller shows it from there).
bool renderer_flip(uint32_t address, uint32_t pitch, uint32_t width, uint32_t height);
// Resolve a frame slot to its current sampled image, opaque view, dimensions, display aspect and console raster height.
void renderer_frame_image(int gpu_frame, VkImage& image, VkImageView& view, uint32_t& width, uint32_t& height, float& aspect, uint32_t& lines);
// Hold from renderer_frame_image until the picture is presented. A flip changing the slot's image waits for it.
std::mutex& renderer_frames_mutex();
// Its pixels, read back (RGBA8, rows packed): a development aid, for pictures saved to files.
void renderer_frame_pixels(int gpu_frame, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height);

}  // namespace rr7
