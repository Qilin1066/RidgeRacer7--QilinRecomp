#pragma once

#include <volk.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace qilin::host::detail {

// How long something has gone on failing, counting only while it is tried: a break of two seconds or more (the window
// minimised, the computer asleep) starts the time anew.
class FailingFor {
public:
    std::chrono::steady_clock::duration failed(std::chrono::steady_clock::time_point now) {
        if (!since_ || now - last_ > std::chrono::seconds(2)) since_ = now;
        last_ = now;
        return now - *since_;
    }
    void worked() { since_.reset(); }

private:
    std::optional<std::chrono::steady_clock::time_point> since_;
    std::chrono::steady_clock::time_point last_{};
};

// Refusals of the window's images that pass by themselves: another program's hold on the window (a recorder, the window
// before this one still being let go), or memory gone for a moment.
inline bool swapchain_refused_for_now(VkResult r) {
    return r == VK_ERROR_INITIALIZATION_FAILED || r == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR || r == VK_ERROR_OUT_OF_HOST_MEMORY ||
           r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

inline VkExtent2D swapchain_extent(const VkSurfaceCapabilitiesKHR& caps, int width, int height) {
    if (caps.currentExtent.width != UINT32_MAX) return caps.currentExtent;
    if (width <= 0 || height <= 0) return {};
    return {std::clamp(static_cast<uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width),
            std::clamp(static_cast<uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height)};
}

// Android gives a turned surface's size as the screen's own (a phone's portrait) way round: drawn unturned (an identity
// pre-transform), the images are the window's way round (landscape), or the compositor squeezes a portrait picture into
// the landscape window. Which way the window is decides, so a system that already gives it turned is left as it is.
inline VkExtent2D unturned_extent(const VkSurfaceCapabilitiesKHR& caps, VkExtent2D extent, VkExtent2D window) {
    constexpr VkSurfaceTransformFlagsKHR kTurned = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
                                                   VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
                                                   VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
    if (!(caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) || !(caps.currentTransform & kTurned)) return extent;
    if (!window.width || !window.height || (window.width > window.height) == (extent.width > extent.height)) return extent;
    if (extent.height > caps.maxImageExtent.width || extent.width > caps.maxImageExtent.height) return extent;
    return {extent.height, extent.width};
}

// One more than the least, and for mailbox at least three: with two (a driver whose least is one), mailbox has no
// image to replace and waits as FIFO does, which is what vsync off was meant to avoid.
inline uint32_t swapchain_image_count(const VkSurfaceCapabilitiesKHR& caps, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR) {
    const uint32_t maximum = caps.maxImageCount ? caps.maxImageCount : std::numeric_limits<uint32_t>::max();
    uint32_t count = caps.minImageCount < maximum ? caps.minImageCount + 1 : caps.minImageCount;
    if (mode == VK_PRESENT_MODE_MAILBOX_KHR && count < 3) count = std::min(3u, maximum);
    return count;
}

inline VkCompositeAlphaFlagBitsKHR swapchain_alpha(VkCompositeAlphaFlagsKHR supported) {
    for (auto mode : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                      VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR})
        if (supported & mode) return mode;
    return static_cast<VkCompositeAlphaFlagBitsKHR>(0);
}

inline VkSurfaceFormatKHR swapchain_format(std::span<const VkSurfaceFormatKHR> formats, VkFormat current) {
    // Preserve the output's sRGB color space even if this requires rebuilding the attachment for a different format.
    const VkSurfaceFormatKHR* same_format = nullptr;
    const VkSurfaceFormatKHR* preferred = nullptr;
    const VkSurfaceFormatKHR* any_srgb = nullptr;  // (rather than the list's first, which may be an HDR colour space)
    for (const auto& format : formats) {
        const bool srgb = format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        if (srgb && !any_srgb) any_srgb = &format;
        if (format.format == current && current != VK_FORMAT_UNDEFINED) {
            if (srgb) return format;
            if (!same_format) same_format = &format;
        }
        if (srgb && (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM))
            preferred = &format;
    }
    VkSurfaceFormatKHR chosen = preferred ? *preferred : same_format ? *same_format : any_srgb ? *any_srgb : formats.front();
    if (chosen.format == VK_FORMAT_UNDEFINED) chosen = {VK_FORMAT_B8G8R8A8_UNORM, chosen.colorSpace};  // (any: the usual one)
    return chosen;
}

inline bool swapchain_needs_refresh(VkResult acquired, VkResult presented, unsigned& suboptimal_rebuilds) {
    if (presented == VK_ERROR_OUT_OF_DATE_KHR) return true;
    if (presented != VK_SUBOPTIMAL_KHR && (presented != VK_SUCCESS || acquired != VK_SUBOPTIMAL_KHR)) return false;
    if (suboptimal_rebuilds == 3) return false;
    ++suboptimal_rebuilds;
    return true;
}

}  // namespace qilin::host::detail
