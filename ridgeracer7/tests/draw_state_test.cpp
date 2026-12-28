// The draw state the renderer gives Vulkan (renderer_pipelines.hpp). First, on the CPU: dynamic_state's blend constants
// (SET_BLEND_COLOR's bytes, where a blend factor reads them; SET_BLEND_COLOR2's halves on a 16-bit float surface), the blend
// equations (the signed three approximated) and SET_ZMIN_MAX_CONTROL's fields. Then polygon offset on the GPU (set_depth_bias): a triangle over an 8 by 8 float depth image
// (D32_SFLOAT_S8_UINT, the renderer's first choice) at a constant depth, drawn with a depth bias of 64 units and no slope,
// its depth read back. The RSX's units are its 24-bit depth's, 2^-24 wherever the depth is; Vulkan's own unit on a float
// attachment follows the primitive's exponent (2^-25 at 0.3, 2^-27 at 0.1). With VK_EXT_depth_bias_control the renderer
// forces 2^-24: checked at depths 0.1, 0.3 and 0.7. Without the extension (or QILIN_NO_DEPTH_BIAS_CONTROL=1) the units
// measured are printed, and the test checks what the renderer then says it does (Vulkan's units). Skipped (77) with no
// Vulkan 1.3 GPU or no D32S8 attachment.
//
// The vertex program (no vertex input, no fragment program: depth only), as glslang made it from
//   layout(push_constant) uniform P { float z; } p;
//   void main() { const vec2 c[3] = vec2[](vec2(-1, -1), vec2(3, -1), vec2(-1, 3)); gl_Position = vec4(c[gl_VertexIndex], p.z, 1); }
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "qilin/host/vulkan.hpp"
#include "qilin/rt/shaders.hpp"
#include "render_state.hpp"
#include "renderer.hpp"
#include "renderer_pipelines.hpp"

// (The renderer's, which a pipeline's key asks: there is none here.)
float rr7::renderer_widescreen() { return 1.0f; }

namespace {

namespace host = qilin::host;

constexpr uint32_t kVertexSpirv[] = {
    0x07230203,0x00010600,0x0008000b,0x0000002d,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x0000001a,0x00000023,
    0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00060005,
    0x0000000b,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000000b,0x00000000,
    0x505f6c67,0x7469736f,0x006e6f69,0x00070006,0x0000000b,0x00000001,0x505f6c67,0x746e696f,
    0x657a6953,0x00000000,0x00070006,0x0000000b,0x00000002,0x435f6c67,0x4470696c,0x61747369,
    0x0065636e,0x00070006,0x0000000b,0x00000003,0x435f6c67,0x446c6c75,0x61747369,0x0065636e,
    0x00030005,0x0000000d,0x00000000,0x00060005,0x0000001a,0x565f6c67,0x65747265,0x646e4978,
    0x00007865,0x00050005,0x0000001d,0x65646e69,0x6c626178,0x00000065,0x00030005,0x00000021,
    0x00000050,0x00040006,0x00000021,0x00000000,0x0000007a,0x00030005,0x00000023,0x00000070,
    0x00030047,0x0000000b,0x00000002,0x00050048,0x0000000b,0x00000000,0x0000000b,0x00000000,
    0x00050048,0x0000000b,0x00000001,0x0000000b,0x00000001,0x00050048,0x0000000b,0x00000002,
    0x0000000b,0x00000003,0x00050048,0x0000000b,0x00000003,0x0000000b,0x00000004,0x00040047,
    0x0000001a,0x0000000b,0x0000002a,0x00030047,0x0000001d,0x00000018,0x00030047,0x00000021,
    0x00000002,0x00050048,0x00000021,0x00000000,0x00000023,0x00000000,0x00020013,0x00000002,
    0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,
    0x00000006,0x00000004,0x00040015,0x00000008,0x00000020,0x00000000,0x0004002b,0x00000008,
    0x00000009,0x00000001,0x0004001c,0x0000000a,0x00000006,0x00000009,0x0006001e,0x0000000b,
    0x00000007,0x00000006,0x0000000a,0x0000000a,0x00040020,0x0000000c,0x00000003,0x0000000b,
    0x0004003b,0x0000000c,0x0000000d,0x00000003,0x00040015,0x0000000e,0x00000020,0x00000001,
    0x0004002b,0x0000000e,0x0000000f,0x00000000,0x00040017,0x00000010,0x00000006,0x00000002,
    0x0004002b,0x00000008,0x00000011,0x00000003,0x0004001c,0x00000012,0x00000010,0x00000011,
    0x0004002b,0x00000006,0x00000013,0xbf800000,0x0005002c,0x00000010,0x00000014,0x00000013,
    0x00000013,0x0004002b,0x00000006,0x00000015,0x40400000,0x0005002c,0x00000010,0x00000016,
    0x00000015,0x00000013,0x0005002c,0x00000010,0x00000017,0x00000013,0x00000015,0x0006002c,
    0x00000012,0x00000018,0x00000014,0x00000016,0x00000017,0x00040020,0x00000019,0x00000001,
    0x0000000e,0x0004003b,0x00000019,0x0000001a,0x00000001,0x00040020,0x0000001c,0x00000007,
    0x00000012,0x00040020,0x0000001e,0x00000007,0x00000010,0x0003001e,0x00000021,0x00000006,
    0x00040020,0x00000022,0x00000009,0x00000021,0x0004003b,0x00000022,0x00000023,0x00000009,
    0x00040020,0x00000024,0x00000009,0x00000006,0x0004002b,0x00000006,0x00000027,0x3f800000,
    0x00040020,0x0000002b,0x00000003,0x00000007,0x00050036,0x00000002,0x00000004,0x00000000,
    0x00000003,0x000200f8,0x00000005,0x0005003b,0x0000001c,0x0000001d,0x00000007,0x00000018,
    0x0004003d,0x0000000e,0x0000001b,0x0000001a,0x00050041,0x0000001e,0x0000001f,0x0000001d,
    0x0000001b,0x0004003d,0x00000010,0x00000020,0x0000001f,0x00050041,0x00000024,0x00000025,
    0x00000023,0x0000000f,0x0004003d,0x00000006,0x00000026,0x00000025,0x00050051,0x00000006,
    0x00000028,0x00000020,0x00000000,0x00050051,0x00000006,0x00000029,0x00000020,0x00000001,
    0x00070050,0x00000007,0x0000002a,0x00000028,0x00000029,0x00000026,0x00000027,0x00050041,
    0x0000002b,0x0000002c,0x0000000d,0x0000000f,0x0003003e,0x0000002c,0x0000002a,0x000100fd,
    0x00010038
};

constexpr int kSkip = 77;
constexpr uint32_t kSide = 8;
constexpr float kUnits = 64.0f;

// Whether there's a Vulkan 1.3 device at all (Gpu::create stops the program without one).
bool have_gpu() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    volkLoadInstanceOnly(instance);
    uint32_t count = 0;
    bool any = false;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count) {
        VkPhysicalDevice devices[16];
        count = count > 16 ? 16 : count;
        if (vkEnumeratePhysicalDevices(instance, &count, devices) >= VK_SUCCESS)
            for (uint32_t i = 0; i < count; ++i) {
                VkPhysicalDeviceProperties p;
                vkGetPhysicalDeviceProperties(devices[i], &p);
                any = any || p.apiVersion >= VK_API_VERSION_1_3;
            }
    }
    vkDestroyInstance(instance, nullptr);
    return any;
}

}  // namespace

// (The pipeline cache linked in here makes none: no translated programs.)
namespace qilin::rt {
extern const TranslatedShader kTranslatedShaders[] = {TranslatedShader{}};
extern const size_t kTranslatedShaderCount = 0;
}  // namespace qilin::rt

int main() {
    constexpr auto fixed_size = rr7::kDepthSurfaceFeatures;
    constexpr auto resized = fixed_size | rr7::kSurfaceBlitFeatures;
    static_assert(rr7::choose_depth_surface(fixed_size, resized, false) == VK_FORMAT_D32_SFLOAT_S8_UINT);
    static_assert(rr7::choose_depth_surface(fixed_size, resized, true) == VK_FORMAT_D24_UNORM_S8_UINT);
    static_assert(rr7::choose_depth_surface(resized, resized, true) == VK_FORMAT_D32_SFLOAT_S8_UINT);
    static_assert(rr7::choose_depth_surface(0, fixed_size, true) == VK_FORMAT_D24_UNORM_S8_UINT);
    static_assert(rr7::choose_depth_surface(0, rr7::kSurfaceBlitFeatures, true) == VK_FORMAT_UNDEFINED);
    {
        // Texture coordinates round a cylinder: both programs in that form or neither.
        const uint32_t word = 0;
        bool right = true;
        qilin::rt::TranslatedShader vs{}, fs{};
        fs.inputs = 1u << 5;
        const auto chosen = [&](uint32_t wrap, rr7::Forms forms = {}) {
            const bool can = rr7::choose_wrap(wrap, vs, fs, forms);
            return std::array<unsigned, 3>{can, forms.vertex, forms.fragment};
        };
        const auto in_form = [](unsigned vertex, unsigned fragment) {
            rr7::Forms f;
            f.vertex = vertex, f.fragment = fragment;
            return f;
        };
        using Chosen = std::array<unsigned, 3>;
        right &= chosen(0x10) == Chosen({0, 0, 0});  // (programs translated before there was the form)
        vs.variant_spirv[qilin::rt::kWrapForm] = &word;
        right &= chosen(0x10) == Chosen({0, 0, 0});
        fs.variant_spirv[qilin::rt::kWrapForm] = &word;
        right &= chosen(0x10) == Chosen({1, 4, 4}) && chosen(0x30) == Chosen({1, 4, 4});
        right &= chosen(0) == Chosen({1, 0, 0}) && chosen(0x20) == Chosen({1, 0, 0});
        right &= chosen(0x10, in_form(1, 0)) == Chosen({0, 1, 0}) && chosen(0x10, in_form(0, 1)) == Chosen({0, 0, 1});
        fs.inputs = 1u << 4;
        right &= chosen(0x10) == Chosen({1, 0, 0});
        if (!right) {
            std::puts("FAILED: the programs' forms for texture coordinates round a cylinder");
            return 1;
        }
    }
    {
        // Points: the form with a size, the RSX's times the render resolution, within the GPU's.
        const uint32_t word = 0;
        qilin::rt::TranslatedShader vs{};
        vs.outputs = 1;
        struct Chosen {
            bool can;
            unsigned form;
            float size;
            bool operator==(const Chosen&) const = default;
        };
        const auto chosen = [&](float size, uint32_t scale, float largest, unsigned form = 0) {
            rr7::Forms forms;
            forms.vertex = form;
            const bool can = rr7::choose_points(size, scale, largest, vs, forms);
            return Chosen{can, forms.vertex, forms.point_size};
        };
        bool right = chosen(1, 1, 64) == Chosen{false, 0, 0};  // (programs translated before there was the form)
        vs.variant_spirv[qilin::rt::kPointsForm] = &word;
        right &= chosen(1, 1, 64) == Chosen{true, 5, 1} && chosen(1, 3, 64) == Chosen{true, 5, 3} && chosen(2.5f, 2, 64) == Chosen{true, 5, 5};
        right &= chosen(1, 1, 1) == Chosen{true, 5, 1} && chosen(1, 4, 1) == Chosen{false, 5, 1} && chosen(1, 1, 64, 1) == Chosen{false, 1, 0};
        vs.outputs |= 1u << 6;
        right &= chosen(1, 1, 64) == Chosen{true, 0, 0};
        if (!right) {
            std::puts("FAILED: the size of points");
            return 1;
        }
    }
    {
        // The index list in 16 bits: each index's low half, the restart index the 16-bit one, at any length and place.
        std::vector<uint32_t> list;
        for (uint32_t i = 0; i < 40; ++i) list.push_back(i % 7 == 3 ? rr7::kRestart : (i * 9973u) % 65535u);
        list[1] = 65534, list[2] = 32768, list[4] = 32767;
        std::vector<uint8_t> out(2 * list.size() + 3);
        for (size_t count = 0; count <= list.size(); ++count) {
            std::ranges::fill(out, uint8_t{0xa5});
            rr7::narrow_indices(out.data() + 1, std::span<const uint32_t>(list.data(), count));
            bool right = out[0] == 0xa5 && out[1 + 2 * count] == 0xa5;
            for (size_t i = 0; i < count; ++i) {
                uint16_t v;
                std::memcpy(&v, out.data() + 1 + 2 * i, 2);
                right &= v == (list[i] == rr7::kRestart ? 0xffffu : list[i]);
            }
            if (!right) {
                std::printf("16-bit indices: a list of %zu came out wrong\n", count);
                return 1;
            }
        }
    }
    {
        // A constant-colour factor: SET_BLEND_COLOR's A, R, G, B bytes as Vulkan's R, G, B, A constants.
        rr7::Draw d;
        d.blend = true;
        d.blend_src = 0x8001u | 0x0302u << 16, d.blend_dst = 0x0303u | 0x0303u << 16, d.blend_color = 0x80ff4000u;
        const rr7::DynamicState s = rr7::dynamic_state(d, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, rr7::Rasterisation{}, false);
        if (s.blend_constants != std::array<float, 4>{1.0f, 64.0f / 255.0f, 0.0f, 128.0f / 255.0f}) {
            std::printf("blend constants %g %g %g %g, not SET_BLEND_COLOR's\n", double(s.blend_constants[0]), double(s.blend_constants[1]),
                        double(s.blend_constants[2]), double(s.blend_constants[3]));
            return 1;
        }
        // ONE_MINUS_CONSTANT_ALPHA in the destination's alpha alone reads them too.
        d.blend_src = 0x0302u | 0x0302u << 16, d.blend_dst = 0x0303u | 0x8004u << 16;
        if (rr7::dynamic_state(d, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, rr7::Rasterisation{}, false).blend_constants[3] != 128.0f / 255.0f) {
            std::printf("a destination alpha factor of ONE_MINUS_CONSTANT_ALPHA didn't take the constants\n");
            return 1;
        }
        // No constant factor, or no blending: left 0 (not set again for nothing).
        d.blend_dst = 0x0303u | 0x0303u << 16;
        if (rr7::dynamic_state(d, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, rr7::Rasterisation{}, false).blend_constants != std::array<float, 4>{}) {
            std::printf("blend constants set with no factor reading them\n");
            return 1;
        }
        // A constant colour of 0 is still a draw blending with the constants.
        d.blend_dst = 0x8002u | 0x0303u << 16, d.blend_color = 0;
        if (!rr7::blends_with_constant(d)) {
            std::printf("a draw with ONE_MINUS_CONSTANT_COLOR and a constant of 0 wasn't taken as blending with the constants\n");
            return 1;
        }
        d.blend = false;
        if (rr7::blends_with_constant(d)) {
            std::printf("an unblended draw was taken as blending with the constants\n");
            return 1;
        }
        std::printf("blend constants: as SET_BLEND_COLOR gives them\n");
    }
    {
        // SET_BLEND_COLOR2: on F_W16Z16Y16X16 (11) the four constants are halves, R and G from SET_BLEND_COLOR's low and high
        // half, B and A from SET_BLEND_COLOR2's; 1.0 0x3c00, -0.5 0xb800, 65504 0x7bff, 2^-24 0x0001 (the least subnormal).
        const std::array<float, 4> half = rr7::blend_constant_colour(0xb8003c00u, 0x00017bffu, 11);
        if (half != std::array<float, 4>{1.0f, -0.5f, 65504.0f, std::ldexp(1.0f, -24)}) {
            std::printf("16-bit float blend constants %g %g %g %g, not 1 -0.5 65504 2^-24\n", double(half[0]), double(half[1]), double(half[2]), double(half[3]));
            return 1;
        }
        // ...and on an 8-bit surface SET_BLEND_COLOR2 is not read.
        if (rr7::blend_constant_colour(0x80ff4000u, 0xffffffffu, 8) != std::array<float, 4>{1.0f, 64.0f / 255.0f, 0.0f, 128.0f / 255.0f}) {
            std::printf("SET_BLEND_COLOR2 changed an 8-bit surface's blend constants\n");
            return 1;
        }
        rr7::Draw d;
        d.blend = true, d.color.format = 11;
        d.blend_src = 0x8003u | 0x8003u << 16, d.blend_dst = 1 | 1 << 16, d.blend_color = 0, d.blend_color2 = 0x3c000000u;
        if (rr7::dynamic_state(d, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, rr7::Rasterisation{}, false).blend_constants[3] != 1.0f) {
            std::printf("a 16-bit float surface's CONSTANT_ALPHA didn't take SET_BLEND_COLOR2's alpha\n");
            return 1;
        }
        std::printf("blend constants: SET_BLEND_COLOR2's halves on a 16-bit float surface\n");
    }
    {
        // The blend equations: OpenGL's five exactly; NV's signed three by their unsigned direction, said to be approximated.
        struct Case {
            uint32_t equation;
            VkBlendOp op;
            bool approximated;
        };
        for (const Case c : {Case{0x8006, VK_BLEND_OP_ADD, false}, Case{0x8007, VK_BLEND_OP_MIN, false}, Case{0x8008, VK_BLEND_OP_MAX, false},
                             Case{0x800a, VK_BLEND_OP_SUBTRACT, false}, Case{0x800b, VK_BLEND_OP_REVERSE_SUBTRACT, false},
                             Case{0xf005, VK_BLEND_OP_REVERSE_SUBTRACT, true}, Case{0xf006, VK_BLEND_OP_ADD, true}, Case{0xf007, VK_BLEND_OP_ADD, true}}) {
            bool approximated = !c.approximated;
            const VkBlendOp op = rr7::blend_equation_op(c.equation, approximated);
            if (op != c.op || approximated != c.approximated) {
                std::printf("blend equation %#x gave operation %d (%s), not %d\n", c.equation, static_cast<int>(op), approximated ? "approximated" : "exact",
                            static_cast<int>(c.op));
                return 1;
            }
        }
        std::printf("blend equations: the five exact, the three signed by their unsigned direction\n");
    }
    {
        // SET_ZMIN_MAX_CONTROL: clipped at the range only with the cull field on and the clamp field off; ignore-w (bits 8-11)
        // changes neither.
        rr7::Draw d;
        for (const uint32_t control : {0x0u, 0x1u, 0x10u, 0x11u, 0x100u, 0x101u, 0x110u})
            if (d.zmin_max_control = control; d.depth_clipped() != ((control & 0xf) && !(control & 0xf0))) {
                std::printf("SET_ZMIN_MAX_CONTROL %#x: clipped %d\n", control, d.depth_clipped());
                return 1;
            }
        std::printf("SET_ZMIN_MAX_CONTROL: clip, clamp and ignore-w as the fields say\n");
    }
    if (!have_gpu()) {
        std::printf("skipped: no Vulkan 1.3 GPU\n");
        return kSkip;
    }
    host::Gpu gpu = host::Gpu::create({}, false);
    constexpr VkFormat kFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(gpu.physical, kFormat, &p);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        if ((p.optimalTilingFeatures & need) != need) {
            std::printf("skipped: %s has no D32_SFLOAT_S8_UINT attachment (the renderer's D24S8 counts in 2^-24 already)\n", gpu.name.c_str());
            gpu.destroy();
            return kSkip;
        }
    }
    const rr7::DepthBiasForm form{gpu.depth_bias_unorm, gpu.depth_bias_exact};
    std::printf("%s: VK_EXT_depth_bias_control %s%s\n", gpu.name.c_str(), form.unorm ? "on" : "off", form.unorm ? (form.exact ? ", exact" : ", not exact") : "");

    host::Image depth = host::Image::create(gpu, kSide, kSide, kFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    bool coherent = true;
    host::Buffer readback = host::Buffer::readback(gpu, kSide * kSide * 4, coherent);

    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kVertexSpirv, mi.pCode = kVertexSpirv;
    VkShaderModule module = VK_NULL_HANDLE;
    host::check(vkCreateShaderModule(gpu.device, &mi, nullptr, &module), "vkCreateShaderModule");
    const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, 4};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.pushConstantRangeCount = 1, li.pPushConstantRanges = &push;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    host::check(vkCreatePipelineLayout(gpu.device, &li, nullptr, &layout), "vkCreatePipelineLayout");

    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_VERTEX_BIT, stage.module = module, stage.pName = "main";
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport{0, 0, float(kSide), float(kSide), 0, 1};
    const VkRect2D scissor{{0, 0}, {kSide, kSide}};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1, vp.pViewports = &viewport, vp.scissorCount = 1, vp.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL, raster.cullMode = VK_CULL_MODE_NONE, raster.lineWidth = 1.0f, raster.depthBiasEnable = VK_TRUE;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = VK_TRUE, ds.depthWriteEnable = VK_TRUE, ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_DEPTH_BIAS};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 1, dynamic.pDynamicStates = dynamic_states;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.depthAttachmentFormat = kFormat;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    pi.stageCount = 1, pi.pStages = &stage;
    pi.pVertexInputState = &vertex, pi.pInputAssemblyState = &assembly, pi.pViewportState = &vp, pi.pRasterizationState = &raster;
    pi.pMultisampleState = &multisample, pi.pDepthStencilState = &ds, pi.pColorBlendState = &blend, pi.pDynamicState = &dynamic;
    pi.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    host::check(vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipeline), "vkCreateGraphicsPipelines");

    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, ci.queueFamilyIndex = gpu.family;
    VkCommandPool pool = VK_NULL_HANDLE;
    host::check(vkCreateCommandPool(gpu.device, &ci, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    host::check(vkAllocateCommandBuffers(gpu.device, &ai, &cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    host::check(vkCreateFence(gpu.device, &fi, nullptr, &fence), "vkCreateFence");

    // The depth drawn with 64 units of bias, less the depth drawn: in units of 2^-24.
    const auto measure = [&](float z) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        host::check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        host::transition(cmd, depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        da.imageView = depth.view, da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil = {1.0f, 0};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = scissor, ri.layerCount = 1, ri.pDepthAttachment = &da;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        rr7::set_depth_bias(cmd, kUnits, 0.0f, form);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &z);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        host::transition(cmd, depth.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        region.imageExtent = {kSide, kSide, 1};
        vkCmdCopyImageToBuffer(cmd, depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
        host::transfer_to_host(cmd);
        host::check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
        host::check(vkQueueSubmit(gpu.queue, 1, &si, fence), "vkQueueSubmit");
        host::wait_fence(gpu.device, fence, "the depth bias test's draw");
        host::check(vkResetFences(gpu.device, 1, &fence), "vkResetFences");
        if (!coherent) {
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = readback.memory, range.size = VK_WHOLE_SIZE;
            host::check(vkInvalidateMappedMemoryRanges(gpu.device, 1, &range), "vkInvalidateMappedMemoryRanges");
        }
        float out[kSide * kSide];
        std::memcpy(out, readback.mapped, sizeof out);
        // (Every pixel of the image is covered and at the same depth: the middle one is taken, the others must agree.)
        const float middle = out[kSide * kSide / 2 + kSide / 2];
        for (const float v : out)
            if (v != middle) return -1.0;
        return (static_cast<double>(middle) - static_cast<double>(z)) * 16777216.0 / kUnits;
    };

    int failures = 0;
    for (const float z : {0.1f, 0.3f, 0.7f}) {
        const double unit = measure(z);
        // Vulkan's own unit on a float attachment: 2^(e - 23), e the exponent of the largest depth (z plus the bias,
        // which doesn't cross a power of two here); frexp's exponent is one more than e. In units of 2^-24: 2^(e + 1).
        int e = 0;
        std::frexp(z, &e);
        const double vulkan_unit = std::ldexp(1.0, e);
        bool ok;
        if (form.unorm) ok = form.exact ? std::fabs(unit - 1.0) < 1e-3 : unit > 1.0 - 1e-3 && unit < 2.0 + 1e-3;
        else ok = unit > 0.0 && unit < 2.0 * vulkan_unit + 1e-3;
        std::printf("depth %.1f: one unit of bias is %.4f x 2^-24 (%s; Vulkan's float unit there: %.4f)\n", static_cast<double>(z), unit,
                    ok ? "as expected" : "WRONG", vulkan_unit);
        failures += !ok;
    }

    vkDestroyFence(gpu.device, fence, nullptr);
    vkDestroyCommandPool(gpu.device, pool, nullptr);
    vkDestroyPipeline(gpu.device, pipeline, nullptr);
    vkDestroyPipelineLayout(gpu.device, layout, nullptr);
    vkDestroyShaderModule(gpu.device, module, nullptr);
    readback.destroy(gpu);
    depth.destroy(gpu);
    gpu.destroy();
    if (failures) std::printf("%d depth(s) biased wrongly\n", failures);
    return failures ? 1 : 0;
}
