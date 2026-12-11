// FSR 3 frame generation (AMD FidelityFX SDK v2.4.0, FSR 3.1.6, MIT;
// licence: third_party.txt): the host side of its optical flow and frame
// interpolation, ported onto the renderer's Vulkan. Interpolation only: the
// SDK's swapchain, pacing and UI composition aren't here (the renderer
// presents). The shaders are the SDK's, compiled to
// SPIR-V (fsr3_fg_spirv.inc).
//
// Each call makes, from the game's frame before this one and this one, the
// frame halfway between them, in `out`. The first call after a reset (or a
// size change, or a frame_id that isn't the last one plus one) has no frame
// before it to go from, and gives this frame back.
#pragma once

#include <cstdint>
#include <string>

#include "volk.h"

namespace rr7 {

// Every image is in VK_IMAGE_LAYOUT_GENERAL before the call and stays so.
struct Fsr3FgInput {
    // This frame at display size w x h, without the HUD (hudless) and with it
    // (with_hud; the same image as hudless when there's no HUD-free copy),
    // and the image the made frame is written to. All three of format fmt;
    // hudless needs TRANSFER_SRC and SAMPLED, with_hud SAMPLED, out STORAGE.
    VkImage hudless, with_hud, out;
    VkImageView hudless_v, with_hud_v, out_v;
    VkFormat fmt;
    uint32_t w, h;
    // This frame's depth (sampled, 0 near, 1 far) and motion (RG16F, render
    // pixels, last frame's position minus this one's, no jitter), both at
    // render_w x render_h.
    VkImageView depth, motion;
    uint32_t render_w, render_h;
    float jitter_x, jitter_y;              // render pixels
    float near_z, far_z, fov_y, dt_ms;     // fov_y in radians; dt_ms since the last frame
    bool reset;
    uint64_t frame_id;                     // one more each call
    // Which of fsr3_fg_init's `slots` this frame's command buffer is: the
    // slot's last command buffer must be done (its fence waited on).
    uint32_t slot = 0;
};

// Makes the pipelines, samplers and per-slot buffers (no images yet). False,
// with why, where the device lacks what the passes need.
bool fsr3_fg_init(VkPhysicalDevice gpu, VkDevice device, VkPipelineCache cache, uint32_t slots, std::string* why);
// Whether fsr3_fg_init succeeded.
bool fsr3_fg_supported();
// Whether this input's sizes or format need new images: the caller waits for
// the GPU to be idle first, as the old ones may still be in use.
bool fsr3_fg_needs_images(const Fsr3FgInput& in);
// Records the passes into cmd (outside a render pass). False if nothing was
// recorded (not supported, or the format can't be written to).
bool fsr3_fg_record(VkCommandBuffer cmd, const Fsr3FgInput& in);
// Frees the images (the GPU idle); the next call starts again.
void fsr3_fg_release();
// Frees everything fsr3_fg_init made (the GPU idle).
void fsr3_fg_shutdown();

}  // namespace rr7
