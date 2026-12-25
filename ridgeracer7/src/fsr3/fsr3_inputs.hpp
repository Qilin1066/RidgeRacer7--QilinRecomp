// What the renderer gives FSR 3's upscaler beyond its own frame
// (docs/graphics.md, "FSR 3"): the motion vectors made from the depth buffer
// and the camera's reprojection (fsr3_motion.comp), and the image the
// upscaler writes the whole frame into.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "volk.h"

namespace rr7::fsr3 {

class Inputs {
public:
    // False (with the reason) where the device can't: RG16F and RGBA8
    // storage images.
    bool init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why);
    void destroy();
    // Frees the motion and output images, keeping the pipeline (needs_images is then true). The GPU must be done with
    // every frame that used them.
    void release_images() { drop(motion_), drop(output_); }
    // The motion image at the render size and the output at the display
    // size: true when they must be made (again), which the caller does with
    // the device idle (make_images, recorded into cmd).
    bool needs_images(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) const;
    bool make_images(VkCommandBuffer cmd, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h);
    // The motion vectors, into the motion image (left in GENERAL, the
    // writes made visible to compute and to colour attachments): `depth` the depth aspect's view, in
    // DEPTH_STENCIL_READ_ONLY_OPTIMAL or GENERAL as `depth_layout` says;
    // `rows` the reprojection, row major, render pixels (none: no motion).
    void motion(VkCommandBuffer cmd, uint32_t slot, VkImageView depth, VkImageLayout depth_layout, const float* rows, float jitter_x,
                float jitter_y);

    VkImageView motion_view() const { return motion_.view; }
    VkImage motion_image() const { return motion_.image; }
    VkImage output_image() const { return output_.image; }
    VkImageView output_view() const { return output_.view; }

private:
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
    };
    bool make_pass();
    bool make(Image& im, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h);
    void drop(Image& im);

    VkDevice device_ = VK_NULL_HANDLE;
    VkPipelineCache cache_ = VK_NULL_HANDLE;
    uint32_t slots_ = 0;
    bool pass_failed_ = false;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets_;  // one for each submission slot
    Image motion_, output_;
};

// The fragment shader of the motion of things that move on their own
// (fsr3_object_motion.frag; the renderer draws them): its SPIR-V and size.
const uint32_t* object_motion_shader(size_t* bytes);

}  // namespace rr7::fsr3
