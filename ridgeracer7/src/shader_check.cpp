// ridgeracer7_shader_check: every translated shader (qilin shaders --out)
// given to this machine's Vulkan driver: a shader module for each, and a
// graphics pipeline for each vertex program with a fragment program, and
// for each fragment program with a vertex program that writes what it
// reads: general and specialised (no alpha test, never a wider picture), as
// the renderer makes both. How long the pipelines took is said. A driver that takes them is a check independent of the SPIR-V
// writer; it is not a proof (no driver checks everything).
//
// Built only with the lifted code (-DQILIN_GEN_DIR), as the shaders are
// derived from the game. Exit 0 if all were taken, 1 otherwise, 77 if
// there is no Vulkan 1.3 device (checked before one is made).
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <vector>

#include "qilin/host/vulkan.hpp"
#include "qilin/rt/shaders.hpp"

using namespace qilin;

namespace {

// A program's module in one of its forms (shaders.hpp: 0 the plain one).
VkShaderModule module_of(const host::Gpu& gpu, const rt::TranslatedShader& s, unsigned form = 0) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = (form ? s.variant_words[form] : s.spirv_words) * 4;
    info.pCode = form ? s.variant_spirv[form] : s.spirv;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(gpu.device, &info, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}

// Whether a Vulkan 1.3 device is here: a loader of 1.3 with none (a machine with no GPU, a runner with no driver) made
// Gpu::create end the program with its error code, 70, where the check is skipped (77).
bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    volkLoadInstance(inst);
    uint32_t n = 0;
    std::vector<VkPhysicalDevice> devs;
    if (vkEnumeratePhysicalDevices(inst, &n, nullptr) == VK_SUCCESS) {
        devs.resize(n);
        if (vkEnumeratePhysicalDevices(inst, &n, devs.data()) < VK_SUCCESS) n = 0;
        devs.resize(n);
    }
    bool ok = false;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        ok |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(inst, nullptr);
    return ok;
}

}  // namespace

int main() {
    if (!vulkan_13_device()) {
        std::puts("shader check: no Vulkan 1.3 device here: skipped");
        return 77;
    }
    host::Gpu gpu = host::Gpu::create({}, false);
    std::printf("shader check on %s\n", gpu.name.c_str());

    // The layout every translated program fits, as the renderer makes it (renderer.cpp): set 0 the two constant blocks
    // (dynamic), set 1 sixteen textures, 32 bytes of push constants for each stage (the fragment programs' at 32: without
    // them a fragment program that reads its push constants didn't fit the layout, and a driver could refuse it here
    // where the game's own pipeline is taken).
    VkDescriptorSetLayoutBinding constants[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        constants[i].binding = i;
        constants[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        constants[i].descriptorCount = 1;
        constants[i].stageFlags = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutBinding textures[16] = {};
    for (uint32_t i = 0; i < 16; ++i) {
        textures[i].binding = i;
        textures[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        textures[i].descriptorCount = 1;
        textures[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayout sets[2];
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 2, set_info.pBindings = constants;
    host::check(vkCreateDescriptorSetLayout(gpu.device, &set_info, nullptr, &sets[0]), "vkCreateDescriptorSetLayout");
    set_info.bindingCount = 16, set_info.pBindings = textures;
    host::check(vkCreateDescriptorSetLayout(gpu.device, &set_info, nullptr, &sets[1]), "vkCreateDescriptorSetLayout");
    const VkPushConstantRange push[] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 32}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 32}};
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 2, layout_info.pSetLayouts = sets, layout_info.pushConstantRangeCount = 2, layout_info.pPushConstantRanges = push;
    VkPipelineLayout layout;
    host::check(vkCreatePipelineLayout(gpu.device, &layout_info, nullptr, &layout), "vkCreatePipelineLayout");

    std::vector<VkShaderModule> modules(rt::kTranslatedShaderCount);
    size_t bad_modules = 0;
    for (size_t i = 0; i < rt::kTranslatedShaderCount; ++i) {
        modules[i] = module_of(gpu, rt::kTranslatedShaders[i]);
        if (!modules[i]) {
            std::printf("  the driver refuses the module of the %s program at %08x\n", rt::kTranslatedShaders[i].vertex ? "vertex" : "fragment", rt::kTranslatedShaders[i].address);
            ++bad_modules;
        }
    }
    // Their other forms for draw state (rsx_spirv.hpp's Variant), where they have them.
    std::vector<std::array<VkShaderModule, rt::kShaderForms>> forms(rt::kTranslatedShaderCount);
    size_t form_count = 0;
    for (size_t i = 0; i < rt::kTranslatedShaderCount; ++i)
        for (unsigned n = 1; n < rt::kShaderForms; ++n) {
            const rt::TranslatedShader& s = rt::kTranslatedShaders[i];
            if (!s.variant_spirv[n]) continue;
            ++form_count;
            forms[i][n] = module_of(gpu, s, n);
            if (!forms[i][n]) {
                std::printf("  the driver refuses the module of the %s program at %08x in its form %u\n", s.vertex ? "vertex" : "fragment", s.address, n);
                ++bad_modules;
            }
        }
    // A fragment program's inputs at their locations: COL0 1, COL1 2, FOGC 5, TEXn 7 + n (rsx_spirv.hpp); in its two-sided
    // forms (2, 3) the back colours too, BFC0 3 and BFC1 4.
    const auto fragment_needs = [](uint32_t inputs, unsigned form = 0) {
        static constexpr unsigned kLocation[14] = {0, 1, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        uint32_t outputs = 0;
        for (unsigned n = 1; n < 14; ++n)
            if (inputs & (1u << n)) outputs |= 1u << kLocation[n];
        if (form & 2) outputs |= (inputs & 6) << 2;
        return outputs;
    };
    // The renderer's specialised pipelines (renderer_pipelines.hpp's kKeySpecial): the vertex programs' constant 6 and the
    // fragment programs' 0, both false.
    static constexpr VkBool32 kOff = VK_FALSE;
    static constexpr VkSpecializationMapEntry kNeverWide{6, 0, sizeof kOff}, kNoAlphaTest{0, 0, sizeof kOff};
    static constexpr VkSpecializationInfo kVertexSpecial{1, &kNeverWide, sizeof kOff, &kOff}, kFragmentSpecial{1, &kNoAlphaTest, sizeof kOff, &kOff};
    std::chrono::steady_clock::duration took[2]{};  // making the general ones, and the specialised
    // A pipeline of vertex program v and fragment program f, in the forms given (0 the plain ones).
    const auto pipeline = [&](size_t v, size_t f, unsigned v_form, unsigned f_form, bool special) {
        VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].module = v_form ? forms[v][v_form] : modules[v], stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].module = f_form ? forms[f][f_form] : modules[f], stages[1].pName = "main";
        if (special) stages[0].pSpecializationInfo = &kVertexSpecial, stages[1].pSpecializationInfo = &kFragmentSpecial;
        std::vector<VkVertexInputAttributeDescription> attributes;
        std::vector<VkVertexInputBindingDescription> bindings;
        for (uint32_t a = 0; a < 16; ++a)
            if (rt::kTranslatedShaders[v].inputs & (1u << a)) {
                bindings.push_back({a, 16, VK_VERTEX_INPUT_RATE_VERTEX});
                attributes.push_back({a, a, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
            }
        VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vertex.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size()), vertex.pVertexBindingDescriptions = bindings.data();
        vertex.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()), vertex.pVertexAttributeDescriptions = attributes.data();
        VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        assembly.topology = v_form == rt::kPointsForm ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = 1, viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend[4] = {};
        for (auto& b : blend) b.colorWriteMask = 0xf;
        VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blending.attachmentCount = 4, blending.pAttachments = blend;
        const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = 2, dynamic.pDynamicStates = dynamic_states;
        const VkFormat formats[4] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = 4, rendering.pColorAttachmentFormats = formats;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        info.pNext = &rendering;
        info.stageCount = 2, info.pStages = stages;
        info.pVertexInputState = &vertex, info.pInputAssemblyState = &assembly, info.pViewportState = &viewport;
        info.pRasterizationState = &raster, info.pMultisampleState = &multisample, info.pColorBlendState = &blending, info.pDynamicState = &dynamic;
        info.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        const auto from = std::chrono::steady_clock::now();
        const VkResult r = vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &info, nullptr, &p);
        took[special] += std::chrono::steady_clock::now() - from;
        if (p) vkDestroyPipeline(gpu.device, p, nullptr);
        return r == VK_SUCCESS;
    };
    size_t pipelines = 0, bad_pipelines = 0;
    size_t first_fragment = rt::kTranslatedShaderCount;
    for (size_t i = 0; i < rt::kTranslatedShaderCount; ++i)
        if (!rt::kTranslatedShaders[i].vertex && modules[i] && rt::kTranslatedShaders[i].inputs == 0) first_fragment = std::min(first_fragment, i);
    // A partner for program i in its form n: for a vertex program, a fragment program reading nothing it doesn't write (failing
    // that, the first that reads nothing at all); for a fragment program, a vertex program writing all it reads.
    const auto partner_of = [&](size_t i, unsigned n) {
        const rt::TranslatedShader& s = rt::kTranslatedShaders[i];
        for (size_t j = 0; j < rt::kTranslatedShaderCount; ++j) {
            const rt::TranslatedShader& o = rt::kTranslatedShaders[j];
            if (o.vertex == s.vertex || !modules[j]) continue;
            if (n == rt::kWrapForm && !forms[j][n]) continue;  // (the form round a cylinder goes with its like alone)
            if (s.vertex ? (fragment_needs(o.inputs) & ~s.outputs) == 0 : (fragment_needs(s.inputs, n) & ~o.outputs) == 0) return j;
        }
        return s.vertex && n != rt::kWrapForm ? first_fragment : rt::kTranslatedShaderCount;
    };
    for (size_t i = 0; i < rt::kTranslatedShaderCount; ++i) {
        if (!modules[i]) continue;
        const rt::TranslatedShader& s = rt::kTranslatedShaders[i];
        // The program in each of its forms, with a partner in its plain one (round a cylinder, in that form too).
        for (unsigned n = 0; n < rt::kShaderForms; ++n) {
            if (n && !forms[i][n]) continue;
            const size_t partner = partner_of(i, n);
            if (partner == rt::kTranslatedShaderCount) {
                std::printf("  no partner for the %s program at %08x in its form %u\n", s.vertex ? "vertex" : "fragment", s.address, n);
                continue;
            }
            for (const bool special : {false, true}) {
                ++pipelines;
                if (s.vertex ? pipeline(i, partner, n, n == rt::kWrapForm ? n : 0, special) : pipeline(partner, i, n == rt::kWrapForm ? n : 0, n, special)) continue;
                std::printf("  the driver refuses a %s pipeline with the %s program at %08x in its form %u\n", special ? "specialised" : "general", s.vertex ? "vertex" : "fragment",
                            s.address, n);
                ++bad_pipelines;
            }
        }
    }
    std::printf("shader check: %zu modules and %zu other forms, %zu refused; %zu pipelines, %zu refused\n", rt::kTranslatedShaderCount, form_count, bad_modules,
                pipelines, bad_pipelines);
    const auto ms = [](std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    std::printf("shader check: the general pipelines took %.0f ms to make, the specialised %.0f\n", ms(took[0]), ms(took[1]));
    for (VkShaderModule m : modules)
        if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
    for (const auto& f : forms)
        for (VkShaderModule m : f)
            if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
    vkDestroyPipelineLayout(gpu.device, layout, nullptr);
    vkDestroyDescriptorSetLayout(gpu.device, sets[0], nullptr);
    vkDestroyDescriptorSetLayout(gpu.device, sets[1], nullptr);
    gpu.destroy();
    return bad_modules || bad_pipelines ? 1 : 0;
}
