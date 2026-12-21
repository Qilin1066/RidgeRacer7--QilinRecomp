#pragma once

#include <volk.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>

namespace qilin::host::detail {

inline VkExtent2D swapchain_extent(const VkSurfaceCapabilitiesKHR& caps, int width, int height) {
    if (caps.currentExtent.width != UINT32_MAX) return caps.currentExtent;
    if (width <= 0 || height <= 0) return {};
    return {std::clamp(static_cast<uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width),
            std::clamp(static_cast<uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height)};
}

inline uint32_t swapchain_image_count(const VkSurfaceCapabilitiesKHR& caps) {
    const uint32_t maximum = caps.maxImageCount ? caps.maxImageCount : std::numeric_limits<uint32_t>::max();
    return caps.minImageCount < maximum ? caps.minImageCount + 1 : caps.minImageCount;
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
    for (const auto& format : formats) {
        const bool srgb = format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        if (format.format == current && current != VK_FORMAT_UNDEFINED) {
            if (srgb) return format;
            if (!same_format) same_format = &format;
        }
        if (srgb && (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM))
            preferred = &format;
    }
    VkSurfaceFormatKHR chosen = preferred ? *preferred : same_format ? *same_format : formats.front();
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
