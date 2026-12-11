// FSR 3.1.6's upscaler (AMD FidelityFX SDK v2.4.0, MIT: third_party.txt):
// AMD's host side (upscalers/fsr3/internal/ffx_fsr3upscaler.cpp and the
// Vulkan backend) redone on this renderer's own Vulkan, running the SDK's
// compute passes (fsr3_upscale_spirv.inc). It takes the jittered frame at
// the render size, its depth and motion, and writes the frame at the output
// size, built up over the frames before it.
#pragma once

#include <cstdint>

#include "volk.h"

namespace rr7 {

// What the renderer made the device with. The passes read and write images
// whose format the shader doesn't name, so they run only where the device
// was made with shaderStorageImageReadWithoutFormat and
// shaderStorageImageWriteWithoutFormat (storage_without_format: both were
// turned on).
struct Fsr3UpscaleDevice {
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    bool storage_without_format = false;
};

// One frame. Every image is in VK_IMAGE_LAYOUT_GENERAL before the call and
// is left in it. color, depth and motion are render_w x render_h and are
// sampled; output is out_w x out_h and is a storage image (written).
struct Fsr3UpscaleInput {
    VkImageView color, depth, motion, output;
    uint32_t render_w, render_h, out_w, out_h;
    // The frame's sub-pixel jitter, in render pixels (-0.5 to 0.5): FSR's
    // jitterOffset, as fsr3_upscale_jitter gives it.
    float jitter_x, jitter_y;
    // The time since the last frame in milliseconds, the camera's near and
    // far planes (depth 0 at near, 1 at far) and its vertical field of view
    // in radians.
    float dt_ms, near_z, far_z, fov_y;
    // reset: the history means nothing (a cut). hdr: color is linear HDR
    // rather than 0 to 1.
    bool reset, hdr;
    // RCAS sharpening after the upscale, 0 (least) to 1 (most); below 0, none.
    float sharpness = -1.0f;
};
// motion is RG16F in render pixels: where each pixel was last frame minus
// where it is now, with no jitter in it.

// Before the rest: the device to make things on.
void fsr3_upscale_init(const Fsr3UpscaleDevice& device);
// Whether the device can run it (the features above and the formats).
bool fsr3_upscale_available();
// Records the passes into cmd. Its pipelines are made on the first call and
// its images whenever the sizes change (history starts again then). False
// where it can't run; nothing was recorded then.
bool fsr3_upscale_record(VkCommandBuffer cmd, const Fsr3UpscaleInput& in);
// Frees the images (the history), keeping the pipelines. The GPU must be
// done with every frame that used them.
void fsr3_upscale_release();
// Frees everything, likewise once the GPU is idle, before the device goes.
void fsr3_upscale_shutdown();

// AMD's jitter: how many frames a cycle has at this scale, and the Halton
// (2, 3) offset of frame index in it, in render pixels.
int32_t fsr3_upscale_phase_count(uint32_t render_w, uint32_t out_w);
void fsr3_upscale_jitter(int32_t index, int32_t phase_count, float* x, float* y);

}  // namespace rr7
