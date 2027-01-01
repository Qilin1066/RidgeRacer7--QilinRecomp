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

// Whether the picture that is already in the window is presented again. The main loop asked for it at every pass: with vsync
// off as fast as the GPU would, and with it in every refresh between the game's frames (half of them on a 120 Hz display),
// each one a whole drawing of the picture, and one more in the queue ahead of the game's next.
enum class OverlayUse { none, with_pictures, always };  // what is drawn over the picture: nothing, something that changes as the pictures do, or a menu
class Repeats {
public:
    using Clock = std::chrono::steady_clock;
    // Now and then all the same: whatever else draws in the window's presents (another program's overlay), and a window
    // system that lost the picture, see one twenty times a second.
    static constexpr Clock::duration kAnyway = std::chrono::milliseconds(50);
    static constexpr Clock::duration kPass = std::chrono::milliseconds(4);  // the longest wait between two passes of the loop

    void presented(Clock::time_point now, OverlayUse overlay) { at_ = now, overlay_ = overlay, there_ = true; }
    void lost() { there_ = false; }  // the window may show something else

    // Zero: present it. Else how long the loop can wait before it asks again. `same`: the picture, its settings and the
    // window are as they were. `paced`: presents wait for the display; else a menu's are a `refresh` apart.
    Clock::duration wait(Clock::time_point now, bool same, OverlayUse overlay, bool paced, Clock::duration refresh) const {
        if (!there_ || !same || overlay != overlay_ || (overlay == OverlayUse::always && paced)) return {};
        const Clock::time_point due = at_ + (overlay == OverlayUse::always ? refresh : kAnyway);
        return now >= due ? Clock::duration{} : std::min<Clock::duration>(due - now, kPass);
    }

private:
    Clock::time_point at_{};
    OverlayUse overlay_ = OverlayUse::none;
    bool there_ = false;
};

// How much longer a picture's reaching the screen is waited for, over all the waits for that one: a display that stops
// refreshing (asleep, covered) costs 50 ms, however often the wait is left to look at the controllers.
class PresentWait {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::nanoseconds kMost = std::chrono::milliseconds(50);
    std::chrono::nanoseconds left(uint64_t id, Clock::time_point now) {
        if (std::exchange(id_, id) != id) since_ = now;
        return std::max<std::chrono::nanoseconds>(kMost - (now - since_), std::chrono::nanoseconds(0));
    }

private:
    uint64_t id_ = 0;
    Clock::time_point since_{};
};

inline bool swapchain_needs_refresh(VkResult acquired, VkResult presented, unsigned& suboptimal_rebuilds) {
    if (presented == VK_ERROR_OUT_OF_DATE_KHR) return true;
    if (presented != VK_SUBOPTIMAL_KHR && (presented != VK_SUCCESS || acquired != VK_SUBOPTIMAL_KHR)) return false;
    if (suboptimal_rebuilds == 3) return false;
    ++suboptimal_rebuilds;
    return true;
}

}  // namespace qilin::host::detail
