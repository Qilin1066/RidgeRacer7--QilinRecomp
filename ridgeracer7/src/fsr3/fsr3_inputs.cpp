// FSR 3's inputs (fsr3_inputs.hpp).
#include "fsr3_inputs.hpp"

#include <cstring>

// Vulkan structures are zero-initialised by naming only their sType, which
// -Wextra would flag in GCC and Clang (as in renderer.cpp).
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

namespace rr7::fsr3 {
namespace {
#include "fsr3_motion_spirv.inc"

// The motion pass's push constants (fsr3_motion.comp's Motion).
struct Push {
    float rows[16];
    float jitter[2];
    uint32_t size[2];
    uint32_t valid;
};

}  // namespace

bool Inputs::init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why) {
    device_ = device;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory_);
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(gpu, &have);
    if (!have.shaderStorageImageExtendedFormats) return *why = "no RG16F storage images", false;
    for (VkFormat f : {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM}) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((fp.optimalTilingFeatures & need) != need) return *why = "no storage images of format " + std::to_string(int(f)), false;
    }
    cache_ = cache, slots_ = slots;
    return true;
}

// The camera's motion pass, made the first time there is a camera's reprojection to run it for.
bool Inputs::make_pass() {
    const VkDevice device = device_;
    const uint32_t slots = slots_;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(device, &si, nullptr, &sampler_) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding b[2]{};
    b[0].binding = 0, b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, b[0].pImmutableSamplers = &sampler_;
    b[1].binding = 1, b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, b[1].descriptorCount = 1;
    b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 2, sl.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &sl, nullptr, &set_layout_) != VK_SUCCESS) return false;
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1, pl.pSetLayouts = &set_layout_, pl.pushConstantRangeCount = 1, pl.pPushConstantRanges = &push;
    if (vkCreatePipelineLayout(device, &pl, nullptr, &layout_) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kFsr3Motion, mi.pCode = kFsr3Motion;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT, ci.stage.module = module, ci.stage.pName = "main";
    ci.layout = layout_;
    const VkResult made = vkCreateComputePipelines(device, cache_, 1, &ci, nullptr, &pipeline_);
    vkDestroyShaderModule(device, module, nullptr);
    if (made != VK_SUCCESS) return false;
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, slots}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, slots}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = slots, dp.poolSizeCount = 2, dp.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &dp, nullptr, &pool_) != VK_SUCCESS) return false;
    sets_.resize(slots);
    const std::vector<VkDescriptorSetLayout> layouts(slots, set_layout_);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_, ai.descriptorSetCount = slots, ai.pSetLayouts = layouts.data();
    if (vkAllocateDescriptorSets(device, &ai, sets_.data()) != VK_SUCCESS) return false;
    return true;
}

void Inputs::destroy() {
    if (!device_) return;
    drop(motion_), drop(output_);
    if (pool_) vkDestroyDescriptorPool(device_, pool_, nullptr);
    if (pipeline_) vkDestroyPipeline(device_, pipeline_, nullptr);
    if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (set_layout_) vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);
    if (sampler_) vkDestroySampler(device_, sampler_, nullptr);
    pool_ = VK_NULL_HANDLE, pipeline_ = VK_NULL_HANDLE, layout_ = VK_NULL_HANDLE, set_layout_ = VK_NULL_HANDLE, sampler_ = VK_NULL_HANDLE;
    sets_.clear();
    device_ = VK_NULL_HANDLE;
}

bool Inputs::make(Image& im, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = format, ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1, ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage, ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ci, nullptr, &im.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, im.image, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size, ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || vkAllocateMemory(device_, &ai, nullptr, &im.memory) != VK_SUCCESS) return false;
    if (vkBindImageMemory(device_, im.image, im.memory, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.image, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &vi, nullptr, &im.view) != VK_SUCCESS) return false;
    im.width = w, im.height = h;
    return true;
}

void Inputs::drop(Image& im) {
    if (im.view) vkDestroyImageView(device_, im.view, nullptr);
    if (im.image) vkDestroyImage(device_, im.image, nullptr);
    if (im.memory) vkFreeMemory(device_, im.memory, nullptr);
    im = {};
}

bool Inputs::needs_images(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) const {
    return motion_.width != render_w || motion_.height != render_h || output_.width != out_w || output_.height != out_h;
}

bool Inputs::make_images(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) {
    drop(motion_), drop(output_);
    if (!make(motion_, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, render_w,
              render_h) ||
        !make(output_, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, out_w,
              out_h)) {
        drop(motion_), drop(output_);
        return false;
    }
    // Both in GENERAL from now on, as the upscaler takes them.
    VkImageMemoryBarrier2 b[2]{};
    for (int i = 0; i < 2; ++i) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b[i].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
        b[i].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, b[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].image = i ? output_.image : motion_.image;
        b[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 2, dep.pImageMemoryBarriers = b;
    vkCmdPipelineBarrier2(cmd, &dep);
    return true;
}

void Inputs::motion(VkCommandBuffer cmd, uint32_t slot, VkImageView depth, VkImageLayout depth_layout, const float* rows, float jitter_x,
                    float jitter_y) {
    // Last frame's uses of the motion (the upscaler's reads, frame generation's, and the moved draws' writes) before this
    // write; this write before the moved draws and the upscaler.
    constexpr VkPipelineStageFlags2 users = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const auto barrier = [&](VkPipelineStageFlags2 from, VkAccessFlags2 src, VkPipelineStageFlags2 to, VkAccessFlags2 dst) {
        VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        m.srcStageMask = from, m.dstStageMask = to;
        m.srcAccessMask = src, m.dstAccessMask = dst;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &m;
        vkCmdPipelineBarrier2(cmd, &dep);
    };
    constexpr VkAccessFlags2 reads = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    if (rows && !pipeline_ && !pass_failed_) pass_failed_ = !make_pass();  // (one try)
    if (!rows || pass_failed_) {
        // No camera to reproject from (this game's case): no motion, a plain clear. (A pass over every pixel wrote the zeros.)
        barrier(users, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, motion_.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        barrier(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, users, reads);
        return;
    }
    barrier(users, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, depth, depth_layout}, {VK_NULL_HANDLE, motion_.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = sets_[slot], w[i].dstBinding = i, w[i].descriptorCount = 1;
        w[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(device_, 2, w, 0, nullptr);
    Push p{};
    std::memcpy(p.rows, rows, sizeof p.rows);
    p.jitter[0] = jitter_x, p.jitter[1] = jitter_y;
    p.size[0] = motion_.width, p.size[1] = motion_.height;
    p.valid = 1;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &sets_[slot], 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(cmd, (motion_.width + 7) / 8, (motion_.height + 7) / 8, 1);
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, users, reads);
}

const uint32_t* object_motion_shader(size_t* bytes) {
    *bytes = sizeof kFsr3ObjectMotion;
    return kFsr3ObjectMotion;
}

}  // namespace rr7::fsr3
