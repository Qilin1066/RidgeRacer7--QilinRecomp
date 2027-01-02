// The RSX's side of a frame, timed on the CPU with no game and no GPU: a synthetic frame of command words (2,000 draws with
// the state changes, vertex constant uploads and texture binds a race's frame has) run through the RSX's command
// processing and draw gathering (rsx_state.hpp) and the renderer's per-draw work (renderer.cpp), with every Vulkan call
// answered by a stub of this file's. The stubs also digest what the GPU would have been given (the draws, their vertices,
// indices, constants and push constants, the texels uploaded, the pipelines' state, the surfaces written back), so that a
// change meant to be faster can be shown to give the GPU exactly the same.
//
//   ridgeracer7_rsx_bench [--frames N] [--lazy] [--touch] [--native-write] [--float-textures] [--pipelines FOLDER [--expect-ahead|--no-memory-ahead|--keys-kept]]
//     --lazy       surfaces are written back when touched (as when faults are handled), not at every flush
//     --touch      ...and touched after every frame, as the game reading a surface would (implies --lazy)
//     --pipelines  the pipelines made are recorded in FOLDER (as the game records them in its data folder), and those an
//                  earlier run recorded there made ahead (waited for before the first frame)
//     --expect-ahead  fails unless every pipeline drawn with was made ahead (a second run on the same folder)
//     --native-write  checks that native output holds off page changes until its guard is released
//     --float-textures  checks X32_FLOAT image formats, remapped views and exact upload bytes
//     --depth-bounds or --depth-bounds-fallback  checks draws on GPUs with or without depth bounds
//     --left-out  checks that a draw the renderer can't do is left out and the next one drawn
//     --optional-features or --optional-features-fallback  checks logic operations and sampler limits
//     --discrete   the GPU's own memory is out of the CPU's reach: kept vertices are copied into it by the command buffer
//     --groups     draws come in groups of eight with the same textures and fragment constants, as a car's or the track's do
//     --surfaces   checks surfaces sampled, copied, flipped and written back, on a model of the images (stub_images)
//     --race       a frame shaped like a race's, its commands written by a game's thread as they are run, with the RSX in
//                  one thread and in two (--repeat N times each): the same digest; then timed in both
//     --cold       scenes never seen before, a thousand draws each: what their first, second and third frames cost, with the
//                  guest's pages really protected; and before that such scenes with the game and the RSX writing over
//                  vertices, indices and textures: every draw must be given what guest memory holds
//
// It prints microseconds per frame for each part, and the digest. In ctest it runs two frames, as a test that the whole
// path runs.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gcm.hpp"
#include "interpolation_cadence.hpp"
#include "kernel_sched.hpp"
#include "qilin/host/image.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/memory.hpp"
#include "qilin/rt/shaders.hpp"
#include "render_formats.hpp"
#include "renderer.hpp"
#include "rsx_render_thread.hpp"
#include "rsx_state.hpp"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#undef DrawState  // (a name of the renderer's)
#else
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

namespace {

// ---- The guest: its address space, the RSX's mapping of main memory ----

qilin::rt::AddressSpace* g_space = nullptr;
bool g_lazy = false, g_float_textures = false;
bool g_discrete = false, g_groups = false;
bool g_cold = false;  // (--cold: guest pages are protected in earnest, and the GPU's memory is touched as it is made)
uint32_t g_page_bytes = 4096;  // (the guest's pages: with --cold the host's own, or those asked for, --page-size)
bool g_verify_sampler_reuse = false;
bool g_verify_cube_shader = false;
unsigned g_cube_draws = 0;
constexpr uint32_t kCubeSpirv[] = {0x07230203u, 0x200301u};
std::unordered_set<VkImageView> g_cube_views;
VkShaderModule g_cube_module = VK_NULL_HANDLE;
unsigned g_sampler_creations = 0, g_sampler_borders = 0;
struct TextureUpload { uint32_t width, height; uint64_t digest; bool native; };
std::vector<TextureUpload>* g_texture_pack_uploads = nullptr;
enum class DepthBoundsCase { none, supported, unavailable };
DepthBoundsCase g_depth_bounds = DepthBoundsCase::none;
constexpr float kBoundsMin = 0.25f, kBoundsMax = 0.75f;
enum class OptionalFeatures { none, supported, unavailable };
OptionalFeatures g_optional_features = OptionalFeatures::none;
constexpr std::array<uint32_t, 3> kGuestLogic{0x1503, 0x1505, 0x1506};
constexpr std::array<VkLogicOp, 3> kVulkanLogic{VK_LOGIC_OP_COPY, VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_XOR};
bool g_checked_positive_bias = false, g_checked_negative_bias = false;
uint32_t g_float_images = 0, g_float_views = 0, g_float_remapped_views = 0, g_float_uploads = 0;
std::unordered_map<VkImage, VkFormat> g_image_formats;
constexpr uint32_t kIo = 0x20000000u, kIoSize = 16u << 20;  // main memory the RSX reads: the command stream
uint32_t io_address(uint32_t offset) { return offset < kIoSize ? kIo + offset : 0; }

// The RSX's memory, as the synthetic frame lays it out.
constexpr uint32_t kWidth = 1280, kHeight = 720, kPitch = kWidth * 4;
constexpr uint32_t kColour = 0, kDepth = 4u << 20, kVertices = 8u << 20, kIndices = 16u << 20, kTextures = 20u << 20, kFragment = 24u << 20;
constexpr uint32_t kDraws = 2000, kTextureCount = 64, kVertexStride = 32, kVerticesPerDraw = 100, kIndicesPerDraw = 150;

// ---- A digest of what the GPU is given ----

uint64_t g_digest = 0xcbf29ce484222325ull;
// (The texels uploaded are digested an upload at a time and added up: when in the batch an upload is recorded is the
// renderer's to choose, what it uploads isn't.)
uint64_t g_upload_digest = 0;
bool g_digesting = true;  // (off while timing: the digest reads far more than the renderer writes)
void digest(const void* p, size_t n) {
    if (!g_digesting) return;
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) g_digest = (g_digest ^ b[i]) * 0x100000001b3ull;
}
template <class T>
void digest_value(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    digest(&v, sizeof v);
}

// ---- Vulkan, stubbed ----

// Handles counted by type, so that one kind made more or less often (descriptor sets) leaves the others' numbers alone.
// (From the first number again on another device: a digest has them in it.)
uint32_t g_devices = 0;
template <class H>
H fake_handle() {
    static uintptr_t next = 0x10000;
    static uint32_t device = 0;
    if (std::exchange(device, g_devices) != g_devices) next = 0x10000;
    next += 16;
    return reinterpret_cast<H>(next);
}
// A buffer: its size, and where its memory is once bound.
struct FakeBuffer {
    VkDeviceSize size = 0;
    uint8_t* memory = nullptr;
};
template <class F>
struct Nop;
template <class R, class... A>
struct Nop<R(VKAPI_PTR*)(A...)> {
    static R VKAPI_PTR call(A...) {
        if constexpr (!std::is_void_v<R>) return R{};
    }
};
#define NOP(name) name = Nop<PFN_##name>::call

// What a pipeline fixes of a draw's GPU state, and what the command buffer's dynamic state commands set: at each draw the
// stubs digest the state in effect (the pipeline's, with its dynamic states taken from the command buffer), not handles,
// so that state moved out of the pipelines into dynamic state (or pipelines made fewer) can be shown to give the GPU the same.
struct GpuState {
    VkPrimitiveTopology topology{};
    VkBool32 restart = VK_FALSE;
    VkCullModeFlags cull = 0;
    VkFrontFace front{};
    VkPolygonMode polygon{};
    VkBool32 bias = VK_FALSE;
    float bias_constant = 0, bias_clamp = 0, bias_slope = 0;
    VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
    VkCompareOp depth_compare{};
    VkBool32 bounds = VK_FALSE;
    float bounds_min = 0, bounds_max = 0;
    VkBool32 stencil = VK_FALSE;
    VkStencilOpState stencil_front{}, stencil_back{};
    std::array<float, 4> blend_constants{};
};
void digest_stencil(const VkStencilOpState& s) {
    digest_value(s.failOp), digest_value(s.passOp), digest_value(s.depthFailOp), digest_value(s.compareOp);
    digest_value(s.compareMask), digest_value(s.writeMask), digest_value(s.reference);
}
void digest_state(const GpuState& s) {
    digest_value(s.topology), digest_value(s.restart), digest_value(s.cull), digest_value(s.front), digest_value(s.polygon);
    digest_value(s.bias), digest_value(s.bias_constant), digest_value(s.bias_clamp), digest_value(s.bias_slope);
    digest_value(s.depth_test), digest_value(s.depth_write), digest_value(s.depth_compare);
    digest_value(s.bounds), digest_value(s.bounds_min), digest_value(s.bounds_max);
    digest_value(s.stencil), digest_stencil(s.stencil_front), digest_stencil(s.stencil_back);
    for (const float c : s.blend_constants) digest_value(c);
}
// The dynamic states the renderer may use, as bits.
enum Dynamic : uint32_t {
    kCull = 1u << 0, kFront = 1u << 1, kTopology = 1u << 2, kRestart = 1u << 3, kDepthTest = 1u << 4, kDepthWrite = 1u << 5, kDepthCompare = 1u << 6,
    kBoundsTest = 1u << 7, kStencilTest = 1u << 8, kStencilOp = 1u << 9, kBiasEnable = 1u << 10, kBias = 1u << 11, kBounds = 1u << 12,
    kStencilCompareMask = 1u << 13, kStencilWriteMask = 1u << 14, kStencilReference = 1u << 15, kViewport = 1u << 16, kScissor = 1u << 17,
    kBlendConstants = 1u << 18,
};
uint32_t dynamic_bit(VkDynamicState d) {
    switch (d) {
    case VK_DYNAMIC_STATE_CULL_MODE: return kCull;
    case VK_DYNAMIC_STATE_FRONT_FACE: return kFront;
    case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: return kTopology;
    case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: return kRestart;
    case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: return kDepthTest;
    case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: return kDepthWrite;
    case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP: return kDepthCompare;
    case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE: return kBoundsTest;
    case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: return kStencilTest;
    case VK_DYNAMIC_STATE_STENCIL_OP: return kStencilOp;
    case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE: return kBiasEnable;
    case VK_DYNAMIC_STATE_DEPTH_BIAS: return kBias;
    case VK_DYNAMIC_STATE_DEPTH_BOUNDS: return kBounds;
    case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK: return kStencilCompareMask;
    case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK: return kStencilWriteMask;
    case VK_DYNAMIC_STATE_STENCIL_REFERENCE: return kStencilReference;
    case VK_DYNAMIC_STATE_VIEWPORT: return kViewport;
    case VK_DYNAMIC_STATE_SCISSOR: return kScissor;
    case VK_DYNAMIC_STATE_BLEND_CONSTANTS: return kBlendConstants;
    default: qilin::rt::fatal("the bench's stubs don't know dynamic state %d", static_cast<int>(d));
    }
}
// A pipeline as made: its fixed state, which of it is dynamic, its shaders and their constants, its blending, formats and
// vertex input.
struct PipelineRecord {
    GpuState state;
    uint32_t dynamic = 0;
    std::array<VkShaderModule, 2> modules{};
    std::vector<uint8_t> specialisation;
    VkPipelineColorBlendAttachmentState blend{};
    VkBool32 logic = VK_FALSE;
    VkLogicOp logic_op{};
    VkFormat colour{}, depth{}, stencil{};
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkVertexInputBindingDescription> bindings;
};
std::mutex g_pipelines_mutex;  // (pipelines may be made on the renderer's worker thread)
std::unordered_map<VkPipeline, PipelineRecord> g_pipelines;
std::unordered_map<VkShaderModule, uint64_t> g_modules;  // each module's code, hashed (not its handle: modules may be made in any order)
std::unordered_map<VkShaderModule, std::vector<std::pair<uint32_t, uint32_t>>> g_module_constants;  // a vertex program's constants read: runs, [first, end)
uint64_t g_pipelines_made = 0, g_depth_clears = 0;
VkClearDepthStencilValue g_depth_clear{};
uint32_t g_pipeline_cache_loads = 0;
std::optional<std::thread::id> g_no_pipeline_memory;  // --no-memory-ahead: the graphics memory is full while pipelines are made ahead, not on this thread
std::atomic<uint32_t> g_pipelines_refused{0};
uint32_t g_modules_asked = 0, g_modules_refused = 0;
bool g_scaled = false;  // --scaled: 2x and widescreen on a GPU that blits to no depth format (AMD's drivers)
VkDeviceSize g_image_bytes = 256;  // what each image takes
std::set<VkImage> g_copied_images;  // made for copies alone
uint32_t g_marks = 0;   // numbers the renderer had the GPU write (vkCmdFillBuffer)

// What the command buffer has bound and set, for the digest at each draw.
struct Bound {
    std::array<const uint8_t*, 16> vertices{};  // by binding
    const uint8_t* indices = nullptr;
    VkIndexType index_type = VK_INDEX_TYPE_UINT32;
    std::array<uint32_t, 2> constant_offsets{};
    const uint8_t* arena = nullptr;  // the buffer set 0 points into (the batch's arena)
    const PipelineRecord* pipeline = nullptr;
    GpuState dynamic;  // the dynamic state set
    VkDescriptorSet textures = VK_NULL_HANDLE;
    VkRect2D scissor{};
    VkViewport viewport{};
    std::array<uint8_t, 64> push{};
} g_bound;
// What each texture set holds: (binding, view, sampler) for each texture written to it.
struct SetTexture {
    uint32_t binding;
    VkImageView view;
    VkSampler sampler;
};
std::unordered_map<VkDescriptorSet, std::vector<SetTexture>> g_sets;
std::unordered_map<VkBuffer, FakeBuffer*> g_buffers;
std::unordered_map<VkDescriptorSet, const uint8_t*> g_set_arenas;  // the buffer each set 0 points into
// Calls and barriers since the bench began.
// The index lists the draws are to be given (check_index_lists: null, not checked), as the plain reading of guest memory has
// them, and where each was: compared once the batch's uploads, which come last here, have been done.
struct ListGiven {
    std::vector<uint32_t> wanted;
    const uint8_t* given = nullptr;
    uint32_t count = 0;
    bool narrow = false;
};
std::vector<ListGiven>* g_lists = nullptr;
std::vector<ListGiven>* g_replayed_lists = nullptr;  // (those of the pictures in between's draws, in turn)
struct Calls {
    uint64_t barrier_calls = 0, image_barriers = 0, vertex_binds = 0, vertex_buffers = 0, constant_binds = 0, set_updates = 0, buffer_copies = 0;
} g_calls;
uint64_t g_vk_draws = 0;
// Rendering instances begun, and their attachments loaded (read from memory first: what a tiler would rather not) and
// cleared by their load operations.
uint64_t g_passes = 0, g_loads = 0, g_load_clears = 0;
// The attachments of the rendering instance being recorded that it doesn't store (1 colour, 2 depth and stencil), how many
// instances left one, and a check that nothing writes them.
uint32_t g_unstored = 0;
uint64_t g_unstored_passes = 0;
void check_stored(bool colour, bool depth) {
    if ((colour && (g_unstored & 1)) || (depth && (g_unstored & 2))) qilin::rt::fatal("an attachment is written in a rendering instance that doesn't store it");
}
void note_stores(const VkRenderingInfo* info) {
    g_unstored = 0;
    if (info->colorAttachmentCount && info->pColorAttachments[0].imageView && info->pColorAttachments[0].storeOp != VK_ATTACHMENT_STORE_OP_STORE) g_unstored |= 1;
    for (const VkRenderingAttachmentInfo* a : {info->pDepthAttachment, info->pStencilAttachment})
        if (a && a->storeOp != VK_ATTACHMENT_STORE_OP_STORE) g_unstored |= 2;
    if (g_unstored) ++g_unstored_passes;
    check_stored(info->colorAttachmentCount && info->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR,
                 (info->pDepthAttachment && info->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ||
                     (info->pStencilAttachment && info->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR));
}
VkRect2D g_render_area{};

// A vertex attribute's value as the GPU reads it, by its Vulkan format (little-endian components; missing ones 0, 0, 0, 1).
std::array<float, 4> read_attribute(VkFormat format, const uint8_t* p) {
    std::array<float, 4> v{0, 0, 0, 1};
    const auto f32 = [&](uint32_t c) {
        float x;
        std::memcpy(&x, p + 4 * c, 4);
        return x;
    };
    const auto s16 = [&](uint32_t c) {
        int16_t x;
        std::memcpy(&x, p + 2 * c, 2);
        return x;
    };
    const auto f16 = [&](uint32_t c) {
        const uint8_t be[2] = {p[2 * c + 1], p[2 * c]};
        return rr7::half_float(be);
    };
    const auto components = [](VkFormat one, VkFormat two, VkFormat f) { return f == one ? 1u : f == two ? 2u : 4u; };
    switch (format) {
    case VK_FORMAT_R32_SFLOAT: v[0] = f32(0); break;
    case VK_FORMAT_R32G32_SFLOAT: v[0] = f32(0), v[1] = f32(1); break;
    case VK_FORMAT_R32G32B32_SFLOAT: v[0] = f32(0), v[1] = f32(1), v[2] = f32(2); break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: v = {f32(0), f32(1), f32(2), f32(3)}; break;
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        for (uint32_t c = 0; c < components(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, format); ++c) v[c] = f16(c);
        break;
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
        for (uint32_t c = 0; c < components(VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, format); ++c) v[c] = std::max(-1.0f, static_cast<float>(s16(c)) / 32767.0f);
        break;
    case VK_FORMAT_R16_SSCALED:
    case VK_FORMAT_R16G16_SSCALED:
    case VK_FORMAT_R16G16B16A16_SSCALED:
        for (uint32_t c = 0; c < components(VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, format); ++c) v[c] = static_cast<float>(s16(c));
        break;
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
        for (uint32_t c = 0; c < components(VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, format); ++c) v[c] = static_cast<float>(p[c]) / 255.0f;
        break;
    case VK_FORMAT_R8_USCALED:
    case VK_FORMAT_R8G8_USCALED:
    case VK_FORMAT_R8G8B8A8_USCALED:
        for (uint32_t c = 0; c < components(VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, format); ++c) v[c] = static_cast<float>(p[c]);
        break;
    default: qilin::rt::fatal("the bench's stubs don't read vertex format %d", static_cast<int>(format));
    }
    return v;
}

std::span<const uint32_t> race_constants(const uint32_t* spirv);  // the constants one of --race's vertex programs reads, by its code; none for the others
uint64_t image_contents(VkImageView view);  // --cold: what was last uploaded to the image it is of
bool model_images();  // whether --surfaces's model of the images is on
// What a draw sees: its state, shaders, blending, textures, window, push constants, vertices (each attribute's values, as
// the GPU reads them through the pipeline's formats) and constants.
void digest_draw(uint32_t vertices) {
    if (!g_digesting) return;
    rr7::renderer_vertices_converted();  // (the vertices converted off the RSX's thread: in the arena by the time the GPU reads it)
    const PipelineRecord& p = *g_bound.pipeline;
    if (g_verify_cube_shader) {
        const auto& textures = g_sets.at(g_bound.textures);
        const auto unit = std::ranges::find(textures, 1u, &SetTexture::binding);
        const bool cube = g_cube_draws++ == 1;
        if (unit == textures.end() || g_cube_views.contains(unit->view) != cube || (p.modules[1] == g_cube_module) != cube)
            qilin::rt::fatal("texture unit 1 and its fragment shader disagree with the expected dimension");
    }
    GpuState s = p.state;
    const GpuState& d = g_bound.dynamic;
    if (p.dynamic & kCull) s.cull = d.cull;
    if (p.dynamic & kFront) s.front = d.front;
    if (p.dynamic & kTopology) s.topology = d.topology;
    if (p.dynamic & kRestart) s.restart = d.restart;
    if (p.dynamic & kDepthTest) s.depth_test = d.depth_test;
    if (p.dynamic & kDepthWrite) s.depth_write = d.depth_write;
    if (p.dynamic & kDepthCompare) s.depth_compare = d.depth_compare;
    if (p.dynamic & kBoundsTest) s.bounds = d.bounds;
    if (p.dynamic & kBounds) s.bounds_min = d.bounds_min, s.bounds_max = d.bounds_max;
    if (p.dynamic & kStencilTest) s.stencil = d.stencil;
    if (g_depth_bounds != DepthBoundsCase::none) {
        const bool supported = g_depth_bounds == DepthBoundsCase::supported;
        const auto bounds_states = p.dynamic & (kBoundsTest | kBounds);
        const auto expected_states = supported ? kBoundsTest | kBounds : 0u;
        if (bounds_states != expected_states || s.bounds != (supported ? VK_TRUE : VK_FALSE) ||
            (supported && (s.bounds_min != kBoundsMin || s.bounds_max != kBoundsMax)) ||
            !s.depth_test || !s.depth_write || !s.stencil)
            qilin::rt::fatal("the draw has incorrect depth bounds, depth or stencil state");
    }
    if (g_optional_features != OptionalFeatures::none) {
        const auto op = kVulkanLogic[((g_vk_draws - 1) % kDraws) % kVulkanLogic.size()];
        if (g_optional_features == OptionalFeatures::supported) {
            if (!p.logic || p.logic_op != op || p.blend.colorWriteMask != 15u) qilin::rt::fatal("incorrect hardware logic operation");
        } else if (p.logic || p.blend.blendEnable || p.blend.colorWriteMask != (op == VK_LOGIC_OP_NO_OP ? 0u : 15u)) {
            qilin::rt::fatal("incorrect logic operation fallback");
        }
    }
    if (p.dynamic & kBiasEnable) s.bias = d.bias;
    if (p.dynamic & kBias) s.bias_constant = d.bias_constant, s.bias_clamp = d.bias_clamp, s.bias_slope = d.bias_slope;
    if (p.dynamic & kBlendConstants) s.blend_constants = d.blend_constants;
    const std::pair<VkStencilOpState*, const VkStencilOpState*> faces[2] = {{&s.stencil_front, &d.stencil_front}, {&s.stencil_back, &d.stencil_back}};
    for (const auto& [face, set] : faces) {
        if (p.dynamic & kStencilOp) face->failOp = set->failOp, face->passOp = set->passOp, face->depthFailOp = set->depthFailOp, face->compareOp = set->compareOp;
        if (p.dynamic & kStencilCompareMask) face->compareMask = set->compareMask;
        if (p.dynamic & kStencilWriteMask) face->writeMask = set->writeMask;
        if (p.dynamic & kStencilReference) face->reference = set->reference;
    }
    const auto may_change = [](const VkStencilOpState& f) {
        return f.writeMask && (f.failOp != VK_STENCIL_OP_KEEP || f.depthFailOp != VK_STENCIL_OP_KEEP || f.passOp != VK_STENCIL_OP_KEEP);
    };
    if (!g_cold) check_stored(p.blend.colorWriteMask != 0, (s.depth_test && s.depth_write) || (s.stencil && (may_change(s.stencil_front) || may_change(s.stencil_back))));
    digest_state(s);
    for (const VkShaderModule m : p.modules) digest_value(g_modules.at(m));
    digest(p.specialisation.data(), p.specialisation.size());
    digest_value(p.blend), digest_value(p.logic), digest_value(p.logic_op), digest_value(p.colour), digest_value(p.depth), digest_value(p.stencil);
    digest_value(g_bound.scissor), digest_value(g_bound.viewport), digest(g_bound.push.data(), g_bound.push.size());
    if (g_bound.textures && !model_images())  // (the model says what they hold)
        for (const SetTexture& t : g_sets.at(g_bound.textures)) digest_value(t.binding), digest_value(g_cold ? image_contents(t.view) : reinterpret_cast<uint64_t>(t.view)), digest_value(t.sampler);
    for (const VkVertexInputAttributeDescription& a : p.attributes) {
        const auto binding = std::ranges::find_if(p.bindings, [&](const VkVertexInputBindingDescription& b) { return b.binding == a.binding; });
        if (binding == p.bindings.end()) qilin::rt::fatal("a pipeline's attribute %u reads binding %u, which it doesn't describe", a.location, a.binding);
        const uint32_t slot = a.binding;
        if (slot >= g_bound.vertices.size() || !g_bound.vertices[slot]) qilin::rt::fatal("a draw reads binding %u, which isn't bound", a.binding);
        digest_value(a.location);
        for (uint32_t v = 0; v < vertices; ++v) {
            const size_t at = a.offset + (binding->inputRate == VK_VERTEX_INPUT_RATE_INSTANCE ? 0 : size_t{v} * binding->stride);
            digest_value(read_attribute(a.format, g_bound.vertices[slot] + at));
        }
    }
    if (g_bound.arena) {
        // (The vertex constants its program reads: those the renderer must give it.)
        for (const auto& [first, end] : g_module_constants.at(p.modules[0]))
            digest(g_bound.arena + g_bound.constant_offsets[0] + size_t{first} * 16, size_t{end - first} * 16);
        digest(g_bound.arena + g_bound.constant_offsets[1], 32);
    }
}

// The memory allocated, for a device let go of with what is on it (--lost: host::Gpu::destroy does so).
std::mutex g_memory_mutex;
std::unordered_set<void*> g_memories;
constexpr VkDeviceSize kImageBlock = VkDeviceSize{64} << 20;  // rr7::TexturePool::kBlockBytes
std::unordered_set<void*> g_kept_blocks;                      // and those of 32 MB: kept vertices'
std::unordered_set<void*> g_image_blocks;                     // those of them that are so large
void end_device() {
    const std::lock_guard lock(g_memory_mutex);
    for (void* const m : g_memories) std::free(m);
    g_memories.clear(), g_image_blocks.clear(), g_kept_blocks.clear(), ++g_devices;
}

void stub_vulkan() {
    vkCreateBuffer = [](VkDevice, const VkBufferCreateInfo* info, const VkAllocationCallbacks*, VkBuffer* out) {
        *out = fake_handle<VkBuffer>();
        g_buffers[*out] = new FakeBuffer{info->size, nullptr};
        return VK_SUCCESS;
    };
    vkDestroyBuffer = [](VkDevice, VkBuffer b, const VkAllocationCallbacks*) {
        if (const auto it = g_buffers.find(b); it != g_buffers.end()) delete it->second, g_buffers.erase(it);
    };
    vkGetBufferMemoryRequirements = [](VkDevice, VkBuffer b, VkMemoryRequirements* req) {
        *req = {};
        req->size = g_buffers.at(b)->size, req->alignment = 256, req->memoryTypeBits = g_discrete ? 3 : 1;
    };
    vkGetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements* req) {
        *req = {};
        req->size = g_image_bytes, req->alignment = 256, req->memoryTypeBits = g_discrete ? 2 : 1;
    };
    vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* out) {
        void* const memory = std::calloc(1, info->allocationSize);
        if (g_cold && memory && !(g_discrete && info->memoryTypeIndex == 1)) std::memset(memory, 1, info->allocationSize);
        *out = reinterpret_cast<VkDeviceMemory>(memory);
        const std::lock_guard lock(g_memory_mutex);
        g_memories.insert(memory);
        if (info->allocationSize == kImageBlock) g_image_blocks.insert(memory);
        if (info->allocationSize == VkDeviceSize{32} << 20) g_kept_blocks.insert(memory);
        return VK_SUCCESS;
    };
    vkFreeMemory = [](VkDevice, VkDeviceMemory m, const VkAllocationCallbacks*) {
        {
            const std::lock_guard lock(g_memory_mutex);
            g_memories.erase(reinterpret_cast<void*>(m));
            g_image_blocks.erase(reinterpret_cast<void*>(m)), g_kept_blocks.erase(reinterpret_cast<void*>(m));
        }
        std::free(reinterpret_cast<void*>(m));
    };
    vkMapMemory = [](VkDevice, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void** out) {
        *out = reinterpret_cast<uint8_t*>(m) + offset;
        return VK_SUCCESS;
    };
    vkBindBufferMemory = [](VkDevice, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) {
        g_buffers.at(b)->memory = reinterpret_cast<uint8_t*>(m) + offset;
        return VK_SUCCESS;
    };
    vkCmdClearDepthStencilImage = [](VkCommandBuffer, VkImage, VkImageLayout, const VkClearDepthStencilValue* value, uint32_t, const VkImageSubresourceRange*) {
        ++g_depth_clears, g_depth_clear = *value;
    };
    NOP(vkBindImageMemory);
    vkGetPhysicalDeviceMemoryProperties = [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* p) {
        *p = {};
        p->memoryTypeCount = 1, p->memoryHeapCount = 1;
        p->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        p->memoryHeaps[0].size = VkDeviceSize{1} << 34;
        if (g_discrete) {
            p->memoryTypeCount = 2;
            p->memoryTypes[0].propertyFlags &= ~VkMemoryPropertyFlags{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
            p->memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        }
    };
    vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties* p) {
        p->linearTilingFeatures = p->optimalTilingFeatures = p->bufferFeatures = ~VkFormatFeatureFlags{0};
    };
    vkCmdFillBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, VkDeviceSize size, uint32_t word) {
        if (size != 4) qilin::rt::fatal("a mark of other than a word");
        std::memcpy(g_buffers.at(b)->memory + offset, &word, 4), ++g_marks;
    };
    vkCreateImage = [](VkDevice, const VkImageCreateInfo* info, const VkAllocationCallbacks*, VkImage* out) {
        *out = fake_handle<VkImage>();
        if (!(info->usage & ~VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT})) g_copied_images.insert(*out);
        if (g_float_textures || g_texture_pack_uploads) g_image_formats[*out] = info->format;
        if (g_float_textures && info->format == VK_FORMAT_R32_SFLOAT && info->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ++g_float_images;
        return VK_SUCCESS;
    };
    vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo* info, const VkAllocationCallbacks*, VkImageView* out) {
        if (g_copied_images.contains(info->image)) qilin::rt::fatal("a view of an image that is only copied to and from");
        if (g_float_textures && info->format == VK_FORMAT_R32_SFLOAT && info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) {
            const auto& c = info->components;
            if (c.g != VK_COMPONENT_SWIZZLE_R || c.b != VK_COMPONENT_SWIZZLE_R)
                qilin::rt::fatal("X32_FLOAT view lost scalar replication");
            if (c.r == VK_COMPONENT_SWIZZLE_R && c.a == VK_COMPONENT_SWIZZLE_R) ++g_float_views;
            else if (c.r == VK_COMPONENT_SWIZZLE_ZERO && c.a == VK_COMPONENT_SWIZZLE_ONE) ++g_float_remapped_views;
            else qilin::rt::fatal("X32_FLOAT view lost remap selectors");
        }
        *out = fake_handle<VkImageView>();
        if (g_verify_cube_shader && info->viewType == VK_IMAGE_VIEW_TYPE_CUBE) g_cube_views.insert(*out);
        return VK_SUCCESS;
    };
    NOP(vkDestroyImage);
    NOP(vkDestroyImageView);
    vkCreateSampler = [](VkDevice, const VkSamplerCreateInfo* info, const VkAllocationCallbacks*, VkSampler* out) {
        ++g_sampler_creations;
        if (g_verify_sampler_reuse && info->addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
            if (info->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK) g_sampler_borders |= 1;
            if (info->borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE) g_sampler_borders |= 2;
        }
        if (g_optional_features != OptionalFeatures::none && info->mipLodBias != 0.0f) {
            const bool supported = g_optional_features == OptionalFeatures::supported;
            if ((info->mipLodBias != 2.0f && info->mipLodBias != -2.0f) ||
                info->minLod != 3.0f || info->maxLod != 3.0f ||
                info->anisotropyEnable != (supported ? VK_TRUE : VK_FALSE) ||
                info->maxAnisotropy != (supported ? 4.0f : 1.0f))
                qilin::rt::fatal("incorrect sampler limits or anisotropy fallback");
            if (info->mipLodBias > 0.0f) g_checked_positive_bias = true;
            else g_checked_negative_bias = true;
        }
        digest_value(info->magFilter), digest_value(info->minFilter), digest_value(info->addressModeU), digest_value(info->maxLod);
        return *out = fake_handle<VkSampler>(), VK_SUCCESS;
    };
    vkCreateShaderModule = [](VkDevice, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks*, VkShaderModule* out) {
        const std::lock_guard lock(g_pipelines_mutex);
        // (Full memory refuses a shader as it does a pipeline: every other one here, for some pipelines to come as far as that.)
        if (g_no_pipeline_memory && std::this_thread::get_id() != g_no_pipeline_memory && ++g_modules_asked % 2) return ++g_modules_refused, VK_ERROR_OUT_OF_DEVICE_MEMORY;
        *out = fake_handle<VkShaderModule>();
        if (g_verify_cube_shader && info->pCode == kCubeSpirv) g_cube_module = *out;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < info->codeSize; ++i) h = (h ^ reinterpret_cast<const uint8_t*>(info->pCode)[i]) * 0x100000001b3ull;
        g_modules[*out] = h;
        // (A vertex program's constants read: all 468 where its table doesn't say.)
        std::vector<std::pair<uint32_t, uint32_t>> constants{{0, 468}};
        if (const std::span<const uint32_t> race = race_constants(info->pCode); !race.empty()) {
            constants.clear();
            for (const uint32_t c : race) constants.emplace_back(c, c + 1);
        } else for (size_t i = 0; i < qilin::rt::kTranslatedShaderCount; ++i)
            if (const qilin::rt::TranslatedShader& t = qilin::rt::kTranslatedShaders[i]; t.spirv == info->pCode && t.vertex && t.constants_end)
                constants = {{t.constants_first, t.constants_end}};
        g_module_constants[*out] = constants;
        return VK_SUCCESS;
    };
    vkCreateGraphicsPipelines = [](VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks*, VkPipeline* out) {
        if (g_no_pipeline_memory && std::this_thread::get_id() != g_no_pipeline_memory) return ++g_pipelines_refused, VK_ERROR_OUT_OF_DEVICE_MEMORY;
        const std::lock_guard lock(g_pipelines_mutex);
        for (uint32_t i = 0; i < count; ++i) {
            const VkGraphicsPipelineCreateInfo& info = infos[i];
            PipelineRecord p;
            GpuState& s = p.state;
            s.topology = info.pInputAssemblyState->topology, s.restart = info.pInputAssemblyState->primitiveRestartEnable;
            const VkPipelineRasterizationStateCreateInfo& r = *info.pRasterizationState;
            s.cull = r.cullMode, s.front = r.frontFace, s.polygon = r.polygonMode;
            s.bias = r.depthBiasEnable, s.bias_constant = r.depthBiasConstantFactor, s.bias_clamp = r.depthBiasClamp, s.bias_slope = r.depthBiasSlopeFactor;
            const VkPipelineDepthStencilStateCreateInfo& z = *info.pDepthStencilState;
            s.depth_test = z.depthTestEnable, s.depth_write = z.depthWriteEnable, s.depth_compare = z.depthCompareOp;
            s.bounds = z.depthBoundsTestEnable, s.bounds_min = z.minDepthBounds, s.bounds_max = z.maxDepthBounds;
            s.stencil = z.stencilTestEnable, s.stencil_front = z.front, s.stencil_back = z.back;
            if (info.pDynamicState)
                for (uint32_t k = 0; k < info.pDynamicState->dynamicStateCount; ++k) p.dynamic |= dynamic_bit(info.pDynamicState->pDynamicStates[k]);
            for (uint32_t k = 0; k < info.stageCount && k < 2; ++k) {
                p.modules[k] = info.pStages[k].module;
                // (The clip planes' tests. Not the constants a specialised pipeline is made by, rsx_spirv.hpp's 6 and a fragment
                // program's 0: it draws what the general one does, which stands in for it until the worker has made it.)
                if (const VkSpecializationInfo* sp = info.pStages[k].pSpecializationInfo; sp && k == 0) {
                    const auto* bytes = static_cast<const uint8_t*>(sp->pData);
                    for (uint32_t n = 0; n < sp->mapEntryCount; ++n)
                        if (const VkSpecializationMapEntry& e = sp->pMapEntries[n]; e.constantID < 6) p.specialisation.insert(p.specialisation.end(), bytes + e.offset, bytes + e.offset + e.size);
                }
            }
            p.blend = info.pColorBlendState->pAttachments[0];
            p.logic = info.pColorBlendState->logicOpEnable, p.logic_op = info.pColorBlendState->logicOpEnable ? info.pColorBlendState->logicOp : VkLogicOp{};
            for (const auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext)
                if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                    const auto& rendering = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(next);
                    p.colour = rendering.colorAttachmentCount ? rendering.pColorAttachmentFormats[0] : VK_FORMAT_UNDEFINED;
                    p.depth = rendering.depthAttachmentFormat, p.stencil = rendering.stencilAttachmentFormat;
                }
            const VkPipelineVertexInputStateCreateInfo& v = *info.pVertexInputState;
            p.attributes.assign(v.pVertexAttributeDescriptions, v.pVertexAttributeDescriptions + v.vertexAttributeDescriptionCount);
            p.bindings.assign(v.pVertexBindingDescriptions, v.pVertexBindingDescriptions + v.vertexBindingDescriptionCount);
            std::ranges::sort(p.attributes, {}, &VkVertexInputAttributeDescription::location);
            out[i] = fake_handle<VkPipeline>();
            g_pipelines[out[i]] = std::move(p);
            ++g_pipelines_made;
        }
        return VK_SUCCESS;
    };
    vkCreatePipelineCache = [](VkDevice, const VkPipelineCacheCreateInfo* info, const VkAllocationCallbacks*, VkPipelineCache* out) {
        if (info->initialDataSize) {
            if (!info->pInitialData || info->initialDataSize != 32) return VK_ERROR_INITIALIZATION_FAILED;
            const auto data = std::span(static_cast<const uint8_t*>(info->pInitialData), info->initialDataSize);
            if (!std::ranges::all_of(data, [](uint8_t byte) { return byte == 0; })) return VK_ERROR_INITIALIZATION_FAILED;
            ++g_pipeline_cache_loads;
        }
        return *out = fake_handle<VkPipelineCache>(), VK_SUCCESS;
    };
    vkGetPipelineCacheData = [](VkDevice, VkPipelineCache, size_t* size, void* data) {
        static std::atomic<bool> grew{false};
        if (!data) {
            *size = grew.load(std::memory_order_relaxed) ? 32 : 16;
            return VK_SUCCESS;
        }
        // The driver's cache grows once between the size query and the read.
        grew.store(true, std::memory_order_relaxed);
        *size = std::min<size_t>(*size, 32);
        std::memset(data, 0, *size);
        return *size == 32 ? VK_SUCCESS : VK_INCOMPLETE;
    };
    NOP(vkDestroyPipeline);
    NOP(vkDestroyPipelineCache);
    vkCmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags v) { g_bound.dynamic.cull = v; };
    vkCmdSetFrontFace = [](VkCommandBuffer, VkFrontFace v) { g_bound.dynamic.front = v; };
    vkCmdSetPrimitiveTopology = [](VkCommandBuffer, VkPrimitiveTopology v) { g_bound.dynamic.topology = v; };
    vkCmdSetPrimitiveRestartEnable = [](VkCommandBuffer, VkBool32 v) { g_bound.dynamic.restart = v; };
    vkCmdSetDepthTestEnable = [](VkCommandBuffer, VkBool32 v) { g_bound.dynamic.depth_test = v; };
    vkCmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32 v) { g_bound.dynamic.depth_write = v; };
    vkCmdSetDepthCompareOp = [](VkCommandBuffer, VkCompareOp v) { g_bound.dynamic.depth_compare = v; };
    vkCmdSetDepthBoundsTestEnable = [](VkCommandBuffer, VkBool32 v) {
        if (g_depth_bounds == DepthBoundsCase::unavailable) qilin::rt::fatal("set depth bounds enable without the feature");
        g_bound.dynamic.bounds = v;
    };
    vkCmdSetDepthBounds = [](VkCommandBuffer, float lo, float hi) {
        if (g_depth_bounds == DepthBoundsCase::unavailable) qilin::rt::fatal("set depth bounds without the feature");
        g_bound.dynamic.bounds_min = lo, g_bound.dynamic.bounds_max = hi;
    };
    vkCmdSetStencilTestEnable = [](VkCommandBuffer, VkBool32 v) { g_bound.dynamic.stencil = v; };
    vkCmdSetBlendConstants = [](VkCommandBuffer, const float c[4]) { std::memcpy(g_bound.dynamic.blend_constants.data(), c, 16); };
    vkCmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32 v) { g_bound.dynamic.bias = v; };
    vkCmdSetDepthBias = [](VkCommandBuffer, float constant, float clamp, float slope) {
        g_bound.dynamic.bias_constant = constant, g_bound.dynamic.bias_clamp = clamp, g_bound.dynamic.bias_slope = slope;
    };
    vkCmdSetStencilOp = [](VkCommandBuffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare) {
        if (faces & VK_STENCIL_FACE_FRONT_BIT) g_bound.dynamic.stencil_front.failOp = fail, g_bound.dynamic.stencil_front.passOp = pass,
                                                g_bound.dynamic.stencil_front.depthFailOp = depth_fail, g_bound.dynamic.stencil_front.compareOp = compare;
        if (faces & VK_STENCIL_FACE_BACK_BIT) g_bound.dynamic.stencil_back.failOp = fail, g_bound.dynamic.stencil_back.passOp = pass,
                                               g_bound.dynamic.stencil_back.depthFailOp = depth_fail, g_bound.dynamic.stencil_back.compareOp = compare;
    };
    vkCmdSetStencilCompareMask = [](VkCommandBuffer, VkStencilFaceFlags faces, uint32_t v) {
        if (faces & VK_STENCIL_FACE_FRONT_BIT) g_bound.dynamic.stencil_front.compareMask = v;
        if (faces & VK_STENCIL_FACE_BACK_BIT) g_bound.dynamic.stencil_back.compareMask = v;
    };
    vkCmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags faces, uint32_t v) {
        if (faces & VK_STENCIL_FACE_FRONT_BIT) g_bound.dynamic.stencil_front.writeMask = v;
        if (faces & VK_STENCIL_FACE_BACK_BIT) g_bound.dynamic.stencil_back.writeMask = v;
    };
    vkCmdSetStencilReference = [](VkCommandBuffer, VkStencilFaceFlags faces, uint32_t v) {
        if (faces & VK_STENCIL_FACE_FRONT_BIT) g_bound.dynamic.stencil_front.reference = v;
        if (faces & VK_STENCIL_FACE_BACK_BIT) g_bound.dynamic.stencil_back.reference = v;
    };
    vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out) {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) out[i] = fake_handle<VkCommandBuffer>();
        return VK_SUCCESS;
    };
    vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* out) {
        for (uint32_t i = 0; i < info->descriptorSetCount; ++i) out[i] = fake_handle<VkDescriptorSet>(), g_sets[out[i]].clear();
        return VK_SUCCESS;
    };
    vkFreeDescriptorSets = [](VkDevice, VkDescriptorPool, uint32_t count, const VkDescriptorSet* sets) {
        for (uint32_t i = 0; i < count; ++i) g_sets.erase(sets[i]);
        return VK_SUCCESS;
    };
    vkUpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet* writes, uint32_t, const VkCopyDescriptorSet*) {
        ++g_calls.set_updates;
        for (uint32_t i = 0; i < count; ++i) {
            if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                g_set_arenas[writes[i].dstSet] = g_buffers.at(writes[i].pBufferInfo->buffer)->memory;
                continue;
            }
            g_sets[writes[i].dstSet].push_back({writes[i].dstBinding, writes[i].pImageInfo->imageView, writes[i].pImageInfo->sampler});
        }
    };
    vkCreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* out) { return *out = fake_handle<VkFence>(), VK_SUCCESS; };
    vkCreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) { return *out = fake_handle<VkCommandPool>(), VK_SUCCESS; };
    vkCreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* out) { return *out = fake_handle<VkDescriptorPool>(), VK_SUCCESS; };
    vkCreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
        return *out = fake_handle<VkDescriptorSetLayout>(), VK_SUCCESS;
    };
    vkCreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) { return *out = fake_handle<VkPipelineLayout>(), VK_SUCCESS; };
    vkCreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo*, const VkAllocationCallbacks*, VkQueryPool* out) { return *out = fake_handle<VkQueryPool>(), VK_SUCCESS; };
    vkGetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t, size_t size, void* data, VkDeviceSize, VkQueryResultFlags) {
        std::memset(data, 0, size);
        return VK_SUCCESS;
    };
    NOP(vkResetDescriptorPool);
    NOP(vkResetCommandBuffer);
    NOP(vkResetCommandPool);
    NOP(vkBeginCommandBuffer);
    NOP(vkEndCommandBuffer);
    NOP(vkQueueSubmit);
    // (What the card says is left of its memory, asked now and then between frames: plenty.)
    vkGetPhysicalDeviceMemoryProperties2 = [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2* out) {
        out->memoryProperties = {};
        out->memoryProperties.memoryHeapCount = 1, out->memoryProperties.memoryHeaps[0] = {VkDeviceSize{8} << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    };
    NOP(vkQueueWaitIdle);
    NOP(vkDeviceWaitIdle);
    NOP(vkWaitForFences);
    NOP(vkResetFences);
    NOP(vkFlushMappedMemoryRanges);
    NOP(vkInvalidateMappedMemoryRanges);
    NOP(vkCmdResetQueryPool);
    NOP(vkCmdWriteTimestamp2);
    vkCmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo* d) {
        ++g_calls.barrier_calls, g_calls.image_barriers += d->imageMemoryBarrierCount;
        // (No stage or access left empty by mistake: a barrier that waits for nothing, or that nothing waits for.)
        for (uint32_t i = 0; i < d->imageMemoryBarrierCount; ++i)
            if (!d->pImageMemoryBarriers[i].srcStageMask || !d->pImageMemoryBarriers[i].dstStageMask || !d->pImageMemoryBarriers[i].dstAccessMask)
                qilin::rt::fatal("an image barrier without a stage or an access");
    };
    // (Copied as it is recorded: the renderer records these when the batch is flushed, its vertices converted by then.)
    vkCmdCopyBuffer = [](VkCommandBuffer, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* copies) {
        rr7::renderer_vertices_converted();
        ++g_calls.buffer_copies;
        for (uint32_t i = 0; i < count; ++i)
            std::memcpy(g_buffers.at(to)->memory + copies[i].dstOffset, g_buffers.at(from)->memory + copies[i].srcOffset, copies[i].size);
    };
    NOP(vkCmdBlitImage);
    NOP(vkCmdClearColorImage);
    // A rendering instance: an attachment cleared as it begins is digested as a clear of the whole area would be
    // (vkCmdClearAttachments), so that a clear made a load operation is shown to give the same.
    vkCmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo* info) {
        ++g_passes;
        note_stores(info);
        g_render_area = info->renderArea;
        VkClearAttachment clears[2] = {};
        uint32_t n = 0;
        for (uint32_t i = 0; i < info->colorAttachmentCount; ++i) {
            const VkRenderingAttachmentInfo& a = info->pColorAttachments[i];
            if (a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) ++g_loads;
            if (a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) clears[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, clears[n].colorAttachment = i, clears[n].clearValue.color = a.clearValue.color, ++n;
        }
        const VkRenderingAttachmentInfo* z = info->pDepthAttachment;
        const VkRenderingAttachmentInfo* st = info->pStencilAttachment;
        if ((z && z->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) || (st && st->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)) ++g_loads;
        const bool clear_depth = z && z->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR, clear_stencil = st && st->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
        if (clear_depth || clear_stencil) {
            clears[n].aspectMask = (clear_depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT} : 0u) | (clear_stencil ? VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT} : 0u);
            clears[n].clearValue.depthStencil = {z ? z->clearValue.depthStencil.depth : 0.0f, st ? st->clearValue.depthStencil.stencil : 0u};
            ++n;
        }
        if (!n) return;
        g_load_clears += n;
        for (uint32_t i = 0; i < n; ++i) digest_value(clears[i]);
        digest_value(VkClearRect{info->renderArea, 0, 1});
    };
    NOP(vkCmdEndRendering);
    NOP(vkCmdCopyImage);
    NOP(vkCmdCopyImageToBuffer);
    vkCmdSetViewport = [](VkCommandBuffer, uint32_t, uint32_t, const VkViewport* v) { g_bound.viewport = *v; };
    vkCmdClearAttachments = [](VkCommandBuffer, uint32_t count, const VkClearAttachment* clears, uint32_t, const VkClearRect* rects) {
        for (uint32_t i = 0; i < count; ++i) check_stored(clears[i].aspectMask == VK_IMAGE_ASPECT_COLOR_BIT, clears[i].aspectMask != VK_IMAGE_ASPECT_COLOR_BIT);
        for (uint32_t i = 0; i < count; ++i) digest_value(clears[i]);
        // (Its rectangle within the rendering's area: what is cleared.)
        VkClearRect rect = rects[0];
        const int32_t x1 = std::min(rect.rect.offset.x + static_cast<int32_t>(rect.rect.extent.width), g_render_area.offset.x + static_cast<int32_t>(g_render_area.extent.width));
        const int32_t y1 = std::min(rect.rect.offset.y + static_cast<int32_t>(rect.rect.extent.height), g_render_area.offset.y + static_cast<int32_t>(g_render_area.extent.height));
        rect.rect.offset.x = std::max(rect.rect.offset.x, g_render_area.offset.x), rect.rect.offset.y = std::max(rect.rect.offset.y, g_render_area.offset.y);
        rect.rect.extent = {static_cast<uint32_t>(std::max(0, x1 - rect.rect.offset.x)), static_cast<uint32_t>(std::max(0, y1 - rect.rect.offset.y))};
        digest_value(rect);
    };
    vkCmdSetScissor = [](VkCommandBuffer, uint32_t, uint32_t, const VkRect2D* r) { g_bound.scissor = *r; };
    vkCmdPushConstants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t offset, uint32_t size, const void* data) {
        std::memcpy(g_bound.push.data() + offset, data, size);
    };
    vkCmdBindPipeline = [](VkCommandBuffer, VkPipelineBindPoint, VkPipeline p) {
        const std::lock_guard lock(g_pipelines_mutex);
        g_bound.pipeline = &g_pipelines.at(p);
    };
    vkCmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t first, uint32_t, const VkDescriptorSet* sets, uint32_t dynamic_count,
                                 const uint32_t* dynamic) {
        if (first == 0 && dynamic_count == 2) ++g_calls.constant_binds, g_bound.constant_offsets = {dynamic[0], dynamic[1]}, g_bound.arena = g_set_arenas.at(sets[0]);
        if (first == 1) g_bound.textures = sets[0];
    };
    vkCmdBindVertexBuffers = [](VkCommandBuffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
        ++g_calls.vertex_binds, g_calls.vertex_buffers += count;
        for (uint32_t i = 0; i < count; ++i) g_bound.vertices.at(first + i) = g_buffers.at(buffers[i])->memory + offsets[i];
    };
    vkCmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, VkIndexType type) {
        g_bound.indices = g_buffers.at(b)->memory + offset, g_bound.index_type = type;
    };
    vkCmdDraw = [](VkCommandBuffer, uint32_t vertices, uint32_t, uint32_t, uint32_t) {
        ++g_vk_draws;
        digest_value(vertices);
        digest_draw(vertices);
    };
    vkCmdDrawIndexed = [](VkCommandBuffer, uint32_t indices, uint32_t, uint32_t first_index, int32_t, uint32_t) {
        ++g_vk_draws;
        if (g_replayed_lists) {
            const bool narrow = g_bound.index_type == VK_INDEX_TYPE_UINT16;
            g_replayed_lists->push_back({{}, g_bound.indices + size_t{first_index} * (narrow ? 2 : 4), indices, narrow});
        }
        if (g_lists) {
            const bool narrow = g_bound.index_type == VK_INDEX_TYPE_UINT16;
            g_lists->back().given = g_bound.indices + size_t{first_index} * (narrow ? 2 : 4), g_lists->back().count = indices, g_lists->back().narrow = narrow;
        }
        if (!g_digesting) return;
        rr7::renderer_vertices_converted();
        digest_value(indices);
        // (Digested as 32-bit indices whichever size they are given in, a primitive's restart as one.)
        uint32_t highest = 0;
        for (uint32_t i = 0; i < indices; ++i) {
            uint32_t index = 0;
            if (g_bound.index_type == VK_INDEX_TYPE_UINT16) {
                uint16_t narrow;
                std::memcpy(&narrow, g_bound.indices + (size_t{first_index} + i) * 2, 2);
                index = narrow == UINT16_MAX && g_bound.dynamic.restart ? rr7::kRestart : narrow;
            } else {
                std::memcpy(&index, g_bound.indices + (size_t{first_index} + i) * 4, 4);
            }
            digest_value(index);
            highest = std::max(highest, index);
        }
        digest_draw(highest + 1);
    };
    vkCmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer b, VkImage image, VkImageLayout, uint32_t count, const VkBufferImageCopy* copies) {
        rr7::renderer_vertices_converted();  // (texels decoded off the RSX's thread: in the arena by the time the GPU copies them)
        const FakeBuffer* from = g_buffers.at(b);
        if (g_float_textures && g_image_formats.at(image) == VK_FORMAT_R32_SFLOAT) {
            ++g_float_uploads;
            for (uint32_t i = 0; i < count; ++i)
                for (size_t texel = 0; texel < size_t{copies[i].imageExtent.width} * copies[i].imageExtent.height; ++texel) {
                    uint32_t bits;
                    std::memcpy(&bits, from->memory + copies[i].bufferOffset + texel * 4, 4);
                    if (bits != 0xc0200000u) qilin::rt::fatal("X32_FLOAT upload changed float bits or included row padding");
                }
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto& copy = copies[i];
            const auto* bytes = from->memory + copy.bufferOffset;
            const auto form = g_image_formats.find(image);
            const bool native = g_texture_pack_uploads && form != g_image_formats.end() && form->second == VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
            const size_t size = native ? size_t{(copy.imageExtent.width + 3) / 4} * ((copy.imageExtent.height + 3) / 4) * 8 : size_t{copy.imageExtent.width} * copy.imageExtent.height * 4;
            if (!g_digesting && !g_texture_pack_uploads) continue;
            uint64_t hash = 0xcbf29ce484222325ull;
            for (size_t j = 0; j < size; ++j) hash = (hash ^ bytes[j]) * 0x100000001b3ull;
            g_upload_digest += hash * 0xff51afd7ed558ccdull;
            if (g_texture_pack_uploads) g_texture_pack_uploads->push_back({copy.imageExtent.width, copy.imageExtent.height, hash, native});
        }
    };
}

// ---- The GPU's work in its order, for --cold and --discrete ----
//
// Draws and copies kept with their command buffer and done when it is submitted, as a GPU would: a draw is digested with the
// vertices, indices and texels that are there then, wherever the renderer put them and in whichever order it recorded them.
std::unordered_map<VkCommandBuffer, std::vector<std::function<void()>>> g_ordered;
std::unordered_map<VkImageView, VkImage> g_view_images;
std::unordered_map<VkImage, uint64_t> g_contents;
uint64_t image_contents(VkImageView view) { return g_contents[g_view_images.at(view)]; }
void stub_order() {
    static const auto make_view = vkCreateImageView;
    vkCreateImageView = [](VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* out) {
        const VkResult made = make_view(device, info, allocator, out);
        g_view_images[*out] = info->image;
        return made;
    };
    vkBeginCommandBuffer = [](VkCommandBuffer cmd, const VkCommandBufferBeginInfo*) { return g_ordered[cmd].clear(), VK_SUCCESS; };
    vkQueueSubmit = [](VkQueue, uint32_t count, const VkSubmitInfo* submits, VkFence) {
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t k = 0; k < submits[i].commandBufferCount; ++k) {
                for (const auto& work : g_ordered[submits[i].pCommandBuffers[k]]) work();
                g_ordered[submits[i].pCommandBuffers[k]].clear();
            }
        return VK_SUCCESS;
    };
    static const auto draw = vkCmdDraw;
    static const auto draw_indexed = vkCmdDrawIndexed;
    static const auto as_bound = [](VkCommandBuffer cmd, auto&& work) {
        g_ordered[cmd].push_back([bound = g_bound, work] {
            const Bound now = std::exchange(g_bound, bound);
            work();
            g_bound = now;
        });
    };
    vkCmdDraw = [](VkCommandBuffer cmd, uint32_t vertices, uint32_t instances, uint32_t first, uint32_t first_instance) {
        if (g_digesting) as_bound(cmd, [=] { draw(cmd, vertices, instances, first, first_instance); });
        else draw(cmd, vertices, instances, first, first_instance);
    };
    vkCmdDrawIndexed = [](VkCommandBuffer cmd, uint32_t indices, uint32_t instances, uint32_t first, int32_t offset, uint32_t first_instance) {
        if (g_digesting) as_bound(cmd, [=] { draw_indexed(cmd, indices, instances, first, offset, first_instance); });
        else draw_indexed(cmd, indices, instances, first, offset, first_instance);
    };
    static const auto copy_buffer = vkCmdCopyBuffer;
    vkCmdCopyBuffer = [](VkCommandBuffer cmd, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* copies) {
        if (g_digesting) g_ordered[cmd].push_back([=, regions = std::vector<VkBufferCopy>(copies, copies + count)] { copy_buffer(cmd, from, to, count, regions.data()); });
        else copy_buffer(cmd, from, to, count, copies);
    };
    vkCmdCopyBufferToImage = [](VkCommandBuffer cmd, VkBuffer from, VkImage image, VkImageLayout, uint32_t count, const VkBufferImageCopy* copies) {
        // (--cold's textures are DXT1 of one level, whole: eight bytes for four texels by four.)
        if (g_digesting && count == 1)
            g_ordered[cmd].push_back([from, image, copy = *copies] {
                uint64_t hash = 0xcbf29ce484222325ull;
                const uint8_t* const texels = g_buffers.at(from)->memory + copy.bufferOffset;
                for (size_t i = 0; i < size_t{copy.imageExtent.width} * copy.imageExtent.height / 2; ++i) hash = (hash ^ texels[i]) * 0x100000001b3ull;
                g_contents[image] = hash;
            });
    };
}

// ---- A model of the images, for --surfaces ----
//
// What each image holds and the layout it is in, followed in the order the GPU does the work: every command that touches an
// image is kept with its command buffer and done when that is submitted. An image's contents are a number made from what was
// drawn, cleared or copied there, so that a draw is known by what it samples, whichever image it samples it from. At each use
// the image must be in the layout named, the last barrier must have covered what came before it and let this use through, and
// no use may write what another reads or writes without a barrier between them.
namespace model {
uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}
uint64_t mix_bytes(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
constexpr uint64_t kNothing = 0;  // contents: undefined
struct Layer {
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool used = false;                        // any barrier or use yet
    VkPipelineStageFlags2 let = 0;            // the stages and accesses the last barrier let through,
    VkAccessFlags2 let_access = 0;
    VkPipelineStageFlags2 read = 0, wrote = 0;  // and those that have used it since
    VkAccessFlags2 wrote_access = 0;
};
struct Image {
    uint32_t width = 0, height = 0, layers = 1, texel = 4;
    std::array<uint64_t, 6> holds{};
    std::array<Layer, 6> each{};
    bool drawn = false;  // a draw's target, ever
};
struct View {
    VkImage image = VK_NULL_HANDLE;
    uint32_t first = 0, count = 1;  // its layers
};
bool on = false;
std::unordered_map<VkImage, Image> images;
std::unordered_map<VkImageView, View> views;
std::unordered_map<VkCommandBuffer, std::vector<std::function<void()>>> commands;
uint64_t seen = 0;  // what the draws were given and sampled, and the pictures shown
uint64_t copies = 0, barriers = 0, sampled = 0, cubes_drawn = 0;  // (the last: cube maps sampled whose image is drawn to)
// Barrier calls and rendering instances recorded, and the instances begun after two calls or more with nothing copied, cleared
// or drawn between them: those could have been one.
uint64_t barrier_calls = 0, passes = 0, two_calls = 0;
struct LastBarrier {
    size_t end = SIZE_MAX;       // where in `commands` the command buffer's last barrier call ended
    bool after_another = false;  // ...which came straight after one before
};
std::unordered_map<VkCommandBuffer, LastBarrier> last_barrier;
const float* constants = nullptr;  // the vertex constants a draw is to be given now (null: not checked)
View target, depth;  // of the rendering instance being done
VkRect2D area{};

VkPipelineStageFlags2 stages(VkPipelineStageFlags2 s) {
    if (s & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) return ~VkPipelineStageFlags2{0};
    if (s & VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) s |= VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT;
    return s;
}
VkAccessFlags2 accesses(VkAccessFlags2 a) { return a & (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) ? ~VkAccessFlags2{0} : a; }
Image& image_of(VkImage i, const char* what) {
    const auto it = images.find(i);
    if (it == images.end()) qilin::rt::fatal("%s uses an image that was destroyed", what);
    return it->second;
}
const View& view_of(VkImageView v, const char* what) {
    const auto it = views.find(v);
    if (it == views.end()) qilin::rt::fatal("%s uses a view that was destroyed", what);
    return it->second;
}
void use(Layer& i, const char* what, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access, bool writes) {
    if (i.layout != layout) qilin::rt::fatal("%s finds its image in layout %d, not %d", what, static_cast<int>(i.layout), static_cast<int>(layout));
    if ((stage & ~i.let) || (access & ~i.let_access)) qilin::rt::fatal("%s isn't let through by its image's last barrier", what);
    if (i.wrote) qilin::rt::fatal("%s comes after a write to its image with no barrier between", what);
    if (writes && i.read) qilin::rt::fatal("%s writes an image read before with no barrier between", what);
    if (writes) i.wrote |= stage, i.wrote_access |= access;
    else i.read |= stage;
}
void barrier(const VkImageMemoryBarrier2& b) {
    Image& image = image_of(b.image, "a barrier");
    const uint32_t first = b.subresourceRange.baseArrayLayer;
    const uint32_t end = b.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS ? image.layers : first + b.subresourceRange.layerCount;
    if (first >= end || end > image.layers) qilin::rt::fatal("a barrier of layers its image hasn't");
    ++barriers;
    for (uint32_t layer = first; layer < end; ++layer) {
        Layer& i = image.each.at(layer);
        if (b.oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && b.oldLayout != i.layout)
            qilin::rt::fatal("a barrier takes an image from layout %d that is in %d", static_cast<int>(b.oldLayout), static_cast<int>(i.layout));
        const VkPipelineStageFlags2 from = stages(b.srcStageMask);
        if (((i.read | i.wrote) & ~from) || (i.used && !(i.read | i.wrote) && !(i.let & from))) qilin::rt::fatal("a barrier doesn't wait for its image's last use");
        if (i.wrote && !(i.wrote_access & accesses(b.srcAccessMask))) qilin::rt::fatal("a barrier doesn't make its image's last write available");
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) image.holds.at(layer) = kNothing;
        i.layout = b.newLayout, i.let = stages(b.dstStageMask), i.let_access = accesses(b.dstAccessMask);
        i.read = i.wrote = 0, i.wrote_access = 0, i.used = true;
    }
}
bool whole(const Image& i, VkOffset2D at, VkExtent2D size) { return at.x <= 0 && at.y <= 0 && size.width >= i.width && size.height >= i.height; }
void clear(uint64_t& holds, const Image& i, uint64_t value, const VkRect2D& rect) {
    holds = whole(i, rect.offset, rect.extent) ? mix(1, value) : mix_bytes(mix(holds, value), &rect, sizeof rect);
}
uint64_t part_of(const Image& i, uint32_t layer, uint32_t width, uint32_t height) {
    const uint64_t holds = i.holds.at(layer);
    return width == i.width && height == i.height ? holds : mix(mix(holds, width), height);
}
void keep(VkCommandBuffer cmd, std::function<void()> work) { commands[cmd].push_back(std::move(work)); }
constexpr VkAccessFlags2 kColourAccess = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
constexpr VkAccessFlags2 kDepthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
}  // namespace model

void stub_images() {
    vkCmdClearDepthStencilImage = [](VkCommandBuffer cmd, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t, const VkImageSubresourceRange*) {
        model::keep(cmd, [=, v = *value] {
            model::Image& i = model::image_of(image, "a clear of a depth image");
            model::use(i.each.at(0), "a clear of a depth image", layout, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
            i.holds.at(0) = model::mix(1, model::mix(model::mix_bytes(4, &v.depth, 4), v.stencil));
        });
    };
    model::on = true;
    vkCreateImage = [](VkDevice, const VkImageCreateInfo* info, const VkAllocationCallbacks*, VkImage* out) {
        *out = fake_handle<VkImage>();
        model::Image i;
        i.width = info->extent.width, i.height = info->extent.height, i.layers = info->arrayLayers;
        model::images[*out] = i;
        return VK_SUCCESS;
    };
    vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo* info, const VkAllocationCallbacks*, VkImageView* out) {
        *out = fake_handle<VkImageView>();
        model::views[*out] = {info->image, info->subresourceRange.baseArrayLayer, info->subresourceRange.layerCount};
        return VK_SUCCESS;
    };
    vkDestroyImage = [](VkDevice, VkImage i, const VkAllocationCallbacks*) { model::images.erase(i); };
    vkDestroyImageView = [](VkDevice, VkImageView v, const VkAllocationCallbacks*) {
        model::views.erase(v);
        // (Another view may be given this one's handle: a set that still held it would be taken for one holding that.)
        for (const auto& [set, textures] : g_sets)
            for (const SetTexture& t : textures)
                if (t.view == v) qilin::rt::fatal("a view is destroyed that a texture set still holds");
    };
    vkBeginCommandBuffer = [](VkCommandBuffer cmd, const VkCommandBufferBeginInfo*) { return model::commands[cmd].clear(), model::last_barrier.erase(cmd), VK_SUCCESS; };
    vkQueueSubmit = [](VkQueue, uint32_t count, const VkSubmitInfo* submits, VkFence) {
        rr7::renderer_vertices_converted();
        for (uint32_t n = 0; n < count; ++n)
            for (uint32_t k = 0; k < submits[n].commandBufferCount; ++k)
                for (const auto& work : model::commands[submits[n].pCommandBuffers[k]]) work();
        return VK_SUCCESS;
    };
    vkCmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo* d) {
        // (Barriers of one call are in no order among themselves: none may be of layers another is of.)
        for (uint32_t i = 0; i < d->imageMemoryBarrierCount; ++i)
            for (uint32_t k = 0; k < i; ++k) {
                const VkImageMemoryBarrier2 &a = d->pImageMemoryBarriers[i], &b = d->pImageMemoryBarriers[k];
                const auto end = [](const VkImageSubresourceRange& r) { return r.layerCount == VK_REMAINING_ARRAY_LAYERS ? uint64_t{UINT32_MAX} : uint64_t{r.baseArrayLayer} + r.layerCount; };
                if (a.image == b.image && a.subresourceRange.baseArrayLayer < end(b.subresourceRange) && b.subresourceRange.baseArrayLayer < end(a.subresourceRange))
                    qilin::rt::fatal("one call has two barriers of the same image");
            }
        ++model::barrier_calls;
        model::LastBarrier& last = model::last_barrier[cmd];
        last.after_another = last.end == model::commands[cmd].size();
        for (uint32_t i = 0; i < d->imageMemoryBarrierCount; ++i) model::keep(cmd, [b = d->pImageMemoryBarriers[i]] { model::barrier(b); });
        last.end = model::commands[cmd].size();
    };
    vkCmdClearColorImage = [](VkCommandBuffer cmd, VkImage image, VkImageLayout layout, const VkClearColorValue* value, uint32_t, const VkImageSubresourceRange* range) {
        model::keep(cmd, [=, v = *value, layer = range->baseArrayLayer] {
            model::Image& i = model::image_of(image, "a clear of an image");
            model::use(i.each.at(layer), "a clear of an image", layout, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
            i.holds.at(layer) = model::mix(1, model::mix_bytes(2, &v, sizeof v));
        });
    };
    vkCmdCopyImage = [](VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to, VkImageLayout to_layout, uint32_t, const VkImageCopy* copies) {
        model::keep(cmd, [=, c = copies[0]] {
            ++model::copies;
            model::Image& a = model::image_of(from, "a copy");
            model::Image& b = model::image_of(to, "a copy");
            model::use(a.each.at(c.srcSubresource.baseArrayLayer), "a copy's source", from_layout, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, false);
            model::use(b.each.at(c.dstSubresource.baseArrayLayer), "a copy's destination", to_layout, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
            uint64_t part = model::part_of(a, c.srcSubresource.baseArrayLayer, c.extent.width, c.extent.height);
            if (c.srcOffset.x || c.srcOffset.y) part = model::mix_bytes(part, &c.srcOffset, sizeof c.srcOffset);
            uint64_t& holds = b.holds.at(c.dstSubresource.baseArrayLayer);
            holds = model::whole(b, {c.dstOffset.x, c.dstOffset.y}, {c.extent.width, c.extent.height}) ? part : model::mix(model::mix_bytes(holds, &c, sizeof c), part);
        });
    };
    vkCmdBlitImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageBlit*, VkFilter) {
        qilin::rt::fatal("a blit at the game's own size");
    };
    vkCmdCopyBufferToImage = [](VkCommandBuffer cmd, VkBuffer buffer, VkImage image, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* copies) {
        model::keep(cmd, [=, list = std::vector<VkBufferImageCopy>(copies, copies + count)] {
            model::Image& i = model::image_of(image, "an upload");
            std::array<bool, 6> written{};
            for (const VkBufferImageCopy& c : list)
                if (!std::exchange(written.at(c.imageSubresource.baseArrayLayer), true))
                    model::use(i.each.at(c.imageSubresource.baseArrayLayer), "an upload", layout, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
            for (const VkBufferImageCopy& c : list) {
                const size_t bytes = size_t{c.imageExtent.width} * c.imageExtent.height * (c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 4);
                const uint64_t hash = model::mix_bytes(0xcbf29ce484222325ull, g_buffers.at(buffer)->memory + c.bufferOffset, bytes);
                uint64_t& holds = i.holds.at(c.imageSubresource.baseArrayLayer);
                const bool all = c.imageSubresource.aspectMask != VK_IMAGE_ASPECT_STENCIL_BIT && c.imageSubresource.mipLevel == 0 &&
                                 model::whole(i, {c.imageOffset.x, c.imageOffset.y}, {c.imageExtent.width, c.imageExtent.height});
                holds = all ? hash : model::mix(model::mix(holds, hash), static_cast<uint64_t>(c.imageOffset.y) << 32 | c.imageSubresource.mipLevel);
            }
        });
    };
    // (Pixels made of the image's contents and their place, so that guest memory shows which picture was written back.)
    vkCmdCopyImageToBuffer = [](VkCommandBuffer cmd, VkImage image, VkImageLayout layout, VkBuffer buffer, uint32_t count, const VkBufferImageCopy* copies) {
        model::keep(cmd, [=, list = std::vector<VkBufferImageCopy>(copies, copies + count)] {
            model::Image& i = model::image_of(image, "a copy to a buffer");
            for (const VkBufferImageCopy& c : list) {
                model::use(i.each.at(c.imageSubresource.baseArrayLayer), "a copy to a buffer", layout, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, false);
                const uint32_t texel = c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 4, row = c.bufferRowLength ? c.bufferRowLength : c.imageExtent.width;
                for (uint32_t y = 0; y < c.imageExtent.height; ++y)
                    for (uint32_t x = 0; x < c.imageExtent.width; ++x) {
                        const uint64_t place = static_cast<uint64_t>(c.imageOffset.y + static_cast<int32_t>(y)) << 32 | static_cast<uint32_t>(c.imageOffset.x + static_cast<int32_t>(x));
                        // (A depth a D32 image can hold: a fraction.)
                        uint32_t v = static_cast<uint32_t>(model::mix(i.holds.at(c.imageSubresource.baseArrayLayer), place));
                        if (c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT) v = std::bit_cast<uint32_t>(static_cast<float>(v >> 8) / 16777216.0f);
                        std::memcpy(g_buffers.at(buffer)->memory + c.bufferOffset + (size_t{y} * row + x) * texel, &v, texel);
                    }
            }
        });
    };
    vkCmdBeginRendering = [](VkCommandBuffer cmd, const VkRenderingInfo* info) {
        note_stores(info), ++model::passes;
        if (const model::LastBarrier& last = model::last_barrier[cmd]; last.after_another && last.end == model::commands[cmd].size()) ++model::two_calls;
        const VkRenderingAttachmentInfo colour = info->colorAttachmentCount ? info->pColorAttachments[0] : VkRenderingAttachmentInfo{};
        const VkRenderingAttachmentInfo depth = info->pDepthAttachment ? *info->pDepthAttachment : VkRenderingAttachmentInfo{};
        const VkRenderingAttachmentInfo stencil = info->pStencilAttachment ? *info->pStencilAttachment : VkRenderingAttachmentInfo{};
        model::keep(cmd, [colour, depth, stencil, area = info->renderArea] {
            model::area = area, model::target = model::depth = {};
            if (colour.imageView) {
                const model::View to = model::view_of(colour.imageView, "a rendering instance");
                model::Image& i = model::image_of(to.image, "a rendering instance");
                uint64_t& holds = i.holds.at(to.first);
                if (to.count != 1) qilin::rt::fatal("a rendering instance on a view of several layers");
                model::use(i.each.at(to.first), "a colour attachment", colour.imageLayout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, model::kColourAccess, true);
                model::target = to;
                if (colour.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && holds == model::kNothing) qilin::rt::fatal("a colour attachment is loaded that holds nothing");
                if (colour.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) model::clear(holds, i, model::mix_bytes(3, &colour.clearValue.color, 16), area);
            }
            if (depth.imageView) {
                const model::View to = model::view_of(depth.imageView, "a rendering instance");
                model::Image& i = model::image_of(to.image, "a rendering instance");
                uint64_t& holds = i.holds.at(to.first);
                if (to.count != 1) qilin::rt::fatal("a rendering instance on a view of several layers");
                model::use(i.each.at(to.first), "a depth attachment", depth.imageLayout, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, model::kDepthAccess, true);
                model::depth = to;
                if (depth.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && holds == model::kNothing) qilin::rt::fatal("a depth attachment is loaded that holds nothing");
                if (depth.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
                    model::clear(holds, i, model::mix(model::mix_bytes(4, &depth.clearValue.depthStencil.depth, 4), stencil.clearValue.depthStencil.stencil), area);
            }
        });
    };
    vkCmdClearAttachments = [](VkCommandBuffer cmd, uint32_t count, const VkClearAttachment* clears, uint32_t, const VkClearRect* rects) {
        for (uint32_t i = 0; i < count; ++i) check_stored(clears[i].aspectMask == VK_IMAGE_ASPECT_COLOR_BIT, clears[i].aspectMask != VK_IMAGE_ASPECT_COLOR_BIT);
        for (uint32_t n = 0; n < count; ++n)
            model::keep(cmd, [c = clears[n], rect = rects[0].rect] {
                const bool colour = c.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT;
                const model::View& to = colour ? model::target : model::depth;
                model::Image& i = model::image_of(to.image, "a clear");
                model::clear(i.holds.at(to.first), i, model::mix_bytes(c.aspectMask, &c.clearValue, colour ? 16 : 8), rect);
            });
    };
    // A draw: what it is given (digest_draw) and what its textures hold when the GPU comes to it.
    static const auto drawn = [](VkCommandBuffer cmd, uint32_t vertices) {
        rr7::renderer_vertices_converted();
        ++g_vk_draws;
        if (model::constants) {
            for (const std::pair<uint32_t, uint32_t>& read : g_module_constants.at(g_bound.pipeline->modules[0]))
                if (std::memcmp(g_bound.arena + g_bound.constant_offsets[0] + size_t{read.first} * 16, model::constants + size_t{read.first} * 4, size_t{read.second - read.first} * 16) != 0)
                    qilin::rt::fatal("a draw is given other vertex constants than the game set");
        }
        // (What it is given is read as it is submitted, each time it is: replay_again.)
        model::keep(cmd, [vertices, bound = g_bound, unstored = g_unstored, textures = g_bound.textures ? g_sets.at(g_bound.textures) : std::vector<SetTexture>{}] {
            const Bound now = std::exchange(g_bound, bound);
            const uint32_t stored = std::exchange(g_unstored, unstored);
            const uint64_t kept = std::exchange(g_digest, 0xcbf29ce484222325ull);
            digest_draw(vertices);
            uint64_t h = std::exchange(g_digest, kept);
            g_bound = now, g_unstored = stored;
            for (const SetTexture& t : textures) {
                const model::View view = model::view_of(t.view, "a draw's texture");
                model::Image& i = model::image_of(view.image, "a draw's texture");
                h = model::mix(h, t.binding);
                if (view.count == 6 && i.drawn) ++model::cubes_drawn;
                for (uint32_t layer = view.first; layer < view.first + view.count; ++layer) {
                    for (const model::View& to : {model::target, model::depth})
                        if (to.image == view.image && to.first == layer) qilin::rt::fatal("a draw samples what it draws to");
                    model::use(i.each.at(layer), "a draw's texture", VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false);
                    if (i.holds.at(layer) == model::kNothing) qilin::rt::fatal("a draw samples an image that holds nothing");
                    h = model::mix(h, i.holds[layer]);
                }
                ++model::sampled;
            }
            model::seen = model::mix(model::seen, h);
            for (const model::View& to : {model::target, model::depth})
                if (to.image) {
                    model::Image& i = model::image_of(to.image, "a draw");
                    i.drawn = true;
                    uint64_t& holds = i.holds.at(to.first);
                    holds = model::mix(holds, h);
                }
        });
    };
    vkCmdDraw = [](VkCommandBuffer cmd, uint32_t vertices, uint32_t, uint32_t, uint32_t) { drawn(cmd, vertices); };
}
bool model_images() { return model::on; }

// ---- The translated programs: synthetic ones, keyed as `qilin shaders` keys them ----

uint64_t fnv(const std::vector<uint8_t>& bytes) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const uint8_t c : bytes) h = (h ^ c) * 0x100000001b3ull;
    return h;
}
void put_be32(uint8_t* p, uint32_t v) {
    v = std::byteswap(v);
    std::memcpy(p, &v, 4);
}

constexpr unsigned kVertexPrograms = 4, kFragmentPrograms = 8, kVertexProgramLength = 6;
// A vertex program's words as uploaded (the last instruction marked by bit 0 of its fourth word).
std::array<uint32_t, 4> vertex_instruction(unsigned program, unsigned i) {
    return {0x00401c6cu ^ (program << 8) ^ i, 0x0040000du + i, 0x8106c083u, 0x6041ff80u | (i == kVertexProgramLength - 1 ? 1u : 0u)};
}
// A fragment program's bytes as the RSX reads them (each word's halves exchanged): four instructions, the first and the
// third with an inline constant after them (at bytes 16 and 64), the last marked as the end.
std::vector<uint8_t> fragment_microcode(unsigned program, uint32_t constant_seed) {
    std::vector<uint8_t> out;
    const auto instruction = [&](uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        for (const uint32_t w : {w0, w1, w2, w3}) {
            out.resize(out.size() + 4);
            put_be32(out.data() + out.size() - 4, (w << 16) | (w >> 16));
        }
    };
    const auto constant = [&](uint32_t seed) {
        for (unsigned c = 0; c < 4; ++c) {
            out.resize(out.size() + 4);
            put_be32(out.data() + out.size() - 4, std::bit_cast<uint32_t>(static_cast<float>(seed % 97) / 97.0f + static_cast<float>(c)));
        }
    };
    instruction(0x9e000100u | (program << 9), 0x2u, 0x0u, 0x0u);  // a source of type 2: a constant follows
    constant(constant_seed);
    instruction(0x02001700u, 0x0u, 0x0u, 0x4u);
    instruction(0x04000e00u | (program << 12), 0x0u, 0x2u, 0x0u);
    constant(constant_seed * 31 + 7);
    instruction(0x10000001u, 0x0u, 0x0u, 0x0u);  // the end
    return out;
}

// (Each program's own code: the magic number and its address.)
uint32_t g_spirv[kVertexPrograms + kFragmentPrograms][2];
const uint32_t kConstantSlots[2] = {16, 64};

qilin::rt::TranslatedShader make_shader(bool vertex, unsigned program) {
    qilin::rt::TranslatedShader s{};
    s.vertex = vertex, s.address = (vertex ? 0x100000u : 0x200000u) + program * 0x100;
    uint32_t* code = g_spirv[vertex ? program : kVertexPrograms + program];
    code[0] = 0x07230203u, code[1] = s.address;
    s.spirv = code, s.spirv_words = 2;
    std::vector<uint8_t> keyed;
    if (vertex) {
        for (unsigned i = 0; i < kVertexProgramLength; ++i)
            for (const uint32_t w : vertex_instruction(program, i)) keyed.resize(keyed.size() + 4), put_be32(keyed.data() + keyed.size() - 4, w);
        s.inputs = 1u << 0 | 1u << 3 | 1u << 8;  // position, colour, texture coordinate 0
        s.outputs = 1u << 0 | 1u << 1 | 1u << 7;  // position, COL0, TEX0
        // The constants read: the matrix (0 to 3), and some of the 64 sent every 50th draw from 16; the last indexes them all.
        s.constants_first = program == 2 ? 2 : 0, s.constants_end = program == kVertexPrograms - 1 ? 468 : 16 + 16 * program;
    } else {
        keyed = fragment_microcode(program, 0);
        std::memset(keyed.data() + 16, 0, 16), std::memset(keyed.data() + 64, 0, 16);
        s.inputs = 1u << 1 | 1u << 4;  // COL0, TEX0
        s.textures = program % 4 == 3 ? 3u : 1u;
        s.constant_slots = kConstantSlots, s.constant_slot_count = 2;
    }
    s.key = fnv(keyed);
    return s;
}

// --race's vertex programs, as the game's are: a matrix or more at the start of the constants and literals at their end, so
// that the range read takes in nearly all 468 and what is read is a few; and one that indexes them (a skinned mesh).
constexpr unsigned kRacePrograms = 4;
struct RaceProgram {
    std::array<uint32_t, 12> constants;
    uint32_t count;
    bool indexed;
};
constexpr RaceProgram kRace[kRacePrograms] = {
    {{0, 1, 2, 3, 466, 467}, 6, false}, {{0, 1, 2, 3, 8, 9, 10, 20, 465, 467}, 10, false}, {{0, 1, 2, 3, 20, 21, 22, 23, 50, 467}, 10, false}, {{0, 1, 2, 3, 24, 467}, 6, true}};
constexpr std::array<uint32_t, 468> kEveryConstant = [] {
    std::array<uint32_t, 468> all{};
    for (uint32_t c = 0; c < 468; ++c) all[c] = c;
    return all;
}();
uint32_t g_race_spirv[kRacePrograms][2];
std::span<const uint32_t> race_constants(const uint32_t* spirv) {
    for (unsigned p = 0; p < kRacePrograms; ++p)
        if (spirv == g_race_spirv[p]) return kRace[p].indexed ? std::span<const uint32_t>(kEveryConstant) : std::span<const uint32_t>(kRace[p].constants.data(), kRace[p].count);
    return {};
}
std::array<uint32_t, 4> race_instruction(unsigned program, unsigned i) {
    const RaceProgram& p = kRace[program];
    const bool last = i == p.count - 1, indexed = p.indexed && p.constants[i] == 24;
    return {0x00401c6cu ^ ((program + kVertexPrograms) << 8) ^ i, 0x0040000du | p.constants[i] << 12, 0x8106c083u | 3u << 23, 0x6041ff80u | (last ? 1u : 0u) | (indexed ? 2u : 0u)};
}
qilin::rt::TranslatedShader make_race_shader(unsigned program) {
    qilin::rt::TranslatedShader s{};
    s.vertex = true, s.address = 0x180000u + program * 0x100;
    uint32_t* code = g_race_spirv[program];
    code[0] = 0x07230203u, code[1] = s.address;
    s.spirv = code, s.spirv_words = 2;
    std::vector<uint8_t> keyed;
    for (unsigned i = 0; i < kRace[program].count; ++i)
        for (const uint32_t w : race_instruction(program, i)) keyed.resize(keyed.size() + 4), put_be32(keyed.data() + keyed.size() - 4, w);
    s.inputs = 1u << 0 | 1u << 3 | 1u << 8, s.outputs = 1u << 0 | 1u << 1 | 1u << 7;
    s.constants_first = 0, s.constants_end = 468;
    s.key = fnv(keyed);
    return s;
}

// A 2D vertex program: one instruction that reads no matrix (the nitrous' streaks, the spot held against a light's depth).
uint32_t g_flat_spirv[2];
constexpr std::array<uint32_t, 4> kFlatInstruction{0x00401c6cu ^ 0x3f00u, 0x0040000du, 0x8106c083u, 0x6041ff81u};
qilin::rt::TranslatedShader make_flat_shader() {
    qilin::rt::TranslatedShader s{};
    s.vertex = true, s.address = 0x190000u;
    g_flat_spirv[0] = 0x07230203u, g_flat_spirv[1] = s.address;
    s.spirv = g_flat_spirv, s.spirv_words = 2;
    std::vector<uint8_t> keyed;
    for (const uint32_t w : kFlatInstruction) keyed.resize(keyed.size() + 4), put_be32(keyed.data() + keyed.size() - 4, w);
    s.inputs = 1u << 0 | 1u << 3 | 1u << 8, s.outputs = 1u << 0 | 1u << 1 | 1u << 7;
    s.constants_first = 0, s.constants_end = 1;
    s.key = fnv(keyed);
    return s;
}

qilin::rt::TranslatedShader make_cube_shader() {
    auto s = make_shader(false, 3);
    s.cube_textures = 2;
    s.texture_source_key = s.key;
    s.key = qilin::rt::fragment_texture_key(s.key, s.cube_textures);
    s.spirv = kCubeSpirv, s.spirv_words = std::size(kCubeSpirv);
    return s;
}

}  // namespace

namespace qilin::rt {
extern const TranslatedShader kTranslatedShaders[] = {
    make_shader(true, 0),  make_shader(true, 1),  make_shader(true, 2),  make_shader(true, 3),  make_shader(false, 0), make_shader(false, 1),
    make_shader(false, 2), make_shader(false, 3), make_shader(false, 4), make_shader(false, 5), make_shader(false, 6), make_shader(false, 7),
    make_cube_shader(),    make_race_shader(0),   make_race_shader(1),   make_race_shader(2),   make_race_shader(3),
    make_flat_shader()};
extern const size_t kTranslatedShaderCount = std::size(kTranslatedShaders);
}  // namespace qilin::rt

// ---- What the renderer needs of the machine ----

namespace rr7 {
uint8_t* guest_memory() { return g_space->base(); }
bool faults_handled() { return g_lazy; }
bool rsx_has(uint32_t address, uint64_t bytes) { return rsx_can_read(address, bytes); }
bool rsx_can_read(uint32_t address, uint64_t bytes) {
    return address >= kRsxLocal ? address - kRsxLocal + bytes <= kRsxLocalSize : address >= kIo && address - kIo + bytes <= kIoSize;
}
uint32_t guest_page_size() { return g_page_bytes; }
// (--cold: what each page is, 0 as any, 1 read-only, 2 unreadable, and the host's own protection so: a write the renderer
// wasn't told of, or a page left as it was, stops the bench.)
std::vector<uint8_t> g_page_states;
uint8_t page_state(uint64_t page) { return g_page_states.empty() ? uint8_t{0} : g_page_states[page]; }
void protect_pages(uint64_t from, uint64_t to, uint8_t state) {
    if (!g_cold) return;
    if (g_page_states.empty()) g_page_states.resize((uint64_t{1} << 32) / guest_page_size());
    std::fill(g_page_states.begin() + static_cast<std::ptrdiff_t>(from / guest_page_size()), g_page_states.begin() + static_cast<std::ptrdiff_t>(to / guest_page_size()), state);
    void* const at = guest_memory() + from;
#if defined(_WIN32)
    DWORD old = 0;
    const bool done = VirtualProtect(at, static_cast<SIZE_T>(to - from), state == 0 ? PAGE_READWRITE : state == 1 ? PAGE_READONLY : PAGE_NOACCESS, &old) != 0;
#else
    const bool done = mprotect(at, static_cast<size_t>(to - from), state == 0 ? PROT_READ | PROT_WRITE : state == 1 ? PROT_READ : PROT_NONE) == 0;
#endif
    if (!done) qilin::rt::fatal("guest pages %llx to %llx can't be protected", static_cast<unsigned long long>(from), static_cast<unsigned long long>(to));
}
void guest_protect(uint64_t from, uint64_t to, bool access) { protect_pages(from, to, access ? 0 : 2); }
void guest_protect_writes(uint64_t from, uint64_t to) { protect_pages(from, to, 1); }
uint32_t current_thread() { return 0; }
}  // namespace rr7

namespace {

using Clock = std::chrono::steady_clock;

// ---- The synthetic frame ----

struct Stream {
    std::vector<uint32_t> words;
    void method(uint32_t m, std::initializer_list<uint32_t> args) {
        words.push_back(static_cast<uint32_t>(args.size()) << 18 | m);
        words.insert(words.end(), args);
    }
    void same(uint32_t m, const std::vector<uint32_t>& args) {
        words.push_back(0x40000000u | static_cast<uint32_t>(args.size()) << 18 | m);
        words.insert(words.end(), args.begin(), args.end());
    }
    void run(uint32_t m, const std::vector<uint32_t>& args) {
        words.push_back(static_cast<uint32_t>(args.size()) << 18 | m);
        words.insert(words.end(), args.begin(), args.end());
    }
};
uint32_t f(float v) { return std::bit_cast<uint32_t>(v); }

// The guest memory a frame reads: vertices, indices, textures, fragment programs (each draw's own copy, its constants
// patched, as the game writes them).
void fill_guest() {
    uint8_t* m = rr7::guest_memory();
    uint8_t* vertices = m + rr7::kRsxLocal + kVertices;
    for (uint32_t v = 0; v < kDraws * kVerticesPerDraw; ++v) {
        uint8_t* p = vertices + size_t{v} * kVertexStride;
        put_be32(p, f(static_cast<float>(v % 1280))), put_be32(p + 4, f(static_cast<float>(v % 720))), put_be32(p + 8, f(0.5f));
        put_be32(p + 12, 0x80ff40c0u ^ v);
        put_be32(p + 16, f(static_cast<float>(v % 7) / 7.0f)), put_be32(p + 20, f(static_cast<float>(v % 5) / 5.0f));
    }
    for (uint32_t d = 0; d < kDraws; ++d)
        for (uint32_t i = 0; i < kIndicesPerDraw; ++i) {
            const uint16_t index = static_cast<uint16_t>((i * 37 + d) % kVerticesPerDraw);
            m[rr7::kRsxLocal + kIndices + d * 512 + 2 * i] = static_cast<uint8_t>(index >> 8);
            m[rr7::kRsxLocal + kIndices + d * 512 + 2 * i + 1] = static_cast<uint8_t>(index);
        }
    for (uint32_t i = 0; i < kTextureCount * 32768; ++i) m[rr7::kRsxLocal + kTextures + i] = static_cast<uint8_t>(i * 2654435761u >> 24);
    if (g_float_textures)
        for (uint32_t i = 0; i < kTextureCount; ++i)
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) put_be32(m + rr7::kRsxLocal + kTextures + i * 32768 + y * 80 + x * 4, 0xc0200000u);
    for (uint32_t d = 0; d < kDraws; ++d) {
        const std::vector<uint8_t> program = fragment_microcode(g_verify_cube_shader ? 3 : g_groups ? d / 8 % kFragmentPrograms : d % kFragmentPrograms, g_groups ? d / 8 : d);
        std::memcpy(m + rr7::kRsxLocal + kFragment + d * 128, program.data(), program.size());
    }
}

// One frame's commands: the surfaces and the window set, a clear, 2,000 draws, a flip.
std::vector<uint32_t> frame_commands(uint32_t draw_count = kDraws) {
    Stream s;
    s.method(0x0194, {0xFEED0000u, 0xFEED0000u});  // colour A, zeta: the RSX's memory
    s.method(0x0200, {kWidth << 16, kHeight << 16, 8u | 2u << 5 | 1u << 8, kPitch, kColour, kDepth});
    s.method(0x0220, {1});
    s.method(0x022c, {kPitch});
    s.method(0x0a00, {kWidth << 16, kHeight << 16});
    s.method(0x0a20, {f(640.0f), f(360.0f), f(0.5f), f(0.0f), f(640.0f), f(-360.0f), f(0.5f), f(0.0f)});
    s.method(0x1d88, {kHeight | 1u << 12});
    s.method(0x08c0, {kWidth << 16, kHeight << 16});
    s.method(0x0324, {0x01010101u});
    if (g_depth_bounds != DepthBoundsCase::none) {
        s.method(0x0328, {1, 0xff, 0x207, 1, 0xff, 0x1e00, 0x1e00, 0x1e00});
        s.method(0x0380, {1, f(kBoundsMin), f(kBoundsMax)});
    }
    s.method(0x1454, {1});
    s.method(0x1d8c, {0xffffff00u, 0x00000000u});  // the clear values
    s.method(0x1d98, {0x0fff0000u, 0x0fff0000u});
    s.method(0x1d94, {0xf3});
    // The vertex arrays' formats: position F x3, colour UB x4, texture coordinate F x2, each 32 bytes apart.
    s.method(0x1740, {2u | 3u << 4 | kVertexStride << 8});
    s.method(0x174c, {4u | 4u << 4 | kVertexStride << 8});
    s.method(0x1760, {2u | 2u << 4 | kVertexStride << 8});
    for (uint32_t d = 0; d < draw_count; ++d) {
        if (d % 100 == 0) s.method(0x1ea0, {(d / 100 % kVertexPrograms) * 32});  // the vertex program
        if (d % 4 == 0) s.method(0x0a6c, {0x203u + d / 4 % 2, 1, 1});            // depth function, mask, test
        if (d % 10 == 0) s.method(0x0310, {d / 10 % 2, 0x03030302u, 0x03030303u});  // blending
        if (d % 10 == 0) s.method(0x0320, {0x80068006u});
        if (g_optional_features != OptionalFeatures::none)
            s.method(0x0374, {1, kGuestLogic[d % kGuestLogic.size()]});
        if (d % 20 == 0) s.method(0x1830, {0x405u, 0x901u});
        if (d % 20 == 0) s.method(0x183c, {d / 20 % 2});
        if (d % 7 == 0) s.method(0x08c0, {(kWidth - d % 64) << 16, kHeight << 16});
        s.method(0x08e4, {(kFragment + d * 128) | 1u});
        // The constants: a matrix every draw, 64 more every 50th.
        s.method(0x1efc, {0});
        std::vector<uint32_t> matrix(16);
        for (uint32_t i = 0; i < 16; ++i) matrix[i] = f(static_cast<float>(d) + static_cast<float>(i) * 0.25f);
        s.run(0x1f00, matrix);
        if (d % 50 == 0) {
            s.method(0x1efc, {16});
            for (uint32_t k = 0; k < 8; ++k) {
                std::vector<uint32_t> block(32);
                for (uint32_t i = 0; i < 32; ++i) block[i] = f(static_cast<float>(k * 32 + i) / 256.0f);
                s.run(0x1f00, block);
            }
        }
        // Texture 0 (and 1 for some programs): DXT1 256 by 256, or A8R8G8B8 swizzled 128 by 128.
        const uint32_t material = g_groups ? d / 8 : d;
        for (uint32_t u = 0; u < (g_verify_cube_shader || material % kFragmentPrograms % 4 == 3 ? 2u : 1u); ++u) {
            const uint32_t which = (material * 7 + u * 13) % kTextureCount;
            const bool dxt = which % 2 == 0;
            const uint32_t levels = g_verify_sampler_reuse && d == 1 ? 2 : 1;
            s.method(0x1a00 + 32 * u, {kTextures + which * 32768, 1u | 2u << 4 | (dxt ? 0x86u : 0x85u) << 8 | levels << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u,
                                       dxt ? (256u << 16 | 256u) : (128u << 16 | 128u), 0});
            s.method(0x1840 + 4 * u, {1u << 20});
            if (g_verify_cube_shader && u == 1) {
                const uint32_t cube = d == 1 ? 1u << 2 : 0;
                s.method(0x1a00 + 32 * u, {kTextures, 1u | cube | 2u << 4 | 0x86u << 8 | 1u << 16});
                s.method(0x1a18 + 32 * u, {32u << 16 | 32u});
            }
            if (g_verify_sampler_reuse) {
                s.method(0x1a08 + 32 * u, {d < 2 ? 0x00010101u : 0x00010104u});
                s.method(0x1a1c + 32 * u, {d % 2 ? 0xffffffffu : 0xff000000u});
            }
            if (g_optional_features != OptionalFeatures::none) {
                s.method(0x1a0c + 32 * u, {0x80000000u | 768u << 19 | 256u << 7 | 7u << 4});
                s.method(0x1a14 + 32 * u, {0x02060000u | (d % 2 == 0 ? 0x0800u : 0x1800u)});
            }
            if (g_float_textures) {
                s.method(0x1a04 + 32 * u, {0x0001bc29u});  // issue #7: X32_FLOAT, linear
                s.method(0x1a10 + 32 * u, {which % 2 ? 0xa1e4u : 0xaae4u});
                s.method(0x1a18 + 32 * u, {(16u << 16) | 16u});
                s.method(0x1840 + 4 * u, {(1u << 20) | 80u});  // padded rows
            }
        }
        s.method(0x1fd8, {1});
        // The arrays: each draw's vertices.
        const uint32_t base = kVertices + d * kVerticesPerDraw * kVertexStride;
        s.method(0x1680, {base});
        s.method(0x168c, {base + 12});
        s.method(0x16a0, {base + 16});
        s.method(0x1714, {0});
        if (d % 2 == 0) {
            s.method(0x181c, {kIndices + d * 512, 0x10});
            s.method(0x1808, {5});
            s.method(0x1824, {(kIndicesPerDraw - 1) << 24});
        } else {
            s.method(0x1808, {6});
            s.method(0x1814, {(kVerticesPerDraw - 1) << 24});
        }
        s.method(0x1808, {0});
    }
    s.method(rr7::kMethodFlip, {0});
    return s.words;
}

// What the RSX's thread does at the methods rsx_state.hpp hands back: here a clear, a flip (a flush), and the draws,
// gathered and drawn as far as `depth` asks.
enum class Depth { parse, gather, draw };
struct Acts {
    bool trace = false;
    Depth depth = Depth::draw;
    rr7::RsxState* s = nullptr;
    uint64_t draws = 0;
    rr7::Draw d;
    std::function<void(uint32_t)> before_index_list;  // (check_index_lists: called with the draw's number)
    std::function<void()> before_draw;                // (verify_cold)
    void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
        ++draws;
        if (before_draw) before_draw();
        if (g_lists && indexed) {
            before_index_list(static_cast<uint32_t>(draws));
            static rr7::Draw plain;
            if (!rr7::gather_draw(*s, {rr7::guest_memory(), io_address}, first, count, indexed, at, plain)) return;
            g_lists->push_back({plain.indices});
        }
        if (depth == Depth::parse) return;
        if (!rr7::gather_draw(*s, {rr7::guest_memory(), io_address, depth == Depth::draw ? rr7::renderer_kept_indices : nullptr}, first, count, indexed, at, d)) return;
        if (depth == Depth::draw) rr7::renderer_draw(d);
    }
    void inline_word(uint32_t, uint32_t, uint32_t) { qilin::rt::fatal("no inline transfers in the bench"); }
    void method(uint32_t method, uint32_t argument, uint32_t) {
        switch (method) {
        case 0x0100:
        case 0x1714:
        case 0x1fd8: return;
        case rr7::kMethodFlip:
            if (depth == Depth::draw) rr7::renderer_flush("a flip");
            return;
        case 0x1d94: {
            if (depth != Depth::draw || g_scaled) return;  // (--scaled: the surfaces are read in as guest memory has them)
            const rr7::RsxState& st = *s;
            rr7::Clear c;
            c.x1 = st[0x0200] >> 16, c.y1 = st[0x0204] >> 16;
            c.color = (argument & 0xf0) != 0, c.color_value = st[0x1d90];
            c.color_surface = {rr7::kRsxLocal + st[0x0210], st[0x020c], st[0x0208] & 0x1f, c.x1, c.y1};
            c.depth = (argument & 1) != 0, c.stencil = (argument & 2) != 0, c.depth_value = st[0x1d8c];
            c.depth_surface = {rr7::kRsxLocal + st[0x0214], st[0x022c], 2, c.x1, c.y1};
            rr7::renderer_clear(c);
            return;
        }
        default: qilin::rt::fatal("the bench's stream has method %04x", method);
        }
    }
};

// Runs the commands in [from, to) of the mapped memory, as the RSX's thread does (no jumps in this stream).
void run_frame(rr7::RsxState& s, Acts& acts, uint32_t bytes) {
    const uint8_t* m = rr7::guest_memory();
    for (uint32_t at = 0; at < bytes;) {
        const uint32_t header = rr7::load_be32(m + kIo + at);
        const uint32_t count = (header >> 18) & 0x7ff, method = header & 0xfffc;
        rr7::run_command(s, method, count, (header & 0x40000000u) != 0, m + kIo + at + 4, at, acts);
        at += 4 + 4 * count;
    }
}

// ---- A race's frame (--race) ----
//
// Shaped like the game's worst measured (runs/w5on: 1,131 draws a flip): 16 passes over surfaces of two sizes, the
// constants written before 815 draws, 259 of them with the values they had, a pipeline for about three draws, kept vertices
// and indices, each draw's fragment constants patched in place by an inline transfer.
//
// Its commands are used as the game uses them (docs/runtime.md, "The RSX's holds and reports"): frames in turn in two
// buffers, each ending with the flip, a label set to 1 and the same label acquired as 0, and then the word where the jump to
// the next frame is to go. A game's thread sees the 1, writes that jump, moves put, makes the label 0 and at once writes
// the frame after next over the buffer the RSX is still in the end of. Like the game's threads it is held back only by
// Hold::catch_up, at what would be its call into the system. So a label written too soon, an acquire passed too soon or a
// draw read too late reads another frame's words, and stops the test or gives another picture.
constexpr uint32_t kRaceDraws = 1131, kRacePasses = 16, kRaceMoving = 40;
constexpr uint32_t kRaceCommands = 4u << 20, kRaceWords = 12u << 20;  // in main memory: the two command buffers, the label and the semaphore
constexpr uint32_t kRaceSurfaces = 32u << 20, kRaceMovingAt = 28u << 20;  // in the RSX's memory
constexpr uint32_t kLabels = kIo + kRaceWords, kLabel = 16, kPut = kLabels + 64;  // (kLabel: its offset, 0x80 in the game)

uint32_t race_vertices(uint32_t frame, uint32_t draw) {
    // (The first of each pass's draws move: vertices written each frame, in one of two places.)
    if (draw % 28 == 0 && draw / 28 < kRaceMoving) return kRaceMovingAt + (frame % 2) * (1u << 20) + draw / 28 * 4096;
    return kVertices + draw * kVerticesPerDraw * kVertexStride;
}
bool g_race_leaves_out = false;  // --race --lost --left-out: some of its draws are followed by others that can't be drawn
std::vector<uint32_t> race_commands(uint32_t frame) {
    Stream s;
    // (Frames of other lengths, as the game's are: a frame's end lies in the middle of another's commands.)
    for (uint32_t i = 0; i < frame % 7 * 90; ++i) s.method(0x0100, {0x1b02u});
    s.method(0x0194, {0xFEED0000u, 0xFEED0000u});
    s.method(0x6188, {0xFEED0000u});
    s.method(0x0a20, {f(640.0f), f(360.0f), f(0.5f), f(0.0f), f(640.0f), f(-360.0f), f(0.5f), f(0.0f)});
    s.method(0x0324, {0x01010101u}), s.method(0x1454, {1}), s.method(0x1d8c, {0xffffff00u, 0u}), s.method(0x1d98, {0x0fff0000u, 0x0fff0000u});
    s.method(0x0380, {1, f(0.0f), f(1.0f)});  // (depth bounds on in every draw, as the game has them)
    s.method(0x1740, {2u | 3u << 4 | kVertexStride << 8}), s.method(0x174c, {4u | 4u << 4 | kVertexStride << 8}), s.method(0x1760, {2u | 2u << 4 | kVertexStride << 8});
    uint32_t matrix_of = 0, written = 0;
    for (uint32_t d = 0; d < kRaceDraws; ++d) {
        const uint32_t pass = d * kRacePasses / kRaceDraws;
        if (d == 0 || pass != (d - 1) * kRacePasses / kRaceDraws) {
            const bool whole = pass % 4 == 3;
            const uint32_t width = whole ? kWidth : kWidth / 2, height = whole ? kHeight : kHeight / 2;
            const uint32_t colour = whole ? kColour : kRaceSurfaces + pass % 4 * (2u << 20), depth = whole ? kDepth : colour + (1u << 20);
            s.method(0x0200, {width << 16, height << 16, 8u | 2u << 5 | 1u << 8, width * 4, colour, depth});
            s.method(0x0220, {1}), s.method(0x022c, {width * 4}), s.method(0x0a00, {width << 16, height << 16}), s.method(0x1d88, {height | 1u << 12});
            s.method(0x08c0, {width << 16, height << 16});
            if (pass < 4) s.method(0x1d94, {0xf3});
        }
        const uint32_t material = d / 3, program = material * 5 % 7 % kRacePrograms;
        if (d % 3 == 0) {
            s.method(0x1ea0, {(kVertexPrograms + program) * 32});
            s.method(0x0310, {material % 4 ? 1u : 0u, 0x03030302u, 0x03030303u}), s.method(0x0320, {0x80068006u});
            s.method(0x0a6c, {0x203u, material % 4 ? 0u : 1u, 1}), s.method(0x1830, {0x405u, 0x901u}), s.method(0x183c, {material / 2 % 2});
            for (uint32_t u = 0; u < 4; ++u) {
                const uint32_t which = (material * 7 + u * 13) % kTextureCount;
                const bool dxt = which % 2 == 0;
                s.method(0x1a00 + 32 * u, {kTextures + which * 32768, 1u | 2u << 4 | (dxt ? 0x86u : 0x85u) << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u,
                                           dxt ? (256u << 16 | 256u) : (128u << 16 | 128u), 0});
                s.method(0x1840 + 4 * u, {1u << 20});
            }
            s.method(0x1fd8, {1});
            s.method(0x1efc, {465});
            std::vector<uint32_t> literals(12);
            for (uint32_t i = 0; i < 12; ++i) literals[i] = f(static_cast<float>(program * 12 + i) * 0.5f);
            s.run(0x1f00, literals);
        }
        // The fragment program: a copy for each material, its first constant patched before each draw (NV308A, four words).
        s.method(0x08e4, {(kFragment + material * 128) | 1u});
        s.method(0x6300, {0xbu, 64u << 16 | 64u, 0u, kFragment + material * 128 + 16});
        s.method(0xa304, {0u, 1u << 16 | 4u, 1u << 16 | 4u});
        s.method(0xa400, {std::rotl(f(static_cast<float>(d) * 0.25f), 16), std::rotl(f(static_cast<float>(frame)), 16), 0u, std::rotl(f(1.0f), 16)});
        // The constants: a matrix (and more for the programs that read more), written again with what it had in one of three.
        if (d % 18 < 13) {
            if (written++ % 3 != 1) matrix_of = d;
            std::vector<uint32_t> matrix(program == 0 ? 16 : program == 3 ? 32 : 24);
            for (uint32_t i = 0; i < matrix.size(); ++i) matrix[i] = f(static_cast<float>(matrix_of * 64 + i) + static_cast<float>(frame) * 0.125f);
            s.method(0x1efc, {0});
            s.run(0x1f00, {matrix.begin(), matrix.begin() + 16});
            if (matrix.size() > 16) s.method(0x1efc, {20}), s.run(0x1f00, {matrix.begin() + 16, matrix.end()});
        }
        const uint32_t base = race_vertices(frame, d);
        s.method(0x1680, {base}), s.method(0x168c, {base + 12}), s.method(0x16a0, {base + 16}), s.method(0x1714, {0});
        const auto drawn = [&] { s.method(0x181c, {kIndices + d * 512, 0x10}), s.method(0x1808, {5}), s.method(0x1824, {(kIndicesPerDraw - 1) << 24}), s.method(0x1808, {0}); };
        drawn();
        if (g_race_leaves_out && d % 40 == 7) {
            // The same again in ways it can't be: to a second colour surface alone, found where the commands are read, and with
            // vertices past the end of memory, found where they are drawn.
            s.method(0x0220, {2}), drawn(), s.method(0x0220, {1});
            s.method(0x1680, {rr7::kRsxLocalSize - 64}), drawn(), s.method(0x1680, {base});
        }
    }
    s.method(rr7::kMethodFlip, {0});
    s.method(0x1d6c, {kLabel}), s.method(0x1d70, {1});     // the back end's label...
    s.method(0x0064, {kLabel}), s.method(0x0068, {0});  // ...and NV406E's acquire of it
    return s.words;
}
// The game's part of a frame: its vertices that move and its commands, written over an earlier frame's.
uint32_t race_write(uint32_t frame) {
    uint8_t* const m = rr7::guest_memory();
    for (uint32_t k = 0; k < kRaceMoving; ++k) {
        const uint32_t at = rr7::kRsxLocal + kRaceMovingAt + (frame % 2) * (1u << 20) + k * 4096;
        rr7::renderer_fault(at);  // (as the write's fault on a watched page has it)
        for (uint32_t v = 0; v < kVerticesPerDraw; ++v) put_be32(m + at + v * kVertexStride, f(static_cast<float>(frame * 1000 + k * 10 + v)));
    }
    const std::vector<uint32_t> words = race_commands(frame);
    for (size_t i = 0; i < words.size(); ++i) put_be32(m + kIo + (frame % 2) * kRaceCommands + 4 * i, words[i]);
    return static_cast<uint32_t>(words.size() * 4);
}
uint32_t atomic_word(uint32_t address) {
    return std::byteswap(reinterpret_cast<std::atomic<uint32_t>*>(rr7::guest_memory() + address)->load(std::memory_order_acquire));
}
void atomic_store(uint32_t address, uint32_t value) {
    reinterpret_cast<std::atomic<uint32_t>*>(rr7::guest_memory() + address)->store(std::byteswap(value), std::memory_order_release);
}

rr7::Hold g_race_hold;
// The RSX's side of it, in one thread or, handed to a render thread (rsx_render_thread.hpp), two: as rsx.cpp has them.
struct RaceActs {
    bool trace = false;
    rr7::RsxState* s = nullptr;
    rr7::RsxRenderThread* render = nullptr;
    bool waits = true, late = false;  // for the semaphore; and is then slow to go on
    rr7::Draw d;
    uint32_t semaphore = 0;
    uint64_t flip = 0;
    void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
        rr7::GuestView view{rr7::guest_memory(), io_address, rr7::renderer_kept_indices};
        view.fragment_in_place = true;
        if (render) {
            if (rr7::gather_state(*s, view, first, count, indexed, at, render->next_draw())) render->push_draw();
            return;
        }
        if (rr7::gather_draw(*s, view, first, count, indexed, at, d)) rr7::renderer_draw(d);
    }
    void inline_word(uint32_t index, uint32_t word, uint32_t) {
        const rr7::RsxState& st = *s;
        const uint32_t from = rr7::kRsxLocal + st[0x630c], width = st[0xa30c] & 0xffff, pitch = st[0x6304] >> 16;
        if (render) return render->inline_word(from, width * 4, pitch, width, index, word);
        if (index == 0) rr7::renderer_guest_written(from, width * 4, "an inline transfer");
        put_be32(rr7::guest_memory() + from + index / width * pitch + index % width * 4, word);
    }
    void method(uint32_t method, uint32_t argument, uint32_t) {
        switch (method) {
        case 0x0100: return;
        case 0x0064: semaphore = argument; return;
        case 0x0068:
            if (render) render->wait_reports();
            if (!waits) return;
            if (late) std::this_thread::sleep_for(std::chrono::microseconds(200));  // (the host took its core just here)
            g_race_hold.begin(kLabels + semaphore, argument, true);
            if (render) render->kick(), render->read_on();
            if (atomic_word(kLabels + semaphore) != argument) g_race_hold.blocked();
            while (atomic_word(kLabels + semaphore) != argument) std::this_thread::yield();
            if (late) std::this_thread::sleep_for(std::chrono::microseconds(200));  // (...or here)
            return;
        case 0x1d70:
            if (render) {
                render->push_report(
                    [](rr7::RsxRenderThread& thread, const rr7::RsxRenderThread::Args& a, uint64_t seq) {
                        rr7::renderer_flush("a label");
                        if (!thread.wait_read_on(seq)) g_race_hold.report();
                        atomic_store(a[0], a[1]);
                    },
                    {kLabels + (*s)[0x1d6c], argument});
                return;
            }
            rr7::renderer_flush("a label");
            g_race_hold.report();
            atomic_store(kLabels + (*s)[0x1d6c], argument);
            return;
        case rr7::kMethodFlip:
            if (render) {
                render->wait_done(flip);  // (the last one, shown)
                flip = render->push_call([](rr7::RsxRenderThread&, const rr7::RsxRenderThread::Args&, uint64_t) { rr7::renderer_flush("a flip"); });
                return;
            }
            rr7::renderer_flush("a flip");
            return;
        case 0x1d94: {
            const rr7::RsxState& st = *s;
            rr7::Clear c;
            c.x1 = st[0x0200] >> 16, c.y1 = st[0x0204] >> 16;
            c.color = c.depth = c.stencil = true, c.color_value = st[0x1d90], c.depth_value = st[0x1d8c];
            c.color_surface = {rr7::kRsxLocal + st[0x0210], st[0x020c], st[0x0208] & 0x1f, c.x1, c.y1};
            c.depth_surface = {rr7::kRsxLocal + st[0x0214], st[0x022c], 2, c.x1, c.y1};
            if (render) return render->push_clear(c);
            rr7::renderer_clear(c);
            return;
        }
        case 0x1714:
        case 0x1fd8: return;
        default: qilin::rt::fatal("the race's stream has method %04x", method);
        }
    }
};
// The command at `at` run; where the next one is.
uint32_t race_step(RaceActs& acts, uint32_t at) {
    const uint8_t* const m = rr7::guest_memory() + kIo;
    const uint32_t header = rr7::load_be32(m + at), count = (header >> 18) & 0x7ff;
    if (!rr7::may_hold(header, at)) {
        g_race_hold.gone_on();
        if (acts.render) acts.render->read_on();
    }
    if ((header & 0xe0000003u) == 0x20000000u) return header & 0x1ffffffcu;
    if (header & 0xa0030003u) qilin::rt::fatal("the race's stream has the word %08x at %08x, which is no command: another frame's", header, at);
    rr7::run_command(*acts.s, header & 0xfffc, count, (header & 0x40000000u) != 0, m + at + 4, at, acts);
    return at + 4 + 4 * count;
}
constexpr uint32_t race_buffer(uint32_t frame) { return frame % 2 * kRaceCommands; }
void race_run(RaceActs& acts, uint32_t frame, uint32_t bytes) {
    for (uint32_t at = race_buffer(frame); at < race_buffer(frame) + bytes;) at = race_step(acts, at);
}
// Frames [from, to), the game's thread writing them as the RSX runs them; the digest of what the GPU is given.
uint64_t race_frames(rr7::RsxState& s, uint32_t from, uint32_t to, bool split, bool late) {
    g_digest = 0xcbf29ce484222325ull;
    // (The RSX held after the frame before the first, at the end of its buffer.)
    uint32_t get = race_buffer(from + 1) + kRaceCommands - 64;
    atomic_store(kLabels + kLabel, 1), atomic_store(kPut, get);
    std::atomic<bool> over{false};
    std::thread game([&, end = get]() mutable {
        const auto released = [] { while (atomic_word(kLabels + kLabel) == 0) std::this_thread::yield(); };
        for (uint32_t frame = from; frame < to; ++frame) {
            const uint32_t bytes = race_write(frame);
            released();
            put_be32(rr7::guest_memory() + kIo + end, 0x20000000u | race_buffer(frame));
            end = race_buffer(frame) + bytes;
            atomic_store(kPut, end), atomic_store(kLabels + kLabel, 0);
            g_race_hold.catch_up([](uint32_t address) { return atomic_word(address); }, [] {});
        }
        released();
        over = true;
        atomic_store(kLabels + kLabel, 0);
    });
    RaceActs acts;
    acts.s = &s, acts.late = late;
    const auto render = split ? std::make_unique<rr7::RsxRenderThread>() : nullptr;
    std::thread drawing;
    if (split) {
        s.note_constants(0, static_cast<uint32_t>(s.constants.size()));  // (a render thread begun with some set)
        acts.render = render.get();
        drawing = std::thread([&] { render->run(rr7::guest_memory()); });
    }
    for (;;) {
        const uint32_t put = atomic_word(kPut);
        if (get == put) {
            g_race_hold.gone_on();
            if (render) render->kick(), render->read_on();
            if (over) break;
            // (Out of commands, it looks again only so often: rsx_wait_word parks a millisecond at a time.)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        while (get != put) get = race_step(acts, get);
    }
    if (split) render->stop(), drawing.join();
    game.join();
    digest_value(g_upload_digest);
    return g_digest;
}
void race_time(rr7::RsxState& s, uint32_t frames, bool split) {
    // (No game's thread: two frames' commands, run in turn.)
    const std::array<uint32_t, 2> bytes{race_write(100), race_write(101)};
    RaceActs acts;
    acts.s = &s, acts.waits = false;
    const auto render = split ? std::make_unique<rr7::RsxRenderThread>() : nullptr;
    std::thread drawing;
    if (split) {
        render->timing = true;
        s.note_constants(0, static_cast<uint32_t>(s.constants.size()));
        acts.render = render.get();
        drawing = std::thread([&] { render->run(rr7::guest_memory()); });
    }
    g_digesting = false;
    for (uint32_t i = 0; i < 8; ++i) race_run(acts, i, bytes[i % 2]);
    std::vector<double> times;
    const Calls calls = g_calls;
    const uint64_t written = rr7::renderer_counters().arena_bytes;
    const Clock::time_point begun = Clock::now();
    for (uint32_t i = 0; i < frames; ++i) {
        const Clock::time_point start = Clock::now();
        race_run(acts, i, bytes[i % 2]);
        times.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) / 1e3);
    }
    if (split) render->drain();
    const double wall = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begun).count()) / 1e3 / frames;
    if (split) render->stop(), drawing.join();
    std::ranges::sort(times);
    std::printf("  a race's frame in %s: %8.1f us a frame, median %8.1f (%.3f us a draw)", split ? "two threads" : "one thread ", wall, times[times.size() / 2], wall / kRaceDraws);
    if (split) {
        const auto us = [&](const std::atomic<uint64_t>& ns) { return static_cast<double>(ns.load()) / 1e3 / (frames + 8); };
        std::printf("; the commands' thread waits %.1f us for the render thread, that one %.1f us for commands", us(render->behind_ns), us(render->idle_ns));
    }
    std::printf("\n  %.0f constant binds, %.0f vertex binds, %.0f KB written to the arenas a frame\n", static_cast<double>(g_calls.constant_binds - calls.constant_binds) / frames,
                static_cast<double>(g_calls.vertex_binds - calls.vertex_binds) / frames, static_cast<double>(rr7::renderer_counters().arena_bytes - written) / frames / 1024);
    g_digesting = true;
}
bool verify_race(rr7::RsxState& s, uint32_t frames, uint32_t repeats) {
    {
        Acts upload;
        upload.s = &s;
        for (unsigned p = 0; p < kRacePrograms; ++p) {
            rr7::run_method(s, 0x1e9c, (kVertexPrograms + p) * 32, 0, upload);
            for (unsigned i = 0; i < kRace[p].count; ++i)
                for (const uint32_t w : race_instruction(p, i)) rr7::run_method(s, 0x0b80, w, 0, upload);
        }
    }
    race_frames(s, 2, 8, false, false);  // (for the caches: textures decoded, pipelines made, vertices kept)
    const auto start = std::make_unique<rr7::RsxState>(s);
    const uint64_t one = race_frames(s, 8, 14, false, false);
    std::printf("a race's frames: digest %016llx\n", static_cast<unsigned long long>(one));
    for (uint32_t i = 0; i < repeats; ++i)
        for (const bool split : {true, false}) {
            s = *start;
            const uint64_t again = race_frames(s, 8, 14, split, i % 2 != 0);
            if (again != one)
                return std::fprintf(stderr, "a race's frames in %s, time %u: digest %016llx, not %016llx\n", split ? "two threads" : "one thread", i,
                                    static_cast<unsigned long long>(again), static_cast<unsigned long long>(one)), false;
        }
    std::printf("the same %u times more in one thread and in two\n", repeats);
    if (frames) race_time(s, frames, false), race_time(s, frames, true);
    return true;
}

// Surfaces twice the game's size and a third wider where the GPU can't blit to a depth format (--scaled): the render resolution
// and the width are as asked (they were refused, #53), and a depth surface goes from guest memory into its image and back
// unchanged, no blit asked for.
std::map<VkImage, std::array<std::vector<uint8_t>, 2>> g_depth_images;  // the depth aspect's bytes and the stencil's
uint64_t g_made_smaller = 0;  // blits to a smaller picture
void stub_depth_images() {
    vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat format, VkFormatProperties* p) {
        p->linearTilingFeatures = p->optimalTilingFeatures = p->bufferFeatures = ~VkFormatFeatureFlags{0};
        if (format == VK_FORMAT_D32_SFLOAT_S8_UINT) p->optimalTilingFeatures &= ~VkFormatFeatureFlags{VK_FORMAT_FEATURE_BLIT_DST_BIT};
        if (format == VK_FORMAT_D24_UNORM_S8_UINT) *p = {};
    };
    vkCmdBlitImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t count, const VkImageBlit* blits, VkFilter) {
        for (uint32_t i = 0; i < count; ++i)
            if (blits[i].srcOffsets[1].x - blits[i].srcOffsets[0].x > blits[i].dstOffsets[1].x - blits[i].dstOffsets[0].x) ++g_made_smaller;
        for (uint32_t i = 0; i < count; ++i)
            if (blits[i].dstSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT) qilin::rt::fatal("a blit to a depth format the GPU can't blit to");
    };
    vkCmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer buffer, VkImage image, VkImageLayout, uint32_t count, const VkBufferImageCopy* copies) {
        for (uint32_t i = 0; i < count; ++i) {
            const VkBufferImageCopy& c = copies[i];
            const bool stencil = c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT;
            if (c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) continue;
            if (c.imageOffset.y || c.bufferOffset % 4) qilin::rt::fatal("a depth surface uploaded in part, or from no multiple of four");
            const uint8_t* const from = g_buffers.at(buffer)->memory + c.bufferOffset;
            g_depth_images[image][stencil].assign(from, from + size_t{c.imageExtent.width} * c.imageExtent.height * (stencil ? 1 : 4));
        }
    };
    vkCmdCopyImageToBuffer = [](VkCommandBuffer, VkImage image, VkImageLayout, VkBuffer buffer, uint32_t count, const VkBufferImageCopy* copies) {
        for (uint32_t i = 0; i < count; ++i) {
            const VkBufferImageCopy& c = copies[i];
            const bool stencil = c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT;
            if (c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) continue;
            const size_t row = size_t{c.imageExtent.width} * (stencil ? 1 : 4), at = row * static_cast<size_t>(c.imageOffset.y), bytes = row * c.imageExtent.height;
            const std::vector<uint8_t>& held = g_depth_images.at(image)[stencil];
            if (at + bytes > held.size()) qilin::rt::fatal("more of a depth surface read back than was uploaded");
            std::memcpy(g_buffers.at(buffer)->memory + c.bufferOffset, held.data() + at, bytes);
        }
    };
}
// As a graphics card with that many MB for the picture (renderer.cpp: graphics_memory), whatever this computer's has.
void set_card(int mb) {
#if defined(_WIN32)
    _putenv_s("RR7_GRAPHICS_MEMORY", std::to_string(mb).c_str());
#else
    setenv("RR7_GRAPHICS_MEMORY", std::to_string(mb).c_str(), 1);
#endif
}

bool verify_scaled(rr7::RsxState& s, uint32_t bytes) {
    if (rr7::renderer_render_scale() != 2 || !(rr7::renderer_widescreen() > 1.3f))
        return std::fprintf(stderr, "2x and widescreen are refused: %ux, %.3f\n", rr7::renderer_render_scale(), static_cast<double>(rr7::renderer_widescreen())), false;
    rr7::renderer_set_display_size(kWidth, kHeight);
    // (Depths a float holds exactly, a stencil of their own beside each other, no two rows alike.)
    uint8_t* const depth = rr7::guest_memory() + rr7::kRsxLocal + kDepth;
    for (uint32_t y = 0; y < kHeight; ++y)
        for (uint32_t x = 0; x < kWidth; ++x) put_be32(depth + size_t{y} * kPitch + size_t{x} * 4, (y * 7919 + x * 104729 + 1) << 8 | ((x ^ y) & 0xff));
    const std::vector<uint8_t> before(depth, depth + size_t{kPitch} * kHeight);
    Acts acts;
    acts.s = &s, acts.depth = Depth::draw;
    run_frame(s, acts, bytes);
    rr7::renderer_flush("the end");
    if (g_depth_images.empty()) return std::fprintf(stderr, "no depth surface was read in from guest memory\n"), false;
    // (Gone from guest memory, so that what is there after is what was written back.)
    rr7::renderer_guest_access(rr7::kRsxLocal + kDepth, uint64_t{kPitch} * kHeight);
    size_t wrong = 0;
    for (size_t i = 0; i < before.size(); ++i) wrong += before[i] != depth[i];
    if (wrong) return std::fprintf(stderr, "%zu bytes of a depth surface changed on their way through a larger image\n", wrong), false;
    std::printf("2x and widescreen without depth blits: a depth surface in and out of its image, the same\n");
    // All of it at the farthest, as the game leaves one it cleared: cleared on the GPU, with its stencil, and not a byte copied.
    for (uint32_t y = 0; y < kHeight; ++y)
        for (uint32_t x = 0; x < kWidth; ++x) put_be32(depth + size_t{y} * kPitch + size_t{x} * 4, 0xffffff05u);
    const uint64_t cleared = g_depth_clears, uploaded = rr7::renderer_counters().copied_bytes;
    run_frame(s, acts, bytes);
    if (g_depth_clears != cleared + 1 || g_depth_clear.depth != 1.0f || g_depth_clear.stencil != 5 || rr7::renderer_counters().copied_bytes - uploaded > uint64_t{kPitch} * kHeight)
        return std::fprintf(stderr, "a depth surface of one value isn't cleared on the GPU: %llu clears, %llu KB copied\n", static_cast<unsigned long long>(g_depth_clears - cleared),
                            static_cast<unsigned long long>((rr7::renderer_counters().copied_bytes - uploaded) >> 10)), false;

    // The picture just drawn laid on another surface as large, as the game lays the race's scene on the screen: at the size it
    // was drawn, never made the game's own size on the way.
    const auto set = [&](uint32_t method, std::initializer_list<uint32_t> values) {
        for (const uint32_t v : values) rr7::run_method(s, method, v, 0, acts), method += 4;
    };
    const auto draw = [&] { set(0x1808, {5}), set(0x1814, {2u << 24}), set(0x1808, {0}); };
    run_frame(s, acts, bytes);
    set(0x0210, {28u << 20});
    set(0x1a00, {kColour, 1u | 2u << 4 | 0xa5u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, kWidth << 16 | kHeight, 0});
    set(0x1840, {1u << 20 | kPitch});
    const uint64_t copied = rr7::renderer_times().surface_textures;
    g_made_smaller = 0;
    draw();
    if (g_made_smaller || rr7::renderer_times().surface_textures != copied)
        return std::fprintf(stderr, "the scene was copied, or made the game's size, on its way to the screen\n"), false;

    // What is flat but the scene's own isn't narrowed into the middle of a wider picture (issue 57): the nitrous' streaks, a mesh that
    // draws that picture again over the whole screen by a texture of noise, whose place stands where the depth would. A mesh over a
    // part, and a file's picture, are.
    {
        constexpr uint32_t kMesh = 26u << 20, kFlatAt = 400;
        rr7::run_method(s, 0x1e9c, kFlatAt, 0, acts);
        for (const uint32_t w : kFlatInstruction) rr7::run_method(s, 0x0b80, w, 0, acts);
        enum class Of { screen, file };
        const auto narrowed = [&](Of of, float right, bool held) {
            constexpr std::array<std::array<float, 2>, 6> places{{{-1.4f, -1.4f}, {0, -1.4f}, {1, -1.4f}, {1, 1.4f}, {0, 1.4f}, {-1.4f, 1.4f}}};
            for (size_t k = 0; k < places.size(); ++k) {
                uint8_t* const p = rr7::guest_memory() + rr7::kRsxLocal + kMesh + k * kVertexStride;
                put_be32(p, f(places[k][0] == 1.0f ? right : places[k][0])), put_be32(p + 4, f(places[k][1])), put_be32(p + 8, f(7.0f * static_cast<float>(k))), put_be32(p + 12, f(-3.0f));
            }
            run_frame(s, acts, bytes);
            set(0x0210, {28u << 20});
            set(0x1ea0, {kFlatAt}), set(0x08e4, {(kFragment + 3 * 128) | 1u});  // (a fragment program that samples two textures)
            set(0x0a6c, {0x203u, 0, held ? 1u : 0u});
            set(0x1680, {kMesh}), set(0x1740, {2u | 4u << 4 | kVertexStride << 8});
            if (of == Of::screen) set(0x1a00, {kColour, 1u | 2u << 4 | 0xa5u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, kWidth << 16 | kHeight, 0}), set(0x1840, {1u << 20 | kPitch});
            else set(0x1a00, {kTextures, 1u | 2u << 4 | 0x86u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, 256u << 16 | 256u, 0});
            set(0x1a20, {kTextures, 1u | 2u << 4 | 0x86u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, 256u << 16 | 256u, 0});
            set(0x1808, {7}), set(0x1814, {5u << 24}), set(0x1808, {0});  // (six vertices, a fan)
            std::array<float, 8> push{};
            std::memcpy(push.data(), g_bound.push.data(), sizeof push);
            return push[6] != 0.0f;
        };
        if (narrowed(Of::screen, 1.4f, false)) return std::fprintf(stderr, "the screen drawn again by a mesh and a file's texture is pressed into the middle of a wide picture\n"), false;
        if (!narrowed(Of::file, 1.4f, false) || !narrowed(Of::file, 1.4f, true) || !narrowed(Of::screen, 0.5f, false))
            return std::fprintf(stderr, "a file's picture, or a part of the screen, isn't kept in the middle of a wide picture\n"), false;
        set(0x0a6c, {0x203u, 1, 1});
    }

    // A player's half of a split screen kept and put back, at the size it was drawn too; and as soon as another is drawn.
    constexpr uint32_t kHalf = 25u << 20;
    const auto halves = [&] {
        for (const uint32_t down : {0u, kHeight / 2}) {
            run_frame(s, acts, bytes);
            g_made_smaller = 0;
            const uint64_t had = rr7::renderer_times().surface_textures;
            const uint32_t from = rr7::kRsxLocal + kColour + down * kPitch, to = rr7::kRsxLocal + kHalf;
            if (!rr7::renderer_copy_screen(from, kPitch, to, kPitch, 4096, kHeight / 2) || !rr7::renderer_copy_screen(from + 4096, kPitch, to + 4096, kPitch, kPitch - 4096, kHeight / 2)) return false;
            set(0x0210, {28u << 20});
            set(0x1a00, {kHalf, 1u | 2u << 4 | 0xa5u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, kWidth << 16 | kHeight / 2, 0});
            set(0x1840, {1u << 20 | kPitch});
            draw();
            rr7::renderer_flush("a label");
            if (g_made_smaller || rr7::renderer_times().surface_textures != had) return false;
        }
        return true;
    };
    if (!halves()) return std::fprintf(stderr, "a half of the screen is made the game's size on its way back to the screen\n"), false;

    // Another render resolution while the game runs, from the next flip; what the surfaces hold stays.
    rr7::set_present_sink([](const rr7::Frame&) {});
    const auto flip = [&] { rr7::renderer_flush("a flip"), static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight)); };
    const auto turn = [&](uint32_t asked, uint32_t got) {
        rr7::renderer_set_render_scale(asked);
        flip();
        run_frame(s, acts, bytes);
        flip();
        return rr7::renderer_render_scale() == got ? true : (std::fprintf(stderr, "%ux asked while playing: %ux drawn, not %ux\n", asked, rr7::renderer_render_scale(), got), false);
    };
    for (const uint32_t scale : {1u, 3u, 1u, 4u, 2u, 3u, 1u, 2u})
        if (!turn(scale, scale)) return false;
    if (!halves()) return std::fprintf(stderr, "after another render resolution a half of the screen is made the game's size\n"), false;
    // Another width too.
    for (const float wide : {1.0f, 2.0f, 4.0f / 3.0f}) {
        rr7::renderer_set_widescreen(wide);
        if (!turn(2, 2)) return false;
        if (rr7::renderer_widescreen() != wide) return std::fprintf(stderr, "%.3f times as wide asked while playing: %.3f drawn\n", static_cast<double>(wide), static_cast<double>(rr7::renderer_widescreen())), false;
    }
    // A card whose memory doesn't hold 4x: a step it does hold, from the start, told once; what it holds isn't refused.
    static_cast<void>(rr7::renderer_take_refused_scale());
    set_card(1500);
    if (!turn(4, 3) && !turn(4, 2)) return false;
    if (rr7::renderer_take_refused_scale() != rr7::renderer_render_scale() || rr7::renderer_take_refused_scale() != 0) return std::fprintf(stderr, "a render resolution refused isn't told once\n"), false;
    if (rr7::renderer_scale_for(4) == 4) return std::fprintf(stderr, "the menu offers 4x where the memory doesn't hold it\n"), false;
    set_card(100000);
    if (!turn(2, 2)) return false;
    // More in use than the card has for this program: not at once (it may be a moment's), and not while another is in front.
    set_card(100);
    rr7::renderer_set_in_front(false);
    for (int i = 0; i < 900; ++i) flip();
    if (rr7::renderer_render_scale() != 2) return std::fprintf(stderr, "behind another window the picture was made smaller\n"), false;
    rr7::renderer_set_in_front(true);
    for (int i = 0; i < 130; ++i) flip();
    if (rr7::renderer_render_scale() != 2) return std::fprintf(stderr, "the picture was made smaller at the first sign of too little memory\n"), false;
    for (int i = 0; i < 600 && rr7::renderer_render_scale() == 2; ++i) flip();
    if (rr7::renderer_render_scale() != 1 || rr7::renderer_take_lowered_scale() != 1) return std::fprintf(stderr, "with too little memory for long, %ux is still drawn\n", rr7::renderer_render_scale()), false;
    // It stays so, whatever else takes and gives back memory by itself, and is said for the setting that asked for more; the
    // same setting chosen again is looked at anew.
    set_card(100000);
    for (const double hz : {240.0, 0.0, 240.0, 0.0}) {
        rr7::renderer_expect_interpolation(hz);
        for (int i = 0; i < 3; ++i) flip();
        if (rr7::renderer_render_scale() != 1) return std::fprintf(stderr, "a picture made smaller for want of memory grew again by itself\n"), false;
    }
    if (rr7::renderer_scale_for(2) != 1 || rr7::renderer_scale_for(3) != 3) return std::fprintf(stderr, "the menu doesn't say what is drawn for the setting\n"), false;
    rr7::renderer_try_scale_again();
    flip();
    if (rr7::renderer_render_scale() != 2) return std::fprintf(stderr, "a render resolution chosen again isn't looked at again\n"), false;
    if (!turn(1, 1) || !turn(2, 2)) return false;
    static const auto allocate = vkAllocateMemory;
    // A faster display, and no memory for the pictures more that takes: done without, and the render resolution stays.
    {
        unsigned shown = 0, between = 0;
        static unsigned refused;
        rr7::set_present_sink([&](const rr7::Frame& frame) { ++(frame.between ? between : shown); });
        const auto frames = [&](double hz, unsigned count) {
            rr7::renderer_set_interpolation(hz > 60, hz), shown = between = 0;
            for (unsigned i = 0; i < count; ++i) run_frame(s, acts, bytes), flip();
        };
        frames(120, 12);
        if (!between || rr7::renderer_render_scale() != 2) return std::fprintf(stderr, "no pictures between at 2x: drawn at %ux, %u shown\n", rr7::renderer_render_scale(), shown), false;
        refused = 0;
        vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory*) { return ++refused, VK_ERROR_OUT_OF_DEVICE_MEMORY; };
        frames(240, 12);
        vkAllocateMemory = allocate;
        const unsigned all = shown;
        frames(240, 12);
        if (!refused || all != 12 || between || rr7::renderer_render_scale() != 2)
            return std::fprintf(stderr, "without memory for a faster display's pictures at 2x: %u refused, %u of 12 shown, then %u between, drawn at %ux\n", refused, all, between, rr7::renderer_render_scale()), false;
        frames(0, 310);
        rr7::set_present_sink([](const rr7::Frame&) {});
    }
    // No memory for a larger picture: a step less, told once, and the game goes on.
    vkAllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* with, VkDeviceMemory* out) {
        return info->allocationSize <= g_image_bytes && rr7::renderer_render_scale() > 2 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : allocate(device, info, with, out);
    };
    static_cast<void>(rr7::renderer_take_lowered_scale());
    rr7::renderer_set_render_scale(4);
    for (int i = 0; i < 4; ++i) flip(), run_frame(s, acts, bytes);
    flip();
    if (rr7::renderer_render_scale() != 2 || rr7::renderer_take_lowered_scale() != 2 || rr7::renderer_take_lowered_scale() != 0)
        return std::fprintf(stderr, "without the memory for 4x: drawn at %ux\n", rr7::renderer_render_scale()), false;
    // Nor for a wide one at the game's own resolution: 16:9, told once, and not as a render resolution.
    vkAllocateMemory = allocate;
    rr7::renderer_set_widescreen(1.0f);
    if (!turn(1, 1)) return false;
    static_cast<void>(rr7::renderer_take_lowered_scale()), static_cast<void>(rr7::renderer_take_lowered_width());
    vkAllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* with, VkDeviceMemory* out) {
        return info->allocationSize <= g_image_bytes && rr7::renderer_widescreen() > 1.0f ? VK_ERROR_OUT_OF_DEVICE_MEMORY : allocate(device, info, with, out);
    };
    rr7::renderer_set_widescreen(4.0f / 3.0f);
    for (int i = 0; i < 4; ++i) flip(), run_frame(s, acts, bytes);
    vkAllocateMemory = allocate;
    if (rr7::renderer_widescreen() != 1.0f || !rr7::renderer_take_lowered_width() || rr7::renderer_take_lowered_width() || rr7::renderer_take_lowered_scale())
        return std::fprintf(stderr, "a wide picture there is no memory for isn't given up for 16:9, and told once\n"), false;
    rr7::renderer_flush("the end");
    rr7::renderer_guest_access(rr7::kRsxLocal + kDepth, uint64_t{kPitch} * kHeight);
    std::printf("the render resolution changed while playing, and lowered without the memory for it\n");
    return true;
}

// The graphics device lost while a race is drawn (--race --lost), wherever in a frame it falls, in one thread and in two: the
// frames go on to their end while another thread, as the window's does, has the renderer let go of and made again; and what
// the copy path used after a reset produces the same frames as normal sampling.
bool verify_lost(rr7::RsxState& s, qilin::host::Gpu& gpu, std::mutex& queue, uint32_t repeats,
                 const std::filesystem::path& pipelines, bool leaves_out) {
    namespace host = qilin::host;
    const auto make_again = [&](bool recovering) {
        rr7::renderer_note_loss();  // (as the window's thread does: ridgeracer7_rsx_loss_told looks for what it says)
        rr7::renderer_let_go();
        end_device();
        rr7::renderer_start(gpu, queue, pipelines, recovering);
    };
    race_frames(s, 2, 8, false, false);
    const auto start = std::make_unique<rr7::RsxState>(s);
    // (A digest as of a renderer just made: nothing kept by it yet.)
    const auto fresh = [&](bool split, bool recovering) {
        make_again(recovering);
        s = *start, g_upload_digest = {};
        race_frames(s, 2, 8, split, false);
        s = *start;
        return race_frames(s, 8, 14, split, false);
    };
    const uint64_t one = fresh(false, /*recovering=*/false);
    g_race_leaves_out = leaves_out;  // (from here on: what is drawn is the same)
    const auto cache_loads = g_pipeline_cache_loads;
    if (!pipelines.empty() && !cache_loads)
        return std::fprintf(stderr, "device-loss test did not load a pipeline cache before recovery\n"), false;
    host::recover_lost_devices(true);
    std::atomic<bool> over{false};
    std::atomic<uint32_t> losses{0};
    std::thread window([&] {
        while (!over) {
            if (host::device_lost()) {
                make_again(/*recovering=*/true);
                ++losses;
                host::device_made_again();
            }
            else std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    for (uint32_t i = 0; i < repeats; ++i)
        for (const bool split : {true, false}) {
            // (Submissions come several to a frame: the next one after so long, which falls elsewhere each time.)
            std::thread driver([&, i] {
                for (uint32_t n = 0; n < 3; ++n) std::this_thread::sleep_for(std::chrono::microseconds(700 * (i + 1) + 1900 * n)), host::lose_device();
            });
            s = *start;
            race_frames(s, 8, 14, split, i % 2 != 0);
            driver.join();
            s = *start;
            race_frames(s, 2, 8, split, false);  // (one asked for as the last frame ended comes here)
        }
    over = true;
    window.join();
    host::recover_lost_devices(false);
    if (!g_marks) return std::fprintf(stderr, "a renderer made again after a lost device doesn't mark where the GPU is\n"), false;
    const uint64_t again = fresh(true, /*recovering=*/true);
    // (Made ahead all the same: made one by one as the draws need them, each was a hitch, and none was recorded for the next start.)
    rr7::renderer_let_go(), end_device(), rr7::renderer_start(gpu, queue, pipelines, /*recovering=*/true);
    rr7::renderer_pipelines_wait();
    if (!pipelines.empty() && !rr7::renderer_counters().pipelines_ahead)
        return std::fprintf(stderr, "no pipelines were made ahead after a lost device\n"), false;
    if (g_pipeline_cache_loads != cache_loads)
        return std::fprintf(stderr, "device recovery reloaded a pipeline cache\n"), false;
    if (!losses || again != one)
        return std::fprintf(stderr, "a race after %u lost devices: digest %016llx, not %016llx\n", losses.load(), static_cast<unsigned long long>(again),
                            static_cast<unsigned long long>(one)), false;
    std::printf("the device lost %u times in a race's frames: they went on, and the same after: digest %016llx\n", losses.load(), static_cast<unsigned long long>(one));
    return true;
}

// ---- Scenes never seen (--cold) ----
//
// Shaped like the first frame of a race: a thousand draws of 20 MB of vertices in 640s, three attributes each, an index list
// a draw, a hundred textures, a surface in main memory's shape (1920x1080, 8,192 bytes a row) drawn to with nothing cleared.
constexpr uint32_t kColdScenes = 5, kColdBase = 32u << 20, kColdScene = 40u << 20, kColdDepth = kColdBase + kColdScenes * kColdScene, kColdBytes = kColdDepth + (12u << 20);
constexpr uint32_t kColdDraws = 1000, kColdVertices = 640, kColdIndices = 768, kColdTextures = 100;
constexpr uint32_t kColdIndicesAt = 22u << 20, kColdTexturesAt = 24u << 20, kColdSurfaceAt = 28u << 20;  // in a scene's memory
uint32_t g_cold_shift = 0;  // (--session: bytes the scenes' textures are moved up, so that they are others)
uint32_t g_cold_vertex_shift = 0;  // (--cold: bytes a scene's vertices are read from further up)
uint32_t cold_scene(uint32_t scene) { return kColdBase + scene * kColdScene; }

// (The scene's `draws` draws from `first`, all of them `times` over.)
uint32_t cold_commands(uint32_t scene, uint32_t draws, uint32_t first = 0, uint32_t times = 1) {
    const uint32_t at = cold_scene(scene);
    Stream s;
    s.method(0x0194, {0xFEED0000u, 0xFEED0000u});
    s.method(0x0200, {1920u << 16, 1080u << 16, 8u | 2u << 5 | 1u << 8, 8192, at + kColdSurfaceAt, kColdDepth});
    s.method(0x0220, {1}), s.method(0x022c, {7680}), s.method(0x0a00, {1920u << 16, 1080u << 16});
    s.method(0x0a20, {f(960.0f), f(540.0f), f(0.5f), f(0.0f), f(960.0f), f(-540.0f), f(0.5f), f(0.0f)});
    s.method(0x1d88, {1080u | 1u << 12}), s.method(0x08c0, {1920u << 16, 1080u << 16}), s.method(0x0324, {0x01010101u}), s.method(0x1454, {1});
    s.method(0x1d8c, {0xffffff00u, 0u}), s.method(0x1d98, {0x0fff0000u, 0x0fff0000u}), s.method(0x1d94, {0x3});
    s.method(0x1740, {2u | 3u << 4 | kVertexStride << 8}), s.method(0x174c, {4u | 4u << 4 | kVertexStride << 8}), s.method(0x1760, {2u | 2u << 4 | kVertexStride << 8});
    s.method(0x0a6c, {0x203u, 1, 1}), s.method(0x0310, {0, 0x03030302u, 0x03030303u}), s.method(0x1830, {0x405u, 0x901u}), s.method(0x183c, {0});
    for (uint32_t n = 0; n < draws * times; ++n) {
        const uint32_t d = first + n % draws;
        if (d % 100 == 0) s.method(0x1ea0, {(d / 100 % kVertexPrograms) * 32});
        s.method(0x08e4, {(kFragment + d / 5 * 128) | 1u});
        std::vector<uint32_t> matrix(16);
        for (uint32_t i = 0; i < 16; ++i) matrix[i] = f(static_cast<float>(d) + static_cast<float>(i) * 0.25f);
        s.method(0x1efc, {0}), s.run(0x1f00, matrix);
        for (uint32_t u = 0; u < 2; ++u) {
            s.method(0x1a00 + 32 * u, {at + kColdTexturesAt + (d / 5 * 3 + u * 41) % kColdTextures * 32768 + g_cold_shift, 1u | 2u << 4 | 0x86u << 8 | 1u << 16, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u,
                                       256u << 16 | 256u, 0});
            s.method(0x1840 + 4 * u, {1u << 20});
        }
        s.method(0x1fd8, {1});
        const uint32_t base = at + d * kColdVertices * kVertexStride + g_cold_vertex_shift;
        s.method(0x1680, {base}), s.method(0x168c, {base + 12}), s.method(0x16a0, {base + 16}), s.method(0x1714, {0});
        s.method(0x181c, {at + kColdIndicesAt + d * 2048, 0x10}), s.method(0x1808, {5});
        for (uint32_t i = 0; i < kColdIndices; i += 256) s.method(0x1824, {255u << 24 | i});
        s.method(0x1808, {0});
    }
    s.method(rr7::kMethodFlip, {0});
    for (size_t i = 0; i < s.words.size(); ++i) put_be32(rr7::guest_memory() + kIo + 4 * i, s.words[i]);
    return static_cast<uint32_t>(s.words.size() * 4);
}
void cold_fill(uint32_t scene, uint32_t contents) {
    uint8_t* const m = rr7::guest_memory() + rr7::kRsxLocal + cold_scene(scene);
    for (uint32_t v = 0; v < kColdDraws * kColdVertices; ++v)
        for (uint32_t w = 0; w < kVertexStride / 4; ++w) put_be32(m + size_t{v} * kVertexStride + 4 * w, w == 3 ? v * 2654435761u : f(static_cast<float>(v % 8192 + w + contents)));
    for (uint32_t d = 0; d < kColdDraws; ++d)
        for (uint32_t i = 0; i < kColdIndices; ++i) {
            const uint32_t index = (i * 37 + d) % kColdVertices;
            m[kColdIndicesAt + d * 2048 + 2 * i] = static_cast<uint8_t>(index >> 8), m[kColdIndicesAt + d * 2048 + 2 * i + 1] = static_cast<uint8_t>(index);
        }
    for (uint32_t i = 0; i < kColdTextures * 32768; ++i) m[kColdTexturesAt + i] = static_cast<uint8_t>((i + contents) * 2654435761u >> 24);
    std::memset(m + kColdSurfaceAt, 0, 8192 * 1080);
}
// The processor time of this thread and of the whole process, in microseconds (Windows: in cycles, as its times go by 15.6 ms).
std::array<double, 2> processor_time() {
#if defined(_WIN32)
    static const double per_us = [] {
        ULONG64 a = 0, b = 0;
        QueryThreadCycleTime(GetCurrentThread(), &a);
        const Clock::time_point from = Clock::now();
        const unsigned long long first = __rdtsc();
        while (Clock::now() - from < std::chrono::milliseconds(20)) {}
        QueryThreadCycleTime(GetCurrentThread(), &b);
        return static_cast<double>(__rdtsc() - first) / (static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - from).count()) / 1e3);
    }();
    ULONG64 thread = 0, process = 0;
    QueryThreadCycleTime(GetCurrentThread(), &thread), QueryProcessCycleTime(GetCurrentProcess(), &process);
    return {static_cast<double>(thread) / per_us, static_cast<double>(process) / per_us};
#else
    const auto us = [](clockid_t clock) {
        timespec t{};
        clock_gettime(clock, &t);
        return static_cast<double>(t.tv_sec) * 1e6 + static_cast<double>(t.tv_nsec) / 1e3;
    };
    return {us(CLOCK_THREAD_CPUTIME_ID), us(CLOCK_PROCESS_CPUTIME_ID)};
#endif
}
bool verify_cold(rr7::RsxState& s) {
    for (uint32_t scene = 0; scene < kColdScenes; ++scene) cold_fill(scene, scene);
    Acts acts;
    acts.s = &s;
    // What is written over: by the game between two frames, on pages found protected only through the fault its write would
    // have; by the RSX between two draws of one.
    uint32_t random = 1;
    const auto next = [&](uint32_t below) { return random ^= random << 13, random ^= random >> 17, random ^= random << 5, random % below; };
    // (Two numbers of one expression are drawn in an order each compiler chooses: a statement each.)
    const auto somewhere = [&](uint32_t scene, uint32_t draws) {
        const uint32_t what = next(4), d = next(draws), from = rr7::kRsxLocal + cold_scene(scene);
        if (what == 0) return from + ((kColdIndicesAt + d * 2048 + 2 * next(kColdIndices - 8) + 1) & ~1u);
        if (what == 1) {
            const uint32_t within = next(8000), texture = next(kColdTextures);
            return from + kColdTexturesAt + texture * 32768 + 4 * within;
        }
        return from + d * kColdVertices * kVertexStride + 4 * next(kColdVertices * 8 - 4);
    };
    const auto write = [&](uint32_t at, uint32_t scene) {
        const bool index = at - rr7::kRsxLocal - cold_scene(scene) - kColdIndicesAt < (2u << 20);
        for (uint32_t i = 0; i < 4; ++i) {
            uint32_t word = 0;
            if (index) {
                const uint32_t one = next(kColdVertices), other = next(kColdVertices);
                word = one << 16 | other;
            } else {
                word = f(static_cast<float>(next(5000)));
            }
            put_be32(rr7::guest_memory() + (at & ~3u) + 4 * i, word);
        }
    };
    const auto allowed = [&](uint32_t at) {
        for (const uint32_t page : {(at & ~3u) / rr7::guest_page_size(), ((at & ~3u) + 15) / rr7::guest_page_size()})
            if (rr7::page_state(page)) rr7::renderer_fault(page * rr7::guest_page_size());
    };
    constexpr uint32_t kDrawn = 150;
    for (uint32_t scene = 0; scene < kColdScenes; ++scene) {
        const uint32_t bytes = cold_commands(scene, kDrawn);
        uint64_t rewritten = rr7::kRsxLocal + cold_scene(scene) + 3 * kColdVertices * kVertexStride;  // (a draw's vertices, written every frame)
        for (uint32_t frame = 0; frame < 12; ++frame) {
            uint64_t drawn = 0;
            acts.before_draw = [&] {
                if (++drawn % 40 || frame % 3 == 2) return;
                const uint32_t at = somewhere(scene, kDrawn);
                rr7::renderer_guest_written(at & ~3u, 16, "an inline transfer");
                allowed(at), write(at, scene);
            };
            if (frame % 4 == 1) rr7::renderer_vertices_read();
            run_frame(s, acts, bytes);
            for (uint32_t i = 0; i < (frame % 4 == 3 ? 0u : 12u); ++i) {
                const uint32_t at = i == 0 ? static_cast<uint32_t>(rewritten) : somewhere(scene, kDrawn);
                allowed(at), write(at, scene);
            }
        }
    }
    acts.before_draw = nullptr;
    std::printf("scenes written over: %llu draws, digest %016llx\n", static_cast<unsigned long long>(g_vk_draws), static_cast<unsigned long long>(g_digest));
    // (What the renderer that hashed everything a draw reads gave.)
    constexpr uint64_t kExpected = 0xe7961454ce1c19bb;
    if (g_digest != kExpected) return std::printf("wrong: expected digest %016llx\n", static_cast<unsigned long long>(kExpected)), false;
    // Vertices drawn for the first time, then written over by the game once get is past them (which ends no batch), and drawn
    // again in the same batch.
    constexpr uint32_t kAgain = 40;
    const auto again = [&](uint32_t unseen, uint32_t shift, uint64_t expected) {
        g_cold_vertex_shift = shift;
        const uint32_t bytes = cold_commands(0, kAgain, unseen, 2);
        uint32_t drawn = 0;
        acts.before_draw = [&] {
            if (drawn++ != kAgain) return;
            rr7::renderer_vertices_read();
            for (uint32_t d = unseen; d < unseen + kAgain; ++d) {
                const uint32_t at = rr7::kRsxLocal + cold_scene(0) + d * kColdVertices * kVertexStride + shift;
                allowed(at), write(at, 0);
            }
        };
        g_digest = 0xcbf29ce484222325ull;
        run_frame(s, acts, bytes);
        acts.before_draw = nullptr, g_cold_vertex_shift = 0;
        std::printf("written over in a batch, %u bytes up: %u draws, digest %016llx\n", shift, drawn, static_cast<unsigned long long>(g_digest));
        if (g_digest != expected) std::printf("wrong: expected digest %016llx\n", static_cast<unsigned long long>(expected));
        return g_digest == expected;
    };
    // (Each draw's vertices on pages of 4 KB of their own; then each draw's last page the next one's first. With larger pages
    // draws share them both times. The digests are what RR7_KEEP_VERTICES=0 gives.)
    const bool apart = again(200, 0, 0x913a2d98e6b96dcf), shared = again(300, 2048, 0x1376dad2721b1fc3);
    // The same of vertices, index lists and textures, each drawn before and watched, and each written over a frame earlier, so
    // that the batch draws it unwatched. (Then the renderer must say so too: in one thread get is shown after every command
    // unless it does. The digests are what the renderer gives that looks at all of a draw's memory at every draw.)
    bool rest = true;
    const auto over = [&](uint32_t what, uint32_t from) {
        const uint32_t base = rr7::kRsxLocal + cold_scene(0);
        for (uint32_t d = from; d < from + kAgain; ++d) {
            if (what == 2 && d % 5) continue;
            for (uint32_t u = 0; u < (what == 2 ? 2u : 1u); ++u) {
                const uint32_t at = what == 0 ? base + d * kColdVertices * kVertexStride : what == 1 ? base + kColdIndicesAt + d * 2048 : base + kColdTexturesAt + (d / 5 * 3 + u * 41) % kColdTextures * 32768;
                allowed(at), write(at, 0);
            }
        }
    };
    constexpr std::array<const char*, 3> kWhat{"vertices", "index lists", "textures"};
    constexpr std::array<uint64_t, 6> kExpectedRest{0x36fab48737cdd2b4, 0x77206eccd64235fb, 0xc05f44e132cce569, 0x17cb7f9b5e9efe02, 0x2bdb703ff4b89a46, 0xeb12be87a20c187d};
    for (uint32_t part = 0; part < 6; ++part) {
        const uint32_t what = part / 2, from = 400 + part * kAgain;
        const bool unwatched = part % 2 != 0;
        const uint32_t once = cold_commands(0, kAgain, from);
        for (uint32_t frame = 0; frame < 4; ++frame) run_frame(s, acts, once);
        if (unwatched) over(what, from), run_frame(s, acts, once);
        const uint32_t twice = cold_commands(0, kAgain, from, 2);
        uint32_t drawn = 0;
        bool told = true;
        acts.before_draw = [&] {
            if (drawn++ != kAgain) return;
            told = !unwatched || rr7::renderer_reads_unwatched();
            rr7::renderer_vertices_read(), over(what, from);
        };
        g_digest = 0xcbf29ce484222325ull;
        const auto before = rr7::renderer_times().read_again;
        run_frame(s, acts, twice);
        acts.before_draw = nullptr;
        // (Counted as read again, by whether it was watched, and found changed.)
        const auto after = rr7::renderer_times().read_again;
        const size_t kind = what * 4 + (unwatched ? 0 : 2);
        const uint64_t hashed = after[kind] - before[kind], changed = after[kind + 1] - before[kind + 1];
        std::printf("%s written over in a batch, %s: digest %016llx; %llu read again, %llu found changed\n", kWhat[what], unwatched ? "unwatched" : "watched",
                    static_cast<unsigned long long>(g_digest), static_cast<unsigned long long>(hashed), static_cast<unsigned long long>(changed));
        if (!hashed) std::printf("wrong: nothing counted as read again\n"), rest = false;
        if (!told) std::printf("wrong: nothing said to be read unwatched\n"), rest = false;
        if (g_digest != kExpectedRest[part]) std::printf("wrong: expected digest %016llx\n", static_cast<unsigned long long>(kExpectedRest[part])), rest = false;
    }
    return apart && shared && rest;
}
// A long session (--session): the same course raced ten times, its data loaded over the last race's each time, then five
// courses in turn, three times, each time with other textures (1,500 in all, and 20,000 runs of vertices and lists). What is drawn must be what guest memory holds, and the last race must be read from guest memory as
// little as the first (after four loadings nothing was watched any more, and every frame hashed all it drew).
// The system out of memory (--low-memory, with --discrete): textures long unused are let go, and the blocks of memory they were in
// go back to the system, which got none of it back while the pool kept them.
// Allocations refused, as a full card's driver does: those g_refuse says.
std::function<bool(const VkMemoryAllocateInfo&)> g_refuse;
uint64_t g_refused = 0;
void refuse_when_asked() {
    static const auto allocate = vkAllocateMemory;
    vkAllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* with, VkDeviceMemory* out) {
        if (g_refuse && g_refuse(*info)) return ++g_refused, VK_ERROR_OUT_OF_DEVICE_MEMORY;
        return allocate(device, info, with, out);
    };
}
// A card with little memory (--texture-bytes, with --discrete): textures long unused go by their bytes, long before there are too many of
// them, and where too much is in use a few at a flip, never all at once.
bool verify_texture_bytes(rr7::RsxState& s) {
    g_image_bytes = 4 << 20;
    Acts acts;
    acts.s = &s;
    rr7::set_present_sink([](const rr7::Frame&) {});
    const auto evicted = [] { return rr7::renderer_times().evicted; };
    const auto scenes = [&] {
        for (uint32_t scene = 0; scene < kColdScenes; ++scene) {
            const uint32_t bytes = cold_commands(scene, 500);
            for (uint32_t frame = 0; frame < 2; ++frame) run_frame(s, acts, bytes);
        }
        return cold_commands(kColdScenes - 1, 1, kColdDraws - 1);
    };
    for (uint32_t scene = 0; scene < kColdScenes; ++scene) cold_fill(scene, scene);
    uint32_t bytes = scenes();
    for (uint32_t i = 0; i < 1500; ++i) run_frame(s, acts, bytes);
    const uint64_t by_bytes = evicted();
    std::printf("textures of 4 MB on a card with 400 MB: %llu of them let go\n", static_cast<unsigned long long>(by_bytes));
    if (by_bytes < 200) return std::fprintf(stderr, "textures long unused aren't let go of by their bytes\n"), false;
    // All of them again, with room, and then a card with less than is in use.
    set_card(100000);
    const auto flip = [&] {
        run_frame(s, acts, bytes);
        static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + cold_scene(kColdScenes - 1) + kColdSurfaceAt, 8192, 1920, 1080));
    };
    for (uint32_t i = 0; i < 130; ++i) flip();
    bytes = scenes();
    for (uint32_t i = 0; i < 130; ++i) flip();
    for (uint32_t i = 0; i < 300; ++i) run_frame(s, acts, bytes);
    set_card(50);
    uint64_t most = 0;
    const uint64_t before = evicted();
    for (uint32_t i = 0; i < 400; ++i) {
        const uint64_t had = evicted();
        flip();
        most = std::max(most, evicted() - had);
    }
    rr7::set_present_sink({});
    std::printf("with 50 MB: %llu more, at most %llu at a flip\n", static_cast<unsigned long long>(evicted() - before), static_cast<unsigned long long>(most));
    if (evicted() == before || most > 64) return std::fprintf(stderr, "with too much memory in use textures aren't let go of a few at a time\n"), false;
    return true;
}
bool verify_low_memory(rr7::RsxState& s) {
    refuse_when_asked();
    g_image_bytes = 1 << 20;  // (64 textures to a block)
    Acts acts;
    acts.s = &s;
    for (uint32_t scene = 0; scene < kColdScenes; ++scene) {
        cold_fill(scene, scene);
        const uint32_t bytes = cold_commands(scene, 500);  // (each of its textures)
        for (uint32_t frame = 0; frame < 2; ++frame) run_frame(s, acts, bytes);
    }
    const size_t before = g_image_blocks.size(), kept_before = g_kept_blocks.size();
    const uint32_t bytes = cold_commands(kColdScenes - 1, 1, kColdDraws - 1);
    const auto pass_time = [&] { for (uint32_t i = 0; i < 1000; ++i) run_frame(s, acts, bytes); };
    pass_time();
    if (g_image_blocks.size() != before) return std::fprintf(stderr, "memory for textures given back with nobody asking\n"), false;
    rr7::renderer_low_memory();
    pass_time();
    std::printf("out of memory: %llu textures let go, %zu blocks of memory for textures of %zu kept\n",
                static_cast<unsigned long long>(rr7::renderer_times().evicted), g_image_blocks.size(), before);
    std::printf("and %zu blocks for kept vertices of %zu\n", g_kept_blocks.size(), kept_before);
    if (kept_before < 2 || g_kept_blocks.size() >= kept_before) return std::fprintf(stderr, "the memory of kept vertices no draw has had for long didn't go back\n"), false;
    // No memory for the block that went: what is drawn anew is kept in the one there still is.
    g_refuse = [](const VkMemoryAllocateInfo& info) { return info.allocationSize == VkDeviceSize{32} << 20; };
    const uint32_t few = cold_commands(0, 20);
    for (uint32_t i = 0; i < 4; ++i) run_frame(s, acts, few);
    const uint64_t kept = rr7::renderer_times().kept_vertex_bytes;
    run_frame(s, acts, few);
    if (rr7::renderer_times().kept_vertex_bytes == kept) return std::fprintf(stderr, "with a block for kept vertices let go and not to be had again, none are kept in the others\n"), false;
    g_refuse = nullptr;
    if (before < 3 || g_image_blocks.size() + 1 >= before) return std::fprintf(stderr, "their memory didn't go back to the system\n"), false;
    return true;
}

bool verify_session(rr7::RsxState& s) {
    Acts acts;
    acts.s = &s;
    const auto load = [&](uint32_t scene, uint32_t contents) {  // (its writes to protected pages faulting, as the game's do)
        const uint64_t page = rr7::guest_page_size(), from = rr7::kRsxLocal + cold_scene(scene);
        for (uint64_t at = from; at < from + kColdScene; at += page)
            if (rr7::page_state(at / page)) rr7::renderer_fault(static_cast<uint32_t>(at));
        cold_fill(scene, contents);
    };
    const auto pass_time = [&](uint32_t frames) {  // (a small picture, of memory nothing else uses)
        const bool digesting = std::exchange(g_digesting, false);
        const uint32_t bytes = cold_commands(kColdScenes - 1, 1, kColdDraws - 1);
        for (uint32_t i = 0; i < frames; ++i) run_frame(s, acts, bytes);
        g_digesting = digesting;
    };
    constexpr uint32_t kDrawn = 150, kRaces = 10, kFrames = 6;
    load(kColdScenes - 1, 0);
    std::array<std::array<uint64_t, kFrames>, kRaces> hashed{};
    for (uint32_t race = 0; race < kRaces; ++race) {
        load(0, race / 2);  // (every other time what is there already)
        const uint32_t bytes = cold_commands(0, kDrawn);
        for (uint32_t frame = 0; frame < kFrames; ++frame) {
            const uint64_t before = rr7::renderer_times().hash_bytes;
            run_frame(s, acts, bytes);
            hashed[race][frame] = rr7::renderer_times().hash_bytes - before;
        }
        pass_time(race % 3 == 2 ? 1100 : 100);  // (a race, or a page of the menus)
    }
    for (uint32_t race = 0; race < kRaces; ++race) {
        std::printf("  race %2u: KB hashed at its frames", race + 1);
        for (const uint64_t n : hashed[race]) std::printf(" %6llu", static_cast<unsigned long long>(n >> 10));
        std::printf("\n");
    }
    double worst = 0;
    for (uint32_t turn = 0; turn < 3; ++turn)
        for (uint32_t scene = 0; scene < kColdScenes; ++scene) {
            load(scene, 10 + turn), g_cold_shift = turn * 4096;
            const uint32_t bytes = cold_commands(scene, kColdDraws);
            for (uint32_t frame = 0; frame < 3; ++frame) run_frame(s, acts, bytes);
            const bool digesting = std::exchange(g_digesting, false);
            for (uint32_t frame = 0; frame < 12; ++frame) {
                const Clock::time_point start = Clock::now();
                run_frame(s, acts, bytes);
                worst = std::max(worst, std::chrono::duration<double, std::milli>(Clock::now() - start).count());
            }
            g_digesting = digesting;
            pass_time(350);
        }
    std::printf("a long session: digest %016llx; the longest of its courses' later frames %.2f ms\n", static_cast<unsigned long long>(g_digest), worst);
    // (What RR7_KEEP_VERTICES=0 with RR7_HASH_TEXTURES=1 gives.)
    constexpr uint64_t kExpected = 0x550deffee3420cec;
    if (g_digest != kExpected) return std::printf("wrong: expected digest %016llx\n", static_cast<unsigned long long>(kExpected)), false;
    const uint64_t evicted = rr7::renderer_times().evicted;
    std::printf("%llu textures let go\n", static_cast<unsigned long long>(evicted));
    if (evicted == 0) return std::printf("wrong: no texture was let go\n"), false;
    if (std::getenv("RR7_HASH_TEXTURES") || std::getenv("RR7_KEEP_VERTICES")) return true;
    for (const auto& race : hashed)
        if (race.back() > hashed.front().back() + (64u << 10)) return std::printf("wrong: a race still hashes %llu KB a frame\n", static_cast<unsigned long long>(race.back() >> 10)), false;
    // A draw's vertices written every so many frames: every few, they are soon left unwatched (no fault a frame for good);
    // seldom, they are watched between.
    for (const uint32_t every : {1u, 5u, 100u}) {
        const uint32_t scene = every == 1 ? 1 : every == 5 ? 2 : 3, at = rr7::kRsxLocal + cold_scene(scene) + 4096;
        const uint32_t bytes = cold_commands(scene, 1);
        const uint64_t faults = rr7::renderer_times().watch_faults, read = rr7::renderer_times().hash_bytes;
        g_digesting = false;
        for (uint32_t frame = 0; frame < 1000; ++frame) {
            if (frame % every == 0) {
                if (rr7::page_state(at / rr7::guest_page_size())) rr7::renderer_fault(at);
                put_be32(rr7::guest_memory() + at, f(static_cast<float>(frame)));
            }
            run_frame(s, acts, bytes);
        }
        const uint64_t faulted = rr7::renderer_times().watch_faults - faults, kb = (rr7::renderer_times().hash_bytes - read) >> 10;
        std::printf("vertices written every %u frames of 1000: %llu faults, %llu KB hashed\n", every, static_cast<unsigned long long>(faulted), static_cast<unsigned long long>(kb));
        if (faulted > 12) return std::printf("wrong: too many faults\n"), false;
        if (every == 100 && kb > 3000) return std::printf("wrong: hashed although seldom written\n"), false;
    }
    return true;
}
void cold_time(rr7::RsxState& s) {
    g_digesting = false;
    Acts acts;
    acts.s = &s;
    constexpr uint32_t kFrames = 6;
    std::array<std::array<std::vector<double>, 3>, kFrames> times;
    std::array<uint64_t, kFrames> written{};
    std::vector<uint8_t> other(64u << 20);
    for (uint32_t scene = 0; scene < kColdScenes; ++scene) {
        const uint32_t bytes = cold_commands(scene, kColdDraws);
        for (size_t i = 0; i < other.size(); i += 64) ++other[i];  // (the scene is not in the processor's caches)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));  // (nor the workers awake)
        for (uint32_t frame = 0; frame < kFrames; ++frame) {
            const uint64_t before = rr7::renderer_counters().arena_bytes;
            const rr7::RendererTimes parts_before = rr7::renderer_times();
            const std::array<double, 2> from = processor_time();
            const Clock::time_point start = Clock::now();
            run_frame(s, acts, bytes);
            const double wall = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) / 1e3;
            const std::array<double, 2> to = processor_time();
            times[frame][0].push_back(wall), times[frame][1].push_back(to[0] - from[0]), times[frame][2].push_back(to[1] - from[1]);
            written[frame] += rr7::renderer_counters().arena_bytes - before;
            if (std::getenv("RR7_TRACE") && scene == kColdScenes - 1) {  // (its draws timed step by step, which takes time too)
                const rr7::RendererTimes now = rr7::renderer_times();
                const auto ms = [](uint64_t a, uint64_t b) { return static_cast<double>(b - a) / 1e6; };
                std::printf("    frame %u: draws %.2f ms (vertices and indices %.2f, textures %.2f, constants %.2f, programs %.2f; hashing %.2f), flush %.2f; steps", frame + 1,
                            ms(parts_before.draw_ns, now.draw_ns), ms(parts_before.vertex_ns, now.vertex_ns), ms(parts_before.texture_ns, now.texture_ns), ms(parts_before.constant_ns, now.constant_ns),
                            ms(parts_before.program_ns, now.program_ns), ms(parts_before.hash_ns, now.hash_ns), ms(parts_before.flush_ns, now.flush_ns));
                for (size_t i = 0; i < rr7::kDrawSteps; ++i) std::printf(" %.2f", ms(parts_before.step_ns[i], now.step_ns[i]));
                std::printf("\n");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    for (uint32_t frame = 0; frame < kFrames; ++frame) {
        for (std::vector<double>& t : times[frame]) std::ranges::sort(t);
        const auto of = [&](size_t what) { return times[frame][what][kColdScenes / 2] / 1e3; };
        std::printf("  a new scene's frame %u: %6.2f ms, this thread's processor time %6.2f, all threads' %6.2f; %5.1f MB written to the arenas\n", frame + 1, of(0), of(1), of(2),
                    static_cast<double>(written[frame]) / kColdScenes / 1048576.0);
    }
}

// Index lists kept between draws (renderer_kept_indices): frames whose index arrays the game leaves alone, changes once, at
// every frame or at every other, or the RSX writes between two draws of a batch. Every draw must be given what a plain
// reading of guest memory gives, and most of the lists come from an earlier draw. `between`: and with pictures in between, whose
// draws are given the lists as they were when the game drew, by then written over.
bool check_index_lists(rr7::RsxState& s, uint32_t bytes, bool between = false) {
    std::vector<ListGiven> lists, replayed;
    size_t again = 0;
    Acts acts;
    acts.s = &s;
    uint32_t frame = 0;
    uint8_t* const arrays = g_space->base() + rr7::kRsxLocal + kIndices;
    const auto change = [&](uint32_t d) {
        uint8_t* const index = arrays + d * 512 + 2 * ((frame * 31 + d) % kIndicesPerDraw);
        rr7::renderer_fault(rr7::kRsxLocal + static_cast<uint32_t>(index - arrays) + kIndices);  // (as the write's fault on a watched page has it)
        index[0] = 0, index[1] = static_cast<uint8_t>((index[1] + 1) % kVerticesPerDraw);
    };
    acts.before_index_list = [&](uint32_t number) {
        const uint32_t d = number - 1;
        if (d / 2 % 8 != 4) return;
        change(d);  // (an inline transfer of the RSX's)
        rr7::renderer_guest_written(rr7::kRsxLocal + kIndices + d * 512, 2 * kIndicesPerDraw, "an index array written");
    };
    const uint64_t kept = rr7::renderer_counters().kept_lists;
    const uint64_t vk_draws = g_vk_draws;
    const bool digesting = std::exchange(g_digesting, false);
    size_t checked = 0;
    const auto right = [&](const std::vector<ListGiven>& given, size_t from) {
        for (size_t n = from; n < given.size(); ++n, ++checked) {
            const ListGiven& list = given[n];
            bool same = list.count == list.wanted.size();
            for (uint32_t i = 0; i < list.count && same; ++i) {
                uint32_t index = 0;
                std::memcpy(&index, list.given + size_t{i} * (list.narrow ? 2 : 4), list.narrow ? 2 : 4);  // (a little-endian host's, as Vulkan's)
                same = index == list.wanted[i];
                if (!same) std::fprintf(stderr, "index %u of %u is %u, not %u\n", i, list.count, index, list.wanted[i]);
            }
            if (!same)
                return std::fprintf(stderr, "frame %u: indexed draw %zu%s is given %u indices other than the %zu guest memory holds\n", frame, n, &given == &replayed ? " of the pictures in between" : "",
                                    list.count, list.wanted.size()), false;
        }
        return true;
    };
    for (; frame < 12; ++frame) {
        for (uint32_t d = 0; d < kDraws; d += 2)
            if (const uint32_t kind = d / 2 % 8; kind == 2 || (kind == 1 && frame == 4) || (kind == 3 && frame % 2 == 1)) change(d);
        lists.clear(), acts.draws = 0;
        g_lists = &lists;
        run_frame(s, acts, bytes);
        if (!right(lists, 0)) return false;
        if (between) {
            // (More of the frame, its first lists written over, and batches enough that the places let go are free: what is kept next
            // would take them, which the pictures in between are still to be drawn from.)
            for (uint32_t part = 0; part < 2; ++part) {
                for (uint32_t d = 0; d < kDraws; d += 2)
                    if (d / 2 % 8 >= 5 && d / 16 % 2 == part) change(d);
                for (uint32_t i = 0; i < 6; ++i) {
                    rr7::Clear c;
                    c.color = true, c.color_surface = {rr7::kRsxLocal + kColour, kPitch, 8, kWidth, kHeight}, c.x1 = c.y1 = 1;
                    rr7::renderer_clear(c), rr7::renderer_flush("a label");
                }
                const size_t before = lists.size();
                acts.draws = 0, run_frame(s, acts, bytes);
                if (!right(lists, before)) return false;
            }
        }
        g_lists = nullptr;
        if (between) {
            rr7::renderer_set_interpolation(true, 240), rr7::set_present_sink([](const rr7::Frame&) {});
            replayed.clear(), g_replayed_lists = &replayed;
            static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight));
            g_replayed_lists = nullptr;
            if (!replayed.empty() && replayed.size() != lists.size()) return std::fprintf(stderr, "frame %u: %zu indexed draws in the pictures in between, %zu in the frame\n", frame, replayed.size(), lists.size()), false;
            for (size_t i = 0; i < replayed.size(); ++i) replayed[i].wanted = lists[i].wanted;
            again += replayed.size();
            if (!right(replayed, 0)) return false;
        }
    }
    g_digesting = digesting, g_vk_draws = vk_draws;
    const uint64_t from_before = rr7::renderer_counters().kept_lists - kept;
    std::printf("index lists: %zu checked, %zu of them pictures' in between, %llu kept from an earlier draw\n", checked, again, static_cast<unsigned long long>(from_before));
    if (between) {
        rr7::renderer_set_interpolation(false), rr7::set_present_sink({});
        if (again == 0) return std::fprintf(stderr, "no picture in between was drawn\n"), false;
    }
    const char* const keep = std::getenv("RR7_KEEP_VERTICES");
    if (keep && std::strcmp(keep, "0") == 0) return from_before == 0;
    // (Of a dozen frames each list the game leaves alone misses two at most: one kept as it was first seen, unhashed, is read
    // again when something beside it on its page is first written, and once more to be kept.)
    // (With pictures in between a third of them is written over in each frame.)
    return from_before > checked * (between ? 1 : 2) / (between ? 4 : 5) && from_before < checked * 3 / 4;
}

bool verify_texture_pack_toggle(rr7::RsxState& state, uint32_t bytes, const std::filesystem::path& prefix) {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    auto root = prefix;
    root += "-" + std::to_string(Clock::now().time_since_epoch().count());
    const auto dump = root / "dump";
    const auto load = root / "load";
    if (!fs::create_directories(load)) return false;
    struct Fixture {
        fs::path root, original, replacement;
        ~Fixture() {
            rr7::renderer_set_texture_packs({}, {});
            g_texture_pack_uploads = nullptr;
            std::error_code ec;
            if (!original.empty()) fs::remove(original, ec);
            if (!replacement.empty()) fs::remove(replacement, ec);
            fs::remove(root / "dump", ec);
            fs::remove(root / "load", ec);
            fs::remove(root, ec);
        }
    } fixture{root, {}, {}};
    Acts drawing;
    drawing.s = &state;
    drawing.depth = Depth::draw;
    std::vector<TextureUpload> uploads;
    g_texture_pack_uploads = &uploads;
    run_frame(state, drawing, bytes);
    if (uploads.size() != 1 || !uploads.front().native) return std::fprintf(stderr, "the texture isn't in the GPU's own form\n"), false;
    const auto plain = uploads.front();
    // With a pack on that has nothing for it a texture goes up as without one: here as the game has written it anew, and back.
    const std::array<uint32_t, 1> dot{0xff0000ff};
    std::string wrong;
    const auto other = load / "1x1_0000000000000001.png";
    if (!qilin::host::save_png(other, 1, 1, dot.data(), wrong)) return std::fprintf(stderr, "cannot write a replacement: %s\n", wrong.c_str()), false;
    rr7::renderer_set_texture_packs(load, {});
    for (int i = 0; i < 100; ++i) run_frame(state, drawing, bytes), std::this_thread::sleep_for(2ms);
    for (int turn = 0; turn < 2; ++turn) {
        for (uint32_t at = kTextures; at < kFragment; at += 4096) rr7::guest_memory()[rr7::kRsxLocal + at] ^= 0xff;
        rr7::renderer_guest_written(rr7::kRsxLocal + kTextures, kFragment - kTextures, "a test");
        run_frame(state, drawing, bytes);
    }
    fs::remove(other);
    if (uploads.size() < 3) return std::fprintf(stderr, "a texture written anew isn't uploaded again\n"), false;
    for (const auto& up : uploads)
        if (!up.native) return std::fprintf(stderr, "a texture the pack doesn't replace is decoded with the pack on\n"), false;
    if (uploads.back().digest != plain.digest) return std::fprintf(stderr, "the texture isn't uploaded as it was\n"), false;
    uploads.clear();
    rr7::renderer_set_texture_packs({}, dump);
    run_frame(state, drawing, bytes);
    if (uploads.size() != 1 || uploads.front().width != 256 || uploads.front().height != 256)
        return std::fprintf(stderr, "the fixture did not upload the original 256x256 texture\n"), false;
    for (const auto deadline = Clock::now() + 5s; fixture.original.empty() && Clock::now() < deadline;) {
        for (const auto& entry : fs::directory_iterator(dump))
            if (entry.path().extension() == ".png") fixture.original = entry.path();
        if (fixture.original.empty()) std::this_thread::sleep_for(1ms);
    }
    if (fixture.original.empty()) return std::fprintf(stderr, "the renderer did not dump the original texture\n"), false;
    const std::array<uint32_t, 4> alternate{0xffff0000, 0xff00ffff, 0xff00ff00, 0xff0000ff};
    std::string error;
    fixture.replacement = load / fixture.original.filename();
    if (!qilin::host::save_png(fixture.replacement, 2, 2, alternate.data(), error))
        return std::fprintf(stderr, "cannot write the replacement fixture: %s\n", error.c_str()), false;
    rr7::renderer_set_texture_packs(load, {});
    for (const auto deadline = Clock::now() + 5s; Clock::now() < deadline;) {
        run_frame(state, drawing, bytes);
        if (uploads.back().width == 2 && uploads.back().height == 2) break;
        std::this_thread::sleep_for(1ms);
    }
    if (uploads.back().width != 2 || uploads.back().height != 2)
        return std::fprintf(stderr, "the fixture did not upload the 2x2 replacement\n"), false;
    const size_t replaced = uploads.size();
    rr7::renderer_set_texture_packs({}, {});
    run_frame(state, drawing, bytes);
    if (uploads.size() != replaced + 1 || uploads.back().width != plain.width ||
        uploads.back().height != plain.height || uploads.back().digest != plain.digest)
        return std::fprintf(stderr, "disabling the pack did not restore the original texture bytes\n"), false;
    run_frame(state, drawing, bytes);
    return uploads.size() == replaced + 1;
}

// A texture pack whose pictures are all read at once (--pack-bytes): they go up a few a flip, each in the end.
bool verify_pack_bytes(rr7::RsxState& state, uint32_t bytes, const std::filesystem::path& prefix) {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    auto root = prefix;
    root += "-" + std::to_string(Clock::now().time_since_epoch().count());
    const auto dump = root / "dump", load = root / "load";
    if (!fs::create_directories(load)) return false;
    std::vector<fs::path> made;
    std::vector<TextureUpload> uploads;
    rr7::set_present_sink([](const rr7::Frame&) {});
    Acts drawing;
    drawing.s = &state;
    const auto frame = [&] {
        run_frame(state, drawing, bytes);
        static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight));
    };
    const auto check = [&]() -> const char* {
        constexpr uint32_t kPictures = 16, kLarge = 1024;
        g_texture_pack_uploads = &uploads;
        rr7::renderer_set_texture_packs({}, dump);
        std::vector<fs::path> names;
        for (const auto until = Clock::now() + 10s; names.size() < kPictures && Clock::now() < until; std::this_thread::sleep_for(20ms)) {
            frame(), names.clear();
            std::error_code none;
            for (const auto& entry : fs::directory_iterator(dump, none))
                if (entry.path().extension() == ".png") names.push_back(entry.path().filename());
        }
        if (names.size() < kPictures) return "the textures aren't dumped";
        rr7::renderer_set_texture_packs({}, {});
        frame();
        const std::vector<uint32_t> picture(size_t{kLarge} * kLarge, 0xff336699u);
        std::string error;
        for (uint32_t i = 0; i < kPictures; ++i) {
            made.push_back(load / names[i]);
            if (!qilin::host::save_png(made.back(), kLarge, kLarge, picture.data(), error)) return "a picture can't be written";
        }
        rr7::renderer_set_texture_packs(load, {});
        // (Asked for by the first frame, and then all given the time to be read.)
        uploads.clear();
        frame();
        std::this_thread::sleep_for(3s);
        uint64_t most = 0;
        size_t up = 0;
        for (const auto until = Clock::now() + 5s; up < kPictures && Clock::now() < until;) {
            const size_t from = uploads.size();
            frame();
            uint64_t sent = 0;
            for (size_t i = from; i < uploads.size(); ++i)
                if (uploads[i].width == kLarge) sent += uint64_t{kLarge} * kLarge * 4, ++up;
            most = std::max(most, sent);
        }
        std::printf("a texture pack's pictures ready at once: %zu gone up, at most %llu MB a flip\n", up, static_cast<unsigned long long>(most >> 20));
        if (up < 8) return "the pictures ready at once aren't drawn";
        return most > uint64_t{32} << 20 ? "a texture pack's pictures all go up in one frame" : nullptr;
    };
    const char* const wrong = check();
    rr7::renderer_set_texture_packs({}, {});
    frame();
    rr7::set_present_sink({});
    g_texture_pack_uploads = nullptr;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dump, ec))
        if (entry.path().extension() == ".png") made.push_back(entry.path());
    for (const fs::path& file : made) fs::remove(file, ec);
    fs::remove(dump, ec), fs::remove(load, ec), fs::remove(root, ec);
    return wrong ? std::fprintf(stderr, "%s\n", wrong), false : true;
}

constexpr uint32_t kSide = 64, kRow = kSide * 4, kBytes = kRow * kSide, kArea = 28u << 20;
constexpr uint32_t kA = kArea, kB = kArea + 0x10000, kC = kArea + 0x18000, kFaces = kArea + 0x20000, kShown = kArea + 0x40000, kZ = kArea + 0x60000, kGrown = kArea + 0x80000, kEnd = kArea + 0x100000;
// Surfaces sampled, copied, flipped and written back, a frame's worth of each case, given to the model above. What the draws
// sampled and what guest memory and the frames' pictures hold afterwards must be the same with surfaces sampled as they are
// and copied (renderer_set_copy_surfaces), and fewer images copied the first way.
bool verify_surfaces(rr7::RsxState& state) {
    Acts acts;
    acts.s = &state;
    const auto set = [&](uint32_t method, std::initializer_list<uint32_t> values) {
        for (const uint32_t v : values) rr7::run_method(state, method, v, 0, acts), method += 4;
    };
    const auto surface = [](uint32_t at, uint32_t side) { return rr7::Surface{rr7::kRsxLocal + at, kRow, 8, side, side}; };
    const auto clear = [&](uint32_t at, uint32_t colour, bool with_depth = false, uint32_t side = kSide) {
        rr7::Clear c;
        c.color = true, c.color_surface = surface(at, side), c.color_value = colour, c.x1 = c.y1 = side;
        if (with_depth) c.depth = c.stencil = true, c.depth_surface = surface(kZ, side), c.depth_surface.format = 2, c.depth_value = 0xffffff00u;
        rr7::renderer_clear(c);
    };
    // A draw on the surface at `to`, by the program of `slot` (3: two textures; else one), textured from `one` and `two`: a
    // surface of `side`, a cube map of six, or a texture of the game's.
    struct Source {
        uint32_t at = kTextures, side = 0;
        bool cube = false;
        uint32_t rows = 0;  // (of a surface's texture, where they aren't as many as its side)
    };
    const auto texture = [&](uint32_t unit, const Source& t) {
        const uint32_t format = t.side ? 1u | (t.cube ? 4u : 0u) | 2u << 4 | 0xa5u << 8 | 1u << 16 : 1u | 2u << 4 | 0x86u << 8 | 1u << 16;
        const uint32_t side = t.side ? t.side : 256;
        set(0x1a00 + 32 * unit, {t.at, format, 0x00010101u, 0x80000000u, 0xaae4u, 0x02020000u, side << 16 | (t.rows ? t.rows : side), 0});
        set(0x1840 + 4 * unit, {1u << 20 | (t.side ? kRow : 0u)});
    };
    bool only_tested = false;       // (a draw with depth doesn't write it)
    uint32_t mask = 0x01010101u;    // (its colour mask)
    const auto draw = [&](uint32_t to, uint32_t slot, Source one, Source two = {}, bool with_depth = false, uint32_t side = kSide, uint32_t program = 0) {
        set(0x0200, {side << 16, side << 16, 8u | 2u << 5 | 1u << 8, kRow, to, kZ});
        set(0x0194, {0xFEED0000u, 0xFEED0000u}), set(0x0220, {1}), set(0x022c, {kRow});
        set(0x0a00, {side << 16, side << 16});
        const float half = static_cast<float>(side) / 2;
        set(0x0a20, {f(half), f(half), f(0.5f), f(0.0f), f(half), f(-half), f(0.5f), f(0.0f)});
        set(0x1d88, {side | 1u << 12}), set(0x08c0, {side << 16, side << 16}), set(0x0324, {mask}), set(0x1454, {1});
        set(0x0a6c, {0x203, with_depth && !only_tested ? 1u : 0u, with_depth ? 1u : 0u}), set(0x0310, {0});
        set(0x1740, {2u | 3u << 4 | kVertexStride << 8}), set(0x174c, {4u | 4u << 4 | kVertexStride << 8}), set(0x1760, {2u | 2u << 4 | kVertexStride << 8});
        set(0x1680, {kVertices}), set(0x168c, {kVertices + 12}), set(0x16a0, {kVertices + 16});
        set(0x1ea0, {program * 32}), set(0x08e4, {(kFragment + slot * 128) | 1u});
        texture(0, one), texture(1, two);
        set(0x1808, {5}), set(0x1814, {5u << 24}), set(0x1808, {0});
    };
    const auto flip = [&](uint32_t at) {
        rr7::renderer_flush("a flip");
        if (!rr7::renderer_flip(rr7::kRsxLocal + at, kRow, kSide, kSide)) qilin::rt::fatal("the flip found its surface in guest memory");
    };
    unsigned shown = 0, between = 0;
    const auto as_seen = [&](const rr7::Frame& frame) {
        std::vector<uint8_t> pixels;
        uint32_t width = 0, height = 0;
        rr7::renderer_frame_pixels(frame.gpu_frame, pixels, width, height);
        model::seen = model::mix_bytes(model::mix(model::seen, frame.between), pixels.data(), pixels.size());
        ++shown, between += frame.between;
    };
    rr7::set_present_sink(as_seen);
    struct Result {
        uint64_t seen, memory, copies, barriers, sampled, cubes;
        unsigned shown, between;
        uint64_t barrier_calls, passes, two_calls;
    };
    double hz = 120;       // the display's
    bool moving = false;   // the vertex constants change every frame
    bool sampled_before = false;  // the picture samples what it draws on only later
    uint32_t many = 0;            // draws more, each with constants of its own, and a second one that reads others of them
    const auto run = [&](uint32_t number, bool copy) {
        rr7::renderer_set_copy_surfaces(copy);
        model::seen = 1, model::copies = model::barriers = model::sampled = model::cubes_drawn = 0, shown = between = 0;
        model::barrier_calls = model::passes = model::two_calls = 0;
        const Source a{kA, kSide}, b{kB, kSide}, corner{kA, kSide / 2}, cube{kFaces, kSide, true}, face{kFaces + 2 * kBytes, kSide};
        const uint32_t grown = kGrown + number * 0x8000;
        for (uint32_t frame = 0; frame < 6; ++frame) {
            const uint32_t screen = kShown + frame % 2 * 0x10000;
            rr7::renderer_set_interpolation(frame >= 2 && frame < 5, hz);
            if (moving) set(0x1efc, {1}), set(0x1f00, {f(static_cast<float>(frame) * 1.25f)});
            if (sampled_before) draw(screen, 0, a);
            clear(kA, 0xff102030u + frame), clear(kB, 0xff405060u);
            for (uint32_t i = 0; i < many; ++i) {
                for (const uint32_t constant : {1u, 20u, 40u, 100u}) set(0x1efc, {constant}), set(0x1f00, {f(static_cast<float>(i) + static_cast<float>(frame * constant) * 0.75f)});
                draw(kB, 0, {}, {}, false, kSide, i % 4), draw(kB, 0, {}, {}, false, kSide, (i + 1 + i / 4 % 3) % 4);
            }
            if (frame == 0) clear(kC, 0xff0a0b0cu);
            draw(kC, 0, {kC, kSide});     // the last frame's picture, drawn on from itself
            draw(kA, 0, {});              // the game's texture
            clear(screen, 0xff000000u, true);
            draw(screen, 0, a, {}, true);  // a surface just drawn, twice; drawn again, and sampled again
            draw(screen, 1, a, {}, true);
            draw(kA, 2, {});
            draw(screen, 0, a, {}, true);
            draw(kA, 0, a);               // a surface drawn from itself, then from another that samples it in turn
            if (moving) set(0x1efc, {1}), set(0x1f00, {f(static_cast<float>(frame) * -3.5f)});
            draw(kB, 0, a), draw(kA, 1, b), draw(screen, 0, b, {}, true);
            draw(screen, 0, corner, {}, true);  // a part of a surface
            draw(screen, 3, a, b, true);        // two at once
            for (uint32_t k = 0; k < 6; ++k) clear(kFaces + k * kBytes, 0xff000000u + k * 0x111111u + frame), draw(kFaces + k * kBytes, 0, k % 2 ? a : Source{});
            draw(screen, 3, face, cube, true);  // a cube map's six, and one of them by itself in the same draw
            draw(screen, 3, face, cube, true);
            // One of its faces drawn from the cube it is in (what it samples of itself is what it was), then sampled again.
            draw(kFaces + 4 * kBytes, 3, face, cube), draw(screen, 3, face, cube, true);
            if (frame == 3) {
                // Surfaces of the batch before, waiting to be written back: sampled, then drawn; and touched by the game
                // while a batch that uses them is recorded.
                rr7::renderer_flush("a label");
                draw(screen, 0, a, {}, true), draw(screen, 0, b, {}, true);
                rr7::renderer_guest_access(rr7::kRsxLocal + kA, 4096);
                draw(kB, 0, {}), draw(screen, 0, b, {}, true);
                rr7::renderer_guest_access(rr7::kRsxLocal + kB, 4096);
                draw(screen, 0, a, {}, true);  // (guest memory's now)
                rr7::renderer_flush("a label");
                rr7::renderer_guest_access(rr7::kRsxLocal + kFaces, 6 * kBytes);
                draw(kA, 0, b), draw(screen, 0, a, {}, true);
            }
            if (frame == 4) {
                // A surface sampled, then drawn larger than its image: made anew, the image and its sets let go.
                clear(grown, 0xff708090u, false, kSide / 2), draw(grown, 0, a, {}, false, kSide / 2), draw(screen, 0, {grown, kSide / 2}, {}, true);
                rr7::renderer_flush("a label");
                draw(screen, 1, {grown, kSide / 2}, {}, true);
                clear(grown, 0xff908070u), draw(grown, 0, b), draw(screen, 0, {grown, kSide}, {}, true);
            }
            flip(screen);
        }
        rr7::renderer_flush("the end");
        rr7::renderer_guest_access(rr7::kRsxLocal + kArea, kEnd - kArea);
        const uint8_t* const memory = rr7::guest_memory() + rr7::kRsxLocal;
        return Result{model::seen, model::mix_bytes(model::mix_bytes(1, memory + kArea, kGrown - kArea), memory + grown, kBytes), model::copies, model::barriers, model::sampled, model::cubes_drawn, shown, between,
                      model::barrier_calls, model::passes, model::two_calls};
    };
    // Constants written before most draws, now the same and now not, in and out of what the next draw's program reads: each draw
    // given the game's, and a block used again where it holds them.
    model::constants = state.constants.data();
    const uint64_t binds = g_calls.constant_binds;
    uint32_t random = 1, draws = 0;
    for (; draws < 400; ++draws) {
        random = random * 1664525u + 1013904223u;
        const uint32_t constant = std::array<uint32_t, 4>{1, 20, 40, 100}[random >> 28 & 3];
        if (random >> 25 & 3) set(0x1efc, {constant}), set(0x1f00, {f(random >> 27 & 1 ? 1.0f : 0.0f)});
        draw(kA, 0, {}, {}, false, kSide, random >> 22 & 3);
    }
    model::constants = nullptr;
    if (const uint64_t bound = g_calls.constant_binds - binds; bound == 0 || bound >= draws * 3 / 4)
        return std::fprintf(stderr, "vertex constants bound %llu times for %u draws\n", static_cast<unsigned long long>(bound), draws), false;
    else std::printf("constants written before most of %u draws, bound for %llu\n", draws, static_cast<unsigned long long>(bound));
    run(0, false);  // (the first makes the images)
    const Result as_they_are = run(1, false), copied = run(2, true), again = run(3, false);
    rr7::set_present_sink({});
    for (const Result* one : {&as_they_are, &copied, &again}) {
        const Result& r = *one;
        std::printf("surfaces %s: %llu textures sampled, digest %016llx, guest memory %016llx; %llu image copies, %llu image barriers, %llu cube maps sampled as they are; %u pictures shown, %u of them between\n",
                    one == &copied ? "copied" : "sampled", static_cast<unsigned long long>(r.sampled), static_cast<unsigned long long>(r.seen), static_cast<unsigned long long>(r.memory),
                    static_cast<unsigned long long>(r.copies), static_cast<unsigned long long>(r.barriers), static_cast<unsigned long long>(r.cubes), r.shown, r.between);
        std::printf("  %llu barrier calls for %llu rendering instances, %llu of which follow two calls or more in a row\n", static_cast<unsigned long long>(r.barrier_calls),
                    static_cast<unsigned long long>(r.passes), static_cast<unsigned long long>(r.two_calls));
    }
    for (const Result* r : {&copied, &again})
        if (r->seen != as_they_are.seen || r->memory != as_they_are.memory || r->sampled != as_they_are.sampled || r->shown != as_they_are.shown)
            return std::fprintf(stderr, "surfaces sampled as they are and copied don't draw the same\n"), false;
    if (std::getenv("RR7_FRAME_TIMES")) std::printf("Vulkan calls of all that: %s\n", rr7::renderer_vulkan_calls(1).c_str());
    // Rendering instances that leave an attachment unwritten: not stored once enough have; and where one that began so is written
    // after all, stored all the same (note_stores and check_stored stop a write to one that isn't).
    const auto passes = [&](uint32_t rounds, bool write_late) {
        const uint64_t before = g_unstored_passes;
        for (uint32_t i = 0; i < rounds; ++i) {
            clear(kA, 0xff000000u, true), draw(kA, 0, {}, {}, true), draw(kB, 0, {});
            only_tested = true;
            draw(kA, 1, {}, {}, true), draw(kA, 1, {}, {}, true);  // depth tested alone
            only_tested = false;
            if (write_late) draw(kA, 1, {}, {}, true);
            clear(kB, 0xff000000u, true);  // (depth written, but in another instance: the guess was right)
            draw(kB, 0, {});
            mask = 0;
            draw(kA, 2, {}, {}, true);  // depth alone
            mask = 0x01010101u;
            if (write_late) draw(kA, 2, {}, {}, true);
            rr7::renderer_flush("a label");
        }
        return g_unstored_passes - before;
    };
    const uint64_t unwritten = passes(20, false), late = passes(20, true), after = passes(20, false);
    std::printf("rendering instances with an attachment not stored: %llu of 40 that leave one unwritten, %llu of 40 that write it after all, %llu of 40 after those\n",
                static_cast<unsigned long long>(unwritten), static_cast<unsigned long long>(late), static_cast<unsigned long long>(after));
    if (unwritten != 24 || late != 2 || after != 0) return std::fprintf(stderr, "unwritten attachments are not left unstored as they should be\n"), false;
    if (as_they_are.two_calls || again.two_calls) return std::fprintf(stderr, "a rendering instance's barriers are given in more than one call\n"), false;
    if (!as_they_are.between) return std::fprintf(stderr, "no interpolated frame was drawn\n"), false;
    const char* reflection_override = std::getenv("RR7_COPY_REFLECTION_CUBES");
    const bool copy_reflections = reflection_override && std::string_view(reflection_override) == "1";
    if ((as_they_are.cubes != 0) == copy_reflections || again.cubes != as_they_are.cubes || copied.cubes)
        return std::fprintf(stderr, "reflection cube sampling did not match the configured copy mode\n"), false;
    if (as_they_are.copies >= copied.copies || again.copies != as_they_are.copies) return std::fprintf(stderr, "sampling surfaces as they are saves no copies\n"), false;

    // A split screen: one half of the picture drawn anew, the other put there as the frame before left it, out of a copy of the
    // screen in two strips. Made on the GPU, with no batch ended for it and nothing read from guest memory; guest memory is given
    // it when touched; what is written there then is the texture; and nothing but a half of the screen is copied so.
    constexpr uint32_t kHalf = kArea + 0xc0800, kRows = kSide / 2, kScreens[2] = {kShown, kShown + 0x10000};
    const Source kept{kHalf, kSide, false, kRows};
    const auto half = [&](uint32_t screen, uint32_t down) {
        const uint32_t to = kHalf, from = rr7::kRsxLocal + screen + down * kRow;
        const bool left = rr7::renderer_copy_screen(from, kRow, rr7::kRsxLocal + to, kRow, 160, kRows);
        return rr7::renderer_copy_screen(from + 160, kRow, rr7::kRsxLocal + to + 160, kRow, kRow - 160, kRows) && left;
    };
    uint8_t* const there = rr7::guest_memory() + rr7::kRsxLocal + kHalf;
    clear(kScreens[0], 0xff112233u), draw(kScreens[0], 0, {});
    if (half(kScreens[0], 0)) return std::fprintf(stderr, "half of a picture that is none of the screen's is copied as the screen's\n"), false;
    rr7::renderer_set_display_size(kSide, kSide);
    rr7::renderer_flush("a flip");
    std::memset(there, 0x5a, kRows * kRow);
    const uint64_t flushes = rr7::renderer_times().flushes;
    model::copies = 0;
    if (!half(kScreens[0], 0)) return std::fprintf(stderr, "half of the screen isn't copied on the GPU\n"), false;
    draw(kScreens[1], 0, kept), draw(kScreens[1], 1, kept);
    if (rr7::renderer_times().flushes != flushes) return std::fprintf(stderr, "a half of the screen copied ends the batch\n"), false;
    rr7::renderer_flush("a flip");
    if (model::copies != 2) return std::fprintf(stderr, "a half of the screen in two strips takes %llu copies\n", static_cast<unsigned long long>(model::copies)), false;
    if (std::any_of(there, there + kRows * kRow, [](uint8_t b) { return b != 0x5a; })) return std::fprintf(stderr, "the copy is written to guest memory before anything looks at it\n"), false;
    // (What the game has behind the copy, on its last page, can be read with the copy left on the GPU.)
    const auto written_back = [] { return rr7::renderer_times().writebacks_rsx + rr7::renderer_times().writebacks_other; };
    const uint64_t back = written_back();
    static_cast<void>(rr7::renderer_fault(rr7::kRsxLocal + kHalf + kRows * kRow + 16));
    if (written_back() != back) return std::fprintf(stderr, "what lies behind a half of the screen can't be read without it written back\n"), false;
    // (Looked at, it is there; and the draws go on with the picture as the GPU has it, until something else is written there.)
    const auto seen_now = [&] {
        rr7::renderer_flush("a label");
        model::seen = 1;
        draw(kScreens[1], 0, kept);
        rr7::renderer_flush("a label");
        return model::seen;
    };
    const uint64_t whole = seen_now();
    rr7::renderer_guest_access(rr7::kRsxLocal + kHalf, kRows * kRow);
    if (written_back() != back + 1) return std::fprintf(stderr, "the copy isn't written back for who looks at it\n"), false;
    if (std::all_of(there, there + kRow, [](uint8_t b) { return b == 0x5a; })) return std::fprintf(stderr, "the copy isn't in guest memory for who looks at it\n"), false;
    if (seen_now() != whole) return std::fprintf(stderr, "a half of the screen, looked at in guest memory, is drawn from there\n"), false;
    if (std::equal(there, there + kRow / 2, there + kRows * kRow - kRow / 2, [](uint8_t, uint8_t b) { return b == 0x5a; })) return std::fprintf(stderr, "the copy's last bytes aren't in guest memory\n"), false;
    std::memset(there, 0x33, kRows * kRow);
    if (seen_now() == whole) return std::fprintf(stderr, "a picture loaded over a half of the screen isn't drawn\n"), false;
    // (Its last page is anyone's to write: what was written there while the copy was on the GPU stays, and is the texture.)
    if (const uint32_t page = rr7::guest_page_size(); page * 2 <= kRows * kRow) {
        constexpr uint32_t kOver = 128;
        uint8_t* const last = there + kRows * kRow - kOver;
        const auto looked_at = [&](bool over) {
            clear(kScreens[0], 0xff112233u), draw(kScreens[0], 0, {});
            if (!half(kScreens[0], 0)) qilin::rt::fatal("a half of the screen isn't copied on the GPU");
            rr7::renderer_flush("a flip");
            if (over) std::memset(last, 0x77, kOver);
            rr7::renderer_guest_access(rr7::kRsxLocal + kHalf, 4);
            return seen_now();
        };
        std::memset(there, 0x33, kRows * kRow);
        const uint64_t as_copied = looked_at(false);
        if (std::all_of(last, last + kOver, [](uint8_t b) { return b == 0x33; })) return std::fprintf(stderr, "the copy's last page isn't in guest memory\n"), false;
        const uint64_t over = looked_at(true);
        if (!std::all_of(last, last + kOver, [](uint8_t b) { return b == 0x77; })) return std::fprintf(stderr, "what was written on the copy's last page is lost\n"), false;
        if (over == as_copied) return std::fprintf(stderr, "what was written on the copy's last page isn't drawn\n"), false;
    }
    // The glow, small pictures one under another on the screen itself: each sampled from where it is, in the same batch.
    const auto glow = [&](uint32_t down) {
        rr7::renderer_flush("a label");
        model::seen = 1;
        clear(kScreens[0], 0xff445566u);
        const uint64_t had = rr7::renderer_times().flushes;
        draw(kScreens[1], 0, {kScreens[0] + down * kRow, kSide / 2, false, 8});
        if (rr7::renderer_times().flushes != had) return uint64_t{0};
        rr7::renderer_flush("a label");
        return model::seen;
    };
    const uint64_t second = glow(8), third = glow(16);
    if (!second || !third) return std::fprintf(stderr, "a part of the screen sampled on a split screen ends the batch\n"), false;
    if (second == third) return std::fprintf(stderr, "a part of the screen is sampled from the wrong place\n"), false;
    // (And where nothing was drawn on it, a texture of the game's under its far side is the game's.)
    const auto beside = [&](uint8_t texel) {
        uint8_t* const under = rr7::guest_memory() + rr7::kRsxLocal + kScreens[0] + 32 * kRow;
        rr7::renderer_flush("a label");
        rr7::renderer_guest_access(rr7::kRsxLocal + kScreens[0], kBytes);
        std::memset(rr7::guest_memory() + rr7::kRsxLocal + kScreens[0], 0x21, kBytes);
        rr7::Clear c;
        c.color = true, c.color_surface = surface(kScreens[0], kSide), c.color_value = 0xff445566u, c.x1 = kSide, c.y1 = 16;
        rr7::renderer_clear(c);
        std::memset(under, texel, 8 * kRow);
        model::seen = 1;
        draw(kScreens[1], 0, {kScreens[0] + 32 * kRow, kSide / 2, false, 8});
        rr7::renderer_flush("a label");
        return model::seen;
    };
    static_cast<void>(beside(0x40));
    if (beside(0x41) == beside(0x42)) return std::fprintf(stderr, "a texture under the undrawn part of a surface isn't read from guest memory\n"), false;
    // (Neither all of the screen, nor a few of its rows, nor half of it from elsewhere than its top or its middle.)
    const uint32_t from = rr7::kRsxLocal + kScreens[1], to = rr7::kRsxLocal + kHalf;
    if (rr7::renderer_copy_screen(from, kRow, to, kRow, kRow, kSide) || rr7::renderer_copy_screen(from, kRow, to, kRow, kRow, 8) || rr7::renderer_copy_screen(from + 8 * kRow, kRow, to, kRow, kRow, kRows) ||
        rr7::renderer_copy_screen(from, kRow, from + 16 * kRow, kRow, kRow, kRows))
        return std::fprintf(stderr, "more than a half of the screen is copied on the GPU\n"), false;
    // Each frame is the other player's view: no picture is made between two of them. And the split screen left, they are again,
    // and the copies' images are let go of.
    rr7::renderer_set_interpolation(true);
    rr7::set_present_sink([&](const rr7::Frame& frame) { ++shown, between += frame.between; });
    const auto frames = [&](uint32_t count, bool split) {
        shown = between = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t screen = kScreens[i % 2];
            clear(screen, 0xff000000u + i, true), draw(screen, 0, {}, {}, true), draw(screen, 1, {}, {}, true);
            if (split && !half(kScreens[(i + 1) % 2], i % 2 * kRows)) qilin::rt::fatal("a half of the screen isn't copied on the GPU");
            if (split) draw(screen, 0, kept);
            flip(screen);
        }
        return between;
    };
    if (!frames(12, false)) return std::fprintf(stderr, "no picture is made between two frames of one view\n"), false;
    if (frames(1, true), frames(12, true)) return std::fprintf(stderr, "pictures are made between two players' views\n"), false;
    const size_t images = model::images.size();
    // (A long split screen only rests them: their memory stays.)
    frames(400, true);
    if (model::images.size() < images) return std::fprintf(stderr, "a split screen gave back the pictures between: %zu images, %zu before\n", model::images.size(), images), false;
    if (!frames(30, false)) return std::fprintf(stderr, "no picture is made between two frames after a split screen\n"), false;
    // (Turned off, the pictures in between's own surfaces go too, after five seconds.)
    rr7::renderer_set_interpolation(false);
    frames(310, false);
    const size_t without = model::images.size();
    if (without + 2 > images) return std::fprintf(stderr, "the memory of the pictures between the game's is kept with them off: %zu images, %zu before\n", without, images), false;
    frames(310, false);
    if (model::images.size() != without - 1) return std::fprintf(stderr, "a split screen's copy is kept after it: %zu images, %zu before\n", model::images.size(), images), false;
    if (!half(kScreens[0], 0)) return std::fprintf(stderr, "a second split screen's halves aren't copied on the GPU\n"), false;
    draw(kScreens[1], 0, kept), flip(kScreens[1]);
    rr7::set_present_sink({});
    std::printf("a split screen's halves copied on the GPU, and no picture made between two players' views\n");
    // Three pictures between two of the game's: the second and third by the first's commands done again (replay_again), or each
    // recorded: the same pictures, all that is drawn and sampled for them the same, and far fewer draws recorded the first way.
    // The layouts and barriers of what is submitted again are the model's to check.
    const auto record_each = [](bool on) {
#if defined(_WIN32)
        _putenv_s("RR7_REPLAY_AGAIN", on ? "0" : "");
#else
        on ? setenv("RR7_REPLAY_AGAIN", "0", 1) : unsetenv("RR7_REPLAY_AGAIN");
#endif
    };
    rr7::set_present_sink(as_seen);
    hz = 240, moving = true;
    uint32_t number = 4;
    // `again`: they can be done again (else each must be recorded: a texture is written that an earlier draw has sampled).
    const auto same_pictures = [&](const char* what, bool copy, bool again_too) {
        std::array<Result, 2> pictures;
        std::array<uint64_t, 2> recorded{};
        record_each(true), run(number++, copy);
        for (uint32_t each = 0; each < 2; ++each) {
            record_each(each != 0);
            const uint64_t before = g_vk_draws;
            pictures[each] = run(number++, copy), recorded[each] = g_vk_draws - before;
        }
        record_each(false);
        std::printf("pictures in between drawn again, %s: %llu draws recorded, %llu with each recorded; digest %016llx, %016llx; %u pictures shown, %u of them between\n", what, static_cast<unsigned long long>(recorded[0]),
                    static_cast<unsigned long long>(recorded[1]), static_cast<unsigned long long>(pictures[0].seen), static_cast<unsigned long long>(pictures[1].seen), pictures[0].shown, pictures[0].between);
        if (pictures[0].seen != pictures[1].seen || pictures[0].memory != pictures[1].memory || pictures[0].shown != pictures[1].shown || pictures[0].between != pictures[1].between)
            return std::fprintf(stderr, "pictures in between drawn by the first one's commands again aren't what they are recorded one by one (%s)\n", what), false;
        if (!pictures[0].between || (again_too && recorded[0] * 4 > recorded[1] * 3)) return std::fprintf(stderr, "the pictures in between are recorded one by one (%s)\n", what), false;
        return true;
    };
    if (!same_pictures("surfaces sampled as they are", false, true) || !same_pictures("surfaces copied", true, true)) return false;
    many = 400;  // (their constants: more than one piece of the arena)
    if (!same_pictures("many constants", false, true)) return false;
    many = 0, sampled_before = true;
    if (!same_pictures("a texture written once sampled", true, false)) return false;
    rr7::renderer_set_copy_surfaces(false);
    rr7::set_present_sink({});
    return true;
}

uint64_t g_drawn;
// Memory refused for what the game can go on without (--short-memory): the blocks kept vertices are in, and the pictures between the
// game's. All of the game's own draws and flips are there, and the pictures between come back once there is memory and they are
// turned on again. And after a driver has stopped twice (care 2) none are made, whatever the settings say.
constexpr uint32_t kFarVertices = 40u << 20, kShortMemoryBytes = 160u << 20;
bool verify_short_memory(rr7::RsxState& s, uint32_t bytes, qilin::host::Gpu& gpu, std::mutex& queue) {
    refuse_when_asked();
    static const auto draw_was = vkCmdDraw;
    static const auto indexed_was = vkCmdDrawIndexed;
    vkCmdDraw = [](VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { ++g_drawn, draw_was(c, a, b, d, e); };
    vkCmdDrawIndexed = [](VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t g) { ++g_drawn, indexed_was(c, a, b, d, e, g); };
    Acts acts;
    acts.s = &s;
    uint64_t shown = 0, between = 0;
    rr7::set_present_sink([&](const rr7::Frame& frame) { ++(frame.between ? between : shown); });
    const auto frames = [&](uint32_t count) {
        shown = between = 0;
        const uint64_t before = g_drawn;
        for (uint32_t i = 0; i < count; ++i) {
            run_frame(s, acts, bytes);
            static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight));
        }
        return g_drawn - before;
    };
    constexpr VkDeviceSize kKeptBlock = 32u << 20;
    g_refuse = [](const VkMemoryAllocateInfo& info) { return info.allocationSize == kKeptBlock; };
    const uint64_t short_of = frames(8);
    if (!g_refused) return std::fprintf(stderr, "no block for kept vertices was asked for\n"), false;
    g_refuse = nullptr;
    if (const uint64_t all = frames(8); short_of != all || !all || shown != 8)
        return std::fprintf(stderr, "without memory for kept vertices %llu draws, %llu with it\n", static_cast<unsigned long long>(short_of), static_cast<unsigned long long>(all)), false;
    // A draw of three million vertices, for which there is no memory: left out, and the next is drawn.
    const auto set = [&](uint32_t method, std::initializer_list<uint32_t> values) {
        for (const uint32_t v : values) rr7::run_method(s, method, v, 0, acts), method += 4;
    };
    std::array<uint8_t, 12> indices{};
    std::memcpy(indices.data(), rr7::guest_memory() + rr7::kRsxLocal + kIndices, indices.size());
    const auto indexed = [&](uint32_t last) {
        for (uint32_t i = 0; i < 3; ++i) put_be32(rr7::guest_memory() + rr7::kRsxLocal + kIndices + 4 * i, i == 2 ? last : i);
        set(0x181c, {kIndices, 0});
        const uint64_t before = g_drawn;
        set(0x1808, {5}), set(0x1824, {2u << 24}), set(0x1808, {0});
        return g_drawn - before;
    };
    const std::array<uint32_t, 3> arrays{s.state[0x1680 / 4], s.state[0x168c / 4], s.state[0x16a0 / 4]};
    set(0x1680, {kFarVertices}), set(0x168c, {kFarVertices + 12}), set(0x16a0, {kFarVertices + 16});
    g_refused = 0, g_refuse = [](const VkMemoryAllocateInfo& info) { return info.allocationSize > uint64_t{64} << 20; };
    if (indexed(2) != 1 || indexed(3000000) != 0 || !g_refused || indexed(2) != 1)
        return std::fprintf(stderr, "a draw too large for the memory there is isn't left out by itself\n"), false;
    set(0x1680, {arrays[0]}), set(0x168c, {arrays[1]}), set(0x16a0, {arrays[2]});
    std::memcpy(rr7::guest_memory() + rr7::kRsxLocal + kIndices, indices.data(), indices.size());
    // The pictures between: every image refused as they begin.
    rr7::renderer_set_interpolation(true);
    g_refused = 0, g_refuse = [](const VkMemoryAllocateInfo& info) { return info.allocationSize <= g_image_bytes || info.allocationSize == kImageBlock; };
    frames(12);
    if (!g_refused || shown != 12 || between) return std::fprintf(stderr, "without memory for pictures between: %llu of 12 shown, %llu between\n", static_cast<unsigned long long>(shown), static_cast<unsigned long long>(between)), false;
    // The same with memory for some of it: what was had goes back at once, with the setting still on, and no draw is recorded any more.
    const auto had = [] {
        const std::lock_guard lock(g_memory_mutex);
        return g_memories.size();
    };
    g_refuse = nullptr;
    rr7::renderer_set_interpolation(false), frames(310);
    const size_t without = had();
    static int left;
    left = 1, g_refused = 0;
    g_refuse = [](const VkMemoryAllocateInfo& info) { return info.allocationSize <= g_image_bytes && left-- <= 0; };
    rr7::renderer_set_interpolation(true), frames(12);
    g_refuse = nullptr;
    if (!g_refused || had() > without) return std::fprintf(stderr, "with no memory for all of the pictures between, what they have is kept: %zu pieces of memory, %zu without them\n", had(), without), false;
    rr7::renderer_set_interpolation(false), frames(2);
    rr7::renderer_set_interpolation(true), frames(12);
    if (!between) return std::fprintf(stderr, "turned on again with memory there is no picture between\n"), false;
    // The window's pictures at each rate of a display, one after another: as many as three flips show, or four at an uneven rate, none of them one of
    // the last two or three flips', and the more a higher rate had are let go of.
    {
        std::array<uint64_t, rr7::InterpolationCadence::kMostPictures> made{};
        uint64_t flips = 4;
        double now_hz = 0;
        rr7::InterpolationCadence::Kept keeps;
        int highest = 0;
        bool early = false;
        rr7::set_present_sink([&](const rr7::Frame& frame) {
            const uint64_t apart = keeps.at(now_hz, flips);
            uint64_t& at = made[static_cast<size_t>(frame.gpu_frame)];
            early = early || (at && flips - at < apart), at = rr7::InterpolationCadence::kept_from(flips, !frame.between_samples, apart), highest = std::max(highest, frame.gpu_frame);
            if (!frame.between) ++flips;
        });
        const auto pictures = [&](double hz, uint32_t count) {
            rr7::renderer_set_interpolation(hz > 60, hz), now_hz = hz;
            for (uint32_t i = 0; i < count; ++i) highest = i < 8 ? 0 : highest, run_frame(s, acts, bytes), static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight));
            return highest + 1;
        };
        for (const auto& [hz, most] : std::initializer_list<std::pair<double, int>>{{144, 11}, {90, 7}, {240, 12}, {60, 3}, {165, 12}, {120, 6}, {240, 12}, {75, 6}, {144, 11}})
            if (const int kept = pictures(hz, 24); kept != most || early)
                return std::fprintf(stderr, "at %.0f Hz %d pictures are kept for the window, not %d%s\n", hz, kept, most, early ? ", and one still to be shown is drawn over" : ""), false;
        static_cast<void>(pictures(240, 24));
        // (None of a flip's pictures waits for the GPU to have finished the one before: for no fence of the last three
        // submissions. At most two flips' worth are in flight.)
        {
            static std::vector<VkFence> submitted;
            static unsigned soon;
            submitted.clear(), soon = 0;
            const auto submit = vkQueueSubmit;
            const auto wait = vkWaitForFences;
            static PFN_vkQueueSubmit submit_as;
            static PFN_vkWaitForFences wait_as;
            submit_as = submit, wait_as = wait;
            vkQueueSubmit = [](VkQueue to, uint32_t n, const VkSubmitInfo* submits, VkFence fence) { return submitted.push_back(fence), submit_as(to, n, submits, fence); };
            vkWaitForFences = [](VkDevice device, uint32_t n, const VkFence* fences, VkBool32 all, uint64_t timeout) {
                for (size_t i = submitted.size(); i && i + 3 > submitted.size(); --i) soon += submitted[i - 1] == fences[0];
                return wait_as(device, n, fences, all, timeout);
            };
            static_cast<void>(pictures(240, 24));
            vkQueueSubmit = submit, vkWaitForFences = wait;
            if (submitted.size() < 24 * 4 || soon) return std::fprintf(stderr, "%u of %zu submissions of flips with pictures between were waited for at once\n", soon, submitted.size()), false;
            // (But the card is never more than a flip behind, whatever a batch is: each flip waits for what the one before it drew.
            // Without pictures between that is the last submission but two: that flip's copy and this one's batch came after it.)
            static std::vector<size_t> behind;
            behind.clear(), submitted.clear();
            static_cast<void>(pictures(60, 4));
            vkQueueSubmit = [](VkQueue to, uint32_t n, const VkSubmitInfo* submits, VkFence fence) { return submitted.push_back(fence), submit_as(to, n, submits, fence); };
            vkWaitForFences = [](VkDevice device, uint32_t n, const VkFence* fences, VkBool32 all, uint64_t timeout) {
                for (size_t i = submitted.size(); i; --i)
                    if (submitted[i - 1] == fences[0]) {
                        behind.push_back(submitted.size() - i);
                        break;
                    }
                return wait_as(device, n, fences, all, timeout);
            };
            static_cast<void>(pictures(60, 24));
            vkQueueSubmit = submit, vkWaitForFences = wait;
            if (const auto held = std::count(behind.begin(), behind.end(), size_t{2}); held < 20)
                return std::fprintf(stderr, "%d of 24 flips waited for what the flip before them drew\n", static_cast<int>(held)), false;
        }
        const size_t high = had();
        static_cast<void>(pictures(120, 400));
        if (had() > high - 6) return std::fprintf(stderr, "a lower rate keeps the pictures a higher one had: %zu pieces of memory, %zu before\n", had(), high), false;
        rr7::set_present_sink([&](const rr7::Frame& frame) { ++(frame.between ? between : shown); });
    }
    // Off because this computer is late with them, not by the setting: they may be back in a moment, and keep their memory.
    const size_t with = had();
    rr7::renderer_expect_interpolation(120.0), rr7::renderer_set_interpolation(false), frames(400);
    if (had() < with) return std::fprintf(stderr, "pictures between that are off for a moment give their memory back\n"), false;
    rr7::renderer_expect_interpolation(0.0), frames(2);
    if (had() >= with) return std::fprintf(stderr, "the setting turned off, the pictures between keep their memory\n"), false;
    // A graphics driver that stopped twice.
    rr7::set_present_sink({});
    rr7::renderer_let_go(), end_device();
    gpu.care = 2;
    rr7::renderer_start(gpu, queue);
    rr7::set_present_sink([&](const rr7::Frame& frame) { ++(frame.between ? between : shown); });
    rr7::renderer_set_interpolation(true), frames(12);
    if (between || shown != 12) return std::fprintf(stderr, "pictures are made between after the driver stopped twice\n"), false;
    rr7::renderer_set_interpolation(false);
    rr7::set_present_sink({});
    std::puts("memory refused for what the game can go on without: it goes on");
    return true;
}

// Draws the renderer can't do, one of each kind between two it can (issue 43): each is left out, the game goes on, and the
// next is drawn as ever, with the pictures between the game's on too (which draw all of them again).
bool verify_left_out(rr7::RsxState& state, uint32_t bytes) {
    static const auto draw_was = vkCmdDraw;
    static const auto indexed_was = vkCmdDrawIndexed;
    vkCmdDraw = [](VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { ++g_drawn, draw_was(c, a, b, d, e); };
    vkCmdDrawIndexed = [](VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t g) { ++g_drawn, indexed_was(c, a, b, d, e, g); };
    Acts acts;
    acts.s = &state;
    run_frame(state, acts, bytes);  // (all the state a draw needs; a draw of one texture)
    const auto set = [&](uint32_t method, std::initializer_list<uint32_t> values) {
        for (const uint32_t v : values) rr7::run_method(state, method, v, 0, acts), method += 4;
    };
    const auto draws = [&] {
        const uint64_t before = g_drawn;
        set(0x1808, {5}), set(0x1814, {2u << 24}), set(0x1808, {0});
        return g_drawn - before;
    };
    const auto registers = [&](uint32_t method) { return state.state[method / 4]; };
    // A fragment program that isn't among the translated ones, in place of one no draw here uses.
    constexpr uint32_t kUnknown = kFragment + (kDraws - 1) * 128;
    const std::vector<uint8_t> unknown = fragment_microcode(kFragmentPrograms + 1, 0);
    std::memcpy(rr7::guest_memory() + rr7::kRsxLocal + kUnknown, unknown.data(), unknown.size());
    const uint32_t format = registers(0x1a04);
    struct Case {
        const char* what;
        uint32_t method, value;
        uint64_t drawn;
    };
    const Case cases[] = {
        {"a texture that isn't enabled", 0x1a0c, 0, 0},
        {"a texture of three dimensions", 0x1a04, (format & ~0xf0u) | 3u << 4, 0},
        {"a program not translated", 0x08e4, kUnknown | 1u, 0},
        {"a cube map where the program has no form for one (its first face)", 0x1a04, format | 4u, 1},
        {"a texture that runs off the end of the RSX's memory", 0x1a00, rr7::kRsxLocalSize - 256, 0},
        {"a surface in a context object unknown", 0x0194, 0x12345678, 0},
        {"a surface where nothing is mapped", 0x0210, rr7::kRsxLocalSize + 0x10000, 0},
        {"a colour surface of an unknown format", 0x0208, (registers(0x0208) & ~0x1fu) | 9, 0},
        {"an antialiased surface", 0x0208, registers(0x0208) | 3u << 12, 0},
        {"colour surface B alone", 0x0220, 2, 0},
        {"colour surfaces A and B (A drawn)", 0x0220, 0x13, 1},
        {"a blend factor there isn't", 0x0314, 0x03020309, 0},
        {"a blend equation there isn't", 0x0320, 0x80068009, 0},
        {"a face to cull there isn't", 0x1830, 0x406, 0},
        {"a vertex attribute of an unknown type", 0x1740, (registers(0x1740) & ~0xfu) | 6, 0},
        {"vertices that run off the end of the RSX's memory", 0x1680, rr7::kRsxLocalSize - 40, 0},
        {"vertices where nothing is mapped", 0x1680, 0x80000000u | (kIoSize + 4096), 0},
        {"a vertex program past the last instruction", 0x1ea0, 600, 0},
        {"a vertex program with no end", 0x1ea0, 500, 0},
        {"a fragment program nowhere", 0x08e4, registers(0x08e4) & ~3u, 0},
        {"a base index", 0x173c, 7, 0},
    };
    set(0x0310, {1}), set(0x0314, {0x03020302, 0x03030303}), set(0x0320, {0x80068006});  // (blended, and with culling: their fields are read)
    set(0x183c, {1}), set(0x1830, {0x405, 0x901});
    for (const bool between : {false, true}) {
        rr7::renderer_set_interpolation(between);
        for (const Case& c : cases) {
            if (draws() != 1) return std::fprintf(stderr, "a plain draw before %s isn't drawn\n", c.what), false;
            const uint32_t was = registers(c.method);
            set(c.method, {c.value});
            if (const uint64_t n = draws(); n != c.drawn)
                return std::fprintf(stderr, "%s: %llu draws, not %llu\n", c.what, static_cast<unsigned long long>(n), static_cast<unsigned long long>(c.drawn)), false;
            set(c.method, {was});
            if (draws() != 1) return std::fprintf(stderr, "the draw after %s isn't drawn\n", c.what), false;
        }
        // An index out of its place: millions of vertices, or past the end of memory.
        const auto indexed_draws = [&](uint32_t bad) {
            for (uint32_t i = 0; i < 3; ++i) put_be32(rr7::guest_memory() + rr7::kRsxLocal + kIndices + 4 * i, i == 2 ? bad : i);
            set(0x181c, {kIndices, 0});
            const uint64_t before = g_drawn;
            set(0x1808, {5}), set(0x1824, {2u << 24}), set(0x1808, {0});
            return g_drawn - before;
        };
        if (indexed_draws(2) != 1 || indexed_draws(0xfffff0) != 0 || indexed_draws(0x7fffffff) != 0 || indexed_draws(2) != 1)
            return std::fprintf(stderr, "a draw with a bad index isn't left out by itself\n"), false;
        rr7::renderer_flush("a flip");
    }
    // The copy the game's library makes of the screen into a texture (cellGcmSetTransferImage, one of its pieces), and those left out.
    {
        const rr7::GuestView view{rr7::guest_memory(), io_address};
        set(0x6188, {0xfeed0000u}), set(0xc184, {0xfeed0000u}), set(0x6300, {0xa, 0x14001400u, 0, 0x500000u});
        set(0xc2fc, {1, 3, 3, 0x00020010u, 0x00100020u, 0x00020010u, 0x00100020u, 1u << 20, 1u << 20}), set(0xc400, {0x00100020u, 0x1400u | 2u << 16, 0x1000u});
        const auto refused = [&](uint32_t place) {
            try {
                (void)rr7::image_copy(state, view, place);
            } catch (const rr7::LeftOut&) {
                return true;
            }
            return false;
        };
        const rr7::ImageCopy copy = rr7::image_copy(state, view, 3u << 20 | 5u << 4);
        if (copy.from != rr7::kRsxLocal + 0x1000 + 3 * 0x1400 + 5 * 4 || copy.to != rr7::kRsxLocal + 0x500000 + 2 * 0x1400 + 0x10 * 4 || copy.bytes != 0x20 * 4 || copy.rows != 0x10 ||
            copy.from_pitch != 0x1400 || copy.to_pitch != 0x1400 || refused(0) || !refused(8))
            return std::fputs("an image copied isn't where the RSX has it\n", stderr), false;
        set(0xc318, {1u << 19});
        if (!refused(0)) return std::fputs("a copy that scales isn't left out\n", stderr), false;
        set(0xc318, {1u << 20}), set(0x630c, {rr7::kRsxLocalSize - 256});
        if (!refused(0)) return std::fputs("a copy off the end of memory isn't left out\n", stderr), false;
    }
    // Words the chip has no place for: nothing past the programs' and constants' memory is written, and what is in place is.
    const auto constants = state.constants;
    const auto program = state.program;
    set(0x1efc, {467}), set(0x1f00, {0, 0, 0, 0x3f800000, 1, 2, 3, 4});
    std::array<uint8_t, 32> words{};
    set(0x1efc, {467}), rr7::run_command(state, 0x1f00, 8, false, words.data(), 0, acts), set(0x1efc, {900}), set(0x1f00, {1, 2, 3, 4});
    set(0x1e9c, {511}), rr7::run_command(state, 0x0b80, 8, false, words.data(), 0, acts), set(0x1e9c, {512}), set(0x0b80, {1, 2, 3, 4});
    if (std::memcmp(constants.data(), state.constants.data(), 467 * 16) != 0 || state.constants[467 * 4 + 3] != 0.0f ||
        std::memcmp(program.data(), state.program.data(), 511 * 16) != 0 || state.program_at != 512 * 4 || state.constant_at != 468 * 4)
        return std::fputs("words past the programs' or constants' memory weren't left out\n", stderr), false;
    set(0x1814, {2u << 24}), set(0x1824, {2u << 24});  // (vertices of no primitive)
    if (!state.ranges.empty() || draws() != 1) return std::fputs("vertices outside a primitive weren't left out\n", stderr), false;
    rr7::renderer_flush("a flip");
    std::puts("draws left out: ok");
    return true;
}

// Draws gathered one after another into the same one, which takes only what the methods changed between them, against each
// gathered anew: whatever is written, with new values or the ones it had, they must be the same.
bool verify_kept_state(rr7::RsxState state) {
    struct {
        void word(uint32_t, uint32_t, uint32_t) {}
        void wait(const char*) {}
        void begin_end(uint32_t, uint32_t) {}
        void arrays(uint32_t, uint32_t, bool, uint32_t) {}
        void draw(uint32_t, uint32_t, bool, uint32_t) {}
        void inline_word(uint32_t, uint32_t, uint32_t) {}
        void method(uint32_t, uint32_t, uint32_t) {}
    } acts;
    state.state[0x0194 / 4] = 0xFEED0000u, state.state[0x0208 / 4] = 0x148, state.state[0x0220 / 4] = 1;
    state.state[0x08e4 / 4] = kFragment | 1u, state.state[0x1d88 / 4] = kHeight | 1u << 12, state.changed = ~0u;
    struct Choice {
        uint32_t method;
        std::array<uint32_t, 3> values;
    };
    static constexpr Choice kChoices[] = {
        {0x0210, {0, 0x100000, 0x200000}}, {0x020c, {2048, 4096, 8192}}, {0x02b8, {0, 16, 32u << 16}}, {0x0324, {0, 0x01010101, 0x00010101}}, {0x0a74, {0, 1, 1}},
        {0x0a70, {0, 1, 1}}, {0x0a6c, {0x201, 0x203, 0x207}}, {0x0380, {0, 0, 1}}, {0x0384, {0, 0x3e800000, 0x3f000000}}, {0x0328, {0, 1, 0}}, {0x0330, {0x202, 0x207, 0x200}},
        {0x0334, {0, 1, 255}}, {0x0348, {0, 1, 0}}, {0x0350, {0x202, 0x207, 0x200}}, {0x0214, {0x400000, 0x500000, 0x600000}}, {0x022c, {2048, 4096, 8192}},
        {0x0a60, {0, 1, 0}}, {0x0a68, {0, 1, 1}}, {0x0a78, {0, 0x3f800000, 0x40000000}}, {0x1828, {0x1b02, 0x1b01, 0x1b02}}, {0x1454, {0, 1, 1}}, {0x0368, {0, 0x1d00, 0x1d01}},
        {0x1450, {0, 1, 0}}, {0x0374, {0, 1, 0}}, {0x0378, {0x1503, 0x1505, 0x150a}}, {0x142c, {0, 1, 0}}, {0x1478, {0, 1, 0x20}}, {0x1db4, {0, 1, 0}}, {0x0304, {0, 1, 1}},
        {0x0308, {0x204, 0x206, 0x207}}, {0x030c, {0, 128, 255}}, {0x0a20, {0, 0x43000000, 0x44000000}}, {0x0a3c, {0, 0x3f000000, 0x3f800000}}, {0x0394, {0, 0x3e000000, 0x3f000000}},
        {0x0398, {0x3f800000, 0x3f400000, 0x3f000000}}, {0x1d78, {1, 0x10, 0x101}}, {0x0a00, {0x5000000, 0x2000010, 0}}, {0x08c0, {0x5000000, 0x2000010, 0}}, {0x08c4, {0x2d00000, 0x100, 0}},
        {0x0310, {0, 1, 1}}, {0x0314, {1, 0x302, 0}}, {0x0318, {0, 0x303, 1}}, {0x0320, {0x80068006, 0x8006800a, 0}}, {0x031c, {0, ~0u, 5}}, {0x037c, {0, 7, 9}}, {0x036c, {0, 2, 0}},
        {0x0370, {0, 0xf0, 0}}, {0x183c, {0, 1, 1}}, {0x1830, {0x404, 0x405, 0x408}}, {0x1834, {0x900, 0x901, 0x900}}, {0x1738, {0, 256, 512}}, {0x1680, {0, 4096, 8192}},
        {0x16bc, {0, 4096, 8192}}, {0x1740, {0, 0x1032, 0x2042}}, {0x177c, {0, 0x1032, 0x2042}}, {0x1d60, {1, 2, 3}},
        {0x0220, {1, 1, 2}}, {0x1ea0, {0, 0, 600}}, {0x0304, {0, 1, 1}},  // (the second colour surface, no such vertex program: left out)
    };
    uint32_t seed = 12345;
    const auto random = [&](uint32_t below) { return (seed = seed * 1664525u + 1013904223u, (seed >> 8) % below); };
    const rr7::GuestView view{rr7::guest_memory(), io_address};
    rr7::Draw kept;
    bool first = true;
    std::array<float, 468 * 4> constants{};
    for (uint32_t n = 0; n < 4000; ++n) {
        for (uint32_t writes = random(6); writes; --writes) {
            const uint32_t what = random(8);
            if (what == 0) {
                // (A texture unit's eight registers in a run, on or off.)
                const uint32_t u = random(16);
                const std::array<uint32_t, 8> unit{random(4) << 12, 0x18501u + (random(2) << 1), random(3), random(2) << 31, 0xaae4, random(5), 64u << 16 | 64, random(2)};
                for (uint32_t i = 0; i < 8; ++i) rr7::run_method(state, 0x1a00 + 32 * u + 4 * i, unit[i], 0, acts);
            } else if (what == 1) {
                rr7::run_method(state, 0x1840 + 4 * random(16), random(3) * 256, 0, acts);
            } else if (what == 2) {
                rr7::run_method(state, 0x1efc, random(468), 0, acts);
                rr7::run_method(state, 0x1f00, random(3) << 23, 0, acts), rr7::run_method(state, 0x1f04, random(3) << 23, 0, acts);
            } else {
                const Choice& c = kChoices[random(static_cast<uint32_t>(std::size(kChoices)))];
                rr7::run_method(state, c.method, c.values[random(3)], 0, acts);
            }
        }
        const bool taken = rr7::gather_state(state, view, 0, 3, false, 0, kept);
        if (taken != (state[0x0220] == 1 && state[0x1ea0] == 0)) return std::fprintf(stderr, "draw %u is %s\n", n, taken ? "taken" : "left out"), false;
        if (!taken) continue;  // (the next one is still told all that changed)
        for (uint32_t i = 0; i < kept.constants_runs; ++i)
            std::memcpy(constants.data() + kept.constants_changed[i].first, state.constants.data() + kept.constants_changed[i].first,
                        size_t{kept.constants_changed[i].end - kept.constants_changed[i].first} * 4);
        rr7::Draw anew;
        rr7::RsxState same = state;
        same.changed = ~0u;
        rr7::gather_state(same, view, 0, 3, false, 0, anew);
        anew.state_version = kept.state_version;  // (all that may differ)
        if (static_cast<const rr7::DrawState&>(anew) != static_cast<const rr7::DrawState&>(kept) || anew.attribute_format != kept.attribute_format ||
            anew.attribute_address != kept.attribute_address || anew.vertex_program != kept.vertex_program || anew.fragment_address != kept.fragment_address ||
            std::memcmp(anew.textures.data(), kept.textures.data(), sizeof anew.textures) != 0)
            return std::fprintf(stderr, "draw %u gathered from what changed isn't as gathered anew\n", n), false;
        if (!first && std::memcmp(constants.data(), state.constants.data(), sizeof constants) != 0) return std::fprintf(stderr, "a change of the constants before draw %u isn't told\n", n), false;
        if (first) constants = state.constants;
        first = false;
    }
    return true;
}

bool verify_reused_draw(rr7::RsxState state) {
    // A plain array draw in a slot previously used for an indexed draw with optional state enabled.
    state.state[0x0194 / 4] = 0xFEED0000u;
    state.state[0x0208 / 4] = 0x108;
    state.state[0x0220 / 4] = 1;
    state.state[0x08e4 / 4] = kFragment | 1u;
    state.state[0x1d88 / 4] = kHeight | 1u << 12;
    state.changed = ~0u;  // (written past the methods)
    rr7::Draw d;
    d.indexed = d.restarts = d.logged = true;
    d.indices = {4, rr7::kRestart, 2};
    d.depth_test = d.depth_write = d.depth_surface = d.stencil_test = d.depth_bounds = true;
    d.depth = {1, 2, 3, 4, 5};
    d.depth_func = 0x203;
    d.bounds_min = d.bounds_max = 0.25f;
    d.stencil_front.ref = d.stencil_back.ref = 19;
    d.flat = d.flat_first = d.logic = true;
    d.logic_op = 0x150a;
    d.alpha_test.fill(0.25f);
    d.attribute_address.fill(1);
    for (auto& texture : d.textures) texture.address = 1;
    if (!rr7::gather_draw(state, {rr7::guest_memory(), io_address}, 0, 3, false, 0, d)) return false;
    const bool cleared = !d.indexed && !d.restarts && !d.logged && d.indices.empty() &&
           !d.depth_test && !d.depth_write && !d.depth_surface && !d.stencil_test && !d.depth_bounds &&
           d.depth.address == 0 && d.depth.width == 0 && d.depth_func == 0 &&
           d.bounds_min == 0.0f && d.bounds_max == 1.0f && d.stencil_front.ref == 0 && d.stencil_back.ref == 0 &&
           !d.flat && !d.flat_first && !d.logic && d.logic_op == 0 && d.alpha_test == rr7::Draw::kAlphaTestOff &&
           std::ranges::all_of(d.attribute_address, [](uint32_t address) { return address == 0; }) &&
           std::ranges::all_of(d.textures, [](const rr7::TextureUnit& t) { return t.address == 0; });
    if (!cleared || state.made_end_word >= state.program.size()) return false;

    const auto program = d.vertex_program;
    const auto original = *program;
    // An upload immediately after the terminal instruction preserves the cached bytes.
    state.program_at = state.made_end_word;
    state.program[state.program_at] ^= 0x80000000;
    state.finish_program_upload(1);
    if (!rr7::gather_draw(state, {rr7::guest_memory(), io_address}, 0, 3, false, 0, d) || d.vertex_program != program) return false;

    // An upload to the program's last word replaces its snapshot while the previous draw retains its bytes.
    state.program_at = state.made_end_word - 1;
    state.program[state.program_at] ^= 0x80000000;
    state.finish_program_upload(1);
    return rr7::gather_draw(state, {rr7::guest_memory(), io_address}, 0, 3, false, 0, d) &&
           d.vertex_program != program && *d.vertex_program != original && *program == original;
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t frames = 30;
    bool touch = false, expect_ahead = false, native_write = false, flip_readback = false, surfaces = false;
    std::string pipelines;
    std::filesystem::path pack_toggle;
    bool race = false, left_out = false;
    bool timing_only = false, session = false, low_memory = false, lost = false, short_memory = false, keys_kept = false, texture_bytes = false;
    std::filesystem::path pack_bytes;
    std::filesystem::path pack_folder;
    uint32_t repeats = 3, asked_page_bytes = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), frames);
            if (value.empty() || error != std::errc{} || end != value.data() + value.size() || !frames)
                return std::fprintf(stderr, "--frames requires a positive 32-bit decimal integer\n"), 2;
        }
        else if (a == "--lazy") g_lazy = true;
        else if (a == "--touch") g_lazy = touch = true;
        else if (a == "--pipelines" && i + 1 < argc) pipelines = argv[++i];
        else if (a == "--texture-pack-toggle" && i + 1 < argc) pack_toggle = argv[++i];
        else if (a == "--sampler-reuse") g_verify_sampler_reuse = true;
        else if (a == "--cube-shader") g_verify_cube_shader = true;
        else if (a == "--discrete") g_discrete = true;
        else if (a == "--left-out") left_out = true;
        else if (a == "--groups") g_groups = true;
        else if (a == "--expect-ahead") expect_ahead = true;
        else if (a == "--no-memory-ahead") g_no_pipeline_memory = std::this_thread::get_id();
        else if (a == "--native-write") native_write = true;
        else if (a == "--race") g_lazy = race = true;
        else if (a == "--repeat" && i + 1 < argc) repeats = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--cold" || a == "--cold-time") g_lazy = g_cold = true, timing_only = a != "--cold";
        else if (a == "--lost") lost = true;
        else if (a == "--scaled") g_lazy = g_scaled = true;
        else if (a == "--session") g_lazy = g_cold = session = true;
        else if (a == "--low-memory") g_lazy = g_cold = low_memory = true;
        else if (a == "--page-size" && i + 1 < argc) asked_page_bytes = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--short-memory") g_lazy = g_discrete = short_memory = true;
        else if (a == "--texture-bytes") g_lazy = g_cold = texture_bytes = true;
        else if (a == "--pack-bytes" && i + 1 < argc) pack_bytes = argv[++i];
        else if (a == "--keys-kept") g_lazy = keys_kept = true;
        else if (a == "--texture-pack" && i + 1 < argc) pack_folder = argv[++i];
        else if (a == "--surfaces") g_lazy = surfaces = true;
        else if (a == "--flip-readback") g_lazy = flip_readback = true;
        else if (a == "--depth-bounds") g_depth_bounds = DepthBoundsCase::supported;
        else if (a == "--depth-bounds-fallback") g_depth_bounds = DepthBoundsCase::unavailable;
        else if (a == "--optional-features") g_optional_features = OptionalFeatures::supported;
        else if (a == "--optional-features-fallback") g_optional_features = OptionalFeatures::unavailable;
        else if ((a == "--float-textures" || a == "--float-texture")) g_float_textures = true;
        else return std::fprintf(stderr, "usage: ridgeracer7_rsx_bench [--frames N] [--lazy] [--touch] [--native-write] [--flip-readback] [--float-textures] "
                                 "[--depth-bounds|--depth-bounds-fallback] [--optional-features|--optional-features-fallback] "
                                 "[--pipelines FOLDER [--expect-ahead|--no-memory-ahead|--keys-kept]] [--texture-pack-toggle FIXTURE_PREFIX] [--sampler-reuse] [--cube-shader] [--discrete] [--groups] [--surfaces] [--scaled] [--race [--repeat N] [--lost [--left-out]]] [--cold|--cold-time|--session|--low-memory] [--short-memory] [--texture-bytes] [--pack-bytes FIXTURE_PREFIX] [--texture-pack FOLDER] [--page-size BYTES]\n"), 2;
    }
#if !defined(_WIN32)
    if (g_cold) g_page_bytes = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
    if (asked_page_bytes) {
        // (--cold protects whole pages of the host's: smaller ones than its own can't be.)
        if (!std::has_single_bit(asked_page_bytes) || asked_page_bytes < g_page_bytes || asked_page_bytes > 65536)
            return std::fprintf(stderr, "--page-size requires a power of two from %u to 65536\n", g_page_bytes), 2;
        g_page_bytes = asked_page_bytes;
    }
    static qilin::rt::AddressSpace space;
    g_space = &space;
    if (!space.base() || !space.commit(kIo, kIoSize) || !space.commit(rr7::kRsxLocal, g_cold ? kColdBytes : race ? 48u << 20 : short_memory ? kShortMemoryBytes : 32u << 20)) return std::fprintf(stderr, "no guest memory\n"), 1;
    fill_guest();
    const uint32_t draws = g_verify_cube_shader ? 3 : g_verify_sampler_reuse ? 4 : pack_toggle.empty() && (!left_out || race) ? kDraws : 1;
    const std::vector<uint32_t> words = frame_commands(draws);
    for (size_t i = 0; i < words.size(); ++i) put_be32(space.base() + kIo + 4 * i, words[i]);
    const uint32_t bytes = static_cast<uint32_t>(words.size() * 4);

    stub_vulkan();
    if (surfaces) stub_images();
    else if (g_cold || g_discrete) stub_order();  // (kept runs' vertices are copied on the GPU before the batch's draws)
    static qilin::host::Gpu gpu;
    gpu.device = reinterpret_cast<VkDevice>(uintptr_t{0x100}), gpu.physical = reinterpret_cast<VkPhysicalDevice>(uintptr_t{0x200});
    gpu.name = "a stub (ridgeracer7_rsx_bench)";
    gpu.properties.limits.minUniformBufferOffsetAlignment = 256, gpu.properties.limits.optimalBufferCopyOffsetAlignment = 16;
    gpu.properties.limits.maxUniformBufferRange = 65536, gpu.properties.limits.timestampPeriod = 1.0f;
    vkGetPhysicalDeviceMemoryProperties(gpu.physical, &gpu.memory);
    gpu.fill_non_solid = gpu.clip_distance = true;
    gpu.depth_bounds = g_depth_bounds != DepthBoundsCase::unavailable;
    gpu.logic_op = g_optional_features != OptionalFeatures::unavailable;
    gpu.max_anisotropy = g_optional_features == OptionalFeatures::supported ? 4.0f : 1.0f;
    gpu.properties.limits.maxSamplerLodBias = 2.0f;
    gpu.texture_bc1 = g_cold || !pack_toggle.empty();
    if (g_scaled) {
        stub_depth_images();
        set_card(100000);
        gpu.properties.limits.maxImageDimension2D = gpu.properties.limits.maxFramebufferWidth = 16384;
        rr7::renderer_set_render_scale(2), rr7::renderer_set_widescreen(4.0f / 3.0f);
    }
    if (texture_bytes) set_card(400);
    static std::mutex queue;
    const std::filesystem::path keys = std::filesystem::path(pipelines) / "pipelines.keys";
    if (std::error_code none; keys_kept) std::filesystem::remove(keys, none);
    rr7::renderer_start(gpu, queue, pipelines);
    rr7::renderer_pipelines_wait();

    static rr7::RsxState s;
    s.state[0x0198 / 4] = 0xFEED0000u, s.state[0x1454 / 4] = 1;
    // The vertex programs, uploaded once (as the game does at its start), at slots 0, 32, 64 and 96.
    {
        Acts upload;
        upload.s = &s;
        for (unsigned p = 0; p < kVertexPrograms; ++p) {
            rr7::run_method(s, 0x1e9c, p * 32, 0, upload);
            for (unsigned i = 0; i < kVertexProgramLength; ++i)
                for (const uint32_t w : vertex_instruction(p, i)) rr7::run_method(s, 0x0b80, w, 0, upload);
        }
    }
    if (!verify_kept_state(s)) return 1;
    if (!verify_reused_draw(s)) return std::fprintf(stderr, "gathered draw retained state from the previous draw\n"), 1;
    if (surfaces) return verify_surfaces(s) ? 0 : 1;
    if (keys_kept) {
        // The pipelines made for the game's draws noted on the disk while it runs (a game that is ended by force, or a computer that
        // stops, made them all over again at its next start).
        Acts acts;
        acts.s = &s;
        rr7::set_present_sink([](const rr7::Frame&) {});
        run_frame(s, acts, bytes);
        const auto there = [&] { std::error_code none; return std::filesystem::file_size(keys, none) != static_cast<std::uintmax_t>(-1); };
        for (const auto until = Clock::now() + std::chrono::seconds(20); !there() && Clock::now() < until; std::this_thread::sleep_for(std::chrono::milliseconds(50)))
            static_cast<void>(rr7::renderer_flip(rr7::kRsxLocal + kColour, kPitch, kWidth, kHeight));
        rr7::set_present_sink({});
        if (!there()) return std::fprintf(stderr, "the pipelines made aren't noted while the game runs\n"), 1;
        return 0;
    }
    if (short_memory) return verify_short_memory(s, bytes, gpu, queue) ? 0 : 1;
    if (!pack_folder.empty()) rr7::renderer_set_texture_packs(pack_folder, {});  // (the frames timed with a texture pack on)
    if (left_out && !race) return verify_left_out(s, bytes) ? 0 : 1;
    if (g_scaled) return verify_scaled(s, bytes) ? 0 : 1;
    if (race && lost) return verify_race(s, 0, 1) && verify_lost(s, gpu, queue, repeats, pipelines, left_out) ? 0 : 1;
    if (race) return verify_race(s, frames, repeats) ? 0 : 1;
    if (g_cold) {
        if (texture_bytes) return verify_texture_bytes(s) ? 0 : 1;
        if (low_memory) return verify_low_memory(s) ? 0 : 1;
        if (session) return verify_session(s) ? 0 : 1;
        if (!timing_only) return verify_cold(s) ? 0 : 1;
        for (uint32_t scene = 0; scene < kColdScenes; ++scene) cold_fill(scene, scene);
        cold_time(s);
        return 0;
    }
    if (!pack_bytes.empty()) return verify_pack_bytes(s, bytes, pack_bytes) ? 0 : 1;
    if (!pack_toggle.empty()) return verify_texture_pack_toggle(s, bytes, pack_toggle) ? 0 : 1;
    if (g_verify_cube_shader) {
        Acts drawing;
        drawing.s = &s;
        drawing.depth = Depth::draw;
        run_frame(s, drawing, bytes);
        return g_cube_draws == draws ? 0 : 1;
    }
    if (g_verify_sampler_reuse) {
        Acts drawing;
        drawing.s = &s;
        drawing.depth = Depth::draw;
        const auto before = g_sampler_creations;
        run_frame(s, drawing, bytes);
        const auto made = g_sampler_creations - before;
        if (made != 3 || g_sampler_borders != 3)
            return std::fprintf(stderr, "expected one repeat sampler and two border samplers, made %u\n", made), 1;
        return 0;
    }
    if (flip_readback) {
        Acts drawing;
        drawing.s = &s;
        drawing.depth = Depth::draw;
        run_frame(s, drawing, bytes);
        rr7::Frame latest;
        rr7::set_present_sink([&](const rr7::Frame& f) { latest = f; });
        const uint32_t address = rr7::kRsxLocal + kColour;
        if (!rr7::renderer_flip(address, kPitch, kWidth, kHeight) || latest.gpu_frame < 0)
            return std::fprintf(stderr, "full-size flip did not retain a GPU image\n"), 1;
        const rr7::Frame original = latest;
        for (unsigned i = 0; i < 3; ++i)
            if (!rr7::renderer_flip(address, kPitch, kWidth / 2, kHeight / 2))
                return std::fprintf(stderr, "resized flip did not retain a GPU image\n"), 1;
        if (latest.gpu_frame != original.gpu_frame || latest.width >= original.width || latest.height >= original.height)
            return std::fprintf(stderr, "fixture did not reuse the original slot at a smaller size\n"), 1;
        uint32_t width = original.width, height = original.height;
        std::vector<uint8_t> pixels;
        rr7::renderer_frame_pixels(original.gpu_frame, pixels, width, height);
        if (width != latest.width || height != latest.height || pixels.size() != size_t{width} * height * 4)
            return std::fprintf(stderr, "readback pixels do not match their live slot dimensions\n"), 1;
        std::printf("GPU readback slot reused from %ux%u to %ux%u, %zu RGBA bytes\n",
                    original.width, original.height, width, height, pixels.size());
        rr7::set_present_sink({});
        return 0;
    }
    std::printf("a frame: %u command words, %u draws; %u frames each, %s write-back%s\n", bytes / 4, kDraws, frames, g_lazy ? "lazy" : "eager",
                touch ? ", surfaces touched after each frame" : "");
    const auto time = [&](Depth depth, const char* what) {
        Acts acts;
        acts.s = &s, acts.depth = depth;
        const uint64_t made_before = g_pipelines_made, passes_start = g_passes, loads_start = g_loads, load_clears_start = g_load_clears;
        run_frame(s, acts, bytes);  // (a frame first, for the caches: textures decoded, pipelines made)
        const uint64_t made_first = g_pipelines_made - made_before;
        const uint64_t first_passes = g_passes - passes_start, first_loads = g_loads - loads_start, first_load_clears = g_load_clears - load_clears_start;
        if (touch && depth == Depth::draw) rr7::renderer_guest_access(rr7::kRsxLocal + kColour, uint64_t{kPitch} * kHeight * 2);
        g_digesting = false;
        // Each frame's time: the best and the median are given (other work on the computer only ever makes a frame slower).
        std::vector<double> times;
        const rr7::RendererCounters before = rr7::renderer_counters();
        const uint64_t passes_before = g_passes, loads_before = g_loads, load_clears_before = g_load_clears;
        for (uint32_t i = 0; i < frames; ++i) {
            const Clock::time_point start = Clock::now();
            run_frame(s, acts, bytes);
            if (touch && depth == Depth::draw) rr7::renderer_guest_access(rr7::kRsxLocal + kColour, uint64_t{kPitch} * kHeight * 2);
            times.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) / 1e3);
        }
        std::sort(times.begin(), times.end());
        std::printf("  %-48s best %8.1f us, median %8.1f us a frame (%.3f us a draw)\n", what, times.front(), times[times.size() / 2], times.front() / kDraws);
        if (depth == Depth::draw) {
            const rr7::RendererCounters after = rr7::renderer_counters();
            std::printf("  pipelines made: %llu in the first frame drawn, %llu in the %u after; a frame writes %.2f MB to the arenas, copies %.2f MB on the GPU\n",
                        static_cast<unsigned long long>(made_first), static_cast<unsigned long long>(g_pipelines_made - made_before - made_first), frames,
                        static_cast<double>(after.arena_bytes - before.arena_bytes) / frames / 1048576.0, static_cast<double>(after.copied_bytes - before.copied_bytes) / frames / 1048576.0);
            std::printf("  rendering instances: %llu in the first frame drawn (%llu attachments loaded, %llu cleared as they begin); %.1f a frame after (%.1f loaded, %.1f cleared)\n",
                        static_cast<unsigned long long>(first_passes), static_cast<unsigned long long>(first_loads), static_cast<unsigned long long>(first_load_clears),
                        static_cast<double>(g_passes - passes_before) / frames, static_cast<double>(g_loads - loads_before) / frames,
                        static_cast<double>(g_load_clears - load_clears_before) / frames);
        }
        g_digesting = true;
    };
    time(Depth::parse, "commands only (rsx_state.hpp: run_command)");
    time(Depth::gather, "commands and draws gathered (gather_draw)");
    time(Depth::draw, "commands, gathered and drawn (renderer, stubs)");
    if (g_float_textures && !g_float_views) return std::fprintf(stderr, "no floating-point texture views were created\n"), 1;
    if (native_write) {
        using namespace std::chrono_literals;
        // Exercise the real renderer, including its page-watch and surface
        // write-back paths, while a native writer owns the destination.
        std::future<void> drawing;
        std::promise<void> started;
        auto ready = started.get_future();
        {
            const rr7::RendererGuestWrite write(rr7::kRsxLocal + kColour + 0x480, 4096);
            drawing = std::async(std::launch::async, [&] {
                Acts acts; acts.s = &s;
                started.set_value();
                run_frame(s, acts, bytes);
            });
            ready.wait();
            if (drawing.wait_for(200ms) != std::future_status::timeout) {
                std::fprintf(stderr, "renderer changed pages during a native write\n");
                std::_Exit(1);
            }
        }
        if (drawing.wait_for(5s) != std::future_status::ready) {
            std::fprintf(stderr, "renderer remained blocked after native write completed\n");
            std::_Exit(1);
        }
        drawing.get();
        // Unwinding the native caller must release the guard as well.
        try {
            const rr7::RendererGuestWrite write(kIo, 4096);
            throw 1;
        } catch (int) {
        }
        // A zero-byte guard must not stop another writer.
        {
            const rr7::RendererGuestWrite empty(kIo, 0);
            auto other = std::async(std::launch::async, [] { const rr7::RendererGuestWrite write(kIo, 4096); });
            if (other.wait_for(5s) != std::future_status::ready) {
                std::fprintf(stderr, "zero-byte native write held the renderer lock\n");
                std::_Exit(1);
            }
            other.get();
        }
        std::puts("native write guard blocks page changes and releases them on return");
    }
    // A surface's conversions to and from guest memory (render_formats.hpp), as a write-back or an upload makes them.
    {
        const size_t pixels = size_t{kWidth} * kHeight;
        std::vector<uint8_t> host(pixels * 5);
        std::vector<uint8_t> guest_bytes(pixels * 4, 0x5a);
        uint8_t* guest = guest_bytes.data();
        const auto best_of = [](auto&& work) {
            double best = 1e30;
            for (int i = 0; i < 10; ++i) {
                const Clock::time_point start = Clock::now();
                work();
                best = std::min(best, static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()) / 1e3);
            }
            return best;
        };
        const double to_host = best_of([&] { rr7::pixels_to_host(8, guest, host.data(), pixels); });
        const double to_guest = best_of([&] { rr7::pixels_to_guest(8, host.data(), guest, pixels); });
        const double depth = best_of([&] {
            rr7::depth_row_to_guest(reinterpret_cast<const uint32_t*>(host.data()), host.data() + pixels * 4, guest, pixels, false);
        });
        const double depth_in = best_of([&] { rr7::depth_row_to_host(guest, reinterpret_cast<uint32_t*>(host.data()), host.data() + pixels * 4, pixels, false); });
        std::printf("  a %ux%u surface: to the image %.1f us, back %.1f us; a depth surface to the image %.1f us, back %.1f us\n", kWidth, kHeight, to_host, to_guest, depth_in, depth);
        // A frame's vertices (its three attributes, 100 vertices a draw), as four floats each and in their own formats.
        const uint8_t* vertices = rr7::guest_memory() + rr7::kRsxLocal + kVertices;
        const uint32_t all = kDraws * kVerticesPerDraw;
        std::vector<uint8_t> out(size_t{all} * 16);
        const uint32_t formats[3] = {2u | 3u << 4, 4u | 4u << 4, 2u | 2u << 4}, offsets[3] = {0, 12, 16};
        const double floats = best_of([&] {
            for (uint32_t a = 0; a < 3; ++a) rr7::decode_attributes(formats[a], vertices + offsets[a], kVertexStride, all, reinterpret_cast<float*>(out.data()));
        });
        const double own = best_of([&] {
            for (uint32_t a = 0; a < 3; ++a) rr7::encode_attributes(static_cast<uint8_t>(formats[a]), vertices + offsets[a], kVertexStride, all, out.data());
        });
        std::printf("  a frame's vertices (%u, three attributes): as four floats %.1f us (%u bytes a vertex), in their own formats %.1f us (%u bytes)\n", all, floats,
                    3 * 16, own, rr7::native_stride(0x32) + rr7::native_stride(0x44) + rr7::native_stride(0x22));
    }
    // The digest of everything the stubs were given (in the first frame drawn and in one more), and of the surfaces as
    // guest memory holds them then.
    {
        Acts acts;
        acts.s = &s;
        run_frame(s, acts, bytes);
    }
    rr7::renderer_flush("the end");
    if (g_lazy) rr7::renderer_guest_access(rr7::kRsxLocal + kColour, uint64_t{kPitch} * kHeight * 2);
    digest(space.base() + rr7::kRsxLocal + kColour, size_t{kPitch} * kHeight);
    digest(space.base() + rr7::kRsxLocal + kDepth, size_t{kPitch} * kHeight);
    rr7::renderer_report();
    if (std::getenv("RR7_FRAME_TIMES")) std::printf("a frame's Vulkan calls: %s\n", rr7::renderer_vulkan_calls(static_cast<double>(g_vk_draws) / kDraws).c_str());
    const rr7::RendererCounters counted = rr7::renderer_counters();
    if (!pipelines.empty()) {
        rr7::renderer_pipelines_save();
        std::printf("pipelines: %llu made ahead, %llu when a draw needed them; recorded in %s\n", static_cast<unsigned long long>(counted.pipelines_ahead),
                    static_cast<unsigned long long>(counted.pipelines_drawing), pipelines.c_str());
    }
    const auto a_frame = [](uint64_t n) { return static_cast<double>(n) * kDraws / static_cast<double>(std::max<uint64_t>(g_vk_draws, 1)); };
    std::printf("a frame: %.1f barrier calls (%.1f images), %.0f vertex binds (%.0f buffers), %.0f constant binds, %.1f set updates, %.1f buffer copies, %.0f KB written to the arenas\n",
                a_frame(g_calls.barrier_calls), a_frame(g_calls.image_barriers), a_frame(g_calls.vertex_binds), a_frame(g_calls.vertex_buffers),
                a_frame(g_calls.constant_binds), a_frame(g_calls.set_updates), a_frame(g_calls.buffer_copies), a_frame(counted.arena_bytes) / 1024);
    digest_value(g_upload_digest);
    std::printf("%llu draws given to Vulkan; digest %016llx\n", static_cast<unsigned long long>(g_vk_draws), static_cast<unsigned long long>(g_digest));
    if (g_vk_draws != uint64_t{kDraws} * (uint64_t{frames} + 2 + (native_write ? 1u : 0u))) return std::fprintf(stderr, "expected %u draws a frame\n", kDraws), 1;
    if (g_optional_features != OptionalFeatures::none && (!g_checked_positive_bias || !g_checked_negative_bias))
        return std::fprintf(stderr, "both sampler LOD bias limits must be exercised\n"), 1;
    if (g_float_textures) {
        if (!g_float_images || !g_float_views || !g_float_remapped_views || !g_float_uploads)
            return std::fprintf(stderr, "float texture path was not exercised completely\n"), 1;
        std::printf("float textures: %u images, %u replicated views, %u remapped views, %u uploads checked\n",
                    g_float_images, g_float_views, g_float_remapped_views, g_float_uploads);
    }
    if (g_no_pipeline_memory && (!g_pipelines_refused || !g_modules_refused || counted.pipelines_ahead != 0 || counted.pipelines_drawing == 0))
        return std::fprintf(stderr, "expected no pipeline made ahead without memory for it, and each made for its draw\n"), 1;
    if (expect_ahead && (counted.pipelines_drawing != 0 || counted.pipelines_ahead == 0))
        return std::fprintf(stderr, "expected every pipeline made ahead, from the folder's record\n"), 1;
    if (!check_index_lists(s, bytes) || !check_index_lists(s, bytes, true)) return std::fprintf(stderr, "index lists kept between draws are wrong, or none are kept\n"), 1;
    return 0;
}
