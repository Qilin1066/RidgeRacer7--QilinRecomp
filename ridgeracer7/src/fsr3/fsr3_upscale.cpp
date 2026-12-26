// FSR 3.1.6's upscaler on this renderer's Vulkan (fsr3_upscale.hpp).
//
// A port of AMD's host logic, FidelityFX SDK v2.4.0 (MIT):
// upscalers/fsr3/internal/ffx_fsr3upscaler.cpp for the resources, the
// constants, the jitter phases, the clears and the order of the passes, and
// backend/vk/ffx_vk.cpp for how those become Vulkan. Two things are simpler
// than the SDK's: every image FSR owns stays in VK_IMAGE_LAYOUT_GENERAL (it
// is both sampled and written), so a pass waits on the one before it with a
// memory barrier rather than a transition of each image; and the images the
// SDK aliases are each their own.
//
// The passes' SPIR-V comes from tools/fsr3_sdk.py with, for each binding,
// its set, number, kind and name (r_input_depth, rw_accumulation,
// cbFSR3Upscaler...). A pass is bound by those names, as the SDK does.
#include "fsr3_upscale.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fsr_constants.hpp"  // (host/src: FSR 1's RCAS, which FSR 3 runs alike)
#include "compile_passes.hpp"
#include "device_rules.hpp"
#include "fsr3_spirv_types.hpp"
#include "image_memory.hpp"
#include "qilin/rt/report.hpp"

// Vulkan structures are zero-initialised by naming only their sType
// (VkFoo f{VK_STRUCTURE_TYPE_FOO}), which -Wextra would flag in GCC and Clang.
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace rr7 {
namespace fsr3 {
#include "fsr3_upscale_spirv.inc"
}  // namespace fsr3
namespace {

using fsr3::Fsr3Binding;

// The passes, in the order a frame runs them (fsr3upscalerDispatch).
enum Pass : uint32_t {
    kPrepareInputs,
    kLumaPyramid,
    kShadingChangePyramid,
    kShadingChange,
    kPrepareReactivity,
    kLumaInstability,
    kAccumulate,
    kAccumulateSharpen,
    kRcas,
    kPassCount
};

struct PassCode {
    std::span<const uint32_t> code;
    std::span<const Fsr3Binding> bindings;
    const char* const* names;  // one for each binding
};

#define FSR3_PASS(name) {fsr3::fsr3_##name, fsr3::fsr3_##name##_bindings, fsr3::fsr3_##name##_names}
// [hdr][pass]: the SDK's permutations for display-range and HDR color (only
// the accumulation differs).
const PassCode kPasses[2][kPassCount] = {
    {FSR3_PASS(prepare_inputs), FSR3_PASS(luma_pyramid), FSR3_PASS(shading_change_pyramid), FSR3_PASS(shading_change),
     FSR3_PASS(prepare_reactivity), FSR3_PASS(luma_instability), FSR3_PASS(accumulate_ldr), FSR3_PASS(accumulate_sharpen_ldr),
     FSR3_PASS(rcas)},
    {FSR3_PASS(prepare_inputs), FSR3_PASS(luma_pyramid), FSR3_PASS(shading_change_pyramid), FSR3_PASS(shading_change),
     FSR3_PASS(prepare_reactivity), FSR3_PASS(luma_instability), FSR3_PASS(accumulate_hdr), FSR3_PASS(accumulate_sharpen_hdr),
     FSR3_PASS(rcas)},
};
#undef FSR3_PASS

VkDescriptorType descriptor_type(uint8_t kind) {
    switch (kind) {
        case fsr3::FSR3_SAMPLED: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case fsr3::FSR3_STORAGE_IMAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case fsr3::FSR3_UNIFORM: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case fsr3::FSR3_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;
        default: return VK_DESCRIPTOR_TYPE_MAX_ENUM;  // a buffer: none of the upscaler's passes has one
    }
}

// The images FSR keeps (getInternalResourceDescriptions and
// getSharedResourceDescriptions). Where there are two, a frame reads one and
// writes the other, and the next frame the other way round.
enum Res : uint32_t {
    kAccumulation1,
    kAccumulation2,
    kLuma1,
    kLuma2,
    kIntermediate,  // the farthest depth, then the luma instability
    kShadingChangeImage,
    kNewLocks,
    kUpscaled1,
    kUpscaled2,
    kSpdMips,
    kFarthestDepthMip1,
    kLumaHistory1,
    kLumaHistory2,
    kSpdAtomic,
    kSpdAtomicShading,  // the shading change pyramid's own, so that it can run beside the luma pyramid
    kDilatedReactive,
    kLanczosLut,
    kDefaultReactivity,
    kDefaultExposure,
    kFrameInfo,
    kDilatedDepth,
    kDilatedMotion,
    kReconstructedDepth,
    kDummy,  // bound where a pass names something this host doesn't give it
    kResCount
};
enum class Size { Render, HalfRender, Upscale, One, Lut };
struct ResDesc {
    VkFormat format;
    Size size;
    bool mips;  // a whole chain
};
constexpr uint32_t kLutWidth = 128;
const ResDesc kRes[kResCount] = {
    {VK_FORMAT_R8_UNORM, Size::Render, false},
    {VK_FORMAT_R8_UNORM, Size::Render, false},
    {VK_FORMAT_R16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R8_UNORM, Size::HalfRender, false},
    {VK_FORMAT_R8_UNORM, Size::Upscale, false},
    {VK_FORMAT_R16G16B16A16_SFLOAT, Size::Upscale, false},
    {VK_FORMAT_R16G16B16A16_SFLOAT, Size::Upscale, false},
    {VK_FORMAT_R16G16_SFLOAT, Size::HalfRender, true},
    {VK_FORMAT_R16_SFLOAT, Size::HalfRender, false},
    {VK_FORMAT_R16G16B16A16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R16G16B16A16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R32_UINT, Size::One, false},
    {VK_FORMAT_R32_UINT, Size::One, false},
    {VK_FORMAT_R8G8B8A8_UNORM, Size::Render, false},
    {VK_FORMAT_R16_SNORM, Size::Lut, false},
    {VK_FORMAT_R8_UNORM, Size::One, false},
    {VK_FORMAT_R32G32_SFLOAT, Size::One, false},
    {VK_FORMAT_R32G32B32A32_SFLOAT, Size::One, false},
    {VK_FORMAT_R32_SFLOAT, Size::Render, false},
    {VK_FORMAT_R16G16_SFLOAT, Size::Render, false},
    {VK_FORMAT_R32_UINT, Size::Render, false},
    {VK_FORMAT_R16G16B16A16_SFLOAT, Size::One, false},
};
constexpr uint32_t kSpdViews = 6;  // rw_spd_mip0 to rw_spd_mip5

// What a binding's name stands for; the pairs that swap each frame are
// worked out per frame (view()).
enum Src : uint8_t {
    InColor,
    InDepth,
    InMotion,
    Output,
    Exposure,
    FrameInfo,
    Reactive,
    ReconstructedDepth,
    DilatedMotion,
    DilatedDepth,
    UpscaledRead,
    UpscaledWrite,  // also RCAS's input
    AccumulationRead,
    AccumulationWrite,
    LumaHistoryRead,
    LumaHistoryWrite,
    LanczosLut,
    SpdMips,
    SpdMip0,  // to SpdMip0 + 5
    SpdAtomic = SpdMip0 + kSpdViews,
    DilatedReactive,
    NewLocks,
    Intermediate,
    FarthestDepthMip1,
    ShadingChange,
    CurrentLuma,
    PreviousLuma,
    Dummy,
    CbMain,
    CbSpd,
    CbRcas,
    CbUnused,
    PointClamp,
    LinearClamp,
};

// The SDK's tables (srvTextureBindingTable, uavTextureBindingTable,
// constantBufferBindingTable), with what each name is in this frame.
struct Name {
    std::string_view name;
    Src src;
};
constexpr Name kNames[] = {
    {"r_input_color_jittered", InColor},
    {"r_input_opaque_only", Dummy},
    {"r_input_motion_vectors", InMotion},
    {"r_input_depth", InDepth},
    {"r_input_exposure", Exposure},
    {"r_frame_info", FrameInfo},
    {"r_reactive_mask", Reactive},
    {"r_transparency_and_composition_mask", Reactive},
    {"r_reconstructed_previous_nearest_depth", ReconstructedDepth},
    {"r_dilated_motion_vectors", DilatedMotion},
    {"r_dilated_depth", DilatedDepth},
    {"r_internal_upscaled_color", UpscaledRead},
    {"r_accumulation", AccumulationRead},
    {"r_luma_history", LumaHistoryRead},
    {"r_rcas_input", UpscaledWrite},
    {"r_lanczos_lut", LanczosLut},
    {"r_spd_mips", SpdMips},
    {"r_dilated_reactive_masks", DilatedReactive},
    {"r_new_locks", NewLocks},
    {"r_farthest_depth", Intermediate},
    {"r_farthest_depth_mip1", FarthestDepthMip1},
    {"r_shading_change", ShadingChange},
    {"r_current_luma", CurrentLuma},
    {"r_previous_luma", PreviousLuma},
    {"r_luma_instability", Intermediate},
    {"rw_reconstructed_previous_nearest_depth", ReconstructedDepth},
    {"rw_dilated_motion_vectors", DilatedMotion},
    {"rw_dilated_depth", DilatedDepth},
    {"rw_internal_upscaled_color", UpscaledWrite},
    {"rw_accumulation", AccumulationWrite},
    {"rw_luma_history", LumaHistoryWrite},
    {"rw_upscaled_output", Output},
    {"rw_dilated_reactive_masks", DilatedReactive},
    {"rw_frame_info", FrameInfo},
    {"rw_spd_global_atomic", SpdAtomic},
    {"rw_new_locks", NewLocks},
    {"rw_output_autoreactive", Dummy},
    {"rw_shading_change", ShadingChange},
    {"rw_farthest_depth", Intermediate},
    {"rw_farthest_depth_mip1", FarthestDepthMip1},
    {"rw_current_luma", CurrentLuma},
    {"rw_luma_instability", Intermediate},
    {"rw_spd_mip0", Src(SpdMip0 + 0)},
    {"rw_spd_mip1", Src(SpdMip0 + 1)},
    {"rw_spd_mip2", Src(SpdMip0 + 2)},
    {"rw_spd_mip3", Src(SpdMip0 + 3)},
    {"rw_spd_mip4", Src(SpdMip0 + 4)},
    {"rw_spd_mip5", Src(SpdMip0 + 5)},
    {"cbFSR3Upscaler", CbMain},
    {"cbSPD", CbSpd},
    {"cbRCAS", CbRcas},
    {"cbGenerateReactive", CbUnused},
    {"s_PointClamp", PointClamp},
    {"s_LinearClamp", LinearClamp},
};

// cbFSR3Upscaler (Fsr3UpscalerConstants).
struct Constants {
    int32_t render_size[2];
    int32_t previous_render_size[2];
    int32_t upscale_size[2];
    int32_t previous_upscale_size[2];
    int32_t max_render_size[2];
    int32_t max_upscale_size[2];
    float device_to_view_depth[4];
    float jitter[2];
    float previous_jitter[2];
    float motion_vector_scale[2];
    float downscale_factor[2];
    float motion_vector_jitter_cancellation[2];
    float tan_half_fov;
    float jitter_phase_count;
    float delta_time;
    float delta_pre_exposure;
    float view_space_to_meters;
    float frame_index;
    float velocity_factor;
    float reactiveness_scale;
    float shading_change_scale;
    float accumulation_added_per_frame;
    float min_disocclusion_accumulation;
};
static_assert(sizeof(Constants) == 148, "cbFSR3Upscaler's size");
// cbSPD (Fsr3UpscalerSpdConstants).
struct SpdConstants {
    uint32_t mips, work_groups, work_group_offset[2], render_size[2];
};

// Descriptor sets and constants are kept for this many frames before they're
// written again: more than the renderer has in flight (three).
constexpr uint32_t kRing = 4;
constexpr VkDeviceSize kCbSlot = 256;  // each block's room, at any device's uniform offset alignment
constexpr uint32_t kCbBlocks = 3;      // main, SPD, RCAS
constexpr uint32_t kMaxSets = 4;

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // every level
    VkImageView level[kSpdViews] = {};  // one level each (rw_spd_mipN)
    uint32_t width = 0, height = 0, levels = 1;
};
struct Images {
    Image res[kResCount];
    fsr3::ImageMemory memory;
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    bool fresh = false;  // not yet given their layout and contents
};

struct Pipeline {
    VkDescriptorSetLayout set_layouts[kMaxSets] = {};
    uint32_t set_count = 0;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::vector<Src> srcs;                  // each binding's
    VkDescriptorSet sets[kRing][kMaxSets] = {};
};
struct Variant {
    bool made = false, failed = false;
    Pipeline passes[kPassCount];
    VkDescriptorPool pool = VK_NULL_HANDLE;
    // What each ring slot's sets were last written for: the images' number, twice, and one more on an odd frame.
    uint64_t written[kRing] = {};
};

struct State {
    Fsr3UpscaleDevice dev;
    VkPhysicalDeviceMemoryProperties memory{};
    int available = -1;  // not asked yet
    VkSampler point = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
    Variant variants[2];  // display range, HDR
    // The constant blocks, kRing x kCbBlocks, and the Lanczos table to copy in.
    VkBuffer host = VK_NULL_HANDLE;
    VkDeviceMemory host_memory = VK_NULL_HANDLE;
    uint8_t* host_data = nullptr;
    Images images;
    uint64_t images_made = 0;  // how often
    // Images of an older size, freed once no frame in flight can use them.
    std::vector<std::pair<uint32_t, Images>> retired;
    // The context (FfxFsr3UpscalerContext_Private).
    Constants constants{};
    bool first = true;
    uint32_t frame = 0;  // resourceFrameIndex
    uint32_t ring = 0;
    float previous_jitter[2] = {};
};
State g;

constexpr VkDeviceSize kLutOffset = kRing * kCbBlocks * kCbSlot;

void say(const char* what, VkResult r) {
    qilin::rt::log("FSR 3: %s failed (VkResult %d)", what, int(r));
}

uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < g.memory.memoryTypeCount; ++i)
        if ((allowed & (1u << i)) && (g.memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (uint32_t i = 0; i < g.memory.memoryTypeCount; ++i)
        if (allowed & (1u << i)) return i;
    return 0;
}

// lanczos2, as the SDK fills FSR3UPSCALER_LanczosLutData with.
float lanczos2(float x) {
    constexpr float pi = 3.141592653589793f;
    return std::fabs(x) < 1e-6f ? 1.0f : (std::sin(pi * x) / (pi * x)) * (std::sin(0.5f * pi * x) / (0.5f * pi * x));
}

float halton(int32_t index, int32_t base) {
    float f = 1.0f, result = 0.0f;
    for (int32_t i = index; i > 0;) {
        f /= float(base);
        result += f * float(i % base);
        i = int32_t(std::floor(float(i) / float(base)));
    }
    return result;
}

void destroy(Images& im) {
    for (Image& r : im.res) {
        for (VkImageView v : r.level)
            if (v) vkDestroyImageView(g.dev.device, v, nullptr);
        if (r.view) vkDestroyImageView(g.dev.device, r.view, nullptr);
        if (r.image) vkDestroyImage(g.dev.device, r.image, nullptr);
        r = Image{};
    }
    im.memory.free(g.dev.device);
}

bool make_image(Image& r, const ResDesc& d, uint32_t w, uint32_t h) {
    r.width = std::max(w, 1u);
    r.height = std::max(h, 1u);
    // A whole chain (the SDK's mipCount 0).
    r.levels = d.mips ? 1 + uint32_t(std::floor(std::log2(float(std::max(r.width, r.height))))) : 1;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = d.format;
    ci.extent = {r.width, r.height, 1};
    ci.mipLevels = r.levels;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d.size != Size::Lut) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const VkResult res = vkCreateImage(g.dev.device, &ci, nullptr, &r.image);
    if (res != VK_SUCCESS) return say("vkCreateImage", res), false;
    return true;
}

// Its views, once it has its memory.
bool make_views(Image& r, const ResDesc& d) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = r.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = d.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, r.levels, 0, 1};
    VkResult res = vkCreateImageView(g.dev.device, &vi, nullptr, &r.view);
    if (res != VK_SUCCESS) return say("vkCreateImageView", res), false;
    if (d.mips) {
        for (uint32_t i = 0; i < kSpdViews && i < r.levels; ++i) {
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1};
            res = vkCreateImageView(g.dev.device, &vi, nullptr, &r.level[i]);
            if (res != VK_SUCCESS) return say("vkCreateImageView", res), false;
        }
    }
    return true;
}

bool make_images(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) {
    Images& im = g.images;
    im.render_w = render_w, im.render_h = render_h, im.out_w = out_w, im.out_h = out_h;
    for (uint32_t i = 0; i < kResCount; ++i) {
        uint32_t w = 1, h = 1;
        switch (kRes[i].size) {
            case Size::Render: w = render_w, h = render_h; break;
            case Size::HalfRender: w = render_w / 2, h = render_h / 2; break;
            case Size::Upscale: w = out_w, h = out_h; break;
            case Size::One: break;
            case Size::Lut: w = kLutWidth; break;
        }
        if (!make_image(im.res[i], kRes[i], w, h)) {
            destroy(im);
            return false;
        }
    }
    std::array<VkImage, kResCount> all;
    for (uint32_t i = 0; i < kResCount; ++i) all[i] = im.res[i].image;
    if (const VkResult r = im.memory.bind(g.dev.device, g.memory, all); r != VK_SUCCESS) {
        say("the images' memory", r);
        destroy(im);
        return false;
    }
    for (uint32_t i = 0; i < kResCount; ++i)
        if (!make_views(im.res[i], kRes[i])) {
            destroy(im);
            return false;
        }
    ++g.images_made;
    im.fresh = true;
    return true;
}

VkSampler make_sampler(VkFilter filter) {
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = filter;
    si.mipmapMode = filter == VK_FILTER_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler s = VK_NULL_HANDLE;
    const VkResult r = vkCreateSampler(g.dev.device, &si, nullptr, &s);
    if (r != VK_SUCCESS) say("vkCreateSampler", r);
    return s;
}

// The samplers, the host buffer (constants and the Lanczos table), made once. A failure part way frees what was made: the
// buffer left behind was taken as made by the next frame, which wrote the constants through a null mapping; and the
// samplers were made again (the first ones leaked) at every try.
bool make_shared() {
    if (g.host_data) return true;
    const auto fail = [](const char* call, VkResult r) {
        if (call) say(call, r);
        if (g.host) vkDestroyBuffer(g.dev.device, g.host, nullptr);
        if (g.host_memory) vkFreeMemory(g.dev.device, g.host_memory, nullptr);
        if (g.point) vkDestroySampler(g.dev.device, g.point, nullptr);
        if (g.linear) vkDestroySampler(g.dev.device, g.linear, nullptr);
        g.host = VK_NULL_HANDLE, g.host_memory = VK_NULL_HANDLE, g.point = VK_NULL_HANDLE, g.linear = VK_NULL_HANDLE;
        return false;
    };
    g.point = make_sampler(VK_FILTER_NEAREST);
    g.linear = make_sampler(VK_FILTER_LINEAR);
    if (!g.point || !g.linear) return fail(nullptr, VK_SUCCESS);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = kLutOffset + kLutWidth * sizeof(int16_t);
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkResult r = vkCreateBuffer(g.dev.device, &bi, nullptr, &g.host);
    if (r != VK_SUCCESS) return g.host = VK_NULL_HANDLE, fail("vkCreateBuffer", r);
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g.dev.device, g.host, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    r = vkAllocateMemory(g.dev.device, &alloc, nullptr, &g.host_memory);
    if (r != VK_SUCCESS) return g.host_memory = VK_NULL_HANDLE, fail("vkAllocateMemory", r);
    r = vkBindBufferMemory(g.dev.device, g.host, g.host_memory, 0);
    if (r != VK_SUCCESS) return fail("vkBindBufferMemory", r);
    void* p = nullptr;
    r = vkMapMemory(g.dev.device, g.host_memory, 0, VK_WHOLE_SIZE, 0, &p);
    if (r != VK_SUCCESS || !p) return fail("vkMapMemory", r);
    g.host_data = static_cast<uint8_t*>(p);
    std::memset(g.host_data, 0, size_t(bi.size));
    int16_t lut[kLutWidth];
    for (uint32_t i = 0; i < kLutWidth; ++i) lut[i] = int16_t(std::round(lanczos2(2.0f * float(i) / float(kLutWidth - 1)) * 32767.0f));
    std::memcpy(g.host_data + kLutOffset, lut, sizeof lut);
    return true;
}

// The pipelines a frame runs, those not made yet: the accumulation is one of two, with sharpening after it or without, and
// both were made at the start (the largest shader of all, for nothing).
bool compile_variant(Variant& v, bool hdr, bool sharpen) {
    std::vector<fsr3::PassToCompile> wanted;
    std::vector<VkPipeline*> into;
    for (uint32_t p = 0; p < kPassCount; ++p) {
        if (v.passes[p].pipeline || p == (sharpen ? kAccumulate : kAccumulateSharpen) || (p == kRcas && !sharpen)) continue;
        wanted.push_back({kPasses[hdr][p].code, v.passes[p].layout});
        into.push_back(&v.passes[p].pipeline);
    }
    if (wanted.empty()) return true;
    fsr3::compile_passes(g.dev.device, g.dev.cache, wanted);
    bool all = true;
    for (size_t i = 0; i < wanted.size(); ++i) {
        *into[i] = wanted[i].pipeline;
        if (wanted[i].result != VK_SUCCESS) say("a pass's pipeline", wanted[i].result), all = false;
    }
    return all;
}

// A variant's layouts and sets (its pipelines: compile_variant).
bool make_variant(bool hdr) {
    Variant& v = g.variants[hdr];
    if (v.made) return true;
    if (v.failed) return false;
    v.failed = true;  // until it's done
    uint32_t counts[4] = {};  // sampled, storage, uniform, sampler descriptors in a ring slot
    uint32_t sets = 0;
    for (uint32_t p = 0; p < kPassCount; ++p) {
        const PassCode& code = kPasses[hdr][p];
        Pipeline& pl = v.passes[p];
        std::vector<VkDescriptorSetLayoutBinding> by_set[kMaxSets];
        for (size_t i = 0; i < code.bindings.size(); ++i) {
            const Fsr3Binding& b = code.bindings[i];
            const std::string_view name = code.names[i];
            const Name* found = nullptr;
            for (const Name& n : kNames)
                if (n.name == name) found = &n;
            if (!found || b.set >= kMaxSets || descriptor_type(b.kind) == VK_DESCRIPTOR_TYPE_MAX_ENUM) {
                qilin::rt::log("FSR 3: a pass names %.*s, which isn't known", int(name.size()), name.data());
                return false;
            }
            pl.srcs.push_back(found->src);
            VkDescriptorSetLayoutBinding lb{};
            lb.binding = b.binding;
            lb.descriptorType = descriptor_type(b.kind);
            lb.descriptorCount = 1;
            lb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            if (lb.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) lb.pImmutableSamplers = found->src == PointClamp ? &g.point : &g.linear;
            by_set[b.set].push_back(lb);
            pl.set_count = std::max<uint32_t>(pl.set_count, b.set + 1u);
            switch (lb.descriptorType) {
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: ++counts[0]; break;
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: ++counts[1]; break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: ++counts[2]; break;
                default: ++counts[3]; break;
            }
        }
        for (uint32_t s = 0; s < pl.set_count; ++s) {
            VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sl.bindingCount = uint32_t(by_set[s].size());
            sl.pBindings = by_set[s].data();
            const VkResult r = vkCreateDescriptorSetLayout(g.dev.device, &sl, nullptr, &pl.set_layouts[s]);
            if (r != VK_SUCCESS) return say("vkCreateDescriptorSetLayout", r), false;
        }
        sets += pl.set_count;
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = pl.set_count;
        li.pSetLayouts = pl.set_layouts;
        const VkResult r = vkCreatePipelineLayout(g.dev.device, &li, nullptr, &pl.layout);
        if (r != VK_SUCCESS) return say("vkCreatePipelineLayout", r), false;
    }
    VkDescriptorPoolSize sizes[4];
    uint32_t n = 0;
    const VkDescriptorType types[4] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLER};
    for (uint32_t i = 0; i < 4; ++i)
        if (counts[i]) sizes[n++] = {types[i], counts[i] * kRing};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = sets * kRing;
    pi.poolSizeCount = n;
    pi.pPoolSizes = sizes;
    VkResult r = vkCreateDescriptorPool(g.dev.device, &pi, nullptr, &v.pool);
    if (r != VK_SUCCESS) return say("vkCreateDescriptorPool", r), false;
    for (Pipeline& pl : v.passes) {
        for (uint32_t k = 0; k < kRing; ++k) {
            if (!pl.set_count) continue;
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = v.pool;
            ai.descriptorSetCount = pl.set_count;
            ai.pSetLayouts = pl.set_layouts;
            r = vkAllocateDescriptorSets(g.dev.device, &ai, pl.sets[k]);
            if (r != VK_SUCCESS) return say("vkAllocateDescriptorSets", r), false;
        }
    }
    v.made = true;
    v.failed = false;
    return true;
}

void destroy_variant(Variant& v) {
    for (Pipeline& pl : v.passes) {
        if (pl.pipeline) vkDestroyPipeline(g.dev.device, pl.pipeline, nullptr);
        if (pl.layout) vkDestroyPipelineLayout(g.dev.device, pl.layout, nullptr);
        for (VkDescriptorSetLayout l : pl.set_layouts)
            if (l) vkDestroyDescriptorSetLayout(g.dev.device, l, nullptr);
        pl = Pipeline{};
    }
    if (v.pool) vkDestroyDescriptorPool(g.dev.device, v.pool, nullptr);
    v = Variant{};
}

// What this frame's bindings are (the srvResources/uavResources swaps).
struct Frame {
    const Fsr3UpscaleInput* in;
    bool odd;
    bool shading = false;  // for the shading change pyramid
};
VkImageView view(const Frame& f, Src s) {
    const Image* r = g.images.res;
    switch (s) {
        case InColor: return f.in->color;
        case InDepth: return f.in->depth;
        case InMotion: return f.in->motion;
        case Output: return f.in->output;
        case Exposure: return r[kDefaultExposure].view;
        case FrameInfo: return r[kFrameInfo].view;
        case Reactive: return r[kDefaultReactivity].view;
        case ReconstructedDepth: return r[kReconstructedDepth].view;
        case DilatedMotion: return r[kDilatedMotion].view;
        case DilatedDepth: return r[kDilatedDepth].view;
        case UpscaledRead: return r[f.odd ? kUpscaled2 : kUpscaled1].view;
        case UpscaledWrite: return r[f.odd ? kUpscaled1 : kUpscaled2].view;
        case AccumulationRead: return r[f.odd ? kAccumulation2 : kAccumulation1].view;
        case AccumulationWrite: return r[f.odd ? kAccumulation1 : kAccumulation2].view;
        case LumaHistoryRead: return r[f.odd ? kLumaHistory2 : kLumaHistory1].view;
        case LumaHistoryWrite: return r[f.odd ? kLumaHistory1 : kLumaHistory2].view;
        case LanczosLut: return r[kLanczosLut].view;
        case SpdMips: return r[kSpdMips].view;
        case SpdAtomic: return r[f.shading ? kSpdAtomicShading : kSpdAtomic].view;
        case DilatedReactive: return r[kDilatedReactive].view;
        case NewLocks: return r[kNewLocks].view;
        case Intermediate: return r[kIntermediate].view;
        case FarthestDepthMip1: return r[kFarthestDepthMip1].view;
        case ShadingChange: return r[kShadingChangeImage].view;
        case CurrentLuma: return r[f.odd ? kLuma2 : kLuma1].view;
        case PreviousLuma: return r[f.odd ? kLuma1 : kLuma2].view;
        default: break;
    }
    if (s >= SpdMip0 && s < SpdMip0 + kSpdViews) {
        // Past the chain's end, its last level (as the backend clamps).
        const Image& m = r[kSpdMips];
        return m.level[std::min<uint32_t>(s - SpdMip0, m.levels - 1)];
    }
    return r[kDummy].view;
}

// A barrier on every image at once: what came before (src) is done and its
// writes seen before what comes after (dst) starts.
void barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
             VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = src_stage;
    mb.srcAccessMask = src_access;
    mb.dstStageMask = dst_stage;
    mb.dstAccessMask = dst_access;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &di);
}
constexpr VkPipelineStageFlags2 kWork = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
constexpr VkAccessFlags2 kWorkWrites = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
constexpr VkAccessFlags2 kWorkAccess = kWorkWrites | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                       VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;

void clear(VkCommandBuffer cmd, const Image& r, float value0, float value1 = 0.0f) {
    // As the backend's clear: the floats' bits, which an R32_UINT image keeps.
    VkClearColorValue c{};
    c.float32[0] = value0, c.float32[1] = value1, c.float32[2] = 0.0f, c.float32[3] = 0.0f;
    if (value1 == 0.0f) c.float32[1] = c.float32[2] = c.float32[3] = value0;
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, r.levels, 0, 1};
    vkCmdClearColorImage(cmd, r.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
}

// New images: to GENERAL, the Lanczos table copied in, the defaults cleared.
void first_use(VkCommandBuffer cmd) {
    std::vector<VkImageMemoryBarrier2> to_general;
    for (const Image& r : g.images.res) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        b.dstStageMask = kWork;
        b.dstAccessMask = kWorkAccess;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = r.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, r.levels, 0, 1};
        to_general.push_back(b);
    }
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = uint32_t(to_general.size());
    di.pImageMemoryBarriers = to_general.data();
    vkCmdPipelineBarrier2(cmd, &di);
    VkBufferImageCopy copy{};
    copy.bufferOffset = kLutOffset;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {kLutWidth, 1, 1};
    vkCmdCopyBufferToImage(cmd, g.host, g.images.res[kLanczosLut].image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    clear(cmd, g.images.res[kDefaultReactivity], 0.0f);
    clear(cmd, g.images.res[kDefaultExposure], 0.0f);  // an exposure of 0 is read as 1
    clear(cmd, g.images.res[kDummy], 0.0f);
    g.images.fresh = false;
}

// setupDeviceDepthToViewSpaceDepthParams, for depth 0 at near and 1 at far
// with a far plane (neither inverted nor infinite).
void depth_params(const Fsr3UpscaleInput& in) {
    const float near_z = std::min(in.near_z, in.far_z), far_z = std::max(in.near_z, in.far_z);
    const float q = far_z / (near_z - far_z);
    g.constants.device_to_view_depth[0] = -1.0f * q;
    g.constants.device_to_view_depth[1] = q * near_z;
    const float aspect = float(in.render_w) / float(in.render_h);
    const float cot_half_fov_y = std::cos(0.5f * in.fov_y) / std::sin(0.5f * in.fov_y);
    g.constants.device_to_view_depth[2] = 1.0f / (cot_half_fov_y / aspect);
    g.constants.device_to_view_depth[3] = 1.0f / cot_half_fov_y;
}

}  // namespace

int32_t fsr3_upscale_phase_count(uint32_t render_w, uint32_t out_w) {
    // ffxFsr3UpscalerGetJitterPhaseCount
    return int32_t(8.0f * std::pow(float(out_w) / float(render_w), 2.0f));
}

void fsr3_upscale_jitter(int32_t index, int32_t phase_count, float* x, float* y) {
    // ffxFsr3UpscalerGetJitterOffset
    if (phase_count <= 0) phase_count = 1;
    *x = halton((index % phase_count) + 1, 2) - 0.5f;
    *y = halton((index % phase_count) + 1, 3) - 0.5f;
}

void fsr3_upscale_init(const Fsr3UpscaleDevice& device) {
    g.dev = device;
    g.available = -1;
    vkGetPhysicalDeviceMemoryProperties(device.gpu, &g.memory);
}

bool fsr3_upscale_available() {
    if (g.available >= 0) return g.available == 1;
    bool ok = g.dev.device && g.dev.storage_without_format;
    for (uint32_t i = 0; ok && i < kResCount; ++i) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(g.dev.gpu, kRes[i].format, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if (kRes[i].size != Size::Lut) need |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        if (kRes[i].format == VK_FORMAT_R32_UINT) need |= VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
        ok = (fp.optimalTilingFeatures & need) == need;
    }
    if (ok) {
        const fsr3::ComputeLimits has = fsr3::compute_limits(g.dev.gpu);
        for (const auto& passes : kPasses)
            for (const PassCode& p : passes) {
                const auto images = std::ranges::count_if(p.bindings, [](const Fsr3Binding& b) { return b.kind == fsr3::FSR3_STORAGE_IMAGE; });
                const std::string lacks = fsr3::compute_lacks(p.code, static_cast<uint32_t>(images), has.limits, has.subgroup);
                if (lacks.empty() || !ok) continue;
                ok = false;
                qilin::rt::log("FSR 3: this device has %s", lacks.c_str());
            }
    }
    g.available = ok ? 1 : 0;
    return ok;
}

bool fsr3_upscale_record(VkCommandBuffer cmd, const Fsr3UpscaleInput& in) {
    if (!fsr3_upscale_available() || !in.render_w || !in.render_h || !in.out_w || !in.out_h) return false;
    const bool sharpen = in.sharpness >= 0.0f;
    if (!make_shared() || !make_variant(in.hdr)) return false;
    if (!compile_variant(g.variants[in.hdr], in.hdr, sharpen)) {
        g.variants[in.hdr].made = false, g.variants[in.hdr].failed = true;  // (not tried again every frame)
        return false;
    }
    // Older images go once every frame that could use them is done.
    for (auto it = g.retired.begin(); it != g.retired.end();) {
        if (--it->first == 0) {
            destroy(it->second);
            it = g.retired.erase(it);
        } else {
            ++it;
        }
    }
    Images& im = g.images;
    if (!im.res[0].image || im.render_w != in.render_w || im.render_h != in.render_h || im.out_w != in.out_w || im.out_h != in.out_h) {
        if (im.res[0].image) g.retired.emplace_back(kRing, std::move(im));
        im = Images{};
        if (!make_images(in.render_w, in.render_h, in.out_w, in.out_h)) return false;
        // A new context: the SDK makes one for each size (its max sizes).
        g.constants = Constants{};
        g.constants.velocity_factor = 1.0f;
        g.constants.reactiveness_scale = 1.0f;
        g.constants.shading_change_scale = 1.0f;
        g.constants.accumulation_added_per_frame = 1.0f / 3.0f;
        g.constants.min_disocclusion_accumulation = -1.0f / 3.0f;
        g.first = true;
        g.frame = 0;
        g.previous_jitter[0] = g.previous_jitter[1] = 0.0f;
    }
    Variant& variant = g.variants[in.hdr];
    const Image* r = im.res;

    // Whatever wrote the inputs (and the last frame's passes) is done.
    barrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, kWork, kWorkAccess);
    if (im.fresh) first_use(cmd);

    const bool first = g.first;
    if (first) {
        clear(cmd, r[kAccumulation1], 0.0f);
        clear(cmd, r[kAccumulation2], 0.0f);
        clear(cmd, r[kLuma1], 0.0f);
        clear(cmd, r[kLuma2], 0.0f);
    }
    const bool odd = (g.frame & 1) != 0;
    const bool reset = in.reset || first;
    g.first = false;

    // The constants (fsr3upscalerDispatch).
    Constants& c = g.constants;
    c.previous_jitter[0] = c.jitter[0];
    c.previous_jitter[1] = c.jitter[1];
    c.jitter[0] = in.jitter_x;
    c.jitter[1] = in.jitter_y;
    c.previous_render_size[0] = c.render_size[0];
    c.previous_render_size[1] = c.render_size[1];
    c.render_size[0] = int32_t(in.render_w);
    c.render_size[1] = int32_t(in.render_h);
    c.max_render_size[0] = int32_t(im.render_w);
    c.max_render_size[1] = int32_t(im.render_h);
    c.max_upscale_size[0] = int32_t(im.out_w);
    c.max_upscale_size[1] = int32_t(im.out_h);
    const float aspect = float(in.render_w) / float(in.render_h);
    const float fov_x = std::atan(std::tan(in.fov_y / 2) * aspect) * 2;
    c.tan_half_fov = std::tan(fov_x * 0.5f);
    c.view_space_to_meters = 1.0f;
    depth_params(in);
    c.previous_upscale_size[0] = c.upscale_size[0];
    c.previous_upscale_size[1] = c.upscale_size[1];
    c.upscale_size[0] = int32_t(in.out_w);
    c.upscale_size[1] = int32_t(in.out_h);
    c.downscale_factor[0] = float(c.render_size[0]) / float(c.upscale_size[0]);
    c.downscale_factor[1] = float(c.render_size[1]) / float(c.upscale_size[1]);
    c.delta_pre_exposure = 1.0f;  // no pre-exposure
    // Motion in render pixels (the scale is 1, 1): to UV.
    c.motion_vector_scale[0] = 1.0f / float(c.render_size[0]);
    c.motion_vector_scale[1] = 1.0f / float(c.render_size[1]);
    c.motion_vector_jitter_cancellation[0] = c.motion_vector_jitter_cancellation[1] = 0.0f;  // motion has no jitter
    const int32_t phases = fsr3_upscale_phase_count(in.render_w, uint32_t(c.upscale_size[0]));
    if (reset || c.jitter_phase_count == 0) {
        c.jitter_phase_count = float(phases);
    } else {
        // Toward a new scale's count one a frame.
        const int32_t delta = int32_t(float(phases) - c.jitter_phase_count);
        if (delta > 0) c.jitter_phase_count += 1.0f;
        else if (delta < 0) c.jitter_phase_count -= 1.0f;
    }
    c.delta_time = std::clamp(in.dt_ms / 1000.0f, 0.0f, 1.0f);
    c.frame_index = reset ? 0.0f : c.frame_index + 1.0f;

    constexpr uint32_t kRegion = 8;  // threadGroupWorkRegionDim
    const uint32_t src_x = (in.render_w + kRegion - 1) / kRegion, src_y = (in.render_h + kRegion - 1) / kRegion;
    const uint32_t dst_x = (in.out_w + kRegion - 1) / kRegion, dst_y = (in.out_h + kRegion - 1) / kRegion;
    const uint32_t shading_x = (uint32_t(float(in.render_w) * 0.5f) + kRegion - 1) / kRegion;
    const uint32_t shading_y = (uint32_t(float(in.render_h) * 0.5f) + kRegion - 1) / kRegion;

    if (reset) {
        // (Each image once: nothing orders two clears of one but a barrier. The first frame's are above.)
        if (!first) clear(cmd, r[odd ? kAccumulation2 : kAccumulation1], 0.0f);
        // Its first six levels are written whole each frame (the shading change pyramid), and the others by nothing: cleared
        // here, not every frame.
        clear(cmd, r[kSpdMips], 0.0f);
        clear(cmd, r[kFrameInfo], -1.0f, 1.0f);
    }
    clear(cmd, r[kReconstructedDepth], 1.0f);  // the farthest depth, as float bits
    clear(cmd, r[kSpdAtomic], 0.0f);
    clear(cmd, r[kSpdAtomicShading], 0.0f);

    // ffxSpdSetup over the render size, every level to 12.
    SpdConstants spd{};
    const uint32_t spd_x = (in.render_w - 1) / 64 + 1, spd_y = (in.render_h - 1) / 64 + 1;
    spd.work_groups = spd_x * spd_y;
    spd.mips = uint32_t(std::min(std::floor(std::log2(float(std::max(in.render_w, in.render_h)))), 12.0f));
    spd.work_group_offset[0] = spd.work_group_offset[1] = 0;
    spd.render_size[0] = in.render_w;
    spd.render_size[1] = in.render_h;
    uint32_t rcas[16] = {};
    if (sharpen) qilin::host::fsr::rcas_constants(in.sharpness, rcas);  // FsrRcasCon at (1 - sharpness) x 2 stops, as the SDK

    uint8_t* blocks = g.host_data + VkDeviceSize(g.ring) * kCbBlocks * kCbSlot;
    std::memcpy(blocks, &c, sizeof c);
    std::memcpy(blocks + kCbSlot, &spd, sizeof spd);
    std::memcpy(blocks + 2 * kCbSlot, rcas, 4 * sizeof(uint32_t));
    const VkDeviceSize block_offset = VkDeviceSize(g.ring) * kCbBlocks * kCbSlot;

    barrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kWork, kWorkAccess);

    // The sets: all of a ring slot's bindings where its images or the frame's parity changed since it was last used, or else
    // only the caller's images (whose views can be made again meanwhile, a new one with an old one's handle).
    const uint64_t writing_for = g.images_made * 2 + odd;
    const bool whole = std::exchange(variant.written[g.ring], writing_for) != writing_for;
    {
        std::array<VkWriteDescriptorSet, 32> writes;
        std::array<VkDescriptorImageInfo, 32> images;
        std::array<VkDescriptorBufferInfo, 32> buffers;
        uint32_t n = 0;
        const auto flush = [&] {
            if (n) vkUpdateDescriptorSets(g.dev.device, n, writes.data(), 0, nullptr);
            n = 0;
        };
        for (uint32_t p = 0; p < kPassCount; ++p) {
            const Pipeline& pl = variant.passes[p];
            const PassCode& code = kPasses[in.hdr][p];
            const Frame f{&in, odd, p == kShadingChangePyramid};
            for (size_t b = 0; b < code.bindings.size(); ++b) {
                const Src s = pl.srcs[b];
                const bool callers = s == InColor || s == InDepth || s == InMotion || s == Output;
                const VkDescriptorType type = descriptor_type(code.bindings[b].kind);
                if (type == VK_DESCRIPTOR_TYPE_SAMPLER || (!whole && !callers)) continue;  // (the samplers: immutable)
                if (n == writes.size()) flush();
                VkWriteDescriptorSet& w = writes[n];
                w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = pl.sets[g.ring][code.bindings[b].set];
                w.dstBinding = code.bindings[b].binding;
                w.descriptorCount = 1;
                w.descriptorType = type;
                if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                    const VkDeviceSize block = s == CbSpd ? 1 : s == CbRcas ? 2 : 0;
                    buffers[n] = {g.host, block_offset + block * kCbSlot, kCbSlot};
                    w.pBufferInfo = &buffers[n];
                } else {
                    images[n] = {VK_NULL_HANDLE, view(f, s), VK_IMAGE_LAYOUT_GENERAL};
                    w.pImageInfo = &images[n];
                }
                ++n;
            }
        }
        flush();
    }
    struct Run {
        Pass pass;
        uint32_t x, y;
    };
    Run runs[8];
    uint32_t count = 0;
    runs[count++] = {kPrepareInputs, src_x, src_y};
    runs[count++] = {kLumaPyramid, spd_x, spd_y};
    runs[count++] = {kShadingChangePyramid, spd_x, spd_y};
    runs[count++] = {kShadingChange, shading_x, shading_y};
    runs[count++] = {kPrepareReactivity, src_x, src_y};
    runs[count++] = {kLumaInstability, src_x, src_y};
    runs[count++] = {sharpen ? kAccumulateSharpen : kAccumulate, dst_x, dst_y};
    if (sharpen) runs[count++] = {kRcas, (in.out_w + 15) / 16, (in.out_h + 15) / 16};

    for (uint32_t i = 0; i < count; ++i) {
        const Pipeline& pl = variant.passes[runs[i].pass];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl.pipeline);
        if (pl.set_count)
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl.layout, 0, pl.set_count, pl.sets[g.ring], 0, nullptr);
        vkCmdDispatch(cmd, runs[i].x, runs[i].y, 1);
        // Each pass reads what the one before wrote; but the two pyramids have nothing of each other's.
        if (i + 1 < count && runs[i].pass != kLumaPyramid)
            barrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kWork, kWorkAccess);
    }
    // The output, and the history, for whatever comes next.
    barrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);

    g.frame = (g.frame + 1) % 16;  // FSR3UPSCALER_MAX_QUEUED_FRAMES
    g.ring = (g.ring + 1) % kRing;
    return true;
}

void fsr3_upscale_release() {
    if (!g.dev.device) return;
    for (auto& r : g.retired) destroy(r.second);
    g.retired.clear();
    destroy(g.images);
    g.images = Images{};
    g.first = true;
}

void fsr3_upscale_shutdown() {
    if (!g.dev.device) return;
    fsr3_upscale_release();
    for (Variant& v : g.variants) destroy_variant(v);
    if (g.host) vkDestroyBuffer(g.dev.device, g.host, nullptr);
    if (g.host_memory) vkFreeMemory(g.dev.device, g.host_memory, nullptr);
    if (g.point) vkDestroySampler(g.dev.device, g.point, nullptr);
    if (g.linear) vkDestroySampler(g.dev.device, g.linear, nullptr);
    g = State{};
}

}  // namespace rr7
