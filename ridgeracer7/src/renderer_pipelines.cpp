#include "renderer_pipelines.hpp"
#include "qilin/host/cache_file.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "lower_thread.hpp"
#include "render_formats.hpp"
#include "pipeline_seed.inc"  // kPipelineSeed: pipelines.keys as the runs made while making this build left it (tools/make_pipeline_seed.py)
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"
#include "qilin/rt/thread.hpp"

namespace rr7 {

namespace {

using qilin::rt::fatal;
namespace host = qilin::host;

}  // namespace

VkResult PipelineCache::module_of(const qilin::rt::TranslatedShader& s, unsigned form, VkShaderModule& module) {
    const std::lock_guard lock(modules_mutex_);
    auto& m = modules_[&s][form];
    if (!m) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = (form ? s.variant_words[form] : s.spirv_words) * 4;
        info.pCode = form ? s.variant_spirv[form] : s.spirv;
        if (!info.pCode) fatal("the %s program at %08x has no form %u", s.vertex ? "vertex" : "fragment", s.address, form);
        if (const VkResult made = vkCreateShaderModule(gpu_->device, &info, nullptr, &m); made != VK_SUCCESS) return m = VK_NULL_HANDLE, made;
    }
    module = m;
    return VK_SUCCESS;
}

namespace {

VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: fatal("blend factor %#x, which the renderer doesn't take yet", f);
    }
}
VkBlendOp blend_op(uint32_t e) {
    bool approximated = false;
    const VkBlendOp op = blend_equation_op(e, approximated);
    if (approximated) {
        // (Said once an equation, from whichever thread makes the pipeline.)
        static std::array<std::atomic<bool>, 3> said{};
        if (!said[e - 0xf005].exchange(true))
            qilin::rt::log("renderer: blend equation %#x (signed) is drawn as its unsigned form, without the half's bias the RSX gives each colour", e);
    }
    return op;
}

VkSamplerAddressMode address_mode(uint32_t mode) {
    switch (mode) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
}

}  // namespace

VkBlendOp blend_equation_op(uint32_t equation, bool& approximated) {
    approximated = false;
    switch (equation) {
    case 0x8006: return VK_BLEND_OP_ADD;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800a: return VK_BLEND_OP_SUBTRACT;
    case 0x800b: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0xf005: approximated = true; return VK_BLEND_OP_REVERSE_SUBTRACT;  // FUNC_REVERSE_SUBTRACT_SIGNED
    case 0xf006:                                                             // FUNC_ADD_SIGNED
    case 0xf007: approximated = true; return VK_BLEND_OP_ADD;                // FUNC_REVERSE_ADD_SIGNED (addition either way)
    default: fatal("blend equation %#x, which the RSX doesn't have", equation);
    }
}

bool blends_with_constant(const Draw& d) {
    return d.blend && (constant_blend_factor(d.blend_src & 0xffff) || constant_blend_factor(d.blend_src >> 16) || constant_blend_factor(d.blend_dst & 0xffff) ||
                       constant_blend_factor(d.blend_dst >> 16));
}

std::array<float, 4> blend_constant_colour(uint32_t color, uint32_t color2, uint32_t surface_format) {
    if (surface_format == 11) {
        // IEEE half: 1 sign, 5 exponent (bias 15), 10 mantissa; subnormals, infinities and NaNs as such.
        const auto half = [](uint32_t h) {
            const uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
            float v;
            if (exponent == 0) v = std::ldexp(static_cast<float>(mantissa), -24);
            else if (exponent == 31) v = mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
            else v = std::ldexp(static_cast<float>(mantissa | 0x400), static_cast<int>(exponent) - 25);
            return sign ? -v : v;
        };
        return {half(color & 0xffff), half(color >> 16), half(color2 & 0xffff), half(color2 >> 16)};
    }
    const auto byte = [&](unsigned shift) { return static_cast<float>((color >> shift) & 0xff) / 255.0f; };
    return {byte(16), byte(8), byte(0), byte(24)};
}

VkSampler PipelineCache::sampler(uint32_t unit, const SamplerFields& s) {
    const float bias_limit = gpu_->properties.limits.maxSamplerLodBias;
    const float bias = gpu_->sampler_lod_bias ? std::clamp(s.bias, -bias_limit, bias_limit) : 0.0f;  // (a Mac's driver may have none)
    const float min_lod = s.mip ? s.min_lod : 0.0f;
    const float max_lod = s.mip ? std::max(s.min_lod, s.max_lod) : 0.25f;
    const float anisotropy = std::min(static_cast<float>(s.anisotropy), gpu_->max_anisotropy);
    // Mip counts belong to the image view. The border's colour counts in every mode made CLAMP_TO_BORDER, not only
    // BORDER (4): by that one alone, a texture with CLAMP was given the sampler, and the border, of another.
    const bool bordered = std::ranges::any_of(s.wrap, [](uint32_t mode) { return address_mode(mode) == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; });
    const uint32_t border = bordered ? s.border : 0;
    // Magnification and minification use one bit each, mip mode uses two, and each wrap mode uses three.
    const uint32_t modes = s.mag | (s.min << 1) | (s.mip << 2) | (s.wrap[0] << 4) | (s.wrap[1] << 7) | (s.wrap[2] << 10);
    const std::array<uint32_t, 6> key{modes, std::bit_cast<uint32_t>(bias), std::bit_cast<uint32_t>(min_lod),
                                      std::bit_cast<uint32_t>(max_lod), std::bit_cast<uint32_t>(anisotropy), border};
    VkSampler& made = samplers_[key];
    if (made) return made;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = s.mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = s.min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = s.mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = address_mode(s.wrap[0]), info.addressModeV = address_mode(s.wrap[1]), info.addressModeW = address_mode(s.wrap[2]);
    info.mipLodBias = bias;
    // With no mipmapping, level 0 alone (Vulkan's way of saying so: a range of a quarter).
    info.minLod = min_lod;
    info.maxLod = max_lod;
    info.anisotropyEnable = anisotropy > 1.0f;
    info.maxAnisotropy = anisotropy;
    // (Every mode drawn with the border, not only BORDER (4): CLAMP and the mirror-once ones are made CLAMP_TO_BORDER too
    // (address_mode), and were drawn with transparent black whatever the game's border colour.)
    if (bordered) {
        // The border colour (A, R, G, B): Vulkan's three standard ones are taken.
        switch (s.border) {
        case 0x00000000u: info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK; break;
        case 0xff000000u: info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; break;
        case 0xffffffffu: info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE; break;
        default: {
            // Another: the nearest of the three (by its alpha, then its brightness), said once for each colour, where
            // the game ended here.
            const uint32_t a = s.border >> 24, r = (s.border >> 16) & 0xff, g = (s.border >> 8) & 0xff, b = s.border & 0xff;
            info.borderColor = a < 0x80 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                             : r * 299 + g * 587 + b * 114 >= 0x80 * 1000 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                                           : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
            static std::set<uint32_t> said;
            if (said.insert(s.border).second)
                qilin::rt::log("renderer: texture %u's border colour %08x isn't one Vulkan has: drawn with %s", unit, s.border,
                               info.borderColor == VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK ? "transparent black"
                               : info.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE   ? "white" : "black");
            break;
        }
        }
    }
    host::check(vkCreateSampler(gpu_->device, &info, nullptr, &made), "vkCreateSampler");
    return made;
}

namespace {

VkCompareOp compare_op(uint32_t f) { return static_cast<VkCompareOp>(f - 0x200); }  // OpenGL's order is Vulkan's

VkStencilOp stencil_op(uint32_t op) {
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1e00: return VK_STENCIL_OP_KEEP;
    case 0x1e01: return VK_STENCIL_OP_REPLACE;
    case 0x1e02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1e03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150a: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: fatal("a stencil operation %#x, which the renderer doesn't know", op);
    }
}
VkStencilOpState stencil_state(const Draw::Stencil& s) {
    VkStencilOpState v{};
    v.failOp = stencil_op(s.fail), v.depthFailOp = stencil_op(s.zfail), v.passOp = stencil_op(s.zpass);
    v.compareOp = compare_op(s.func), v.compareMask = s.func_mask, v.writeMask = s.write_mask, v.reference = s.ref;
    return v;
}

static_assert(VK_LOGIC_OP_CLEAR == 0 && VK_LOGIC_OP_COPY == 3 && VK_LOGIC_OP_XOR == 6 && VK_LOGIC_OP_SET == 15, "Vulkan lists the logic operations in OpenGL's order (logic_op)");

// A topology's class, which a pipeline fixes (Vulkan 1.3 sets the topology per draw only within one), and the class's list
// topology a pipeline is made with.
uint32_t topology_class(VkPrimitiveTopology t) {
    switch (t) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return 0;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return 1;
    default: return 2;
    }
}
constexpr VkPrimitiveTopology kClassTopology[3] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};

uint64_t fnv64(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// The files kept in the data folder: the driver's pipeline cache behind a header of ours (the device and driver it was
// written by, its length and hash: a cache from another device or driver, or a damaged one, is not given to the driver), and
// the keys of the pipelines made (behind their layout's version, their count and hash).
constexpr char kCacheMagic[8] = {'R', 'R', '7', 'P', 'C', 'A', 'C', 'H'};
constexpr char kKeysMagic[8] = {'R', 'R', '7', 'P', 'K', 'E', 'Y', 'S'};
constexpr uint32_t kCacheVersion = 2;  // 2: the fragment programs without OpQuantizeToF16; what the driver made of the ones before is of no use
constexpr const char* kCacheFile = "pipelines.cache";
constexpr const char* kKeysFile = "pipelines.keys";

struct CacheHeader {
    char magic[8];
    uint32_t version, vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    uint64_t bytes, hash;
};
CacheHeader cache_header(const host::Gpu& gpu, uint64_t bytes, uint64_t hash) {
    CacheHeader h{};
    std::memcpy(h.magic, kCacheMagic, sizeof h.magic);
    h.version = kCacheVersion, h.vendor = gpu.properties.vendorID, h.device = gpu.properties.deviceID, h.driver = gpu.properties.driverVersion;
    std::memcpy(h.uuid, gpu.properties.pipelineCacheUUID, VK_UUID_SIZE);
    h.bytes = bytes, h.hash = hash;
    return h;
}
struct KeysHeader {
    char magic[8];
    uint32_t version, count;
    uint64_t hash;
};

std::vector<uint8_t> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    std::vector<uint8_t> bytes;
    if (size <= 0 || static_cast<uintmax_t>(size) > bytes.max_size() || size > std::numeric_limits<std::streamsize>::max()) return {};
    bytes.resize(static_cast<size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) || in.peek() != std::char_traits<char>::eof()) return {};
    return bytes;
}
// Written whole or not at all: to a file beside it, then put in its place.
bool write_file(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    return qilin::host::cache_file::write(path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

// The keys in a pipelines.keys file's bytes (or the seed's), added to `out` unless `seen` has them. False if they are of
// another version, or damaged.
bool read_keys(const uint8_t* bytes, size_t size, std::vector<PipelineKey>& out, std::unordered_set<PipelineKey, WordsHash>& seen) {
    if (size < sizeof(KeysHeader)) return false;
    KeysHeader h;
    std::memcpy(&h, bytes, sizeof h);
    const size_t body = size - sizeof h;
    if (std::memcmp(h.magic, kKeysMagic, sizeof h.magic) != 0 || h.version != kPipelineKeyVersion || body != size_t{h.count} * sizeof(PipelineKey) ||
        h.hash != fnv64(bytes + sizeof h, body))
        return false;
    for (uint32_t i = 0; i < h.count; ++i) {
        PipelineKey k;
        std::memcpy(k.data(), bytes + sizeof h + size_t{i} * sizeof k, sizeof k);
        if (seen.insert(k).second) out.push_back(k);
    }
    return true;
}
template <class T>
void append(std::vector<uint8_t>& out, const T& v) {
    const auto* b = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), b, b + sizeof v);
}

// The driver's cache as its file has it, behind the header (also in `h`); empty if the driver doesn't give it.
std::vector<uint8_t> driver_cache_file(const host::Gpu& gpu, VkPipelineCache cache, CacheHeader& h) {
    std::vector<uint8_t> out;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t bytes = 0;
        if (vkGetPipelineCacheData(gpu.device, cache, &bytes, nullptr) != VK_SUCCESS || !bytes || bytes > out.max_size() - sizeof(CacheHeader)) return {};
        out.resize(sizeof(CacheHeader) + bytes);
        uint8_t* const payload = out.data() + sizeof(CacheHeader);
        const VkResult result = vkGetPipelineCacheData(gpu.device, cache, &bytes, payload);
        if (result == VK_INCOMPLETE) continue;  // another pipeline made the cache grow between calls
        if (result != VK_SUCCESS || !bytes || bytes > out.size() - sizeof(CacheHeader)) return {};
        h = cache_header(gpu, bytes, fnv64(payload, bytes));
        std::memcpy(out.data(), &h, sizeof h);
        out.resize(sizeof h + bytes);
        return out;
    }
    return {};
}

}  // namespace

VkPrimitiveTopology vulkan_topology(Topology t) {
    switch (t) {
    case Topology::points: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case Topology::lines: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case Topology::line_strip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case Topology::triangles: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case Topology::triangle_strip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VertexInput vertex_input(uint8_t f) {
    if (f == kVertexFloats) return {};
    if (f == kVertexConstant) return {VK_FORMAT_R32G32B32A32_SFLOAT, 16, true};
    // By the RSX's type (S1, F, SF, UB, S32K, -, UB256) and size (three 8- and 16-bit components given as four).
    static constexpr VkFormat kFormats[8][4] = {
        {},
        {VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_SNORM},
        {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT},
        {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT},
        {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM},
        {VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED},
        {},
        {VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_USCALED},
    };
    if (!vertex_format_native(f)) fatal("a vertex format %02x, which the renderer doesn't make", f);
    return {kFormats[f & 0xf][(f >> 4) - 1], native_stride(f), false};
}

uint8_t PipelineCache::vertex_format(uint32_t format_word) const {
    const uint32_t type = format_word & 0xf, size = (format_word >> 4) & 0xf;
    if (size == 0) return kVertexConstant;
    const auto f = static_cast<uint8_t>(type | size << 4);
    return vertex_format_native(f) && native_[f] ? f : kVertexFloats;
}

DynamicState dynamic_state(const Draw& d, VkPrimitiveTopology topology, const Rasterisation& rasterising, bool gpu_depth_bounds) {
    DynamicState s;
    s.topology = topology;
    // Culling (OpenGL's faces: front 0x404, back 0x405, both 0x408; windings: clockwise 0x900, anticlockwise 0x901). The
    // winding is in window coordinates, which count down from the top as Vulkan's framebuffer does (rsx.cpp: the window's
    // origin), so the RSX's anticlockwise is Vulkan's (*a stated reading, held to the picture*).
    if (d.cull) {
        switch (d.cull_face) {
        case 0x404: s.cull = VK_CULL_MODE_FRONT_BIT; break;
        case 0x405: s.cull = VK_CULL_MODE_BACK_BIT; break;
        case 0x408: s.cull = VK_CULL_MODE_FRONT_AND_BACK; break;
        default: fatal("culling of face %#x", d.cull_face);
        }
    }
    if (d.front_face != 0x900 && d.front_face != 0x901 && d.cull) fatal("a front face of %#x", d.front_face);
    s.front = d.front_face == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    if (rasterising.depth_bias) s.bias = VK_TRUE, s.bias_slope = d.bias_factor, s.bias_constant = d.bias_units;
    if (d.depth_test) {
        s.depth_test = VK_TRUE;
        s.depth_write = d.depth_write ? VK_TRUE : VK_FALSE;
        s.depth_compare = compare_op(d.depth_func);
    }
    if (d.depth_bounds && gpu_depth_bounds) {
        // Vulkan takes bounds within [0, 1] only; the depth stored is within it, so clamping them changes no result.
        s.bounds_test = VK_TRUE;
        s.bounds_min = std::clamp(d.bounds_min, 0.0f, 1.0f), s.bounds_max = std::clamp(d.bounds_max, 0.0f, 1.0f);
    }
    if (d.stencil_test) {
        s.stencil_test = VK_TRUE;
        s.stencil_front = stencil_state(d.stencil_front), s.stencil_back = stencil_state(d.stencil_back);
    }
    // (Unblended draws, and blending with no constant factor, leave them 0, so that they aren't set again for nothing.)
    if (blends_with_constant(d)) s.blend_constants = blend_constant_colour(d.blend_color, d.blend_color2, d.color.format);
    return s;
}

void set_depth_bias(VkCommandBuffer cmd, float constant, float slope, const DepthBiasForm& form) {
    if (!form.unorm) {
        vkCmdSetDepthBias(cmd, constant, 0.0f, slope);
        return;
    }
    VkDepthBiasRepresentationInfoEXT representation{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT};
    representation.depthBiasRepresentation = VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT;
    representation.depthBiasExact = form.exact ? VK_TRUE : VK_FALSE;
    VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &representation};
    info.depthBiasConstantFactor = constant, info.depthBiasClamp = 0.0f, info.depthBiasSlopeFactor = slope;
    vkCmdSetDepthBias2EXT(cmd, &info);
}

void set_dynamic_state(VkCommandBuffer cmd, const DynamicState& want, const DynamicState* have, bool bounds_dynamic, const DepthBiasForm& bias_form) {
    if (!have || have->topology != want.topology) vkCmdSetPrimitiveTopology(cmd, want.topology);
    if (!have || have->restart != want.restart) vkCmdSetPrimitiveRestartEnable(cmd, want.restart);
    if (!have || have->cull != want.cull) vkCmdSetCullMode(cmd, want.cull);
    if (!have || have->front != want.front) vkCmdSetFrontFace(cmd, want.front);
    if (!have || have->depth_test != want.depth_test) vkCmdSetDepthTestEnable(cmd, want.depth_test);
    if (!have || have->depth_write != want.depth_write) vkCmdSetDepthWriteEnable(cmd, want.depth_write);
    if (!have || have->depth_compare != want.depth_compare) vkCmdSetDepthCompareOp(cmd, want.depth_compare);
    if (bounds_dynamic) {
        if (!have || have->bounds_test != want.bounds_test) vkCmdSetDepthBoundsTestEnable(cmd, want.bounds_test);
        if (!have || have->bounds_min != want.bounds_min || have->bounds_max != want.bounds_max) vkCmdSetDepthBounds(cmd, want.bounds_min, want.bounds_max);
    }
    if (!have || have->bias != want.bias) vkCmdSetDepthBiasEnable(cmd, want.bias);
    if (!have || have->bias_constant != want.bias_constant || have->bias_slope != want.bias_slope) set_depth_bias(cmd, want.bias_constant, want.bias_slope, bias_form);
    if (!have || have->stencil_test != want.stencil_test) vkCmdSetStencilTestEnable(cmd, want.stencil_test);
    if (!have || have->blend_constants != want.blend_constants) vkCmdSetBlendConstants(cmd, want.blend_constants.data());
    // Each face's operations, masks and reference, the two faces in one command where they agree.
    const auto faces = [&](auto same, auto set) {
        const bool front = !have || !same(have->stencil_front, want.stencil_front), back = !have || !same(have->stencil_back, want.stencil_back);
        if (front && back && same(want.stencil_front, want.stencil_back)) set(VK_STENCIL_FACE_FRONT_AND_BACK, want.stencil_front);
        else {
            if (front) set(VK_STENCIL_FACE_FRONT_BIT, want.stencil_front);
            if (back) set(VK_STENCIL_FACE_BACK_BIT, want.stencil_back);
        }
    };
    faces([](const VkStencilOpState& a, const VkStencilOpState& b) { return a.failOp == b.failOp && a.passOp == b.passOp && a.depthFailOp == b.depthFailOp && a.compareOp == b.compareOp; },
          [&](VkStencilFaceFlags f, const VkStencilOpState& s) { vkCmdSetStencilOp(cmd, f, s.failOp, s.passOp, s.depthFailOp, s.compareOp); });
    faces([](const VkStencilOpState& a, const VkStencilOpState& b) { return a.compareMask == b.compareMask; },
          [&](VkStencilFaceFlags f, const VkStencilOpState& s) { vkCmdSetStencilCompareMask(cmd, f, s.compareMask); });
    faces([](const VkStencilOpState& a, const VkStencilOpState& b) { return a.writeMask == b.writeMask; },
          [&](VkStencilFaceFlags f, const VkStencilOpState& s) { vkCmdSetStencilWriteMask(cmd, f, s.writeMask); });
    faces([](const VkStencilOpState& a, const VkStencilOpState& b) { return a.reference == b.reference; },
          [&](VkStencilFaceFlags f, const VkStencilOpState& s) { vkCmdSetStencilReference(cmd, f, s.reference); });
}

PipelineKey PipelineCache::key(const Draw& d, const qilin::rt::TranslatedShader& vs, const qilin::rt::TranslatedShader& fs, const Forms& forms, VkFormat format,
                               VkPrimitiveTopology topology, const Rasterisation& rasterising, const std::array<uint8_t, 16>& vertex_formats) const {
    uint32_t logic = 0;
    const bool floating_colour = format == VK_FORMAT_R32_SFLOAT;
    const bool hardware_logic = d.logic && !floating_colour && gpu_->logic_op;
    // (Never into a 32-bit float surface: the RSX doesn't blend those, whatever SET_BLEND_ENABLE says, and the colour
    // is written as the program gives it. Blended where the GPU could, the surface took a mix the console never made.)
    const bool blend = d.blend && (!d.logic || hardware_logic) && !floating_colour;
    bool suppress_writes = false;
    if (d.logic) {
        // Logic operations replace blending. A zero write mask implements NO_OP
        // when hardware logic is unavailable. Other operations fall back to a copy.
        const std::optional<uint32_t> op = logic_op(d.logic_op);
        if (!op) fatal("a logic operation %#x, which the renderer doesn't know", d.logic_op);
        if (hardware_logic) logic = *op;
        else suppress_writes = !floating_colour && *op == VK_LOGIC_OP_NO_OP;
    }
    // The RSX's colour mask is blue bit 0, green 8, red 16, alpha 24.
    constexpr VkColorComponentFlags kR = VK_COLOR_COMPONENT_R_BIT, kG = VK_COLOR_COMPONENT_G_BIT, kB = VK_COLOR_COMPONENT_B_BIT,
                                    kA = VK_COLOR_COMPONENT_A_BIT, kNone = 0;
    const uint32_t write_mask = ((d.color_mask >> 16) & 1 ? kR : kNone) | ((d.color_mask >> 8) & 1 ? kG : kNone) |
                                (d.color_mask & 1 ? kB : kNone) | ((d.color_mask >> 24) & 1 ? kA : kNone);
    PipelineKey k{};
    k[0] = static_cast<uint32_t>(vs.key), k[1] = static_cast<uint32_t>(vs.key >> 32), k[2] = static_cast<uint32_t>(fs.key), k[3] = static_cast<uint32_t>(fs.key >> 32);
    k[4] = forms.vertex | forms.fragment << 8 | topology_class(topology) << 16 | static_cast<uint32_t>(rasterising.mode) << 20 | uint32_t{d.depth_surface} << 24 |
           uint32_t{blend} << 25 | uint32_t{hardware_logic} << 26 | uint32_t{d.depth_clipped()} << 27;
    // What of its programs this draw has no use for (every side of the alpha test passing: it discards nothing).
    if (d.alpha_test[4] >= 0.5f && d.alpha_test[5] >= 0.5f && d.alpha_test[6] >= 0.5f) k[4] |= kKeyNoAlphaTest;
    if (renderer_widescreen() == 1.0f) k[4] |= kKeyNeverWide;
    k[5] = forms.vertex == 1 ? d.clip_planes : forms.vertex == qilin::rt::kPointsForm ? std::bit_cast<uint32_t>(forms.point_size) : 0;
    k[6] = static_cast<uint32_t>(format);
    k[7] = suppress_writes ? 0u : write_mask;
    if (blend) k[8] = d.blend_src, k[9] = d.blend_dst, k[10] = d.blend_equation;
    k[11] = logic;
    for (uint32_t a = 0; a < 16; ++a) k[12 + a / 4] |= uint32_t{vertex_formats[a]} << (8 * (a % 4));
    return k;
}

VkPipeline PipelineCache::make(const PipelineKey& k, bool recorded) {
    const auto shader = [&](uint32_t lo, uint32_t hi, bool vertex) -> const qilin::rt::TranslatedShader* {
        const auto it = shaders_.find(uint64_t{lo} | uint64_t{hi} << 32);
        if (it == shaders_.end() || it->second->vertex != vertex) {
            if (!recorded) fatal("a pipeline's %s program (key %08x%08x) isn't among the translated", vertex ? "vertex" : "fragment", hi, lo);
            return nullptr;
        }
        return it->second;
    };
    const qilin::rt::TranslatedShader* vs = shader(k[0], k[1], true);
    const qilin::rt::TranslatedShader* fs = shader(k[2], k[3], false);
    const unsigned vertex_form = k[4] & 0xff, fragment_form = (k[4] >> 8) & 0xff, topology = (k[4] >> 16) & 0xf;
    const auto mode = static_cast<PolygonMode>((k[4] >> 20) & 0xf);
    const bool depth_attachment = (k[4] >> 24) & 1, blend_on = (k[4] >> 25) & 1, logic_on = (k[4] >> 26) & 1, depth_clipped = (k[4] >> 27) & 1;
    const bool sized_points = vertex_form == qilin::rt::kPointsForm;
    const float point_size = sized_points ? std::bit_cast<float>(k[5]) : 1.0f;
    if (recorded) {
        // (A key written by an earlier run, perhaps on another device: made only if this one can.)
        if (!vs || !fs || vertex_form >= qilin::rt::kShaderForms || fragment_form >= qilin::rt::kShaderForms ||
            (vertex_form == qilin::rt::kWrapForm) != (fragment_form == qilin::rt::kWrapForm) || topology > 2 || (vertex_form && !vs->variant_spirv[vertex_form]) ||
            (fragment_form && !fs->variant_spirv[fragment_form]) || (logic_on && !gpu_->logic_op) || (mode != PolygonMode::fill && !gpu_->fill_non_solid) ||
            (vertex_form == 1 && !gpu_->clip_distance) || fragment_form == qilin::rt::kPointsForm ||
            (sized_points && (topology != 0 || !(point_size >= 1.0f && point_size <= std::max(gpu_->max_point_size, 1.0f)))) || (k[6] != VK_FORMAT_R8G8B8A8_UNORM && k[6] != VK_FORMAT_R32_SFLOAT) ||
            (blend_on && k[6] == VK_FORMAT_R32_SFLOAT && !float_blend_))
            return VK_NULL_HANDLE;
        for (uint32_t a = 0; a < 16; ++a)
            if (const uint8_t f = static_cast<uint8_t>(k[12 + a / 4] >> (8 * (a % 4))); f && !vertex_format_usable(f)) return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].pName = "main";
    // The vertex program's specialisation constants (rsx_spirv.hpp): the clip form's planes' tests, 0 to 5, 6, whether the
    // picture may be wider than the game's, and 7, the points form's size. A constant the program doesn't have is passed over.
    std::array<uint32_t, 8> vertex_constants{};
    for (uint32_t n = 0; n < 6 && !sized_points; ++n) vertex_constants[n] = (k[5] >> (4 * n)) & 0xf;
    vertex_constants[6] = k[4] & kKeyNeverWide ? VK_FALSE : VK_TRUE;
    vertex_constants[7] = std::bit_cast<uint32_t>(point_size);
    std::array<VkSpecializationMapEntry, 8> vertex_entries{};
    for (uint32_t n = 0; n < 8; ++n) vertex_entries[n] = {n, n * 4, 4};
    const uint32_t first_entry = vertex_form == 1 ? 0 : 6;
    const VkSpecializationInfo vertex_info{(sized_points ? 8 : 7) - first_entry, &vertex_entries[first_entry], sizeof vertex_constants, vertex_constants.data()};
    stages[0].pSpecializationInfo = &vertex_info;
    // The fragment program's: 0, whether its alpha test is made.
    const VkBool32 alpha_tested = k[4] & kKeyNoAlphaTest ? VK_FALSE : VK_TRUE;
    const VkSpecializationMapEntry fragment_entry{0, 0, sizeof alpha_tested};
    const VkSpecializationInfo fragment_info{1, &fragment_entry, sizeof alpha_tested, &alpha_tested};
    stages[1].pSpecializationInfo = &fragment_info;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].pName = "main";
    std::array<VkVertexInputBindingDescription, 16> bindings{};
    std::array<VkVertexInputAttributeDescription, 16> attributes{};
    uint32_t inputs = 0;
    for (uint32_t a = 0; a < 16; ++a)
        if (const uint8_t f = static_cast<uint8_t>(k[12 + a / 4] >> (8 * (a % 4)))) {
            const VertexInput in = vertex_input(f);
            bindings[inputs] = {a, in.stride, in.per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            attributes[inputs] = {a, a, static_cast<VkFormat>(in.format), 0};
            ++inputs;
        }
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex.vertexBindingDescriptionCount = inputs, vertex.pVertexBindingDescriptions = bindings.data();
    vertex.vertexAttributeDescriptionCount = inputs, vertex.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = kClassTopology[topology];  // (the draw's own, of this class, is dynamic)
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1, viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1.0f;
    // (Where the GPU has no depth clamp, clipped at the range: said once, by the renderer.)
    // (RR7_NO_DEPTH_CLAMP=1, a development aid for comparing pictures: clipped at the range whatever the game asks.)
    static const bool no_depth_clamp = std::getenv("RR7_NO_DEPTH_CLAMP") != nullptr;
    raster.depthClampEnable = !depth_clipped && gpu_->depth_clamp && !no_depth_clamp ? VK_TRUE : VK_FALSE;
    raster.polygonMode = mode == PolygonMode::line ? VK_POLYGON_MODE_LINE : mode == PolygonMode::point ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_FILL;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = k[7];
    if (blend_on) {
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = blend_factor(k[8] & 0xffff), blend.srcAlphaBlendFactor = blend_factor(k[8] >> 16);
        blend.dstColorBlendFactor = blend_factor(k[9] & 0xffff), blend.dstAlphaBlendFactor = blend_factor(k[9] >> 16);
        blend.colorBlendOp = blend_op(k[10] & 0xffff), blend.alphaBlendOp = blend_op(k[10] >> 16);
    }
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1, blending.pAttachments = &blend;
    if (logic_on) blending.logicOpEnable = VK_TRUE, blending.logicOp = static_cast<VkLogicOp>(k[11]);
    // Everything extended dynamic state 1 and 2 set per draw (set_dynamic_state), primitive restart among them (on for a strip
    // that restarts: render_state.hpp's assemble); the depth bounds only where the GPU has the test.
    std::array<VkDynamicState, 20> dynamic_states{};
    uint32_t dynamic_count = 0;
    for (const VkDynamicState s : {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_CULL_MODE,
                                   VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                   VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                                   VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                   VK_DYNAMIC_STATE_BLEND_CONSTANTS})
        dynamic_states[dynamic_count++] = s;
    if (bounds_dynamic()) dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, dynamic_states[dynamic_count++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = dynamic_count, dynamic.pDynamicStates = dynamic_states.data();
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    const VkFormat format = static_cast<VkFormat>(k[6]);
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1, rendering.pColorAttachmentFormats = &format;
    if (depth_attachment) rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = depth_format_;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = 2, info.pStages = stages;
    info.pVertexInputState = &vertex, info.pInputAssemblyState = &assembly, info.pViewportState = &viewport;
    info.pRasterizationState = &raster, info.pMultisampleState = &multisample, info.pColorBlendState = &blending, info.pDynamicState = &dynamic;
    info.pDepthStencilState = &depth;
    info.layout = layout_;
    VkPipeline p = VK_NULL_HANDLE;
    // (Its programs given to the driver first: one it won't have, or has no memory for, is as the pipeline refused. The game ended for
    // it, even where no draw had asked for that program yet.)
    const auto create = [&] {
        VkResult r = module_of(*vs, vertex_form, stages[0].module);
        if (r == VK_SUCCESS) r = module_of(*fs, fragment_form, stages[1].module);
        return r == VK_SUCCESS ? vkCreateGraphicsPipelines(gpu_->device, vk_cache_, 1, &info, nullptr, &p) : r;
    };
    const VkResult made = recorded ? create() : host::when_memory_is_short(create);
    if (made == VK_SUCCESS) return p;
    // (One made ahead for which there is no memory just now is left: the game ended for it, though no draw may ever ask for
    // it. The draw that does makes it then, waiting for memory a while as other allocations do.)
    if (recorded && host::out_of_memory(made)) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) qilin::rt::log("memory is short: some pipelines aren't made ahead, but when a draw needs them (%s)", host::result_name(made));
        return VK_NULL_HANDLE;
    }
    // Memory run out or the device lost is the end, as anywhere (host::check says which). Anything else is the driver
    // refusing this one pipeline (its compiler turning down a program the translator wrote: Wind Waker HD's recomp met
    // one on NVIDIA's): said, the two programs saved for a report, and the game goes on without the draws that need it.
    if (made == VK_ERROR_OUT_OF_HOST_MEMORY || made == VK_ERROR_OUT_OF_DEVICE_MEMORY || made == VK_ERROR_DEVICE_LOST)
        host::check(made, "vkCreateGraphicsPipelines");
    std::string saved;
    if (!folder_.empty()) {
        const auto write = [&](const qilin::rt::TranslatedShader& program, unsigned form, uint32_t lo, uint32_t hi) {
            const uint32_t* words = form ? program.variant_spirv[form] : program.spirv;
            const size_t count = form ? program.variant_words[form] : program.spirv_words;
            char name[64];
            std::snprintf(name, sizeof name, "failed_%s_%08x%08x_%u.spv", program.vertex ? "vertex" : "fragment", hi, lo, form);
            const auto* bytes = reinterpret_cast<const uint8_t*>(words);
            if (words && write_file(folder_ / name, std::vector<uint8_t>(bytes, bytes + count * 4))) saved += std::string(saved.empty() ? "" : ", ") + name;
        };
        write(*vs, vertex_form, k[0], k[1]);
        write(*fs, fragment_form, k[2], k[3]);
    }
    qilin::rt::log("the graphics driver refused a pipeline (%s, %d): the vertex program %08x%08x (form %u) with the fragment program %08x%08x (form %u). "
                   "What is drawn with it is left out, and the game goes on%s%s%s",
                   host::result_name(made), static_cast<int>(made), k[1], k[0], vertex_form, k[3], k[2], fragment_form,
                   saved.empty() ? "" : "; the two programs are saved for a report as ", saved.c_str(),
                   saved.empty() ? "" : (" in " + qilin::utf8_path(folder_)).c_str());
    return VK_NULL_HANDLE;
}

VkPipeline PipelineCache::pipeline(const PipelineKey& wanted) {
    // (A draw like the one before, as most are: its pipeline without a look in the table, unless that was a stand-in and
    // the worker has made another specialised one since.)
    if (last_pipeline_ && wanted == last_key_ && (!standing_in_ || made_special_.load(std::memory_order_acquire) == special_seen_)) return last_pipeline_;
    // (Or like one shortly before: a scene goes back and forth between some tens of them. A pipeline once made stays, so
    // what was found needs no look in the table, nor its lock, which the worker holds as it makes others.)
    const uint32_t mixed = (wanted[0] ^ std::rotl(wanted[2], 7) ^ std::rotl(wanted[4], 13) ^ std::rotl(wanted[8], 19) ^ wanted[7]) * 0x9e3779b1u;
    Found& found = found_[mixed >> 26];
    static_assert(std::tuple_size_v<decltype(found_)> == size_t{1} << 6);
    if (found.pipeline && found.key == wanted) {
        last_key_ = wanted, standing_in_ = false;
        return last_pipeline_ = found.pipeline;
    }
    PipelineKey key = wanted;
    std::unique_lock lock(mutex_);
    // The specialised pipeline if it is there. If not, the general one, which draws the same, stands in for it while the
    // worker makes it: a draw never waits for a specialised one.
    standing_in_ = false;
    if ((wanted[4] & kKeySpecial) != 0) {
        special_seen_ = made_special_.load(std::memory_order_relaxed);
        if (const auto it = pipelines_.find(wanted); it != pipelines_.end() && it->second) {
            last_key_ = wanted, found = {wanted, it->second};
            return last_pipeline_ = it->second;
        }
        key[4] &= ~kKeySpecial;
        if (working_ && special_asked_.insert(wanted).second) special_.push_back(wanted), work_.notify_one();
        standing_in_ = true;
    }
    if (!refused_.empty() && refused_.contains(key)) return VK_NULL_HANDLE;  // (the driver won't make it: said when it refused)
    for (bool waited = false;;) {
        const auto it = pipelines_.find(key);
        if (it == pipelines_.end()) break;
        if (it->second) {
            last_key_ = wanted;
            if (!standing_in_) found = {wanted, it->second};
            return last_pipeline_ = it->second;
        }
        // (The worker is making it.)
        if (!waited) ++waited_, waited = true;
        made_.wait(lock);
    }
    pipelines_.emplace(key, VK_NULL_HANDLE);
    lock.unlock();
    const auto making = std::chrono::steady_clock::now();
    const VkPipeline p = make(key, false);
    const auto took = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - making).count());
    made_drawing_ns_ += took;
    // (Each one a draw waited for is a hitch in the frame: said, the first 40, with its key for pipeline_seed.inc.)
    if (const uint64_t n = made_drawing_.load() + 1; n <= 40)
        qilin::rt::log("the renderer made a pipeline when a draw needed it (%llu so far), in %.1f ms: vertex program %08x%08x, fragment program %08x%08x",
                       static_cast<unsigned long long>(n), static_cast<double>(took) / 1e6, key[1], key[0], key[3], key[2]);
    lock.lock();
    if (!p) {  // (refused by the driver: remembered, so that it is asked, and says so, once)
        pipelines_.erase(key);
        refused_.insert(key);
        made_.notify_all();
        return VK_NULL_HANDLE;
    }
    pipelines_[key] = p;
    made_.notify_all();
    ++made_drawing_, ++made_since_save_;
    last_key_ = wanted;
    return last_pipeline_ = p;
}

void PipelineCache::start(const host::Gpu& gpu, VkPipelineLayout layout, VkFormat depth_format, uint32_t scale, const std::filesystem::path& folder, bool anew) {
    gpu_ = &gpu, layout_ = layout, depth_format_ = depth_format, folder_ = folder;
    for (size_t i = 0; i < qilin::rt::kTranslatedShaderCount; ++i) shaders_[qilin::rt::kTranslatedShaders[i].key] = &qilin::rt::kTranslatedShaders[i];
    // The attributes' formats the GPU reads from a vertex buffer: the floats every attribute can be given as must be there;
    // the attributes' own formats are used where they are (each one missing named, and given as floats).
    const auto readable = [&](VkFormat f) {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &p);
        return (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    };
    {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, VK_FORMAT_R32_SFLOAT, &p);
        float_blend_ = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
        float_linear_ = (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    }
    if (!readable(VK_FORMAT_R32G32B32A32_SFLOAT)) fatal("the GPU reads no vertices of four floats (VK_FORMAT_R32G32B32A32_SFLOAT)");
    static constexpr const char* kTypes[8] = {"", "S1", "F", "SF", "UB", "S32K", "", "UB256"};
    for (uint32_t type = 1; type < 8; ++type)
        for (uint32_t size = 1; size <= 4; ++size) {
            const auto f = static_cast<uint8_t>(type | size << 4);
            if (!vertex_format_native(f)) continue;
            native_[f] = readable(vertex_input(f).format);
            if (!native_[f]) qilin::rt::log("the GPU reads no vertices of Vulkan format %d: the RSX's %s x%u is given to it as floats", static_cast<int>(vertex_input(f).format), kTypes[type], size);
        }
    // The driver's cache as an earlier run left it, if this device and driver wrote it and it is whole.
    std::vector<uint8_t> file;
    std::span<const uint8_t> data;
    if (!folder_.empty()) {
        // One card's cache in kCacheFile; another's (a laptop's second one, an external one) in a file with its numbers in the
        // name, so that going from one to the other and back doesn't make every pipeline again. (The same card with
        // another driver writes over its own.)
        cache_path_ = folder_ / kCacheFile;
        file = read_file(cache_path_);
        if (file.size() >= sizeof(CacheHeader)) {
            CacheHeader h;
            std::memcpy(&h, file.data(), sizeof h);
            if (std::memcmp(h.magic, kCacheMagic, sizeof h.magic) == 0 && (h.vendor != gpu.properties.vendorID || h.device != gpu.properties.deviceID)) {
                char own[64];
                std::snprintf(own, sizeof own, "pipelines-%04x-%04x.cache", gpu.properties.vendorID, gpu.properties.deviceID);
                cache_path_ = folder_ / own;
                file = read_file(cache_path_);
            }
        }
        if (file.size() >= sizeof(CacheHeader)) {
            CacheHeader h;
            std::memcpy(&h, file.data(), sizeof h);
            const auto body = std::span<const uint8_t>(file).subspan(sizeof h);
            const CacheHeader want = cache_header(gpu, body.size(), h.hash);
            if (anew) qilin::rt::log("renderer: the pipelines are made anew after the lost device, without the driver's cache on disk");
            else if (std::memcmp(&h, &want, sizeof h) == 0 && h.hash == fnv64(body.data(), body.size())) data = body, cache_on_disk_ = {h.bytes, h.hash};
            else qilin::rt::log("the pipeline cache on disk was written by another device, driver or version, or is damaged: not used");
        }
    }
    VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pci.initialDataSize = data.size(), pci.pInitialData = data.empty() ? nullptr : data.data();
    host::check(vkCreatePipelineCache(gpu.device, &pci, nullptr, &vk_cache_), "vkCreatePipelineCache");
    if (folder_.empty()) return;
    elsewhere_bytes_ = cache_bytes();
    // The pipelines seen while making this build (the seed: Mario Kart Double Dash's and Billy Hatcher's design), then those
    // an earlier run made, each once, made again on the worker before the game draws.
    std::vector<PipelineKey> recorded;
    std::unordered_set<PipelineKey, WordsHash> on_disk;
    const std::vector<uint8_t> keys = read_file(folder_ / kKeysFile);
    if (keys.size() >= sizeof(KeysHeader)) {
        KeysHeader h;
        std::memcpy(&h, keys.data(), sizeof h);
        if (read_keys(keys.data(), keys.size(), recorded, on_disk)) keys_on_disk_ = {keys.size(), h.hash};
        else qilin::rt::log("the pipelines recorded on disk are of another version, or damaged: not made ahead");
    }
    std::unordered_set<PipelineKey, WordsHash> seen;
    if (!read_keys(kPipelineSeed, sizeof kPipelineSeed, ahead_, seen))
        qilin::rt::log("the pipelines built in (pipeline_seed.inc) are of another version: not made ahead (tools/make_pipeline_seed.py makes them again)");
    const size_t seeded = ahead_.size();
    // The built-in ones the folder hasn't recorded are written to it once made, with the driver's cache, so that a first
    // run that makes none for a draw still leaves the cache for the next start.
    for (const PipelineKey& k : recorded)
        if (seen.insert(k).second) ahead_.push_back(k);
    const size_t known = ahead_.size();
    // Keys from before the forms round a cylinder have their programs in the plain ones: the pipelines of programs that have
    // both are made in those too, so that neither the built-in keys nor a player's have to be made again to be of use.
    for (size_t i = 0; i < known; ++i) {
        PipelineKey k = ahead_[i];
        if (k[4] & kKeyForms) continue;
        if (((k[4] >> 16) & 0xf) == 0) {
            // (Likewise those of points, from before the form that gives them their size: the RSX's 1, the only one the game sets.)
            const auto it = shaders_.find(uint64_t{k[0]} | uint64_t{k[1]} << 32);
            Forms forms;
            if (it == shaders_.end() || (it->second->outputs & (1u << 6))) continue;
            choose_points(1.0f, scale, gpu.max_point_size, *it->second, forms);
            if (!forms.vertex) continue;
            k[4] |= forms.vertex, k[5] = std::bit_cast<uint32_t>(forms.point_size);
            if (seen.insert(k).second) ahead_.push_back(k);
            continue;
        }
        const auto has_form = [&](uint32_t lo, uint32_t hi) {
            const auto it = shaders_.find(uint64_t{lo} | uint64_t{hi} << 32);
            return it != shaders_.end() && it->second->variant_spirv[qilin::rt::kWrapForm];
        };
        if (!has_form(k[0], k[1]) || !has_form(k[2], k[3])) continue;
        k[4] |= kKeyWrapForms;
        if (seen.insert(k).second) ahead_.push_back(k);
    }
    unrecorded_.resize(ahead_.size());
    for (size_t i = 0; i < ahead_.size(); ++i) unrecorded_[i] = !on_disk.contains(ahead_[i]);
    // The specialised ones after all the general ones: any of those stands in for its own, and nothing for it.
    std::vector<PipelineKey> special;
    for (size_t i = 0; i < ahead_.size();) {
        if (!(ahead_[i][4] & kKeySpecial)) {
            ++i;
            continue;
        }
        special.push_back(ahead_[i]);
        ahead_.erase(ahead_.begin() + static_cast<std::ptrdiff_t>(i));
        if (i < unrecorded_.size()) unrecorded_.erase(unrecorded_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    general_ = ahead_.size();
    ahead_.insert(ahead_.end(), special.begin(), special.end());
    special_asked_.insert(special.begin(), special.end());
    qilin::rt::log("the renderer makes %zu pipelines ahead (%zu built in, %zu more recorded by an earlier run, %zu for texture coordinates round a cylinder and points), with %zu bytes of the driver's cache",
                   ahead_.size(), seeded, known - seeded, ahead_.size() - known, data.size());
    qilin::rt::wanted_thread("making pipelines ahead", [this] {
        thread_ = std::thread([this] { worker(); });
        const std::lock_guard lock(mutex_);
        working_ = true;
    });
}

void PipelineCache::worker() {
    qilin::rt::name_this_thread("pipelines");
    try {
        make_pipelines();
    } catch (const host::DeviceLost&) {
        // (Noted where it was found: the renderer ends this cache. What was being made never will be: a draw waiting for it
        // makes its own, and finds the device lost too.)
        const std::lock_guard lock(mutex_);
        std::erase_if(pipelines_, [](const auto& entry) { return !entry.second; });
        ahead_done_ = true;
        made_.notify_all();
    }
}

void PipelineCache::stop() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    work_.notify_all();
    if (!thread_.joinable()) return;
    thread_.join();
    if (!host::device_lost()) save(true);  // (a driver that has just failed isn't asked for its cache)
}

void PipelineCache::make_pipelines() {
    for (size_t i = 0; i < general_; ++i) {
        const PipelineKey& key = ahead_[i];
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) break;
            if (!pipelines_.emplace(key, VK_NULL_HANDLE).second) continue;  // (made already, or being made, for a draw)
        }
        const VkPipeline p = make(key, true);
        const std::lock_guard lock(mutex_);
        if (p && i < unrecorded_.size() && unrecorded_[i]) ++made_since_save_;  // (a built-in one the folder hasn't recorded)
        if (p) pipelines_[key] = p, ++made_ahead_;
        else pipelines_.erase(key);  // (this device can't, or its driver won't: a draw that needs it will say why)
        made_.notify_all();
    }
    std::unique_lock lock(mutex_);
    // Then the specialised: those the draws ask for before those an earlier run recorded.
    const auto make_special = [&](const PipelineKey& key, bool recorded) {
        if (pipelines_.contains(key)) return;
        lock.unlock();
        const VkPipeline p = make(key, true);
        lock.lock();
        if (!p) return;  // (the general one goes on standing in)
        pipelines_[key] = p;
        ++made_ahead_;
        if (!recorded) ++made_since_save_, last_special_ = std::chrono::steady_clock::now();
        made_special_.fetch_add(1, std::memory_order_release);
    };
    const auto make_asked = [&] {
        while (!special_.empty() && !stopping_) {
            const PipelineKey key = special_.front();
            special_.pop_front();
            make_special(key, false);
        }
    };
    for (size_t i = general_; i < ahead_.size() && !stopping_; ++i) make_asked(), make_special(ahead_[i], true);
    ahead_done_ = true;
    made_.notify_all();
    for (;;) {
        work_.wait(lock, [&] { return save_asked_ || keys_asked_ || stopping_ || !special_.empty(); });
        if (stopping_) return;
        make_asked();
        if (std::exchange(keys_asked_, false)) {
            lock.unlock();
            write_keys();
            lock.lock();
        }
        if (!save_asked_) continue;
        save_asked_ = false;
        lock.unlock();
        write_files(false);
        lock.lock();
    }
}

void PipelineCache::wait_ahead() {
    if (folder_.empty()) return;
    std::unique_lock lock(mutex_);
    made_.wait(lock, [&] { return ahead_done_; });
}

size_t PipelineCache::cache_bytes() const {
    size_t bytes = 0;
    return vkGetPipelineCacheData(gpu_->device, vk_cache_, &bytes, nullptr) == VK_SUCCESS ? bytes : 0;
}

void PipelineCache::made_elsewhere() {
    if (folder_.empty()) return;
    // (Found in the cache as it was read from disk, they add nothing to it, and the files needn't be written again.)
    const size_t bytes = cache_bytes();
    if (bytes != elsewhere_bytes_.exchange(bytes)) ++made_since_save_;
}

void PipelineCache::save(bool now) {
    if (folder_.empty()) return;
    if (now) return write_files(true);  // wait for any batch the worker has already taken
    const std::lock_guard lock(mutex_);
    const auto time = std::chrono::steady_clock::now();
    // (Nor while the worker is still making specialised ones, a few at a time as the game first draws with them.)
    if (!made_since_save_.load() || save_asked_ || time < retry_after_ || !special_.empty() || time - last_special_ < std::chrono::seconds(3)) return;
    save_asked_ = true;
    work_.notify_one();
}

void PipelineCache::keep_keys(std::chrono::nanoseconds quiet) {
    const uint64_t made = made_drawing_.load(std::memory_order_relaxed) + made_special_.load(std::memory_order_relaxed);
    if (made == keys_kept_ || folder_.empty()) return;
    const auto time = std::chrono::steady_clock::now();
    if (made != keys_seen_) keys_seen_ = made, keys_quiet_from_ = time;
    if (time - keys_quiet_from_ < quiet) return;
    const std::lock_guard lock(mutex_);
    if (!working_ || time < retry_after_) return;
    keys_kept_ = made, keys_asked_ = true;
    work_.notify_one();
}

std::vector<uint8_t> PipelineCache::keys_file(std::vector<PipelineKey> keys, uint64_t& hash) {
    std::ranges::sort(keys);  // (the same pipelines, the same file)
    std::vector<uint8_t> out;
    KeysHeader kh{};
    std::memcpy(kh.magic, kKeysMagic, sizeof kh.magic);
    kh.version = kPipelineKeyVersion, kh.count = static_cast<uint32_t>(keys.size());
    hash = kh.hash = fnv64(keys.data(), keys.size() * sizeof(PipelineKey));
    append(out, kh);
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(keys.data()), reinterpret_cast<const uint8_t*>(keys.data() + keys.size()));
    return out;
}

// (What was made stays to be saved: the driver's own cache goes to disk with it at a quiet time, as before. A failure is said then.)
void PipelineCache::write_keys() {
    const std::lock_guard files(files_mutex_);
    std::vector<PipelineKey> keys;
    {
        const std::lock_guard lock(mutex_);
        for (const auto& [key, p] : pipelines_)
            if (p) keys.push_back(key);
    }
    uint64_t hash = 0;
    const std::vector<uint8_t> out = keys_file(std::move(keys), hash);
    const OnDisk now{out.size(), hash};
    if (now == keys_on_disk_) return;
    std::error_code e;
    std::filesystem::create_directories(folder_, e);
    if (write_file(folder_ / kKeysFile, out)) keys_on_disk_ = now;
}

void PipelineCache::write_files(bool now) {
    const std::lock_guard files(files_mutex_);
    uint64_t pending;
    std::vector<PipelineKey> keys;
    {
        const std::lock_guard lock(mutex_);
        if (!now && std::chrono::steady_clock::now() < retry_after_) return;
        pending = made_since_save_.exchange(0);
        if (!pending) return;
        keys.reserve(pipelines_.size());
        for (const auto& [key, p] : pipelines_)
            if (p) keys.push_back(key);
    }
    uint64_t keys_hash = 0;
    const std::vector<uint8_t> out = keys_file(std::move(keys), keys_hash);
    CacheHeader ch{};
    const std::vector<uint8_t> cache = driver_cache_file(*gpu_, vk_cache_, ch);
    // Only a file whose bytes would differ is written: a pipeline a draw made before the worker came to it counts as made, though
    // an earlier run recorded it, and both files were written again as they were.
    const OnDisk new_keys{out.size(), keys_hash}, new_cache{ch.bytes, ch.hash};
    bool keys_written = new_keys == keys_on_disk_, cache_written = !cache.empty() && new_cache == cache_on_disk_;
    const auto write = [&] {
        std::error_code e;
        std::filesystem::create_directories(folder_, e);
        if (!keys_written && (keys_written = write_file(folder_ / kKeysFile, out))) keys_on_disk_ = new_keys;
        if (!cache_written && !cache.empty() && (cache_written = write_file(cache_path_, cache))) cache_on_disk_ = new_cache;
    };
    if (!keys_written || !cache_written) {
        // While the game plays, by a thread of its own behind the game's, waited for here (so that all it uses is still this
        // one's): the worker itself stays as it is, for the pipelines, and what the driver locks to give its cache was let go above.
        const auto behind = [&] {
            std::thread([&write] {
                lower_thread();
                write();
            }).join();
        };
        if (now || !qilin::rt::wanted_thread("writing the pipelines' files", behind)) write();
    }
    const bool saved = keys_written && cache_written;
    bool first_failure = false;
    {
        const std::lock_guard lock(mutex_);
        retry_after_ = {};
        if (saved) {
            retry_wait_ = kFirstRetry;
        } else {
            // (Each time twice as long after the last, and said once: a full disk had the files made and written in vain,
            // and a line in the log, every three seconds for as long as the game ran.)
            first_failure = retry_wait_ == kFirstRetry;
            retry_after_ = std::chrono::steady_clock::now() + retry_wait_;
            retry_wait_ = std::min(retry_wait_ * 2, kLongestRetry);
            made_since_save_.fetch_add(pending);  // keep failures and concurrent additions pending
        }
    }
    if (first_failure) qilin::rt::log("the renderer couldn't save its pipeline cache in %s", qilin::utf8_path(folder_).c_str());
}

}  // namespace rr7
