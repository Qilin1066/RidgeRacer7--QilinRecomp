// The surfaces' memory (ridgeracer7/src/image_pool.hpp): an image that is drawn into, made just after buffers in the GPU's
// memory that the CPU writes, keeps what is drawn into it (a driver lost it in a shared block). Exit 77 (skipped) where
// there's no Vulkan 1.3 device; with QILIN_REQUIRE_GRAPHICS set that is a failure.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "blit_down.hpp"
#include "image_pool.hpp"
#include "qilin/host/vulkan.hpp"

namespace {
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
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());
    bool ok = false;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        ok |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(inst, nullptr);
    return ok;
}

// Lights of one pixel in a picture four times the size (blit_down.hpp), and one drawn small in its corner: each pixel of `to` after
// the blit by halves, and of the whole after the stretch.
int blits(const qilin::host::Gpu& gpu, VkCommandPool pool) {
    using namespace qilin::host;
    constexpr uint32_t kSmall = 16, kLarge = 4 * kSmall;
    constexpr VkImageUsageFlags kUse = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    Image large, small;
    Buffer up = Buffer::host_visible(gpu, kLarge * kLarge * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Buffer back = Buffer::host_visible(gpu, kLarge * kLarge * 4 + kSmall * kSmall * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!Image::try_create(large, gpu, kLarge, kLarge, VK_FORMAT_R8G8B8A8_UNORM, kUse) || !Image::try_create(small, gpu, kSmall, kSmall, VK_FORMAT_R8G8B8A8_UNORM, kUse)) return 1;
    // (One pixel of each four by four, its corner, is lit: a sixteenth of the light.)
    auto* const px = static_cast<uint32_t*>(up.mapped);
    for (uint32_t y = 0; y < kLarge; ++y)
        for (uint32_t x = 0; x < kLarge; ++x) px[y * kLarge + x] = x % 4 == 0 && y % 4 == 0 ? 0xffffffffu : 0xff000000u;
    rr7::BlitDown down;
    const rr7::HalfSteps steps = rr7::half_steps(kLarge, kLarge, kSmall, kSmall);
    if (steps.count != 1 || !down.ready(gpu, steps, [](const Image&) {})) return 1;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (vkAllocateCommandBuffers(gpu.device, &cai, &cmd) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return 1;
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {kLarge, kLarge, 1};
    transition(cmd, large.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, up.buffer, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    transition(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(cmd, small.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = copy.imageSubresource;
    blit.srcOffsets[1] = {static_cast<int32_t>(kLarge), static_cast<int32_t>(kLarge), 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(kSmall), static_cast<int32_t>(kSmall), 1};
    down.record(cmd, large.image, small.image, blit, steps);
    transition(cmd, small.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    copy.bufferOffset = kLarge * kLarge * 4, copy.imageExtent = {kSmall, kSmall, 1};
    vkCmdCopyImageToBuffer(cmd, small.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
    // The stretch: the picture's corner white by half its width, the rest as it was; afterwards white to the last pixel.
    transition(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkClearColorValue grey{{0.2f, 0.2f, 0.2f, 1.0f}};
    const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &whole);
    transition(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    transition(cmd, large.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // (White by a copy: the left top quarter.)
    VkBufferImageCopy corner{};
    corner.imageSubresource = copy.imageSubresource, corner.bufferRowLength = 1, corner.imageExtent = {1, kLarge / 2, 1};
    std::vector<VkBufferImageCopy> columns(kLarge / 2, corner);
    for (uint32_t x = 0; x < kLarge / 2; ++x) columns[x].imageOffset.x = static_cast<int32_t>(x), columns[x].bufferOffset = 0;
    Buffer white = Buffer::host_visible(gpu, kLarge * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    for (uint32_t i = 0; i < kLarge; ++i) static_cast<uint32_t*>(white.mapped)[i] = 0xffffffffu;
    vkCmdCopyBufferToImage(cmd, white.buffer, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(columns.size()), columns.data());
    transition(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    down.stretch(cmd, large.image, kLarge / 2, kLarge / 2, kLarge, kLarge);
    transition(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    copy.bufferOffset = 0, copy.imageExtent = {kLarge, kLarge, 1};
    vkCmdCopyImageToBuffer(cmd, large.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
    int wrong = vkEndCommandBuffer(cmd) != VK_SUCCESS || vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(gpu.queue) != VK_SUCCESS;
    const auto* const got = static_cast<const uint32_t*>(back.mapped);
    for (uint32_t i = 0; i < kSmall * kSmall && !wrong; ++i)
        if (const uint32_t v = got[kLarge * kLarge + i] & 0xff; v < 12 || v > 20) std::printf("image pool test: a light of one pixel in 16 is %u of 255, not 16\n", v), ++wrong;
    for (uint32_t i = 0; i < kLarge * kLarge && !wrong; ++i)
        if (got[i] != 0xffffffffu) std::printf("image pool test: a picture stretched from its corner isn't whole at %u, %u\n", i % kLarge, i / kLarge), ++wrong;
    white.destroy(gpu), up.destroy(gpu), back.destroy(gpu), large.destroy(gpu), small.destroy(gpu), down.let_go(gpu);
    return wrong;
}
}  // namespace

int main() {
    using namespace qilin::host;
    if (!vulkan_13_device()) {
        std::puts("image pool test: no Vulkan 1.3 device here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    Gpu gpu = Gpu::create({}, false);
    constexpr uint32_t kSide = 64, kRounds = 6;
    constexpr VkDeviceSize kBytes = VkDeviceSize(kSide) * kSide * 4;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = gpu.family;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<Image> images;
    std::vector<std::pair<VkBuffer, VkDeviceMemory>> buffers;
    Buffer back = Buffer::host_visible(gpu, kBytes * kRounds, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    rr7::TexturePool surfaces;
    int failures = vkCreateCommandPool(gpu.device, &pci, nullptr, &pool) != VK_SUCCESS;
    for (uint32_t round = 0; round < kRounds && !failures; ++round) {
        constexpr VkMemoryPropertyFlags kBoth = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        for (const VkDeviceSize size : {VkDeviceSize(3) << 20, VkDeviceSize(1) << 20, VkDeviceSize(256) << 10}) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = size, bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
            VkBuffer buffer = VK_NULL_HANDLE;
            if (vkCreateBuffer(gpu.device, &bci, nullptr, &buffer) != VK_SUCCESS) continue;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(gpu.device, buffer, &req);
            VkDeviceMemory memory = VK_NULL_HANDLE;
            for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && !memory; ++i) {
                if (!(req.memoryTypeBits & (1u << i)) || (gpu.memory.memoryTypes[i].propertyFlags & kBoth) != kBoth) continue;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.allocationSize = req.size, mai.memoryTypeIndex = i;
                if (vkAllocateMemory(gpu.device, &mai, nullptr, &memory) != VK_SUCCESS) memory = VK_NULL_HANDLE;
            }
            if (memory) (void)vkBindBufferMemory(gpu.device, buffer, memory, 0);
            buffers.emplace_back(buffer, memory);
        }
        constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        images.emplace_back();
        Image& im = images.back();
        im.format = VK_FORMAT_R8G8B8A8_UNORM, im.width = im.height = kSide, im.levels = 1;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D, ici.format = im.format, ici.extent = {kSide, kSide, 1};
        ici.mipLevels = 1, ici.arrayLayers = 1, ici.samples = VK_SAMPLE_COUNT_1_BIT, ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = kUsage;
        check(vkCreateImage(gpu.device, &ici, nullptr, &im.image), "vkCreateImage");
        surfaces.bind_own(gpu, im.image, im.memory, [&] { surfaces.let_go(gpu); });
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = im.image, vci.viewType = VK_IMAGE_VIEW_TYPE_2D, vci.format = im.format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView");
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        if (vkAllocateCommandBuffers(gpu.device, &cai, &cmd) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
            ++failures;
            break;
        }
        transition(cmd, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo red{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        red.imageView = im.view, red.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        red.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, red.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        red.clearValue.color.float32[0] = red.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {kSide, kSide}, ri.layerCount = 1, ri.colorAttachmentCount = 1, ri.pColorAttachments = &red;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdEndRendering(cmd);
        transition(cmd, im.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.bufferOffset = kBytes * round;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kSide, kSide, 1};
        vkCmdCopyImageToBuffer(cmd, im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &dep);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1, si.pCommandBuffers = &cmd;
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS || vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(gpu.queue) != VK_SUCCESS) {
            ++failures;
            break;
        }
        const auto* px = static_cast<const uint8_t*>(back.mapped) + size_t(kBytes) * round;
        if (px[0] != 255 || px[1] != 0 || px[2] != 0 || px[3] != 255) {
            std::printf("image pool test: image %u lost what was drawn into it: %u,%u,%u,%u\n", round, px[0], px[1], px[2], px[3]);
            ++failures;
        }
    }
    if (!failures) failures += blits(gpu, pool);
    vkDeviceWaitIdle(gpu.device);
    for (Image& im : images) im.destroy(gpu);
    for (const auto& [buffer, memory] : buffers) {
        vkDestroyBuffer(gpu.device, buffer, nullptr);
        vkFreeMemory(gpu.device, memory, nullptr);
    }
    back.destroy(gpu);
    surfaces.let_go(gpu);
    vkDestroyCommandPool(gpu.device, pool, nullptr);
    gpu.destroy();
    if (!failures) std::puts("image pool test passed");
    return failures ? 1 : 0;
}
