// A picture brought down to a smaller one, all of its pixels counted. A filtered blit reads four of them for each one it writes:
// at two times the size that is all there are, at three times it is one of nine (a pixel's own middle), at four times four of
// sixteen. Thin bright things, the lights the glow and the cars' reflections are made from, came and went as they moved. So by
// halves, through pictures in between. Apart from the renderer, so that a test can go through it (image_pool_test).
#pragma once
#include <array>
#include <cstdint>

#include "qilin/host/vulkan.hpp"

namespace rr7 {

struct HalfSteps {
    uint32_t count = 0;
    std::array<std::array<uint32_t, 2>, 3> size{};  // the pictures in between, width and height, largest first
};
// (A step is never more than two times smaller each way, for as many steps as there are; eight times is more than any picture needs.)
constexpr HalfSteps half_steps(uint32_t from_w, uint32_t from_h, uint32_t to_w, uint32_t to_h) {
    HalfSteps s;
    while (s.count < s.size.size() && (from_w > 2 * to_w || from_h > 2 * to_h)) {
        if (from_w > 2 * to_w) from_w = (from_w + 1) / 2;
        if (from_h > 2 * to_h) from_h = (from_h + 1) / 2;
        s.size[s.count++] = {from_w, from_h};
    }
    return s;
}

// The pictures in between (RGBA8), kept: made as large as the largest asked for. One recording thread.
class BlitDown {
public:
    // Whether the pictures such a step needs are there, or made now: false without the memory for them (the caller then blits at
    // once, as before), and it isn't tried again until let_go. `retire` is given the ones too small, which the GPU may be using.
    template <typename Retire>
    bool ready(const qilin::host::Gpu& gpu, const HalfSteps& steps, Retire&& retire) {
        if (no_memory_) return false;
        for (uint32_t i = 0; i < steps.count; ++i) {
            qilin::host::Image& im = between_[i];
            const auto [w, h] = steps.size[i];
            if (im.image && im.width >= w && im.height >= h) continue;
            const uint32_t width = im.width > w ? im.width : w, height = im.height > h ? im.height : h;
            if (im.image) retire(im), im = {};
            if (!qilin::host::Image::try_create(im, gpu, width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
                return no_memory_ = true, false;
        }
        return true;
    }
    // `blit` (one region, both images in their TRANSFER layouts, any RGBA8 format) by halves through the pictures `ready` saw to.
    void record(VkCommandBuffer cmd, VkImage from, VkImage to, VkImageBlit blit, const HalfSteps& steps) const {
        VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        for (uint32_t i = 0; i < steps.count; ++i) {
            const VkImage next = between_[i].image;
            // (What it held isn't wanted, but what read it, the step before in this batch or the last one, comes first.)
            barrier(cmd, next, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit step{};
            step.srcSubresource = blit.srcSubresource, step.srcOffsets[0] = blit.srcOffsets[0], step.srcOffsets[1] = blit.srcOffsets[1];
            step.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            step.dstOffsets[1] = {static_cast<int32_t>(steps.size[i][0]), static_cast<int32_t>(steps.size[i][1]), 1};
            vkCmdBlitImage(cmd, from, layout, next, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &step, VK_FILTER_LINEAR);
            barrier(cmd, next, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            from = next;
            blit.srcSubresource = step.dstSubresource, blit.srcOffsets[0] = {}, blit.srcOffsets[1] = step.dstOffsets[1];
        }
        vkCmdBlitImage(cmd, from, layout, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    // A picture drawn in the top left corner of its image, `w` by `h` of it, made to fill it (`full_w` by `full_h`), through the first
    // of the pictures in between: `ready` with one step of that size. The image comes in TRANSFER_SRC_OPTIMAL and is left in
    // TRANSFER_DST_OPTIMAL.
    void stretch(VkCommandBuffer cmd, VkImage image, uint32_t w, uint32_t h, uint32_t full_w, uint32_t full_h) const {
        const VkImage aside = between_[0].image;
        barrier(cmd, aside, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {w, h, 1};
        vkCmdCopyImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aside, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier(cmd, aside, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = copy.srcSubresource;
        blit.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(full_w), static_cast<int32_t>(full_h), 1};
        vkCmdBlitImage(cmd, aside, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    // Given back (no batch in flight using them).
    void let_go(const qilin::host::Gpu& gpu) {
        for (qilin::host::Image& im : between_) im.destroy(gpu);
        no_memory_ = false;
    }

private:
    static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout was, VkImageLayout is) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = is == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VkAccessFlags2{0};
        b.dstAccessMask = is == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.oldLayout = was, b.newLayout = is;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image, b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.imageMemoryBarrierCount = 1, d.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &d);
    }
    std::array<qilin::host::Image, 3> between_{};
    bool no_memory_ = false;
};

}  // namespace rr7
