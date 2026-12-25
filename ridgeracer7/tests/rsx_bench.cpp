// The RSX's side of a frame, timed on the CPU with no game and no GPU: a synthetic frame of command words (2,000 draws with
// the state changes, vertex constant uploads and texture binds a race's frame has) run through the RSX's command
// processing and draw gathering (rsx_state.hpp) and the renderer's per-draw work (renderer.cpp), with every Vulkan call
// answered by a stub of this file's. The stubs also digest what the GPU would have been given (the draws, their vertices,
// indices, constants and push constants, the texels uploaded, the pipelines' state, the surfaces written back), so that a
// change meant to be faster can be shown to give the GPU exactly the same.
//
//   ridgeracer7_rsx_bench [--frames N] [--lazy] [--touch] [--native-write] [--float-textures] [--pipelines FOLDER [--expect-ahead]]
//     --lazy       surfaces are written back when touched (as when faults are handled), not at every flush
//     --touch      ...and touched after every frame, as the game reading a surface would (implies --lazy)
//     --pipelines  the pipelines made are recorded in FOLDER (as the game records them in its data folder), and those an
//                  earlier run recorded there made ahead (waited for before the first frame)
//     --expect-ahead  fails unless every pipeline drawn with was made ahead (a second run on the same folder)
//     --native-write  checks that native output holds off page changes until its guard is released
//     --float-textures  checks X32_FLOAT image formats, remapped views and exact upload bytes
//     --depth-bounds or --depth-bounds-fallback  checks draws on GPUs with or without depth bounds
//     --optional-features or --optional-features-fallback  checks logic operations and sampler limits
//     --discrete   the GPU's own memory is out of the CPU's reach: kept vertices are copied into it by the command buffer
//     --groups     draws come in groups of eight with the same textures and fragment constants, as a car's or the track's do
//
// It prints microseconds per frame for each part, and the digest. In ctest it runs two frames, as a test that the whole
// path runs.
#include <algorithm>
#include <array>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gcm.hpp"
#include "qilin/host/image.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/rt/memory.hpp"
#include "qilin/rt/shaders.hpp"
#include "render_formats.hpp"
#include "renderer.hpp"
#include "rsx_state.hpp"

namespace {

// ---- The guest: its address space, the RSX's mapping of main memory ----

qilin::rt::AddressSpace* g_space = nullptr;
bool g_lazy = false, g_float_textures = false;
bool g_discrete = false, g_groups = false;
bool g_verify_sampler_reuse = false;
bool g_verify_cube_shader = false;
unsigned g_cube_draws = 0;
constexpr uint32_t kCubeSpirv[] = {0x07230203u, 0x200301u};
std::unordered_set<VkImageView> g_cube_views;
VkShaderModule g_cube_module = VK_NULL_HANDLE;
unsigned g_sampler_creations = 0, g_sampler_borders = 0;
struct TextureUpload { uint32_t width, height; uint64_t digest; };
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
template <class H>
H fake_handle() {
    static uintptr_t next = 0x10000;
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
std::unordered_map<VkShaderModule, uint64_t> g_modules;
std::unordered_map<VkShaderModule, std::pair<uint32_t, uint32_t>> g_module_constants;  // a vertex program's constants read, [first, end)  // each module's code, hashed (not its handle: modules may be made in any order)
uint64_t g_pipelines_made = 0;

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
struct Calls {
    uint64_t barrier_calls = 0, image_barriers = 0, vertex_binds = 0, vertex_buffers = 0, constant_binds = 0, set_updates = 0, buffer_copies = 0;
} g_calls;
uint64_t g_vk_draws = 0;
// Rendering instances begun, and their attachments loaded (read from memory first: what a tiler would rather not) and
// cleared by their load operations.
uint64_t g_passes = 0, g_loads = 0, g_load_clears = 0;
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

// What a draw sees: its state, shaders, blending, textures, window, push constants, vertices (each attribute's values, as
// the GPU reads them through the pipeline's formats) and constants.
void digest_draw(uint32_t vertices) {
    if (!g_digesting) return;
    rr7::renderer_vertices_read();  // (the vertices converted off the RSX's thread: in the arena by the time the GPU reads it)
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
    digest_state(s);
    for (const VkShaderModule m : p.modules) digest_value(g_modules.at(m));
    digest(p.specialisation.data(), p.specialisation.size());
    digest_value(p.blend), digest_value(p.logic), digest_value(p.logic_op), digest_value(p.colour), digest_value(p.depth), digest_value(p.stencil);
    digest_value(g_bound.scissor), digest_value(g_bound.viewport), digest(g_bound.push.data(), g_bound.push.size());
    if (g_bound.textures)
        for (const SetTexture& t : g_sets.at(g_bound.textures)) digest_value(t.binding), digest_value(t.view), digest_value(t.sampler);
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
        const auto [first, end] = g_module_constants.at(p.modules[0]);
        digest(g_bound.arena + g_bound.constant_offsets[0] + size_t{first} * 16, size_t{end - first} * 16);
        digest(g_bound.arena + g_bound.constant_offsets[1], 32);
    }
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
        req->size = 256, req->alignment = 256, req->memoryTypeBits = g_discrete ? 2 : 1;
    };
    vkAllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* out) {
        *out = reinterpret_cast<VkDeviceMemory>(std::calloc(1, info->allocationSize));
        return VK_SUCCESS;
    };
    vkFreeMemory = [](VkDevice, VkDeviceMemory m, const VkAllocationCallbacks*) { std::free(reinterpret_cast<void*>(m)); };
    vkMapMemory = [](VkDevice, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize, VkMemoryMapFlags, void** out) {
        *out = reinterpret_cast<uint8_t*>(m) + offset;
        return VK_SUCCESS;
    };
    vkBindBufferMemory = [](VkDevice, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) {
        g_buffers.at(b)->memory = reinterpret_cast<uint8_t*>(m) + offset;
        return VK_SUCCESS;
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
    vkCreateImage = [](VkDevice, const VkImageCreateInfo* info, const VkAllocationCallbacks*, VkImage* out) {
        *out = fake_handle<VkImage>();
        if (g_float_textures) g_image_formats[*out] = info->format;
        if (g_float_textures && info->format == VK_FORMAT_R32_SFLOAT && info->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ++g_float_images;
        return VK_SUCCESS;
    };
    vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo* info, const VkAllocationCallbacks*, VkImageView* out) {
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
        *out = fake_handle<VkShaderModule>();
        if (g_verify_cube_shader && info->pCode == kCubeSpirv) g_cube_module = *out;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < info->codeSize; ++i) h = (h ^ reinterpret_cast<const uint8_t*>(info->pCode)[i]) * 0x100000001b3ull;
        g_modules[*out] = h;
        // (A vertex program's constants read: all 468 where its table doesn't say.)
        std::pair<uint32_t, uint32_t> constants{0, 468};
        for (size_t i = 0; i < qilin::rt::kTranslatedShaderCount; ++i)
            if (const qilin::rt::TranslatedShader& t = qilin::rt::kTranslatedShaders[i]; t.spirv == info->pCode && t.vertex && t.constants_end)
                constants = {t.constants_first, t.constants_end};
        g_module_constants[*out] = constants;
        return VK_SUCCESS;
    };
    vkCreateGraphicsPipelines = [](VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks*, VkPipeline* out) {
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
    NOP(vkQueueWaitIdle);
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
        rr7::renderer_vertices_read();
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
        if (!g_digesting) return;
        rr7::renderer_vertices_read();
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
        rr7::renderer_vertices_read();  // (texels decoded off the RSX's thread: in the arena by the time the GPU copies them)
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
            const size_t size = size_t{copy.imageExtent.width} * copy.imageExtent.height * 4;
            if (!g_digesting && !g_texture_pack_uploads) continue;
            uint64_t hash = 0xcbf29ce484222325ull;
            for (size_t j = 0; j < size; ++j) hash = (hash ^ bytes[j]) * 0x100000001b3ull;
            g_upload_digest += hash * 0xff51afd7ed558ccdull;
            if (g_texture_pack_uploads) g_texture_pack_uploads->push_back({copy.imageExtent.width, copy.imageExtent.height, hash});
        }
    };
}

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
    make_cube_shader()};
extern const size_t kTranslatedShaderCount = std::size(kTranslatedShaders);
}  // namespace qilin::rt

// ---- What the renderer needs of the machine ----

namespace rr7 {
uint8_t* guest_memory() { return g_space->base(); }
bool faults_handled() { return g_lazy; }
uint32_t guest_page_size() { return 4096; }
void guest_protect(uint64_t, uint64_t, bool) {}
void guest_protect_writes(uint64_t, uint64_t) {}
uint32_t current_thread() { return 0; }
void raise_frame_thread(const char*) {}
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
    void draw(uint32_t first, uint32_t count, bool indexed, uint32_t at) {
        ++draws;
        if (depth == Depth::parse) return;
        if (!rr7::gather_draw(*s, {rr7::guest_memory(), io_address}, first, count, indexed, at, d)) return;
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
            if (depth != Depth::draw) return;
            const rr7::RsxState& st = *s;
            rr7::Clear c;
            c.x1 = kWidth, c.y1 = kHeight;
            c.color = (argument & 0xf0) != 0, c.color_value = st[0x1d90];
            c.color_surface = {rr7::kRsxLocal + st[0x0210], st[0x020c], st[0x0208] & 0x1f, kWidth, kHeight};
            c.depth = (argument & 1) != 0, c.stencil = (argument & 2) != 0, c.depth_value = st[0x1d8c];
            c.depth_surface = {rr7::kRsxLocal + st[0x0214], st[0x022c], 2, kWidth, kHeight};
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
    rr7::renderer_set_texture_packs({}, dump);
    run_frame(state, drawing, bytes);
    if (uploads.size() != 1 || uploads.front().width != 256 || uploads.front().height != 256)
        return std::fprintf(stderr, "the fixture did not upload the original 256x256 texture\n"), false;
    const auto original = uploads.front();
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
    if (uploads.size() != replaced + 1 || uploads.back().width != original.width ||
        uploads.back().height != original.height || uploads.back().digest != original.digest)
        return std::fprintf(stderr, "disabling the pack did not restore the original texture bytes\n"), false;
    run_frame(state, drawing, bytes);
    return uploads.size() == replaced + 1;
}

bool verify_reused_draw(rr7::RsxState state) {
    // A plain array draw in a slot previously used for an indexed draw with optional state enabled.
    state.state[0x0194 / 4] = 0xFEED0000u;
    state.state[0x0208 / 4] = 0x108;
    state.state[0x0220 / 4] = 1;
    state.state[0x08e4 / 4] = kFragment | 1u;
    state.state[0x1d88 / 4] = kHeight | 1u << 12;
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
    bool touch = false, expect_ahead = false, native_write = false, flip_readback = false;
    std::string pipelines;
    std::filesystem::path pack_toggle;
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
        else if (a == "--groups") g_groups = true;
        else if (a == "--expect-ahead") expect_ahead = true;
        else if (a == "--native-write") native_write = true;
        else if (a == "--flip-readback") g_lazy = flip_readback = true;
        else if (a == "--depth-bounds") g_depth_bounds = DepthBoundsCase::supported;
        else if (a == "--depth-bounds-fallback") g_depth_bounds = DepthBoundsCase::unavailable;
        else if (a == "--optional-features") g_optional_features = OptionalFeatures::supported;
        else if (a == "--optional-features-fallback") g_optional_features = OptionalFeatures::unavailable;
        else if ((a == "--float-textures" || a == "--float-texture")) g_float_textures = true;
        else return std::fprintf(stderr, "usage: ridgeracer7_rsx_bench [--frames N] [--lazy] [--touch] [--native-write] [--flip-readback] [--float-textures] "
                                 "[--depth-bounds|--depth-bounds-fallback] [--optional-features|--optional-features-fallback] "
                                 "[--pipelines FOLDER [--expect-ahead]] [--texture-pack-toggle FIXTURE_PREFIX] [--sampler-reuse] [--cube-shader] [--discrete] [--groups]\n"), 2;
    }
    static qilin::rt::AddressSpace space;
    g_space = &space;
    if (!space.base() || !space.commit(kIo, kIoSize) || !space.commit(rr7::kRsxLocal, 32u << 20)) return std::fprintf(stderr, "no guest memory\n"), 1;
    fill_guest();
    const uint32_t draws = g_verify_cube_shader ? 3 : g_verify_sampler_reuse ? 4 : pack_toggle.empty() ? kDraws : 1;
    const std::vector<uint32_t> words = frame_commands(draws);
    for (size_t i = 0; i < words.size(); ++i) put_be32(space.base() + kIo + 4 * i, words[i]);
    const uint32_t bytes = static_cast<uint32_t>(words.size() * 4);

    stub_vulkan();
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
    static std::mutex queue;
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
    if (!verify_reused_draw(s)) return std::fprintf(stderr, "gathered draw retained state from the previous draw\n"), 1;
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
    if (expect_ahead && (counted.pipelines_drawing != 0 || counted.pipelines_ahead == 0))
        return std::fprintf(stderr, "expected every pipeline made ahead, from the folder's record\n"), 1;
    return 0;
}
