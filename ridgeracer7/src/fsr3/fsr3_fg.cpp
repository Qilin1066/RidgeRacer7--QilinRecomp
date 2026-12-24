// FSR 3 frame generation (fsr3_fg.hpp): AMD's host logic from the FidelityFX
// SDK v2.4.0 (MIT, its licence: third_party.txt), framegeneration/fsr3/internal/
// ffx_opticalflow.cpp and ffx_frameinterpolation.cpp, with the parts of
// backend/vk/ffx_vk.cpp they lean on (resources, clears, copies, samplers)
// done here on plain Vulkan: the same resources, constants, pass order and
// dispatch sizes. The SDK's swapchain and frame pacing aren't ported.
//
// Every internal image stays in GENERAL, and a global memory barrier between
// each pair of steps stands in for the SDK's per-resource transitions. The
// passes bind by the names the shaders declare (fsr3_<pass>_names), looked
// up in the same tables of names the SDK keeps (its srv and uav bindings),
// one pair for the optical flow and one for the interpolation, as the two
// use some names (r_optical_flow) for different images.
#include "fsr3_fg.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "device_rules.hpp"
#include "fsr3_spirv_types.hpp"
#include "qilin/rt/report.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace rr7 {
namespace fsr3 {
#include "fsr3_fg_spirv.inc"
}  // namespace fsr3

namespace {

using namespace fsr3;  // the binding kinds

// ---- The passes

struct PassCode {
    const uint32_t* code;
    size_t bytes;
    const Fsr3Binding* bindings;
    const char* const* names;
    uint32_t count;
};

#define FSR3_FG_PASS(p)                                                                                                \
    PassCode {                                                                                                         \
        fsr3::fsr3_##p, sizeof fsr3::fsr3_##p, fsr3::fsr3_##p##_bindings,                   \
            fsr3::fsr3_##p##_names, uint32_t(std::size(fsr3::fsr3_##p##_bindings))                   \
    }

enum PassId : uint32_t {
    // Optical flow (ffx_opticalflow.cpp's pipelines).
    kOfPrepareLuma,
    kOfInputPyramid,
    kOfScdHistogram,
    kOfScdDivergence,
    kOfSearch,
    kOfFilter,
    kOfScale,
    // Frame interpolation (ffx_frameinterpolation.cpp's).
    kFiReconstructAndDilate,
    kFiSetup,
    kFiReconstructPreviousDepth,
    kFiGameMotionVectorField,
    kFiGameVectorFieldInpaintingPyramid,
    kFiOpticalFlowVectorField,
    kFiDisocclusionMask,
    kFiInterpolate,
    kFiInpaintingPyramid,
    kFiInpainting,
    kPassCount
};

const PassCode kPasses[kPassCount] = {
    FSR3_FG_PASS(of_prepare_luma),
    FSR3_FG_PASS(of_compute_luminance_pyramid),
    FSR3_FG_PASS(of_generate_scd_histogram),
    FSR3_FG_PASS(of_compute_scd_divergence),
    FSR3_FG_PASS(of_compute_optical_flow),
    FSR3_FG_PASS(of_filter_optical_flow),
    FSR3_FG_PASS(of_scale_optical_flow),
    FSR3_FG_PASS(fi_reconstruct_and_dilate),
    FSR3_FG_PASS(fi_setup),
    FSR3_FG_PASS(fi_reconstruct_previous_depth),
    FSR3_FG_PASS(fi_game_motion_vector_field),
    FSR3_FG_PASS(fi_game_vector_field_inpainting_pyramid),
    FSR3_FG_PASS(fi_optical_flow_vector_field),
    FSR3_FG_PASS(fi_disocclusion_mask),
    FSR3_FG_PASS(fi_interpolation),
    FSR3_FG_PASS(fi_inpainting_pyramid),
    FSR3_FG_PASS(fi_inpainting),
};

#undef FSR3_FG_PASS

constexpr const char* kEntry = "CS";  // the SDK's passes' entry point

// ---- Constants, laid out as the SDK's (its cbuffers take them as they are)

constexpr uint32_t kOfLevels = 7;          // OpticalFlowMaxPyramidLevels
constexpr uint32_t kHistogramBins = 256;
constexpr uint32_t kHistogramsPerDim = 3;
constexpr uint32_t kHistogramShifts = 3;
constexpr uint32_t kOfBlock = 8;           // opticalFlowBlockSize
constexpr uint32_t kOfQueuedFrames = 16;   // FFX_OPTICALFLOW_MAX_QUEUED_FRAMES

struct OfConstants {  // cbOF
    int32_t inputLumaResolution[2];
    uint32_t opticalFlowPyramidLevel;
    uint32_t opticalFlowPyramidLevelCount;
    int32_t frameIndex;
    uint32_t backbufferTransferFunction;
    float minMaxLuminance[2];
};
static_assert(sizeof(OfConstants) == 32);

struct OfSpdConstants {  // cbOF_SPD
    uint32_t mips;
    uint32_t numworkGroups;
    uint32_t workGroupOffset[2];
    uint32_t numworkGroupsOpticalFlowInputPyramid;
    uint32_t pad[3];
};
static_assert(sizeof(OfSpdConstants) == 32);

struct FiConstants {  // cbFI
    int32_t renderSize[2];
    int32_t displaySize[2];
    float displaySizeRcp[2];
    float cameraNear;
    float cameraFar;
    int32_t colorRectSize[2];
    int32_t Mode;
    int32_t Reset;
    float deviceToViewDepth[4];
    float deltaTime;
    int32_t HUDLessAttachedFactor;
    int32_t distortionFieldSize[2];
    float opticalFlowScale[2];
    int32_t opticalFlowBlockSize;
    uint32_t dispatchFlags;
    int32_t maxRenderSize[2];
    int32_t opticalFlowHalfResMode;
    int32_t numInstances;
    int32_t interpolationRectBase[2];
    int32_t interpolationRectSize[2];
    float debugBarColor[3];
    uint32_t backBufferTransferFunction;
    float minMaxLuminance[2];
    float fTanHalfFOV;
    float _pad1;
    float jitter[2];
    float motionVectorScale[2];
    int32_t colorRectBase[2];
    int32_t _pad2[2];
};
static_assert(sizeof(FiConstants) == 192);

struct PyramidConstants {  // cbInpaintingPyramid
    uint32_t mips;
    uint32_t numworkGroups;
    uint32_t workGroupOffset[2];
};

// ffxSpdSetup: thread groups over a w x h rectangle at the origin, and the
// mips (computed from the size where mips < 0).
struct Spd {
    uint32_t groups_x, groups_y, groups, mips, offset_x, offset_y;
};
Spd spd_setup(uint32_t w, uint32_t h, int32_t mips) {
    Spd s{};
    s.groups_x = (w - 1) / 64 + 1;
    s.groups_y = (h - 1) / 64 + 1;
    s.groups = s.groups_x * s.groups_y;
    s.mips = mips >= 0 ? uint32_t(mips) : uint32_t(std::min(std::floor(std::log2(float(std::max(w, h)))), 12.0f));
    return s;
}

// ---- Resources

enum ImageId : uint32_t {
    // Optical flow: two luma pyramids and two flow pyramids, swapped each frame.
    kOfInput1 = 0,
    kOfInput2 = kOfInput1 + kOfLevels,
    kOfFlow1 = kOfInput2 + kOfLevels,
    kOfFlow2 = kOfFlow1 + kOfLevels,
    kScdHistogram = kOfFlow2 + kOfLevels,
    kScdPreviousHistogram,
    kScdTemp,
    kOfVector,  // shared with the interpolation (the SDK's FSR3 shared resources)
    kOfScd,
    // Frame interpolation.
    kReconstructedDepthInterpolated,
    kGameMotionVectorFieldX,
    kGameMotionVectorFieldY,
    kInpaintingPyramid,
    kOfMotionVectorFieldX,
    kOfMotionVectorFieldY,
    kPreviousInterpolationSource,
    kInpaintingMask,
    kDisocclusionMask,
    kDefaultDistortionField,
    kDilatedDepth,
    kDilatedMotionVectors,
    kReconstructedPreviousDepth,
    kImageCount
};

constexpr uint32_t kPyramidUavs = 13;  // rw_inpainting_pyramid0-12

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;                  // every mip
    std::array<VkImageView, kPyramidUavs> mips{};       // one mip each (the pyramid only)
    uint32_t levels = 1;
};

struct Pass {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

// A frame slot's descriptor pool and constant buffer ring, both reset when
// the slot is recorded again.
struct Slot {
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer ubo = VK_NULL_HANDLE;
    VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    VkDeviceSize used = 0;
};

constexpr VkDeviceSize kUboBytes = 64 << 10;
constexpr uint32_t kSetsPerSlot = 64;

// Where each name points for the next dispatch: the SDK's srv and uav
// binding tables, for one effect.
struct Bindings {
    std::unordered_map<std::string_view, VkImageView> srv, uav;
    // Its constant buffers, by name, as staged at each dispatch.
    std::unordered_map<std::string_view, std::pair<const void*, uint32_t>> cb;
};

struct Context {
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    VkDeviceSize ubo_align = 256;
    bool ready = false;

    VkSampler point = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
    Pass passes[kPassCount];
    std::vector<Slot> slots;

    // Images, for this size.
    Image images[kImageCount];
    VkBuffer counters = VK_NULL_HANDLE;  // FI_Counters: the SPD passes' atomic counter
    VkDeviceMemory counters_memory = VK_NULL_HANDLE;
    Image dummy;                         // 1x1 R32_UINT, for a name nothing is bound to
    uint32_t w = 0, h = 0, render_w = 0, render_h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    bool fresh = true;                   // images just made: cleared at the next record

    // Optical flow state (FfxOpticalflowContext_Private).
    OfConstants of{};
    OfSpdConstants of_spd{};
    bool of_first = true;
    uint32_t of_resource_frame = 0;
    Bindings of_bind;

    // Frame interpolation state (FfxFrameInterpolationContext_Private).
    FiConstants fi{};
    PyramidConstants pyramid{};
    uint64_t dispatch_count = 0;
    uint64_t previous_frame_id = 0;
    Bindings fi_bind;

    // The recording under way.
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    Slot* slot = nullptr;
    bool failed = false;
} g;

bool ok(VkResult r, const char* what, std::string* why = nullptr) {
    if (r == VK_SUCCESS) return true;
    if (why) *why = std::string(what) + " failed (" + std::to_string(int(r)) + ")";
    else qilin::rt::log("FSR 3 frame generation: %s failed (%d)", what, int(r));
    return false;
}

uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < g.memory.memoryTypeCount; ++i)
        if ((allowed & (1u << i)) && (g.memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (uint32_t i = 0; i < g.memory.memoryTypeCount; ++i)
        if (allowed & (1u << i)) return i;
    return 0;
}

VkDescriptorType descriptor_type(uint8_t kind) {
    switch (kind) {
        case FSR3_SAMPLED: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case FSR3_STORAGE_IMAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case FSR3_UNIFORM: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case FSR3_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;
        default: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;  // FSR3_STORAGE_BUFFER (r_counters, rw_counters)
    }
}

// The formats the internal images have, each to be sampled and stored to.
constexpr VkFormat kFormats[] = {VK_FORMAT_R8_UINT,        VK_FORMAT_R16G16_SINT,  VK_FORMAT_R32_UINT,
                                 VK_FORMAT_R32_SFLOAT,     VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                 VK_FORMAT_R8_UNORM,       VK_FORMAT_R8G8_UNORM};

bool usable(VkFormat f, VkFormatFeatureFlags wanted) {
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(g.gpu, f, &p);
    return (p.optimalTilingFeatures & wanted) == wanted;
}

bool make_pass(PassId id, std::string* why) {
    const PassCode& c = kPasses[id];
    Pass& p = g.passes[id];
    std::vector<VkDescriptorSetLayoutBinding> b(c.count);
    for (uint32_t i = 0; i < c.count; ++i) {
        if (c.bindings[i].set != 0) {
            if (why) *why = std::string("pass binding ") + c.names[i] + " isn't in set 0";
            return false;
        }
        b[i] = {};
        b[i].binding = c.bindings[i].binding;
        b[i].descriptorType = descriptor_type(c.bindings[i].kind);
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = c.count;
    sl.pBindings = b.data();
    if (!ok(vkCreateDescriptorSetLayout(g.device, &sl, nullptr, &p.set_layout), "vkCreateDescriptorSetLayout", why))
        return false;
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &p.set_layout;
    if (!ok(vkCreatePipelineLayout(g.device, &pl, nullptr, &p.layout), "vkCreatePipelineLayout", why)) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = c.bytes;
    mi.pCode = c.code;
    VkShaderModule module = VK_NULL_HANDLE;
    if (!ok(vkCreateShaderModule(g.device, &mi, nullptr, &module), "vkCreateShaderModule", why)) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = kEntry;
    ci.layout = p.layout;
    const VkResult r = vkCreateComputePipelines(g.device, g.cache, 1, &ci, nullptr, &p.pipeline);
    vkDestroyShaderModule(g.device, module, nullptr);
    return ok(r, "vkCreateComputePipelines", why);
}

void drop_image(Image& im) {
    // Each mip's view once: those past the last mip repeat the last one's.
    for (uint32_t m = 0; m < kPyramidUavs; ++m)
        if (im.mips[m] && im.mips[m] != im.view && (m == 0 || im.mips[m] != im.mips[m - 1]))
            vkDestroyImageView(g.device, im.mips[m], nullptr);
    if (im.view) vkDestroyImageView(g.device, im.view, nullptr);
    if (im.image) vkDestroyImage(g.device, im.image, nullptr);
    if (im.memory) vkFreeMemory(g.device, im.memory, nullptr);
    im = Image{};
}

bool make_image(Image& im, VkFormat format, uint32_t w, uint32_t h, uint32_t levels, VkImageUsageFlags usage) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {std::max(w, 1u), std::max(h, 1u), 1};
    info.mipLevels = levels;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ok(vkCreateImage(g.device, &info, nullptr, &im.image), "vkCreateImage")) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g.device, im.image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!ok(vkAllocateMemory(g.device, &alloc, nullptr, &im.memory), "vkAllocateMemory")) return false;
    if (!ok(vkBindImageMemory(g.device, im.image, im.memory, 0), "vkBindImageMemory")) return false;
    im.levels = levels;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = im.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
    if (!ok(vkCreateImageView(g.device, &view, nullptr, &im.view), "vkCreateImageView")) return false;
    if (levels == 1) {
        im.mips.fill(im.view);
        return true;
    }
    // A storage view per mip; past the last, the last (the SDK's SPD writes
    // only `mips` of them).
    for (uint32_t m = 0; m < kPyramidUavs; ++m) {
        if (m >= levels) {
            im.mips[m] = im.mips[levels - 1];
            continue;
        }
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m, 1, 0, 1};
        if (!ok(vkCreateImageView(g.device, &view, nullptr, &im.mips[m]), "vkCreateImageView")) return false;
    }
    return true;
}

void drop_images() {
    for (Image& im : g.images) drop_image(im);
    drop_image(g.dummy);
    if (g.counters) vkDestroyBuffer(g.device, g.counters, nullptr);
    if (g.counters_memory) vkFreeMemory(g.device, g.counters_memory, nullptr);
    g.counters = VK_NULL_HANDLE;
    g.counters_memory = VK_NULL_HANDLE;
    g.w = g.h = g.render_w = g.render_h = 0;
    g.fmt = VK_FORMAT_UNDEFINED;
}

uint32_t half_up(uint32_t v) { return (v + 1) / 2; }

// getInternalResourceDescriptions and getSharedResourceDescriptions, both
// effects', for a display of w x h and a render size of rw x rh.
bool make_images(uint32_t w, uint32_t h, uint32_t rw, uint32_t rh, VkFormat fmt) {
    drop_images();
    constexpr VkImageUsageFlags rw_use =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // Optical flow, at display size: luma pyramids (each level half the
    // one above, rounded down) and flow pyramids (an 8x8 block a vector,
    // each level half the one above, rounded up).
    uint32_t fw = (w + kOfBlock - 1) / kOfBlock, fh = (h + kOfBlock - 1) / kOfBlock;
    for (uint32_t l = 0; l < kOfLevels; ++l) {
        if (!make_image(g.images[kOfInput1 + l], VK_FORMAT_R8_UINT, w >> l, h >> l, 1, rw_use) ||
            !make_image(g.images[kOfInput2 + l], VK_FORMAT_R8_UINT, w >> l, h >> l, 1, rw_use) ||
            !make_image(g.images[kOfFlow1 + l], VK_FORMAT_R16G16_SINT, fw, fh, 1, rw_use) ||
            !make_image(g.images[kOfFlow2 + l], VK_FORMAT_R16G16_SINT, fw, fh, 1, rw_use))
            return false;
        fw = half_up(fw), fh = half_up(fh);
    }
    const uint32_t histogram_w = kHistogramBins * kHistogramsPerDim * kHistogramsPerDim;
    const uint32_t mips = 1 + uint32_t(std::floor(std::log2(float(std::max({w / 2, h / 2, 1u})))));
    struct {
        ImageId id;
        VkFormat format;
        uint32_t w, h, levels;
    } const list[] = {
        {kScdHistogram, VK_FORMAT_R32_UINT, histogram_w, 1, 1},
        {kScdPreviousHistogram, VK_FORMAT_R32_SFLOAT, histogram_w, 1, 1},
        {kScdTemp, VK_FORMAT_R32_UINT, 3, 1, 1},
        {kOfVector, VK_FORMAT_R16G16_SINT, (w + kOfBlock - 1) / kOfBlock, (h + kOfBlock - 1) / kOfBlock, 1},
        {kOfScd, VK_FORMAT_R32_UINT, 3, 1, 1},
        {kReconstructedDepthInterpolated, VK_FORMAT_R32_UINT, rw, rh, 1},
        {kGameMotionVectorFieldX, VK_FORMAT_R32_UINT, rw, rh, 1},
        {kGameMotionVectorFieldY, VK_FORMAT_R32_UINT, rw, rh, 1},
        {kInpaintingPyramid, VK_FORMAT_R16G16B16A16_SFLOAT, w / 2, h / 2, std::min(mips, kPyramidUavs)},
        {kOfMotionVectorFieldX, VK_FORMAT_R32_UINT, w / 8, h / 8, 1},
        {kOfMotionVectorFieldY, VK_FORMAT_R32_UINT, w / 8, h / 8, 1},
        {kPreviousInterpolationSource, fmt, w, h, 1},
        {kInpaintingMask, VK_FORMAT_R8_UNORM, w, h, 1},
        {kDisocclusionMask, VK_FORMAT_R8G8_UNORM, rw, rh, 1},
        {kDefaultDistortionField, VK_FORMAT_R8G8_UNORM, 1, 1, 1},
        {kDilatedDepth, VK_FORMAT_R32_SFLOAT, rw, rh, 1},
        {kDilatedMotionVectors, VK_FORMAT_R16G16_SFLOAT, rw, rh, 1},
        {kReconstructedPreviousDepth, VK_FORMAT_R32_UINT, rw, rh, 1},
    };
    for (const auto& d : list) {
        // The previous frame is a copy, only sampled.
        const VkImageUsageFlags use =
            d.id == kPreviousInterpolationSource ? VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT : rw_use;
        if (!make_image(g.images[d.id], d.format, d.w, d.h, d.levels, use)) return false;
    }
    if (!make_image(g.dummy, VK_FORMAT_R32_UINT, 1, 1, 1, rw_use)) return false;
    // FI_Counters: a buffer of two 32-bit counters.
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 8;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!ok(vkCreateBuffer(g.device, &bi, nullptr, &g.counters), "vkCreateBuffer")) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g.device, g.counters, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!ok(vkAllocateMemory(g.device, &alloc, nullptr, &g.counters_memory), "vkAllocateMemory")) return false;
    if (!ok(vkBindBufferMemory(g.device, g.counters, g.counters_memory, 0), "vkBindBufferMemory")) return false;
    g.w = w, g.h = h, g.render_w = rw, g.render_h = rh, g.fmt = fmt;
    g.fresh = true;
    return true;
}

// ---- Recording

// Everything before (compute, copies and clears, and the caller's work) is
// done and visible to what comes after.
void barrier(VkPipelineStageFlags2 src = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
             VkPipelineStageFlags2 dst = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = src;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = dst;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(g.cmd, &dep);
}

// FFX_GPU_JOB_CLEAR_FLOAT: the value's bits, whatever the format (as the
// SDK's backend does: 1.0f in an R32_UINT image is 0x3f800000).
void clear(ImageId id, float value) {
    const Image& im = g.images[id];
    VkClearColorValue c{};
    c.float32[0] = c.float32[1] = c.float32[2] = c.float32[3] = value;
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, im.levels, 0, 1};
    vkCmdClearColorImage(g.cmd, im.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
}

// Stages a constant buffer's bytes in the slot's ring.
VkDescriptorBufferInfo stage(const void* data, uint32_t bytes) {
    Slot& s = *g.slot;
    const VkDeviceSize at = (s.used + g.ubo_align - 1) / g.ubo_align * g.ubo_align;
    if (at + bytes > kUboBytes) {
        g.failed = true;
        return {s.ubo, 0, bytes};
    }
    std::memcpy(s.mapped + at, data, bytes);
    s.used = at + bytes;
    return {s.ubo, at, bytes};
}

// scheduleDispatch: binds each of the pass's names to what the effect's
// tables hold for it now, and dispatches.
void dispatch(PassId id, const Bindings& t, uint32_t x, uint32_t y, uint32_t z = 1) {
    if (g.failed) return;
    const PassCode& c = kPasses[id];
    const Pass& p = g.passes[id];
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g.slot->pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &p.set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!ok(vkAllocateDescriptorSets(g.device, &ai, &set), "vkAllocateDescriptorSets")) {
        g.failed = true;
        return;
    }
    std::vector<VkWriteDescriptorSet> w(c.count);
    std::vector<VkDescriptorImageInfo> images(c.count);
    std::vector<VkDescriptorBufferInfo> buffers(c.count);
    for (uint32_t i = 0; i < c.count; ++i) {
        const std::string_view name = c.names[i];
        const uint8_t kind = c.bindings[i].kind;
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = c.bindings[i].binding;
        w[i].descriptorCount = 1;
        w[i].descriptorType = descriptor_type(kind);
        if (kind == FSR3_UNIFORM) {
            const auto cb = t.cb.find(name);
            if (cb == t.cb.end()) {
                qilin::rt::log("FSR 3 frame generation: no constant buffer %s", c.names[i]);
                g.failed = true;
                return;
            }
            buffers[i] = stage(cb->second.first, cb->second.second);
            w[i].pBufferInfo = &buffers[i];
        } else if (kind == FSR3_SAMPLER) {
            images[i] = {name.find("Linear") != std::string_view::npos ? g.linear : g.point, VK_NULL_HANDLE,
                         VK_IMAGE_LAYOUT_UNDEFINED};
            w[i].pImageInfo = &images[i];
        } else if (kind == FSR3_SAMPLED || kind == FSR3_STORAGE_IMAGE) {
            const auto& table = kind == FSR3_SAMPLED ? t.srv : t.uav;
            const auto found = table.find(name);
            VkImageView v = found != table.end() ? found->second : VK_NULL_HANDLE;
            if (!v) v = g.dummy.view;  // a name the SDK leaves unbound too
            images[i] = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            w[i].pImageInfo = &images[i];
        } else {
            buffers[i] = {g.counters, 0, VK_WHOLE_SIZE};
            w[i].pBufferInfo = &buffers[i];
        }
    }
    vkUpdateDescriptorSets(g.device, c.count, w.data(), 0, nullptr);
    vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(g.cmd, std::max(x, 1u), std::max(y, 1u), std::max(z, 1u));
    barrier();
}

VkImageView view(ImageId id) { return g.images[id].view; }

// ffxOpticalflowContextDispatch's dispatch(): luma pyramids of this frame
// and the last, scene change detection, and a coarse to fine block search,
// filtered at each level and scaled to the next, into kOfVector and kOfScd.
void optical_flow(VkImageView color, bool reset) {
    Bindings& t = g.of_bind;
    t.srv["r_input_color"] = color;
    reset = reset || g.of_first;
    g.of_first = false;
    g.of.frameIndex = reset ? 0 : g.of.frameIndex + 1;
    if (reset) {
        clear(kScdTemp, 0), clear(kOfScd, 0), clear(kScdHistogram, 0), clear(kScdPreviousHistogram, 0);
        for (uint32_t l = 0; l < kOfLevels; ++l) clear(ImageId(kOfInput1 + l), 0), clear(ImageId(kOfInput2 + l), 0);
        barrier();
    }
    const Spd spd = spd_setup(g.w, g.h, 4);
    g.of_spd.numworkGroups = spd.groups;
    g.of_spd.mips = spd.mips;
    g.of_spd.workGroupOffset[0] = spd.offset_x;
    g.of_spd.workGroupOffset[1] = spd.offset_y;
    g.of_spd.numworkGroupsOpticalFlowInputPyramid = spd.groups;

    t.uav["rw_optical_flow_scd_histogram"] = view(kScdHistogram);
    t.uav["rw_optical_flow_scd_previous_histogram"] = view(kScdPreviousHistogram);
    t.uav["rw_optical_flow_scd_temp"] = view(kScdTemp);
    t.uav["rw_optical_flow_scd_output"] = view(kOfScd);
    const bool odd = g.of_resource_frame & 1;
    const uint32_t input = odd ? kOfInput2 : kOfInput1, previous_input = odd ? kOfInput1 : kOfInput2;
    const uint32_t flow = odd ? kOfFlow2 : kOfFlow1, previous_flow = odd ? kOfFlow1 : kOfFlow2;
    static constexpr const char* kLevelUavs[kOfLevels] = {
        "rw_optical_flow_input",         "rw_optical_flow_input_level_1", "rw_optical_flow_input_level_2",
        "rw_optical_flow_input_level_3", "rw_optical_flow_input_level_4", "rw_optical_flow_input_level_5",
        "rw_optical_flow_input_level_6"};
    for (uint32_t l = 0; l < kOfLevels; ++l) t.uav[kLevelUavs[l]] = view(ImageId(input + l));
    t.srv["r_optical_flow_input"] = view(ImageId(input));
    t.srv["r_optical_flow_previous_input"] = view(ImageId(previous_input));
    t.srv["r_optical_flow"] = view(ImageId(flow));
    t.uav["rw_optical_flow"] = view(ImageId(flow));
    t.srv["r_optical_flow_previous"] = view(ImageId(previous_flow));

    dispatch(kOfPrepareLuma, t, ((g.w + 1) / 2 + 15) / 16, ((g.h + 1) / 2 + 15) / 16);
    dispatch(kOfInputPyramid, t, spd.groups_x, spd.groups_y);
    const uint32_t strata_w = (g.w / 4) / kHistogramsPerDim;
    dispatch(kOfScdHistogram, t, (strata_w + 31) / 32, 16, kHistogramsPerDim * kHistogramsPerDim);
    dispatch(kOfScdDivergence, t, kHistogramsPerDim * kHistogramsPerDim, kHistogramShifts);

    uint32_t level_w[kOfLevels], level_h[kOfLevels];
    level_w[0] = (g.w + kOfBlock - 1) / kOfBlock, level_h[0] = (g.h + kOfBlock - 1) / kOfBlock;
    for (uint32_t l = 1; l < kOfLevels; ++l) level_w[l] = half_up(level_w[l - 1]), level_h[l] = half_up(level_h[l - 1]);
    for (int level = int(kOfLevels) - 1; level >= 0; --level) {
        const bool odd_level = level & 1;
        const uint32_t in_a = odd ? kOfInput2 : kOfInput1, in_b = odd ? kOfInput1 : kOfInput2;
        const uint32_t flow_a = odd != odd_level ? kOfFlow2 : kOfFlow1, flow_b = odd != odd_level ? kOfFlow1 : kOfFlow2;
        g.of.opticalFlowPyramidLevel = uint32_t(level);
        g.of.opticalFlowPyramidLevelCount = kOfLevels;
        t.srv["r_optical_flow_input"] = view(ImageId(in_a + level));
        t.srv["r_optical_flow_previous_input"] = view(ImageId(in_b + level));
        t.uav["rw_optical_flow"] = view(ImageId(flow_a + level));
        t.srv["r_optical_flow_previous"] = view(ImageId(flow_b + level));
        {
            const uint32_t luma_w = std::max(g.w >> level, 1u), luma_h = std::max(g.h >> level, 1u);
            constexpr uint32_t thread_pixels = 4, group_h = 16, group = 64;
            dispatch(kOfSearch, t, ((luma_w + thread_pixels - 1) / thread_pixels * group_h + group - 1) / group,
                     (luma_h + group_h - 1) / group_h);
        }
        t.srv["r_optical_flow_previous"] = view(ImageId(flow_a + level));
        t.uav["rw_optical_flow"] = level == 0 ? view(kOfVector) : view(ImageId(flow_b + level));
        dispatch(kOfFilter, t, (level_w[level] + 15) / 16, (level_h[level] + 3) / 4);
        if (level > 0) {
            t.srv["r_optical_flow"] = view(ImageId(flow_b + level));
            t.uav["rw_optical_flow_next_level"] = view(ImageId(flow_b + level - 1));
            dispatch(kOfScale, t, (level_w[level - 1] + 3) / 4, (level_h[level - 1] + 3) / 4);
        }
    }
    g.of_resource_frame = (g.of_resource_frame + 1) % kOfQueuedFrames;
}

// setupDeviceDepthToViewSpaceDepthParams, for depth 0 near, 1 far, not infinite.
void device_to_view_depth(float near_z, float far_z, float fov_y, uint32_t rw, uint32_t rh) {
    const float lo = std::min(near_z, far_z), hi = std::max(near_z, far_z);
    const float q = hi / (lo - hi);
    g.fi.deviceToViewDepth[0] = -1.0f * q;
    g.fi.deviceToViewDepth[1] = q * lo * 1.0f;  // viewSpaceToMetersFactor 1
    const float aspect = float(rw) / float(rh);
    const float cot_half = std::cos(0.5f * fov_y) / std::sin(0.5f * fov_y);
    g.fi.deviceToViewDepth[2] = 1.0f / (cot_half / aspect);
    g.fi.deviceToViewDepth[3] = 1.0f / cot_half;
}

// ffxFrameInterpolationPrepare: this frame's depth and motion, dilated, and
// the depth reconstructed for the frame before.
void prepare(const Fsr3FgInput& in) {
    Bindings& t = g.fi_bind;
    g.fi.renderSize[0] = int32_t(in.render_w);
    g.fi.renderSize[1] = int32_t(in.render_h);
    g.fi.jitter[0] = in.jitter_x;
    g.fi.jitter[1] = in.jitter_y;
    // Motion in render pixels: a scale of 1 over the render size (low
    // resolution motion vectors).
    g.fi.motionVectorScale[0] = 1.0f / float(in.render_w);
    g.fi.motionVectorScale[1] = 1.0f / float(in.render_h);
    t.srv["r_input_depth"] = in.depth;
    t.srv["r_input_motion_vectors"] = in.motion;
    clear(kReconstructedPreviousDepth, 1.0f);
    barrier();
    dispatch(kFiReconstructAndDilate, t, (in.render_w + 7) / 8, (in.render_h + 7) / 8);
}

// ffxFrameInterpolationDispatch: the frame between the last and this one.
void interpolate(const Fsr3FgInput& in, bool reset, bool hudless) {
    Bindings& t = g.fi_bind;
    g.fi.renderSize[0] = int32_t(in.render_w);
    g.fi.renderSize[1] = int32_t(in.render_h);
    g.fi.displaySize[0] = int32_t(in.w);
    g.fi.displaySize[1] = int32_t(in.h);
    g.fi.displaySizeRcp[0] = 1.0f / float(in.w);
    g.fi.displaySizeRcp[1] = 1.0f / float(in.h);
    g.fi.Mode = 0;
    g.fi.Reset = reset;
    g.fi.deltaTime = in.dt_ms;
    g.fi.HUDLessAttachedFactor = hudless;
    g.fi.opticalFlowScale[0] = 1.0f / float(in.w);
    g.fi.opticalFlowScale[1] = 1.0f / float(in.h);
    g.fi.opticalFlowBlockSize = int32_t(kOfBlock);
    g.fi.dispatchFlags = 0;
    g.fi.cameraNear = in.near_z;
    g.fi.cameraFar = in.far_z;
    g.fi.interpolationRectBase[0] = g.fi.interpolationRectBase[1] = 0;
    g.fi.interpolationRectSize[0] = g.fi.colorRectSize[0] = int32_t(in.w);
    g.fi.interpolationRectSize[1] = g.fi.colorRectSize[1] = int32_t(in.h);
    g.fi.colorRectBase[0] = g.fi.colorRectBase[1] = 0;
    g.fi.backBufferTransferFunction = 0;  // sRGB
    g.fi.minMaxLuminance[0] = g.fi.minMaxLuminance[1] = 0;
    const float aspect = float(in.render_w) / float(in.render_h);
    const float fov_x = std::atan(std::tan(in.fov_y / 2) * aspect) * 2;
    g.fi.fTanHalfFOV = std::tan(fov_x * 0.5f);
    g.fi.distortionFieldSize[0] = g.fi.distortionFieldSize[1] = 1;
    device_to_view_depth(in.near_z, in.far_z, in.fov_y, in.render_w, in.render_h);

    t.srv["r_present_backbuffer"] = in.with_hud_v;
    t.srv["r_current_interpolation_source"] = hudless ? in.hudless_v : in.with_hud_v;
    t.uav["rw_output"] = in.out_v;
    t.srv["r_output"] = in.out_v;

    const uint32_t display_x = (in.w + 7) / 8, display_y = (in.h + 7) / 8;
    const uint32_t render_x = (in.render_w + 7) / 8, render_y = (in.render_h + 7) / 8;
    const uint32_t flow_x = uint32_t(float(in.w) / float(kOfBlock) + 7) / 8;
    const uint32_t flow_y = uint32_t(float(in.h) / float(kOfBlock) + 7) / 8;

    dispatch(kFiSetup, t, render_x, render_y);
    if (!reset) {
        clear(kGameMotionVectorFieldX, 0), clear(kGameMotionVectorFieldY, 0);
        clear(kOfMotionVectorFieldX, 0), clear(kOfMotionVectorFieldY, 0);
        clear(kReconstructedDepthInterpolated, 1.0f);
        barrier();
        dispatch(kFiReconstructPreviousDepth, t, render_x, render_y);
        dispatch(kFiGameMotionVectorField, t, render_x, render_y);
        const Spd spd = spd_setup(in.render_w, in.render_h, -1);
        g.pyramid = {spd.mips, spd.groups, {spd.offset_x, spd.offset_y}};
        dispatch(kFiGameVectorFieldInpaintingPyramid, t, spd.groups_x, spd.groups_y);
        dispatch(kFiOpticalFlowVectorField, t, flow_x, flow_y);
        dispatch(kFiDisocclusionMask, t, render_x, render_y);
    }
    dispatch(kFiInterpolate, t, display_x, display_y);
    const Spd spd = spd_setup(in.w, in.h, -1);
    g.pyramid = {spd.mips, spd.groups, {spd.offset_x, spd.offset_y}};
    dispatch(kFiInpaintingPyramid, t, spd.groups_x, spd.groups_y);
    dispatch(kFiInpainting, t, display_x, display_y);

    // This frame's interpolation source is the next one's previous.
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {in.w, in.h, 1};
    vkCmdCopyImage(g.cmd, hudless ? in.hudless : in.with_hud, VK_IMAGE_LAYOUT_GENERAL,
                   g.images[kPreviousInterpolationSource].image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
}

// The interpolation's tables' fixed entries: its own images (the SDK copies
// its srv table to the uav one at creation), the shared ones and the
// optical flow's results.
void bind_fixed() {
    Bindings& t = g.fi_bind;
    t.srv.clear(), t.uav.clear();
    struct {
        ImageId id;
        const char* srv;
        const char* uav;
    } const list[] = {
        {kDilatedDepth, "r_dilated_depth", "rw_dilated_depth"},
        {kDilatedMotionVectors, "r_dilated_motion_vectors", "rw_dilated_motion_vectors"},
        {kReconstructedPreviousDepth, "r_reconstructed_depth_previous_frame", "rw_reconstructed_depth_previous_frame"},
        {kReconstructedDepthInterpolated, "r_reconstructed_depth_interpolated_frame",
         "rw_reconstructed_depth_interpolated_frame"},
        {kPreviousInterpolationSource, "r_previous_interpolation_source", nullptr},
        {kDisocclusionMask, "r_disocclusion_mask", "rw_disocclusion_mask"},
        {kGameMotionVectorFieldX, "r_game_motion_vector_field_x", "rw_game_motion_vector_field_x"},
        {kGameMotionVectorFieldY, "r_game_motion_vector_field_y", "rw_game_motion_vector_field_y"},
        {kOfMotionVectorFieldX, "r_optical_flow_motion_vector_field_x", "rw_optical_flow_motion_vector_field_x"},
        {kOfMotionVectorFieldY, "r_optical_flow_motion_vector_field_y", "rw_optical_flow_motion_vector_field_y"},
        {kOfVector, "r_optical_flow", nullptr},
        {kOfScd, "r_optical_flow_scd", nullptr},
        {kInpaintingMask, "r_inpainting_mask", "rw_inpainting_mask"},
        {kInpaintingPyramid, "r_inpainting_pyramid", nullptr},
        {kDefaultDistortionField, "r_input_distortion_field", nullptr},
    };
    for (const auto& e : list) {
        t.srv[e.srv] = view(e.id);
        if (e.uav) t.uav[e.uav] = view(e.id);
    }
    static constexpr const char* kPyramid[kPyramidUavs] = {
        "rw_inpainting_pyramid0", "rw_inpainting_pyramid1", "rw_inpainting_pyramid2",  "rw_inpainting_pyramid3",
        "rw_inpainting_pyramid4", "rw_inpainting_pyramid5", "rw_inpainting_pyramid6",  "rw_inpainting_pyramid7",
        "rw_inpainting_pyramid8", "rw_inpainting_pyramid9", "rw_inpainting_pyramid10", "rw_inpainting_pyramid11",
        "rw_inpainting_pyramid12"};
    for (uint32_t m = 0; m < kPyramidUavs; ++m) t.uav[kPyramid[m]] = g.images[kInpaintingPyramid].mips[m];
    g.of_bind.srv.clear(), g.of_bind.uav.clear();
}

void reset_state() {
    g.of = {};
    g.of_spd = {};
    g.of_first = true;
    g.of_resource_frame = 0;
    g.fi = {};
    g.pyramid = {};
    g.dispatch_count = 0;
    g.previous_frame_id = 0;
}

// frameinterpolationCreate's constants.
void create_constants(const Fsr3FgInput& in) {
    reset_state();
    g.of.inputLumaResolution[0] = int32_t(in.w);
    g.of.inputLumaResolution[1] = int32_t(in.h);
    g.fi.maxRenderSize[0] = int32_t(in.render_w);
    g.fi.maxRenderSize[1] = int32_t(in.render_h);
    g.fi.displaySize[0] = int32_t(in.w);
    g.fi.displaySize[1] = int32_t(in.h);
    g.fi.displaySizeRcp[0] = 1.0f / float(in.w);
    g.fi.displaySizeRcp[1] = 1.0f / float(in.h);
    g.fi.interpolationRectSize[0] = g.fi.colorRectSize[0] = int32_t(in.w);
    g.fi.interpolationRectSize[1] = g.fi.colorRectSize[1] = int32_t(in.h);
    g.of_bind.cb = {{"cbOF", {&g.of, uint32_t(sizeof g.of)}}, {"cbOF_SPD", {&g.of_spd, uint32_t(sizeof g.of_spd)}}};
    g.fi_bind.cb = {{"cbFI", {&g.fi, uint32_t(sizeof g.fi)}},
                    {"cbInpaintingPyramid", {&g.pyramid, uint32_t(sizeof g.pyramid)}}};
}

}  // namespace

bool fsr3_fg_init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why) {
    if (g.ready) return true;
    g.gpu = gpu, g.device = device, g.cache = cache;
    vkGetPhysicalDeviceMemoryProperties(gpu, &g.memory);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(gpu, &props);
    g.ubo_align = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
    // The shaders read and write typed storage images without a format in
    // the SPIR-V, and store to the extended formats.
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(gpu, &features);
    if (!features.shaderStorageImageReadWithoutFormat || !features.shaderStorageImageWriteWithoutFormat) {
        if (why) *why = "the device can't use storage images without a format";
        return false;
    }
    for (VkFormat f : kFormats)
        if (!usable(f, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                           VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
            if (why) *why = "format " + std::to_string(int(f)) + " can't be a storage image";
            return false;
        }
    const ComputeLimits has = compute_limits(gpu);
    for (const PassCode& p : kPasses) {
        const std::span bindings(p.bindings, p.count);
        const auto images = std::ranges::count_if(bindings, [](const Fsr3Binding& b) { return b.kind == FSR3_STORAGE_IMAGE; });
        const std::string lacks = compute_lacks({p.code, p.bytes / sizeof *p.code}, static_cast<uint32_t>(images), has.limits, has.subgroup);
        if (lacks.empty()) continue;
        if (why) *why = "this device has " + lacks;
        return false;
    }
    auto fail = [&] {
        fsr3_fg_shutdown();
        return false;
    };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    si.borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
    si.minFilter = si.magFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (!ok(vkCreateSampler(device, &si, nullptr, &g.point), "vkCreateSampler", why)) return fail();
    si.minFilter = si.magFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (!ok(vkCreateSampler(device, &si, nullptr, &g.linear), "vkCreateSampler", why)) return fail();
    for (uint32_t i = 0; i < kPassCount; ++i)
        if (!make_pass(PassId(i), why)) return fail();
    g.slots.resize(std::max(slots, 1u));
    for (Slot& s : g.slots) {
        const VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSetsPerSlot * 16}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSetsPerSlot * 16},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSetsPerSlot * 2}, {VK_DESCRIPTOR_TYPE_SAMPLER, kSetsPerSlot * 2},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSetsPerSlot * 2}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kSetsPerSlot;
        dp.poolSizeCount = uint32_t(std::size(sizes));
        dp.pPoolSizes = sizes;
        if (!ok(vkCreateDescriptorPool(device, &dp, nullptr, &s.pool), "vkCreateDescriptorPool", why)) return fail();
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = kUboBytes;
        bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        if (!ok(vkCreateBuffer(device, &bi, nullptr, &s.ubo), "vkCreateBuffer", why)) return fail();
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, s.ubo, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex =
            memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!ok(vkAllocateMemory(device, &alloc, nullptr, &s.ubo_memory), "vkAllocateMemory", why)) return fail();
        if (!ok(vkBindBufferMemory(device, s.ubo, s.ubo_memory, 0), "vkBindBufferMemory", why)) return fail();
        void* p = nullptr;
        if (!ok(vkMapMemory(device, s.ubo_memory, 0, VK_WHOLE_SIZE, 0, &p), "vkMapMemory", why)) return fail();
        s.mapped = static_cast<uint8_t*>(p);
    }
    g.ready = true;
    return true;
}

bool fsr3_fg_supported() { return g.ready; }

bool fsr3_fg_needs_images(const Fsr3FgInput& in) {
    return in.w != g.w || in.h != g.h || in.render_w != g.render_w || in.render_h != g.render_h || in.fmt != g.fmt;
}

bool fsr3_fg_record(VkCommandBuffer cmd, const Fsr3FgInput& in) {
    if (!g.ready || !in.w || !in.h || !in.render_w || !in.render_h || in.slot >= g.slots.size()) return false;
    if (!usable(in.fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    if (fsr3_fg_needs_images(in)) {
        if (!make_images(in.w, in.h, in.render_w, in.render_h, in.fmt)) {
            drop_images();
            return false;
        }
        create_constants(in);
        bind_fixed();
    }
    g.cmd = cmd;
    g.slot = &g.slots[in.slot];
    g.failed = false;
    vkResetDescriptorPool(g.device, g.slot->pool, 0);
    g.slot->used = 0;

    // The caller's images, written by its passes, are read from here on.
    barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    if (g.fresh) {
        // New images: from UNDEFINED to GENERAL, the counters and the
        // default distortion field zero.
        std::vector<VkImageMemoryBarrier2> to_general;
        auto add = [&](const Image& im) {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im.levels, 0, 1};
            to_general.push_back(b);
        };
        for (const Image& im : g.images) add(im);
        add(g.dummy);
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = uint32_t(to_general.size());
        dep.pImageMemoryBarriers = to_general.data();
        vkCmdPipelineBarrier2(cmd, &dep);
        vkCmdFillBuffer(cmd, g.counters, 0, VK_WHOLE_SIZE, 0);
        clear(kDefaultDistortionField, 0);
        clear(kPreviousInterpolationSource, 0);
        {
            VkClearColorValue zero{};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, g.dummy.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        }
        barrier();
    }

    // The provider's reset: asked for, the first frame, or frames not one
    // after the other.
    const bool disjoint = in.frame_id < g.previous_frame_id || in.frame_id - g.previous_frame_id > 1;
    const bool reset = in.reset || g.fresh || g.dispatch_count == 0 || disjoint;
    g.fresh = false;
    g.previous_frame_id = in.frame_id;
    ++g.dispatch_count;
    const bool hudless = in.hudless_v && in.hudless_v != in.with_hud_v;

    prepare(in);
    optical_flow(hudless ? in.hudless_v : in.with_hud_v, reset);
    interpolate(in, reset, hudless);
    // The output (and the caller's images) for what the caller does next.
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    g.cmd = VK_NULL_HANDLE;
    g.slot = nullptr;
    return !g.failed;
}

void fsr3_fg_release() {
    if (!g.device) return;
    drop_images();
    reset_state();
}

void fsr3_fg_shutdown() {
    if (!g.device) return;
    fsr3_fg_release();
    for (Pass& p : g.passes) {
        if (p.pipeline) vkDestroyPipeline(g.device, p.pipeline, nullptr);
        if (p.layout) vkDestroyPipelineLayout(g.device, p.layout, nullptr);
        if (p.set_layout) vkDestroyDescriptorSetLayout(g.device, p.set_layout, nullptr);
        p = Pass{};
    }
    for (Slot& s : g.slots) {
        if (s.pool) vkDestroyDescriptorPool(g.device, s.pool, nullptr);
        if (s.mapped) vkUnmapMemory(g.device, s.ubo_memory);
        if (s.ubo) vkDestroyBuffer(g.device, s.ubo, nullptr);
        if (s.ubo_memory) vkFreeMemory(g.device, s.ubo_memory, nullptr);
    }
    g.slots.clear();
    if (g.point) vkDestroySampler(g.device, g.point, nullptr);
    if (g.linear) vkDestroySampler(g.device, g.linear, nullptr);
    g.point = g.linear = VK_NULL_HANDLE;
    g.of_bind = {};
    g.fi_bind = {};
    g.ready = false;
    g.device = VK_NULL_HANDLE;
}

}  // namespace rr7
