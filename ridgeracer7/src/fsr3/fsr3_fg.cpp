// FSR 3 frame generation (fsr3_fg.hpp): AMD's host logic from the FidelityFX
// SDK v2.4.0 (MIT, its licence: third_party.txt), framegeneration/fsr3/internal/
// ffx_opticalflow.cpp and ffx_frameinterpolation.cpp, with the parts of
// backend/vk/ffx_vk.cpp they lean on (resources, clears, copies, samplers)
// done here on plain Vulkan: the same resources, constants, pass order and
// dispatch sizes. The SDK's swapchain and frame pacing aren't ported.
//
// Every internal image stays in GENERAL, and global memory barriers stand in
// for the SDK's per-resource transitions: one is recorded only before a step
// that touches what an earlier one wrote (or writes what one read), worked out
// from the passes' bindings, and the steps that have nothing to do with each
// other are recorded side by side (kSteps). The passes bind by the names the
// shaders declare (fsr3_<pass>_names), as in the tables of names the SDK keeps
// (its srv and uav bindings); each step's descriptor set is written once for
// a size, and only the caller's images each frame.
#include "fsr3_fg.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <span>
#include <string_view>
#include <vector>

#include "compile_passes.hpp"
#include "device_rules.hpp"
#include "fsr3_spirv_types.hpp"
#include "image_memory.hpp"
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
    VkImageView view = VK_NULL_HANDLE;                  // every mip
    std::array<VkImageView, kPyramidUavs> mips{};       // one mip each (the pyramid only)
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t levels = 1;
};

struct Pass {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t uniforms = 0;  // its constant buffers, each with a dynamic offset
};

// ---- The steps

// What a step binds that isn't one of the images above: the counters' buffer, and the caller's images, which change from one
// frame to the next. Of the caller's, only the frame made is written here.
enum : uint8_t { kCounters = kImageCount, kOutput, kTracked, kInDepth = kTracked, kInMotion, kInColor, kInPresent, kInSource, kUnbound };
static_assert(kTracked <= 64, "a bit each in a step's masks");
constexpr uint64_t bit(uint32_t resource) { return resource < kTracked ? uint64_t{1} << resource : 0; }

// A frame's passes, in the order they are recorded: the SDK's, but for the interpolation's first passes, which want nothing
// of the optical flow and run beside its first ones (they waited for each other's end). `level`: the flow pyramid's.
struct Step {
    PassId pass;
    uint8_t level = 0;
};
constexpr uint32_t kFlowSteps = 3 * kOfLevels - 1;
enum StepId : uint32_t {
    kStepPrepare,
    kStepLuma,
    kStepPreviousDepth,
    kStepLumaPyramid,
    kStepGameField,
    kStepHistogram,
    kStepDivergence,
    kStepFlow,  // a level's search, filter and scale to the next, from the coarsest; the finest has no scale
    kStepSetup = kStepFlow + kFlowSteps,
    kStepFlowField,
    kStepGamePyramid,
    kStepDisocclusion,
    kStepInterpolate,
    kStepInpaintingPyramid,
    kStepInpainting,
    kStepCount
};
constexpr std::array<Step, kStepCount> kSteps = [] {
    std::array<Step, kStepCount> s{};
    s[kStepPrepare] = {kFiReconstructAndDilate};
    s[kStepLuma] = {kOfPrepareLuma};
    s[kStepPreviousDepth] = {kFiReconstructPreviousDepth};
    s[kStepLumaPyramid] = {kOfInputPyramid};
    s[kStepGameField] = {kFiGameMotionVectorField};
    s[kStepHistogram] = {kOfScdHistogram};
    s[kStepDivergence] = {kOfScdDivergence};
    uint32_t at = kStepFlow;
    for (uint32_t level = kOfLevels; level-- > 0;) {
        s[at++] = {kOfSearch, uint8_t(level)};
        s[at++] = {kOfFilter, uint8_t(level)};
        if (level) s[at++] = {kOfScale, uint8_t(level)};
    }
    s[kStepSetup] = {kFiSetup};
    s[kStepFlowField] = {kFiOpticalFlowVectorField};
    s[kStepGamePyramid] = {kFiGameVectorFieldInpaintingPyramid};
    s[kStepDisocclusion] = {kFiDisocclusionMask};
    s[kStepInterpolate] = {kFiInterpolate};
    s[kStepInpaintingPyramid] = {kFiInpaintingPyramid};
    s[kStepInpainting] = {kFiInpainting};
    return s;
}();

// The constants a frame's steps take, each written once a frame at its own place in the slot's part of the buffer.
enum : uint32_t { kCbInterpolation, kCbPyramidRender, kCbPyramidDisplay, kCbFlow, kCbCount = kCbFlow + kOfLevels };
constexpr VkDeviceSize kCbBytes = 256;  // each one's room, at any device's uniform offset alignment (256 at most)

// A frame slot: a set for each step, for the even and the odd frames (the optical flow's images swap).
struct Slot {
    std::array<std::array<VkDescriptorSet, kStepCount>, 2> sets{};
};

// A binding of the caller's images, written every frame: their views can be made again between two frames, and a new one can
// have an old one's handle, so that there is nothing to compare.
struct OutsideBinding {
    uint8_t step, binding, resource;
    bool storage;
};

struct Context {
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    bool ready = false;

    VkSampler point = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
    Pass passes[kPassCount];
    std::vector<Slot> slots;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<OutsideBinding> outside;
    std::array<uint64_t, kStepCount> reads[2]{}, writes[2]{};  // what each step touches, a bit a resource
    VkBuffer ubo = VK_NULL_HANDLE;                             // the slots' constants
    VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    VkFormat storable = VK_FORMAT_UNDEFINED;                   // the last picture format found usable

    // Images, for this size.
    Image images[kImageCount];
    ImageMemory image_memory;
    VkBuffer counters = VK_NULL_HANDLE;  // FI_Counters: the SPD passes' atomic counter
    VkDeviceMemory counters_memory = VK_NULL_HANDLE;
    Image dummy;                         // 1x1 R32_UINT, for a name nothing is bound to
    uint32_t w = 0, h = 0, render_w = 0, render_h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    bool fresh = true;                   // images just made: cleared at the next record

    // Optical flow state (FfxOpticalflowContext_Private).
    OfConstants of{};
    bool of_first = true;
    uint32_t of_resource_frame = 0;

    // Frame interpolation state (FfxFrameInterpolationContext_Private).
    FiConstants fi{};
    uint64_t dispatch_count = 0;
    uint64_t previous_frame_id = 0;

    // The recording under way.
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t read = 0, written = 0;  // since the last barrier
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
        case FSR3_UNIFORM: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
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

// A pass's layouts (its pipeline: compile_passes).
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
        if (c.bindings[i].kind == FSR3_SAMPLER)
            b[i].pImmutableSamplers = std::string_view(c.names[i]).find("Linear") != std::string_view::npos ? &g.linear : &g.point;
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = c.count;
    sl.pBindings = b.data();
    if (!ok(vkCreateDescriptorSetLayout(g.device, &sl, nullptr, &p.set_layout), "vkCreateDescriptorSetLayout", why))
        return false;
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &p.set_layout;
    return ok(vkCreatePipelineLayout(g.device, &pl, nullptr, &p.layout), "vkCreatePipelineLayout", why);
}

void drop_image(Image& im) {
    // Each mip's view once: those past the last mip repeat the last one's.
    for (uint32_t m = 0; m < kPyramidUavs; ++m)
        if (im.mips[m] && im.mips[m] != im.view && (m == 0 || im.mips[m] != im.mips[m - 1]))
            vkDestroyImageView(g.device, im.mips[m], nullptr);
    if (im.view) vkDestroyImageView(g.device, im.view, nullptr);
    if (im.image) vkDestroyImage(g.device, im.image, nullptr);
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
    im.format = format;
    im.levels = levels;
    return true;
}

// Its views, once it has its memory.
bool make_views(Image& im) {
    const uint32_t levels = im.levels;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = im.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = im.format;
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
    g.image_memory.free(g.device);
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
    std::array<VkImage, kImageCount + 1> all{};
    for (uint32_t i = 0; i < kImageCount; ++i) all[i] = g.images[i].image;
    all[kImageCount] = g.dummy.image;
    if (!ok(g.image_memory.bind(g.device, g.memory, all), "the images' memory")) return false;
    for (Image& im : g.images)
        if (!make_views(im)) return false;
    if (!make_views(g.dummy)) return false;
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
    b.srcAccessMask = src == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT ? VK_ACCESS_2_MEMORY_WRITE_BIT
                                                                  : VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = dst;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(g.cmd, &dep);
    g.read = g.written = 0;
}

// Before a step that reads and writes these: the barrier it needs, if any of it was written since the last one, or read and
// is now written.
void touch(uint64_t reads, uint64_t writes) {
    if (((reads | writes) & g.written) || (writes & g.read)) barrier();
    g.read |= reads, g.written |= writes;
}

// FFX_GPU_JOB_CLEAR_FLOAT: the value's bits, whatever the format (as the
// SDK's backend does: 1.0f in an R32_UINT image is 0x3f800000).
void clear(ImageId id, float value) {
    const Image& im = g.images[id];
    touch(0, bit(id));
    VkClearColorValue c{};
    c.float32[0] = c.float32[1] = c.float32[2] = c.float32[3] = value;
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, im.levels, 0, 1};
    vkCmdClearColorImage(g.cmd, im.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
}

// What a name is for a step, on even or odd frames: the SDK's srv and uav binding tables as they stand at its dispatch.
struct Named {
    uint8_t resource = kUnbound;
    uint8_t mip = 0;  // (rw_inpainting_pyramid0-12)
};
Named named(const Step& s, bool odd, std::string_view name) {
    const uint32_t input = odd ? kOfInput2 : kOfInput1, previous_input = odd ? kOfInput1 : kOfInput2;
    // The search writes flow a and the filter reads it; the filter writes flow b, and the scale takes it to the next level.
    const bool odd_level = s.level & 1;
    const uint32_t flow_a = odd != odd_level ? kOfFlow2 : kOfFlow1, flow_b = odd != odd_level ? kOfFlow1 : kOfFlow2;
    const auto is = [](uint32_t id, uint32_t mip = 0) { return Named{uint8_t(id), uint8_t(mip)}; };
    if (name.ends_with("_counters")) return is(kCounters);
    if (s.pass <= kOfScale) {
        constexpr std::string_view level_name = "rw_optical_flow_input_level_";
        if (name == "r_input_color") return is(kInColor);
        if (name == "rw_optical_flow_input") return is(input);
        if (name.starts_with(level_name)) return is(input + uint32_t(name[level_name.size()] - '0'));
        if (name == "r_optical_flow_input") return is(input + s.level);
        if (name == "r_optical_flow_previous_input") return is(previous_input + s.level);
        if (name == "rw_optical_flow_scd_histogram") return is(kScdHistogram);
        if (name == "rw_optical_flow_scd_previous_histogram") return is(kScdPreviousHistogram);
        if (name == "rw_optical_flow_scd_temp") return is(kScdTemp);
        if (name == "rw_optical_flow_scd_output") return is(kOfScd);
        if (name == "rw_optical_flow") return is(s.pass == kOfSearch ? flow_a + s.level : s.level ? flow_b + s.level : uint32_t(kOfVector));
        if (name == "r_optical_flow_previous") return is(flow_a + s.level);
        if (name == "r_optical_flow") return is(flow_b + s.level);
        if (name == "rw_optical_flow_next_level") return is(flow_b + s.level - 1);
        return {};
    }
    constexpr std::string_view pyramid = "rw_inpainting_pyramid";
    if (name.starts_with(pyramid)) {
        uint32_t mip = 0;
        for (const char c : name.substr(pyramid.size())) mip = mip * 10 + uint32_t(c - '0');
        return is(kInpaintingPyramid, std::min(mip, kPyramidUavs - 1));
    }
    static constexpr std::pair<std::string_view, uint32_t> kNames[] = {
        {"r_input_depth", kInDepth},
        {"r_input_motion_vectors", kInMotion},
        {"r_present_backbuffer", kInPresent},
        {"r_current_interpolation_source", kInSource},
        {"r_output", kOutput},
        {"rw_output", kOutput},
        {"r_dilated_depth", kDilatedDepth},
        {"rw_dilated_depth", kDilatedDepth},
        {"r_dilated_motion_vectors", kDilatedMotionVectors},
        {"rw_dilated_motion_vectors", kDilatedMotionVectors},
        {"r_reconstructed_depth_previous_frame", kReconstructedPreviousDepth},
        {"rw_reconstructed_depth_previous_frame", kReconstructedPreviousDepth},
        {"r_reconstructed_depth_interpolated_frame", kReconstructedDepthInterpolated},
        {"rw_reconstructed_depth_interpolated_frame", kReconstructedDepthInterpolated},
        {"r_previous_interpolation_source", kPreviousInterpolationSource},
        {"r_disocclusion_mask", kDisocclusionMask},
        {"rw_disocclusion_mask", kDisocclusionMask},
        {"r_game_motion_vector_field_x", kGameMotionVectorFieldX},
        {"rw_game_motion_vector_field_x", kGameMotionVectorFieldX},
        {"r_game_motion_vector_field_y", kGameMotionVectorFieldY},
        {"rw_game_motion_vector_field_y", kGameMotionVectorFieldY},
        {"r_optical_flow_motion_vector_field_x", kOfMotionVectorFieldX},
        {"rw_optical_flow_motion_vector_field_x", kOfMotionVectorFieldX},
        {"r_optical_flow_motion_vector_field_y", kOfMotionVectorFieldY},
        {"rw_optical_flow_motion_vector_field_y", kOfMotionVectorFieldY},
        {"r_optical_flow", kOfVector},
        {"r_optical_flow_scd", kOfScd},
        {"r_inpainting_mask", kInpaintingMask},
        {"rw_inpainting_mask", kInpaintingMask},
        {"r_inpainting_pyramid", kInpaintingPyramid},
        {"r_input_distortion_field", kDefaultDistortionField},
    };
    for (const auto& [known, resource] : kNames)
        if (known == name) return is(resource);
    return {};
}

// What each step touches, and which of its bindings are the caller's images: once, from the passes' names. A pass whose
// constants aren't known is refused.
bool plan_steps(std::string* why) {
    g.outside.clear();
    for (uint32_t i = 0; i < kStepCount; ++i) {
        const PassCode& c = kPasses[kSteps[i].pass];
        for (uint32_t odd = 0; odd < 2; ++odd) {
            uint64_t reads = 0, writes = 0;
            for (uint32_t b = 0; b < c.count; ++b) {
                const uint8_t kind = c.bindings[b].kind;
                const std::string_view name = c.names[b];
                if (kind == FSR3_UNIFORM) {
                    if (name == "cbOF" || name == "cbFI" || name == "cbInpaintingPyramid") continue;
                    if (why) *why = "no constant buffer " + std::string(name);
                    return false;
                }
                if (kind == FSR3_SAMPLER) continue;
                const uint8_t resource = named(kSteps[i], odd != 0, name).resource;
                (name.starts_with("rw_") ? writes : reads) |= bit(resource);
                if (!odd && resource >= kOutput && resource != kUnbound)
                    g.outside.push_back({uint8_t(i), c.bindings[b].binding, resource, kind == FSR3_STORAGE_IMAGE});
            }
            g.reads[odd][i] = reads, g.writes[odd][i] = writes;
        }
    }
    return true;
}

// Every step's set in every slot, for the images as they are (just made; nothing recorded uses the sets): all but the
// caller's images, which each frame writes.
void write_sets() {
    std::vector<VkWriteDescriptorSet> w;
    std::vector<VkDescriptorImageInfo> images;
    std::vector<VkDescriptorBufferInfo> buffers;
    size_t most = 0;
    for (const Step& s : kSteps) most += kPasses[s.pass].count;
    images.reserve(most), buffers.reserve(most), w.reserve(most);  // (their addresses are kept until the update)
    for (size_t slot = 0; slot < g.slots.size(); ++slot)
        for (uint32_t odd = 0; odd < 2; ++odd) {
            w.clear(), images.clear(), buffers.clear();
            for (uint32_t i = 0; i < kStepCount; ++i) {
                const PassCode& c = kPasses[kSteps[i].pass];
                for (uint32_t b = 0; b < c.count; ++b) {
                    const uint8_t kind = c.bindings[b].kind;
                    if (kind == FSR3_SAMPLER) continue;  // immutable
                    VkWriteDescriptorSet d{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    d.dstSet = g.slots[slot].sets[odd][i];
                    d.dstBinding = c.bindings[b].binding;
                    d.descriptorCount = 1;
                    d.descriptorType = descriptor_type(kind);
                    if (kind == FSR3_UNIFORM) {
                        buffers.push_back({g.ubo, 0, kCbBytes});  // (its place: the dynamic offset)
                        d.pBufferInfo = &buffers.back();
                    } else if (kind == FSR3_STORAGE_BUFFER) {
                        buffers.push_back({g.counters, 0, VK_WHOLE_SIZE});
                        d.pBufferInfo = &buffers.back();
                    } else {
                        const Named n = named(kSteps[i], odd != 0, c.names[b]);
                        if (n.resource >= kOutput && n.resource != kUnbound) continue;
                        // (A name the SDK leaves unbound too: the 1x1 image.)
                        const VkImageView v = n.resource == kUnbound ? g.dummy.view
                                              : kind == FSR3_STORAGE_IMAGE ? g.images[n.resource].mips[n.mip]
                                                                           : g.images[n.resource].view;
                        images.push_back({VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
                        d.pImageInfo = &images.back();
                    }
                    w.push_back(d);
                }
            }
            vkUpdateDescriptorSets(g.device, uint32_t(w.size()), w.data(), 0, nullptr);
        }
}

// The caller's images into this frame's sets.
void write_outside(const Fsr3FgInput& in, const Slot& slot, bool odd, bool hudless) {
    std::array<VkWriteDescriptorSet, 16> w;
    std::array<VkDescriptorImageInfo, 16> images;
    uint32_t n = 0;
    const auto flush = [&] {
        if (n) vkUpdateDescriptorSets(g.device, n, w.data(), 0, nullptr);
        n = 0;
    };
    const VkImageView source = hudless ? in.hudless_v : in.with_hud_v;
    for (const OutsideBinding& o : g.outside) {
        if (n == w.size()) flush();
        const VkImageView v = o.resource == kInDepth     ? in.depth
                              : o.resource == kInMotion  ? in.motion
                              : o.resource == kInPresent ? in.with_hud_v
                              : o.resource == kOutput    ? in.out_v
                                                         : source;  // kInColor, kInSource
        images[n] = {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = slot.sets[odd][o.step];
        w[n].dstBinding = o.binding;
        w[n].descriptorCount = 1;
        w[n].descriptorType = o.storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w[n].pImageInfo = &images[n];
        ++n;
    }
    flush();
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

// The optical flow's constants, one block a level, and the interpolation's (ffxOpticalflowContextDispatch,
// ffxFrameInterpolationPrepare and ffxFrameInterpolationDispatch), into the slot's part of the buffer.
void write_constants(const Fsr3FgInput& in, uint8_t* to, bool flow_reset, bool reset, bool hudless, const Spd& render, const Spd& display) {
    const auto put = [&](uint32_t block, const void* data, size_t bytes) { std::memcpy(to + block * kCbBytes, data, bytes); };
    g.of.frameIndex = flow_reset ? 0 : g.of.frameIndex + 1;
    g.of.opticalFlowPyramidLevelCount = kOfLevels;
    for (uint32_t level = 0; level < kOfLevels; ++level) {
        g.of.opticalFlowPyramidLevel = level;
        put(kCbFlow + level, &g.of, sizeof g.of);
    }
    g.fi.renderSize[0] = int32_t(in.render_w);
    g.fi.renderSize[1] = int32_t(in.render_h);
    g.fi.jitter[0] = in.jitter_x;
    g.fi.jitter[1] = in.jitter_y;
    // Motion in render pixels: a scale of 1 over the render size (low
    // resolution motion vectors).
    g.fi.motionVectorScale[0] = 1.0f / float(in.render_w);
    g.fi.motionVectorScale[1] = 1.0f / float(in.render_h);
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
    put(kCbInterpolation, &g.fi, sizeof g.fi);
    const PyramidConstants at_render{render.mips, render.groups, {render.offset_x, render.offset_y}};
    const PyramidConstants at_display{display.mips, display.groups, {display.offset_x, display.offset_y}};
    put(kCbPyramidRender, &at_render, sizeof at_render);
    put(kCbPyramidDisplay, &at_display, sizeof at_display);
}

// The frame's passes: the optical flow (luma pyramids of this frame and the last, scene change detection, and a coarse to
// fine block search, filtered at each level and scaled to the next, into kOfVector and kOfScd), and the frame between the
// last and this one (nothing of the last one's after a reset).
void run_passes(const Fsr3FgInput& in, const Slot& slot, uint32_t slot_at, bool odd, bool flow_reset, bool reset, bool hudless, const Spd& render,
                const Spd& display) {
    // The clears first, all together: one barrier for them.
    if (flow_reset) {
        clear(kScdTemp, 0), clear(kOfScd, 0), clear(kScdHistogram, 0), clear(kScdPreviousHistogram, 0);
        for (uint32_t l = 0; l < kOfLevels; ++l) clear(ImageId(kOfInput1 + l), 0), clear(ImageId(kOfInput2 + l), 0);
    }
    clear(kReconstructedPreviousDepth, 1.0f);
    if (!reset) {
        clear(kGameMotionVectorFieldX, 0), clear(kGameMotionVectorFieldY, 0);
        clear(kOfMotionVectorFieldX, 0), clear(kOfMotionVectorFieldY, 0);
        clear(kReconstructedDepthInterpolated, 1.0f);
    }
    const uint32_t base = uint32_t(slot_at * kCbCount * kCbBytes);
    const auto run = [&](uint32_t step, uint32_t x, uint32_t y, uint32_t z = 1) {
        const PassId id = kSteps[step].pass;
        const Pass& p = g.passes[id];
        touch(g.reads[odd][step], g.writes[odd][step]);
        // The uniform blocks, in the bindings' order: cbOF alone, cbFI alone, or cbFI and cbInpaintingPyramid; or none.
        const uint32_t block = id <= kOfScale ? kCbFlow + kSteps[step].level : uint32_t(kCbInterpolation);
        const uint32_t pyramid = id == kFiInpaintingPyramid ? kCbPyramidDisplay : kCbPyramidRender;
        const uint32_t offsets[2] = {base + block * uint32_t(kCbBytes), base + pyramid * uint32_t(kCbBytes)};
        vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
        vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 1, &slot.sets[odd][step], p.uniforms, offsets);
        vkCmdDispatch(g.cmd, std::max(x, 1u), std::max(y, 1u), std::max(z, 1u));
    };
    const uint32_t display_x = (in.w + 7) / 8, display_y = (in.h + 7) / 8;
    const uint32_t render_x = (in.render_w + 7) / 8, render_y = (in.render_h + 7) / 8;
    const uint32_t flow_x = uint32_t(float(in.w) / float(kOfBlock) + 7) / 8;
    const uint32_t flow_y = uint32_t(float(in.h) / float(kOfBlock) + 7) / 8;
    const Spd luma = spd_setup(in.w, in.h, 4);

    run(kStepPrepare, render_x, render_y);
    run(kStepLuma, ((in.w + 1) / 2 + 15) / 16, ((in.h + 1) / 2 + 15) / 16);
    if (!reset) run(kStepPreviousDepth, render_x, render_y);
    run(kStepLumaPyramid, luma.groups_x, luma.groups_y);
    if (!reset) run(kStepGameField, render_x, render_y);
    run(kStepHistogram, ((in.w / 4) / kHistogramsPerDim + 31) / 32, 16, kHistogramsPerDim * kHistogramsPerDim);
    run(kStepDivergence, kHistogramsPerDim * kHistogramsPerDim, kHistogramShifts);

    uint32_t level_w[kOfLevels], level_h[kOfLevels];
    level_w[0] = (in.w + kOfBlock - 1) / kOfBlock, level_h[0] = (in.h + kOfBlock - 1) / kOfBlock;
    for (uint32_t l = 1; l < kOfLevels; ++l) level_w[l] = half_up(level_w[l - 1]), level_h[l] = half_up(level_h[l - 1]);
    for (uint32_t step = kStepFlow; step < kStepFlow + kFlowSteps; ++step) {
        const uint32_t level = kSteps[step].level;
        if (kSteps[step].pass == kOfSearch) {
            const uint32_t luma_w = std::max(in.w >> level, 1u), luma_h = std::max(in.h >> level, 1u);
            constexpr uint32_t thread_pixels = 4, group_h = 16, group = 64;
            run(step, ((luma_w + thread_pixels - 1) / thread_pixels * group_h + group - 1) / group, (luma_h + group_h - 1) / group_h);
        } else if (kSteps[step].pass == kOfFilter) {
            run(step, (level_w[level] + 15) / 16, (level_h[level] + 3) / 4);
        } else {
            run(step, (level_w[level - 1] + 3) / 4, (level_h[level - 1] + 3) / 4);
        }
    }

    run(kStepSetup, render_x, render_y);
    if (!reset) {
        run(kStepFlowField, flow_x, flow_y);
        run(kStepGamePyramid, render.groups_x, render.groups_y);
        run(kStepDisocclusion, render_x, render_y);
    }
    run(kStepInterpolate, display_x, display_y);
    run(kStepInpaintingPyramid, display.groups_x, display.groups_y);
    // This frame's interpolation source is the next one's previous: copied beside the passes left, which don't read it.
    touch(0, bit(kPreviousInterpolationSource));
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {in.w, in.h, 1};
    vkCmdCopyImage(g.cmd, hudless ? in.hudless : in.with_hud, VK_IMAGE_LAYOUT_GENERAL,
                   g.images[kPreviousInterpolationSource].image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    run(kStepInpainting, display_x, display_y);
}

void reset_state() {
    g.of = {};
    g.of_first = true;
    g.of_resource_frame = 0;
    g.fi = {};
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
}

}  // namespace

bool fsr3_fg_init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why) {
    if (g.ready) return true;
    g.gpu = gpu, g.device = device, g.cache = cache;
    vkGetPhysicalDeviceMemoryProperties(gpu, &g.memory);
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
    if (!plan_steps(why)) return fail();
    std::array<PassToCompile, kPassCount> compiled;
    for (uint32_t i = 0; i < kPassCount; ++i) {
        if (!make_pass(PassId(i), why)) return fail();
        const PassCode& c = kPasses[i];
        g.passes[i].uniforms = uint32_t(std::ranges::count_if(std::span(c.bindings, c.count), [](const Fsr3Binding& b) { return b.kind == FSR3_UNIFORM; }));
        compiled[i].code = {c.code, c.bytes / sizeof *c.code};
        compiled[i].layout = g.passes[i].layout;
    }
    compile_passes(device, cache, compiled);
    for (uint32_t i = 0; i < kPassCount; ++i) g.passes[i].pipeline = compiled[i].pipeline;  // (every one kept first, for fail to free)
    for (const PassToCompile& p : compiled)
        if (!ok(p.result, "a pass's pipeline", why)) return fail();
    // The sets: one for each step, twice (even and odd frames), for each slot.
    g.slots.resize(std::max(slots, 1u));
    const uint32_t rounds = 2 * uint32_t(g.slots.size());
    std::array<uint32_t, 5> count{};  // by FSR3_ kind
    for (const Step& s : kSteps)
        for (uint32_t b = 0; b < kPasses[s.pass].count; ++b) ++count[kPasses[s.pass].bindings[b].kind];
    std::array<VkDescriptorPoolSize, 5> sizes;
    uint32_t kinds = 0;
    for (uint8_t k = 0; k < count.size(); ++k)
        if (count[k]) sizes[kinds++] = {descriptor_type(k), count[k] * rounds};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = kStepCount * rounds;
    dp.poolSizeCount = kinds;
    dp.pPoolSizes = sizes.data();
    if (!ok(vkCreateDescriptorPool(device, &dp, nullptr, &g.pool), "vkCreateDescriptorPool", why)) return fail();
    std::array<VkDescriptorSetLayout, kStepCount> layouts;
    for (uint32_t i = 0; i < kStepCount; ++i) layouts[i] = g.passes[kSteps[i].pass].set_layout;
    for (Slot& s : g.slots)
        for (auto& sets : s.sets) {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = g.pool;
            ai.descriptorSetCount = kStepCount;
            ai.pSetLayouts = layouts.data();
            if (!ok(vkAllocateDescriptorSets(device, &ai, sets.data()), "vkAllocateDescriptorSets", why)) return fail();
        }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = g.slots.size() * kCbCount * kCbBytes;
    bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (!ok(vkCreateBuffer(device, &bi, nullptr, &g.ubo), "vkCreateBuffer", why)) return fail();
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, g.ubo, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!ok(vkAllocateMemory(device, &alloc, nullptr, &g.ubo_memory), "vkAllocateMemory", why)) return fail();
    if (!ok(vkBindBufferMemory(device, g.ubo, g.ubo_memory, 0), "vkBindBufferMemory", why)) return fail();
    void* p = nullptr;
    if (!ok(vkMapMemory(device, g.ubo_memory, 0, VK_WHOLE_SIZE, 0, &p), "vkMapMemory", why)) return fail();
    g.mapped = static_cast<uint8_t*>(p);
    g.ready = true;
    return true;
}

bool fsr3_fg_supported() { return g.ready; }

bool fsr3_fg_needs_images(const Fsr3FgInput& in) {
    return in.w != g.w || in.h != g.h || in.render_w != g.render_w || in.render_h != g.render_h || in.fmt != g.fmt;
}

bool fsr3_fg_record(VkCommandBuffer cmd, const Fsr3FgInput& in) {
    if (!g.ready || !in.w || !in.h || !in.render_w || !in.render_h || in.slot >= g.slots.size()) return false;
    if (in.fmt != g.storable) {
        if (!usable(in.fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
        g.storable = in.fmt;
    }
    if (fsr3_fg_needs_images(in)) {
        if (!make_images(in.w, in.h, in.render_w, in.render_h, in.fmt)) {
            drop_images();
            return false;
        }
        create_constants(in);
        write_sets();
    }
    g.cmd = cmd;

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

    // The optical flow's own reset covers its first frame too; its images swap each frame.
    const bool odd = g.of_resource_frame & 1, flow_reset = reset || g.of_first;
    g.of_first = false;
    const Slot& slot = g.slots[in.slot];
    const Spd render = spd_setup(in.render_w, in.render_h, -1), display = spd_setup(in.w, in.h, -1);
    write_constants(in, g.mapped + in.slot * kCbCount * kCbBytes, flow_reset, reset, hudless, render, display);
    write_outside(in, slot, odd, hudless);
    run_passes(in, slot, in.slot, odd, flow_reset, reset, hudless, render, display);
    g.of_resource_frame = (g.of_resource_frame + 1) % kOfQueuedFrames;
    // The output (and the caller's images) for what the caller does next.
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    g.cmd = VK_NULL_HANDLE;
    return true;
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
    if (g.pool) vkDestroyDescriptorPool(g.device, g.pool, nullptr);
    if (g.mapped) vkUnmapMemory(g.device, g.ubo_memory);
    if (g.ubo) vkDestroyBuffer(g.device, g.ubo, nullptr);
    if (g.ubo_memory) vkFreeMemory(g.device, g.ubo_memory, nullptr);
    g.pool = VK_NULL_HANDLE, g.ubo = VK_NULL_HANDLE, g.ubo_memory = VK_NULL_HANDLE, g.mapped = nullptr;
    g.storable = VK_FORMAT_UNDEFINED;
    g.slots.clear();
    if (g.point) vkDestroySampler(g.device, g.point, nullptr);
    if (g.linear) vkDestroySampler(g.device, g.linear, nullptr);
    g.point = g.linear = VK_NULL_HANDLE;
    g.ready = false;
    g.device = VK_NULL_HANDLE;
}

}  // namespace rr7
