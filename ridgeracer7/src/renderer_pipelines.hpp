// What the RSX's drawing state becomes among Vulkan's objects: the translated programs' shader modules, the graphics
// pipelines and the samplers (renderer.cpp draws with them).
//
// A pipeline fixes only what Vulkan 1.3 can't set per draw: the programs in their forms, the vertex formats, the blending,
// the colour write mask, the logic operation, the polygon mode, the topology's class and the attachments' formats. The rest
// of the depth, stencil and rasterisation state is dynamic (extended dynamic state 1 and 2, core in 1.3, which Mesa's v3dv
// has: docs/efficiency-research.md), set per draw where it changes (DynamicState). So a frame needs a few pipelines, not one
// for each mix of depth function, culling and stencil.
//
// Pipelines are made ahead where they can be: each one made is recorded by its key (words that mean the same in every
// run), and at the next start a worker thread makes them all again before the game draws, through a VkPipelineCache kept
// on disk beside the keys (both in the data folder, the cache checked against the device and driver that wrote it). A
// pipeline the worker hasn't reached yet when a draw needs it is waited for, not made twice. Keys built into the program
// (pipeline_seed.inc, from tools/make_pipeline_seed.py) are made ahead first, so a first run has them too.
//
// Runtime code: no std::format.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "qilin/host/vulkan.hpp"
#include "qilin/rt/shaders.hpp"
#include "render_formats.hpp"
#include "render_state.hpp"
#include "renderer.hpp"
#include "textures.hpp"

namespace rr7 {

inline constexpr VkFormatFeatureFlags kDepthSurfaceFeatures =
    VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
inline constexpr VkFormatFeatureFlags kSurfaceBlitFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;

constexpr VkFormat choose_depth_surface(VkFormatFeatureFlags d32, VkFormatFeatureFlags d24, bool resized) {
    constexpr auto resize_features = kDepthSurfaceFeatures | kSurfaceBlitFeatures;
    if (resized) {
        if ((d32 & resize_features) == resize_features) return VK_FORMAT_D32_SFLOAT_S8_UINT;
        if ((d24 & resize_features) == resize_features) return VK_FORMAT_D24_UNORM_S8_UINT;
    }
    if ((d32 & kDepthSurfaceFeatures) == kDepthSurfaceFeatures) return VK_FORMAT_D32_SFLOAT_S8_UINT;
    if ((d24 & kDepthSurfaceFeatures) == kDepthSurfaceFeatures) return VK_FORMAT_D24_UNORM_S8_UINT;
    return VK_FORMAT_UNDEFINED;
}

// The render resolution and width a GPU's largest image takes: as asked, or the most that fits, the width first (at 32:9
// and 4x the picture is 15,360 across).
struct PictureSize {
    uint32_t scale = 1;
    float wide = 1.0f;
};
constexpr PictureSize fitting_picture(uint32_t scale, float wide, uint32_t most) {
    PictureSize p{scale ? scale : 1, wide};
    if (p.wide > 1.0f && 1920.0f * p.wide > static_cast<float>(most)) p.wide = 1.0f;
    while (p.scale > 1 && 1920.0f * p.wide * static_cast<float>(p.scale) > static_cast<float>(most)) --p.scale;
    return p;
}

// A hash of a key made of words, for the renderer's hash tables.
struct WordsHash {
    template <size_t N>
    size_t operator()(const std::array<uint32_t, N>& key) const noexcept {
        uint64_t h = 0x9e3779b97f4a7c15ull;
        for (const uint32_t w : key) h = (h ^ w) * 0xff51afd7ed558ccdull;
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

// The forms of a draw's programs (shaders.hpp) its state asks for.
struct Forms {
    unsigned vertex = 0, fragment = 0;
    std::array<int32_t, 6> clip{};  // the clip form's: each plane's test (specialisation constants 0 to 5)
    float point_size = 0;           // the points form's: a point's side in the image's pixels (specialisation constant 7)
};

// SET_CYLINDRICAL_WRAP: gives the draw the forms round a cylinder of both its programs (rsx_spirv.hpp: number 4) where the
// state asks for the wrap drawn here (kWrapDrawn) and the fragment program reads that coordinate. False where they can't
// be: a program without the form, or one in another form already.
inline bool choose_wrap(uint32_t wrap, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs, Forms& forms) {
    constexpr uint32_t kTexCoord1 = 1u << 5;  // among a fragment program's inputs
    if (!(wrap & kWrapDrawn) || !(fs.inputs & kTexCoord1)) return true;
    constexpr unsigned form = qilin::rt::kWrapForm;
    if (forms.vertex || forms.fragment || !vs.variant_spirv[form] || !fs.variant_spirv[form]) return false;
    forms.vertex = forms.fragment = form;
    return true;
}

// SET_POINT_SIZE, for a draw of points: gives it its vertex program's form with a size (rsx_spirv.hpp: number 5), the size
// being the RSX's times the render resolution, within what the GPU draws (1 and nothing else where it has no larger points).
// False where the size isn't the RSX's: a program without the form, or in another form already, and a GPU that can't.
inline bool choose_points(float size, uint32_t scale, float largest, const qilin::rt::TranslatedShader& vs, Forms& forms) {
    if (vs.outputs & (1u << 6)) return scale == 1;  // (its own size, o[PSZ])
    if (forms.vertex || !vs.variant_spirv[qilin::rt::kPointsForm]) return false;
    const float wanted = (size > 0.0f ? size : 1.0f) * static_cast<float>(scale);
    forms.vertex = qilin::rt::kPointsForm;
    forms.point_size = std::min(std::max(wanted, 1.0f), std::max(largest, 1.0f));
    return forms.point_size == wanted;
}

VkPrimitiveTopology vulkan_topology(Topology t);

// How a pipeline reads an attribute given to the GPU as `f` (render_formats.hpp: kVertexFloats, kVertexConstant or its own
// format): the Vulkan format, the bytes a vertex, and whether one value serves every vertex (a binding read per instance,
// and one instance drawn).
struct VertexInput {
    VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
    uint32_t stride = 16;
    bool per_instance = false;
};
VertexInput vertex_input(uint8_t f);

// A pipeline's key: everything it fixes, as words that mean the same in every run (the programs by their keys, not their
// places in memory), so that the keys a run made can be written down and made again by the next.
//   0-1 the vertex program's key, 2-3 the fragment program's
//   4   the vertex form | the fragment form << 8 | the topology's class << 16 (0 points, 1 lines, 2 triangles) | the polygon
//       mode << 20 | a depth-stencil attachment << 24 | blending << 25 | a logic operation << 26 | the depth clipped,
//       not clamped << 27 | the specialised pipelines' two bits (kKeySpecial)
//   5   the clip form's plane tests (as SET_USER_CLIP_PLANE_CONTROL: 4 bits a plane), the points form's size (a float's
//       bits), 0 in other forms
//   6   the colour attachment's VkFormat
//   7   Vulkan's colour write mask
//   8-10 blending's source and destination factors and equation (the RSX's words), 0 without blending
//   11  the logic operation (a VkLogicOp), 0 without one
//   12-15 each attribute's vertex format (render_formats.hpp: vertex_format), a byte each, 0 for one not read
using PipelineKey = std::array<uint32_t, 16>;
// The words a pipeline key's layout is in: bumped whenever it changes, so that keys written by another version are not read.
inline constexpr uint32_t kPipelineKeyVersion = 1;
// (The forms' numbers are bytes of word 4: a form added later, as the one round a cylinder was, leaves every key as it was,
// and a build that doesn't have it passes its keys over: make.)
inline constexpr uint32_t kKeyForms = 0xffff, kKeyWrapForms = qilin::rt::kWrapForm | qilin::rt::kWrapForm << 8;
// A specialised pipeline: made without what its draws have no use for (rsx_spirv.hpp's specialisation constants), the
// alpha test where every fragment passes it, so that the GPU may test depth before the fragment program, and the wider
// picture's arithmetic where the picture is the game's own. The same key without the bits is the general pipeline, which
// draws the same; it stands in until the worker has made the specialised one. (Keys written before the bits are general.)
inline constexpr uint32_t kKeyNoAlphaTest = 1u << 28, kKeyNeverWide = 1u << 29, kKeySpecial = kKeyNoAlphaTest | kKeyNeverWide;

// The state a draw sets per draw rather than fixes in its pipeline, as Vulkan takes it.
struct DynamicState {
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkBool32 restart = VK_FALSE;  // primitive restart (render_state.hpp's Assembly::restart)
    VkCullModeFlags cull = VK_CULL_MODE_NONE;
    VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
    VkCompareOp depth_compare = VK_COMPARE_OP_NEVER;
    VkBool32 bounds_test = VK_FALSE;
    float bounds_min = 0, bounds_max = 0;
    VkBool32 stencil_test = VK_FALSE;
    VkStencilOpState stencil_front{}, stencil_back{};
    VkBool32 bias = VK_FALSE;
    float bias_constant = 0, bias_slope = 0;
    // The blend constants (OpenGL's CONSTANT_COLOR 0x8001 to ONE_MINUS_CONSTANT_ALPHA 0x8004 factors read them): SET_BLEND_COLOR's,
    // where a factor of the draw's blending uses them, else 0.
    std::array<float, 4> blend_constants{};
};
// Whether a blend factor (OpenGL's, as the RSX takes them) reads the blend constants.
constexpr bool constant_blend_factor(uint32_t f) { return f >= 0x8001 && f <= 0x8004; }
// Whether a draw's blending reads the blend constants (a factor of its colour's or alpha's, source's or destination's).
bool blends_with_constant(const Draw& d);
// The blend constants (R, G, B, A) as the RSX takes them for a colour surface of `surface_format` (SET_SURFACE_FORMAT's low
// five bits): on F_W16Z16Y16X16 (11) four halves, red and green in SET_BLEND_COLOR's low and high half, blue and alpha in
// SET_BLEND_COLOR2's; on the others SET_BLEND_COLOR's A, R, G, B bytes, high to low, over 255.
std::array<float, 4> blend_constant_colour(uint32_t color, uint32_t color2, uint32_t surface_format);
// The Vulkan operation for an RSX blend equation (OpenGL's FUNC_ADD 0x8006 ... FUNC_REVERSE_SUBTRACT 0x800B, and NV's
// signed FUNC_REVERSE_SUBTRACT_SIGNED 0xF005, FUNC_ADD_SIGNED 0xF006, FUNC_REVERSE_ADD_SIGNED 0xF007). The signed three
// treat each colour as a signed value biased by a half (x - 0.5), which Vulkan's fixed blending can't add or take away: they
// are drawn by the unsigned operation of the same direction, and `approximated` set. An equation the RSX doesn't have
// stops the game by name.
VkBlendOp blend_equation_op(uint32_t equation, bool& approximated);
// A draw's dynamic state; what Vulkan or the GPU can't do stops the game by name.
DynamicState dynamic_state(const Draw& d, VkPrimitiveTopology topology, const Rasterisation& rasterising, bool gpu_depth_bounds);
// How a depth bias's constant is given to the GPU. The RSX's polygon offset units are its 24-bit depth's: 2^-24 each,
// wherever the depth is. Vulkan's unit on a D32_SFLOAT attachment follows each primitive's largest depth exponent instead
// (2^(e-23): 2^-24 only for depths from 0.5 to 1, half of it below 0.5, a quarter below 0.25 ...), so near geometry got
// less bias than the game asked for. With VK_EXT_depth_bias_control (`unorm`, Gpu::depth_bias_unorm) the unit is forced to
// 2^-24 (a float's mantissa and one, 24 bits), exactly so where the GPU has depthBiasExact (`exact`).
struct DepthBiasForm {
    bool unorm = false, exact = false;
};
void set_depth_bias(VkCommandBuffer cmd, float constant, float slope, const DepthBiasForm& form);
// Sets on the command buffer what of `want` differs from `have` (everything when `have` is null: a command buffer begun).
void set_dynamic_state(VkCommandBuffer cmd, const DynamicState& want, const DynamicState* have, bool bounds_dynamic, const DepthBiasForm& bias_form);

// How long no new pipeline is made before those made are noted on the disk (PipelineCache::keep_keys).
inline constexpr std::chrono::seconds kKeysQuiet{10};
class PipelineCache {
public:
    // `folder`: where the pipeline cache and the keys are kept (empty: nowhere, nothing made ahead). The keys found there
    // are made on a worker thread from now. `anew`: without the driver's own cache of an earlier run (a driver that has just
    // lost the device is given nothing of its own back), which is then written over.
    void start(const qilin::host::Gpu& gpu, VkPipelineLayout layout, VkFormat depth_format, uint32_t scale, const std::filesystem::path& folder, bool anew = false);
    // The key of a draw's pipeline: its programs in their forms and every piece of its state that goes into one; what Vulkan
    // or the GPU can't do stops the game by name.
    PipelineKey key(const Draw& d, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs, const Forms& forms, VkFormat format,
                    VkPrimitiveTopology topology, const Rasterisation& rasterising, const std::array<uint8_t, 16>& vertex_formats) const;
    // Its pipeline, or the general one standing in for a specialised one not made yet: made now if neither an earlier draw nor the worker has made it (or waited for, if the worker is making it).
    // (Null where the driver refused to make it: said in the log once, and the draw is to be left out.)
    VkPipeline pipeline(const PipelineKey& wanted);
    // Whether the last one given stands in for a specialised one still to be made (the RSX's thread).
    bool standing_in() const { return standing_in_; }
    // A texture unit's sampler, made once for each set of fields.
    VkSampler sampler(uint32_t unit, const SamplerFields& s);
    // How an attribute of this format word (SET_VERTEX_DATA_ARRAY_FORMAT) is given to the GPU (render_formats.hpp): in its own
    // format where the GPU reads it (checked at the start: one it can't is converted to floats, and said so once).
    uint8_t vertex_format(uint32_t format_word) const;
    // Whether the GPU reads vertices given as `f`.
    bool vertex_format_usable(uint8_t f) const { return f == kVertexFloats || f == kVertexConstant || (vertex_format_native(f) && native_[f]); }
    // Whether the pipeline state's depth bounds are dynamic (only where the GPU has the test).
    bool bounds_dynamic() const { return gpu_ && gpu_->depth_bounds; }
    // Whether a 32-bit float texture (R32_SFLOAT) can be sampled with linear filtering here (not required of a Vulkan device:
    // where it can't, such a texture is sampled nearest).
    bool float_linear() const { return float_linear_; }
    // The pipeline cache and the keys to disk, if pipelines were made since they were last written (on the worker thread:
    // `now` false; or before returning). Called by the renderer when the game has made none for a while.
    void save(bool now);
    // At each of the game's frames (the thread that draws): the keys alone to disk, on the worker, once `quiet` has passed since the last
    // pipeline a draw asked for. A game that stops in the middle of a race, or that a phone ends, lost all it had learnt of that race,
    // and each of them was a hitch again the next time.
    void keep_keys(std::chrono::nanoseconds quiet);
    // The driver's own cache, for pipelines made elsewhere (FSR 3's): they are found in it at the next start. After making some,
    // made_elsewhere() has the files written again, if the driver's cache has grown for them.
    VkPipelineCache driver_cache() const { return vk_cache_; }
    void made_elsewhere();
    // The worker ended (once it is done with the pipeline it is making) and what was made since kept on disk: before the
    // device goes, lost. The cache is of no use after.
    void stop();
    ~PipelineCache() { stop(); }
    // Waits until the worker has made every pipeline it found at the start (a development aid, for the bench).
    void wait_ahead();
    struct Counts {
        uint64_t ahead = 0;    // pipelines made by the worker: from the keys of an earlier run, and the specialised ones
        uint64_t drawing = 0;  // made when a draw needed them
        uint64_t waited = 0;   // draws that waited for the worker
        uint64_t drawing_ns = 0;  // the time making those a draw needed took
    };
    Counts counts() const { return {made_ahead_.load(), made_drawing_.load(), waited_.load(), made_drawing_ns_.load()}; }
    // When the last pipeline was made for a draw, as a count of saves asked for (renderer.cpp asks at quiet times).
    uint64_t made_since_save() const { return made_since_save_.load(); }

private:
    // A program's module in one of its forms (shaders.hpp: 0 the plain one), made the first time it is drawn with.
    // What the driver says where it can't be.
    VkResult module_of(const qilin::rt::TranslatedShader& s, unsigned form, VkShaderModule& module);
    // The pipeline a key describes (on whichever thread asks), or null for one this device can't make (a recorded key).
    VkPipeline make(const PipelineKey& key, bool recorded);
    void worker();
    void make_pipelines();  // (the worker's work)
    void write_files(bool now);
    void write_keys();
    static std::vector<uint8_t> keys_file(std::vector<PipelineKey> keys, uint64_t& hash);

    const qilin::host::Gpu* gpu_ = nullptr;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkFormat depth_format_ = VK_FORMAT_UNDEFINED;
    bool float_blend_ = false, float_linear_ = false;  // R32_SFLOAT: blended as a colour attachment, filtered when sampled
    VkPipelineCache vk_cache_ = VK_NULL_HANDLE;
    size_t cache_bytes() const;               // what the driver's cache would take on disk now (0: it doesn't say)
    std::atomic<size_t> elsewhere_bytes_{0};  // ...and when last looked at for made_elsewhere: at the start, or since
    std::filesystem::path folder_;
    std::filesystem::path cache_path_;  // the driver's cache in it: this graphics card's own (start)
    std::unordered_map<uint64_t, const qilin::rt::TranslatedShader*> shaders_;  // by key

    std::mutex modules_mutex_;
    std::unordered_map<const qilin::rt::TranslatedShader*, std::array<VkShaderModule, qilin::rt::kShaderForms>> modules_;  // by program, then its form

    // The pipelines made, by key; a null one is being made (by the worker or a draw), and is waited for.
    std::mutex mutex_;
    std::condition_variable made_;
    std::unordered_map<PipelineKey, VkPipeline, WordsHash> pipelines_;
    std::unordered_set<PipelineKey, WordsHash> refused_;  // those the driver wouldn't make for a draw (under mutex_)
    PipelineKey last_key_{};                     // the last draw's key (the RSX's thread alone),
    VkPipeline last_pipeline_ = VK_NULL_HANDLE;  // and its pipeline,
    bool standing_in_ = false;                   // whether that is the general one, for want of the specialised,
    uint64_t special_seen_ = 0;                  // and how many of those had been made when it was looked for
    struct Found {
        PipelineKey key{};
        VkPipeline pipeline = VK_NULL_HANDLE;
    };
    std::array<Found, 64> found_{};  // pipelines found lately, by a mix of their keys, none a stand-in (the RSX's thread alone)

    // The worker: the recorded keys to make, then saves when asked.
    std::vector<PipelineKey> ahead_;
    std::vector<bool> unrecorded_;  // by ahead_'s index: a built-in key, or one that follows from another, the data folder's file doesn't hold
    size_t general_ = 0;            // how many of ahead_ are general pipelines: they come first
    std::deque<PipelineKey> special_;  // the specialised ones draws have asked for, to make (under mutex_, as the next three)
    std::unordered_set<PipelineKey, WordsHash> special_asked_;  // every one asked for or recorded: each is made once
    std::chrono::steady_clock::time_point last_special_{};
    bool working_ = false;  // whether there is a worker
    std::atomic<uint64_t> made_special_{0};
    bool keys_asked_ = false;                                // (keep_keys, under mutex_)
    uint64_t keys_kept_ = 0, keys_seen_ = 0;                 // how many were made when the keys were last asked to be written, and
    std::chrono::steady_clock::time_point keys_quiet_from_{};  // when last looked at; and since when no more (the drawing thread alone)
    bool ahead_done_ = false, save_asked_ = false, stopping_ = false;
    static constexpr std::chrono::seconds kFirstRetry{3}, kLongestRetry{300};
    std::chrono::steady_clock::time_point retry_after_{};  // under mutex_, as the next:
    std::chrono::seconds retry_wait_ = kFirstRetry;        // how long the next failed save is left
    std::condition_variable work_;
    std::thread thread_;
    std::mutex files_mutex_;  // (one writer of the files at a time)
    // What each file holds, as last read or written, by its header's length and hash (under files_mutex_; at first, nothing).
    struct OnDisk {
        uint64_t bytes = 0, hash = 0;
        bool operator==(const OnDisk&) const = default;
    } keys_on_disk_, cache_on_disk_;
    std::atomic<uint64_t> made_ahead_{0}, made_drawing_{0}, waited_{0}, made_since_save_{0}, made_drawing_ns_{0};

    std::array<bool, 256> native_{};  // the attributes' own formats the GPU reads, by vertex_format's byte
    std::unordered_map<std::array<uint32_t, 6>, VkSampler, WordsHash> samplers_;  // by the fields they're made from
};

}  // namespace rr7
