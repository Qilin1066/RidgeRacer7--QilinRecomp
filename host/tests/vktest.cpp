// The host Vulkan layer, headless: a frame presented into a 64x36 target at a
// 2:1 aspect must land letterboxed, with black bars above and below.
// Exit 77 (skipped) where there's no Vulkan 1.3 device; with
// QILIN_REQUIRE_GRAPHICS set (CI under Xvfb and Mesa) that is a failure.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <SDL3/SDL_video.h>

#include "qilin/host/display.hpp"
#include "qilin/host/vulkan.hpp"
#include "../src/swapchain.hpp"
#include "../src/vulkan_list.hpp"

namespace {
VkImage counted_image = VK_NULL_HANDLE;
unsigned counted_transitions = 0;
PFN_vkCmdPipelineBarrier2 forward_barrier = nullptr;
unsigned readback_allocations = 0;
uint32_t readback_memory_type = UINT32_MAX;
PFN_vkAllocateMemory forward_allocate = nullptr;
unsigned readback_copies = 0;
PFN_vkCmdCopyImageToBuffer forward_readback_copy = nullptr;
unsigned early_readbacks = 0;
PFN_vkCmdDispatch forward_dispatch = nullptr;
unsigned dispatched = 0;
VKAPI_ATTR void VKAPI_CALL count_dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    ++dispatched;
    forward_dispatch(cmd, x, y, z);
}

PFN_vkUpdateDescriptorSets forward_descriptor_update = nullptr;
unsigned descriptor_writes = 0, descriptor_calls = 0;

VKAPI_ATTR void VKAPI_CALL count_descriptor_update(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes,
                                                    uint32_t copy_count, const VkCopyDescriptorSet* copies) {
    descriptor_writes += write_count;
    ++descriptor_calls;
    forward_descriptor_update(device, write_count, writes, copy_count, copies);
}

VKAPI_ATTR void VKAPI_CALL count_barrier(VkCommandBuffer cmd, const VkDependencyInfo* info) {
    for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
        const auto& image = info->pImageMemoryBarriers[i];
        if (image.image == counted_image && image.oldLayout != image.newLayout) ++counted_transitions;
    }
    forward_barrier(cmd, info);
}

VKAPI_ATTR VkResult VKAPI_CALL count_allocation(VkDevice device, const VkMemoryAllocateInfo* info,
                                               const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) {
    ++readback_allocations;
    readback_memory_type = info->memoryTypeIndex;
    return forward_allocate(device, info, callbacks, memory);
}

VKAPI_ATTR void VKAPI_CALL count_early_readback(VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, uint32_t, const VkBufferImageCopy*) {
    ++early_readbacks;
}

VKAPI_ATTR void VKAPI_CALL count_readback_copy(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                              VkBuffer buffer, uint32_t count, const VkBufferImageCopy* regions) {
    ++readback_copies;
    forward_readback_copy(cmd, image, layout, buffer, count, regions);
}

bool cached_readback_available(const qilin::host::Gpu& gpu, VkDeviceSize bytes) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer probe = VK_NULL_HANDLE;
    qilin::host::check(vkCreateBuffer(gpu.device, &info, nullptr, &probe), "readback test buffer");
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(gpu.device, probe, &requirements);
    vkDestroyBuffer(gpu.device, probe, nullptr);
    constexpr VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < gpu.memory.memoryTypeCount; ++i)
        if ((requirements.memoryTypeBits & (1u << i)) && (gpu.memory.memoryTypes[i].propertyFlags & cached) == cached) return true;
    return false;
}

bool swapchain_capabilities() {
    using namespace qilin::host::detail;
    VkSurfaceCapabilitiesKHR caps{};
    caps.currentExtent = {UINT32_MAX, UINT32_MAX};
    caps.minImageExtent = {32, 48};
    caps.maxImageExtent = {1000, 1200};
    const auto clamped = swapchain_extent(caps, 10, 1500);
    if (clamped.width != 32 || clamped.height != 1200 || swapchain_extent(caps, -1, 600).width != 0 ||
        swapchain_extent(caps, 800, 0).height != 0) return false;
    caps.currentExtent = {640, 480};
    const auto fixed = swapchain_extent(caps, 10, 1500);
    if (fixed.width != 640 || fixed.height != 480) return false;
    caps.minImageCount = 12;
    if (swapchain_image_count(caps) != 13) return false;
    caps.maxImageCount = 12;
    if (swapchain_image_count(caps) != 12) return false;
    caps.maxImageCount = 0;
    caps.minImageCount = UINT32_MAX;
    if (swapchain_image_count(caps) != UINT32_MAX) return false;
    // Mailbox: three images at least, where the driver allows them.
    caps.minImageCount = 1, caps.maxImageCount = 0;
    if (swapchain_image_count(caps, VK_PRESENT_MODE_MAILBOX_KHR) != 3 || swapchain_image_count(caps) != 2) return false;
    caps.maxImageCount = 2;
    if (swapchain_image_count(caps, VK_PRESENT_MODE_MAILBOX_KHR) != 2) return false;
    caps.maxImageCount = 0;
    if (swapchain_alpha(VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ||
        swapchain_alpha(VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) return false;
    const VkSurfaceFormatKHR formats[] = {{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
                                          {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    if (swapchain_format(formats, VK_FORMAT_UNDEFINED).format != VK_FORMAT_R8G8B8A8_UNORM ||
        swapchain_format(formats, VK_FORMAT_B8G8R8A8_UNORM).format != VK_FORMAT_B8G8R8A8_UNORM) return false;
    const VkSurfaceFormatKHR mixed[] = {{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT},
                                        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    const auto display = swapchain_format(mixed, VK_FORMAT_B8G8R8A8_UNORM);
    if (display.format != VK_FORMAT_R8G8B8A8_UNORM || display.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return false;
    // A driver that lists UNDEFINED (any format): a real one is chosen, also the first time (current UNDEFINED).
    const VkSurfaceFormatKHR any[] = {{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    if (swapchain_format(any, VK_FORMAT_UNDEFINED).format != VK_FORMAT_B8G8R8A8_UNORM) return false;
    // With no 8-bit sRGB format, an sRGB one of another format rather than the list's first (an HDR colour space).
    const VkSurfaceFormatKHR wide[] = {{VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT},
                                       {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}};
    if (swapchain_format(wide, VK_FORMAT_UNDEFINED).colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return false;
    unsigned attempts = 0;
    if (!swapchain_needs_refresh(VK_SUBOPTIMAL_KHR, VK_SUCCESS, attempts) ||
        swapchain_needs_refresh(VK_SUCCESS, VK_SUCCESS, attempts) ||
        !swapchain_needs_refresh(VK_SUCCESS, VK_SUBOPTIMAL_KHR, attempts) ||
        !swapchain_needs_refresh(VK_SUBOPTIMAL_KHR, VK_SUBOPTIMAL_KHR, attempts) ||
        swapchain_needs_refresh(VK_SUCCESS, VK_SUBOPTIMAL_KHR, attempts) ||
        !swapchain_needs_refresh(VK_SUCCESS, VK_ERROR_OUT_OF_DATE_KHR, attempts)) return false;
    std::vector<int> items{99};
    unsigned calls = 0;
    const auto list = [&](uint32_t* count, int* values) {
        if (!values) {
            *count = ++calls;
            return VK_SUCCESS;
        }
        values[0] = 1;
        if (*count == 1) return VK_INCOMPLETE;
        values[1] = 2;
        return VK_SUCCESS;
    };
    if (vulkan_list(items, list) != VK_SUCCESS || items != std::vector<int>{1, 2}) return false;
    const auto lost = [](uint32_t* count, int* values) {
        *count = 1;
        return values ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
    };
    return vulkan_list(items, lost) == VK_ERROR_SURFACE_LOST_KHR && items == std::vector<int>{1, 2};
}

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

// No graphics driver: told in plain words, with what to do, not as a Vulkan call's result.
int no_driver_test() {
    try {
        const qilin::host::Attempt attempt;
        qilin::host::Gpu gpu = qilin::host::Gpu::create({}, false);
        gpu.destroy();
        return std::puts("vktest: this computer's driver is found all the same: skipped"), 77;
    } catch (const qilin::host::NoDevice& none) {
        std::printf("vktest: without a driver: %s\n", none.why.c_str());
        const bool plain = (none.why.find("no working graphics driver") != std::string::npos || none.why.find("may not use the graphics card") != std::string::npos) && none.why.find("VK_ERROR") == std::string::npos;
        return plain ? 0 : 1;
    }
}

// A window that can be seen, maximised and minimised: only by hand, on a desktop of its own (QILIN_TEST_WINDOW_STATES=1).
int window_states_test() {
    namespace host = qilin::host;
    if (!std::getenv("QILIN_TEST_WINDOW_STATES")) return std::puts("vktest: --window-states shows a window (QILIN_TEST_WINDOW_STATES=1)"), 77;
    host::Display::Options o;
    o.width = 640, o.height = 360, o.x = 120, o.y = 130, o.remembered = true;
    host::Display display(o);
    auto* const window = static_cast<SDL_Window*>(display.sdl_window());
    const std::vector<uint8_t> frame(8 * 4 * 4, 200);
    (void)display.take_present_stats();
    const auto go_on = [&](int ms) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        uint32_t shown = 0;
        while (std::chrono::steady_clock::now() < until) {
            (void)display.poll();
            display.present(8, 4, frame.data(), 2.0f, 4);
            shown += display.take_present_stats().presents;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return shown;
    };
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        failures += !ok;
    };
    int x = 0, y = 0, w = 0, h = 0;
    bool maximized = false;
    const auto place = [&](const char* when) {
        const bool known = display.window_geometry(x, y, w, h, maximized);
        std::printf("     %s: %d, %d, %dx%d%s\n", when, x, y, w, h, maximized ? " maximised" : "");
        return known;
    };
    check(go_on(1000) > 10 && place("open") && x == 120 && y == 130 && w == 640 && h == 360, "opens where it was left");
    SDL_MaximizeWindow(window);
    (void)go_on(700), x = y = w = h = 0;
    check(place("maximised") && maximized && x == 120 && y == 130 && w == 640 && h == 360, "maximised: the place before it is known");
    display.move_to("");
    (void)go_on(700);
    check((SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0, "moved to a display while maximised: maximised there");
    SDL_RestoreWindow(window);
    (void)go_on(1000);
    check(place("restored") && !maximized && x != 120 && w == 640, "and it did move");
    const int own_x = x, own_y = y;
    // (In the desktop's own mode: Windows refuses another to a desktop nobody sees, where this runs.)
    host::Picture as_it_is;
    as_it_is.match_refresh = false;
    display.set_picture(as_it_is);
    display.set_fullscreen(true);
    (void)go_on(700), x = y = w = h = 0;
    check(display.fullscreen() && place("full screen") && !maximized && x == own_x && y == own_y && w == 640 && h == 360, "full screen: the place before it is known");
    display.set_fullscreen(false);
    (void)go_on(700);
    SDL_MinimizeWindow(window);
    (void)go_on(300), x = y = w = h = 0;
    check(display.minimized() && display.out_of_sight() && go_on(1500) == 0, "minimised: nothing is drawn");
    check(place("minimised") && x == own_x && w == 640, "minimised: the place before it is known");
    SDL_RestoreWindow(window);
    check(go_on(700) > 10, "pictures again once it is back");
    std::printf("     the worst frame: %.0f ms\n", display.frame_times().summary().worst_ms);
    check(display.frame_times().summary().worst_ms < 1000, "the time minimised isn't a frame's");
    return failures != 0;
}

// A window (hidden) whose surface and device are lost, as a driver's update, a screen's change or a remote session's start
// takes them: pictures reach it again after each. QILIN_TEST_SURFACE_LOST names the images the surface is lost at.
int window_test() {
    namespace host = qilin::host;
    if (!std::getenv("QILIN_TEST_HIDDEN_WINDOW")) return std::puts("vktest: --window is for a hidden one (QILIN_TEST_HIDDEN_WINDOW=1)"), 1;
    host::Display::Options o;
    o.width = 320, o.height = 180;
    std::unique_ptr<host::Display> display;
    try {
        const host::Attempt attempt;
        display = std::make_unique<host::Display>(o);
    } catch (const host::NoDevice& none) {
        std::printf("vktest: no window to draw to here (%s): skipped\n", none.why.c_str());
        return 77;
    }
    const std::vector<uint8_t> frame(8 * 4 * 4, 200);
    // Pictures given until `most` have reached the window (at most 200 tries, some 3 s).
    const auto reach = [&](size_t most) {
        (void)display->take_present_stats();
        size_t shown = 0;
        for (int i = 0; i < 200 && shown < most; ++i) {
            (void)display->poll();
            display->present(8, 4, frame.data(), 2.0f, 4);
            shown += static_cast<size_t>(display->take_present_stats().presents);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return shown >= most;
    };
    if (!reach(6)) return std::puts("vktest: no picture reaches the window after its surface was lost"), 1;
    host::recover_lost_devices(true);
    const auto lose_and_make_again = [&](const char* how) {
        bool lost = false;
        try {
            (void)reach(20);
        } catch (const host::DeviceLost&) {
            lost = true;
        }
        if (!lost) return std::printf("vktest: %s isn't told as a lost device\n", how), false;
        display->graphics_gone();
        std::string why;
        if (!display->graphics_back(why)) return std::printf("vktest: no device after %s: %s\n", how, why.c_str()), false;
        host::device_made_again();
        return reach(6) || (std::printf("vktest: no picture reaches the window after %s\n", how), false);
    };
    host::lose_device();
    if (!lose_and_make_again("a lost device")) return 1;
    // No graphics memory left, however often a submission is tried again: told and got over in the same way, and told apart.
    if (host::lost_to_memory()) return std::puts("vktest: a lost device is told as memory used up"), 1;
    try {
        host::check(VK_ERROR_OUT_OF_DEVICE_MEMORY, "a test's allocation");
        return std::puts("vktest: memory used up isn't told"), 1;
    } catch (const host::DeviceLost&) {
        if (!host::lost_to_memory() || !host::device_lost()) return std::puts("vktest: memory used up is told as a lost device"), 1;
        display->graphics_gone();
        std::string why;
        if (!display->graphics_back(why)) return std::printf("vktest: no device after the memory ran out: %s\n", why.c_str()), 1;
        host::device_made_again();
        if (host::lost_to_memory() || !reach(6)) return std::puts("vktest: no picture reaches the window after the memory ran out"), 1;
    }
    // The window on a screen this device can't draw to, as its surface is made again.
    static PFN_vkGetPhysicalDeviceSurfaceSupportKHR support;
    static PFN_vkAcquireNextImageKHR acquire;
    support = vkGetPhysicalDeviceSurfaceSupportKHR, acquire = vkAcquireNextImageKHR;
    vkAcquireNextImageKHR = [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*) {
        vkAcquireNextImageKHR = acquire;
        return VK_ERROR_SURFACE_LOST_KHR;
    };
    vkGetPhysicalDeviceSurfaceSupportKHR = [](VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* can) {
        vkGetPhysicalDeviceSurfaceSupportKHR = support;
        *can = VK_FALSE;
        return VK_SUCCESS;
    };
    if (!lose_and_make_again("a window moved to another device's screen")) return 1;
    // No memory for a moment, wherever the window's images are asked for, handed over or looked up: the picture comes later.
    static PFN_vkQueuePresentKHR present;
    static PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats;
    static PFN_vkGetPhysicalDeviceSurfacePresentModesKHR modes;
    static int refusals, asked;
    acquire = vkAcquireNextImageKHR, present = vkQueuePresentKHR;
    formats = vkGetPhysicalDeviceSurfaceFormatsKHR, modes = vkGetPhysicalDeviceSurfacePresentModesKHR;
    refusals = 12;
    vkAcquireNextImageKHR = [](VkDevice device, VkSwapchainKHR chain, uint64_t limit, VkSemaphore s, VkFence f, uint32_t* i) {
        if (refusals > 6) return --refusals, VK_ERROR_OUT_OF_DEVICE_MEMORY;
        return acquire(device, chain, limit, s, f, i);
    };
    vkQueuePresentKHR = [](VkQueue queue, const VkPresentInfoKHR* info) {
        if (refusals > 0) return --refusals, VK_ERROR_OUT_OF_HOST_MEMORY;
        return present(queue, info);
    };
    const auto steps = [&] { vkGetPhysicalDeviceSurfaceFormatsKHR = formats, vkGetPhysicalDeviceSurfacePresentModesKHR = modes; };
    static int looks;
    looks = 6;
    vkGetPhysicalDeviceSurfaceFormatsKHR = [](VkPhysicalDevice gpu, VkSurfaceKHR surface, uint32_t* n, VkSurfaceFormatKHR* out) {
        if (looks > 3) return --looks, VK_ERROR_OUT_OF_HOST_MEMORY;
        return formats(gpu, surface, n, out);
    };
    vkGetPhysicalDeviceSurfacePresentModesKHR = [](VkPhysicalDevice gpu, VkSurfaceKHR surface, uint32_t* n, VkPresentModeKHR* out) {
        if (looks > 0) return --looks, VK_ERROR_OUT_OF_DEVICE_MEMORY;
        return modes(gpu, surface, n, out);
    };
    try {
        const host::Attempt attempt;
        if (!reach(20) || refusals || looks) return std::printf("vktest: no picture after memory was short (%d, %d left)\n", refusals, looks), 1;
    } catch (const host::NoDevice& ended) {
        return std::printf("vktest: memory short for a moment ends the game: %s\n", ended.why.c_str()), 1;
    }
    steps();
    vkQueuePresentKHR = present;
    // Out of date each time: tried at the display's pace, not as fast as the processor goes.
    vkAcquireNextImageKHR = [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*) { return ++asked, VK_ERROR_OUT_OF_DATE_KHR; };
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < until) {
        (void)display->poll();
        display->present(8, 4, frame.data(), 2.0f, 4);
    }
    vkAcquireNextImageKHR = acquire;
    std::printf("vktest: always out of date: the images made anew %d times in half a second\n", asked);
    if (asked > 40 || !reach(6)) return std::puts("vktest: a window always out of date isn't paced, or never comes back"), 1;
    std::puts("vktest: the window's surface and device lost and made again: passed");
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--no-driver") return no_driver_test();
    if (!swapchain_capabilities()) {
        std::fputs("vktest: swapchain capability selection failed\n", stderr);
        return 1;
    }
    if (!vulkan_13_device()) {
        std::puts("vktest: no Vulkan 1.3 device here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;  // CI under Xvfb and Mesa: a skip is a failure
    }
    if (argc > 1 && std::string_view(argv[1]) == "--window") return window_test();
    if (argc > 1 && std::string_view(argv[1]) == "--window-states") return window_states_test();
    qilin::host::Display::Options o;
    o.headless = true;
    o.width = 64;
    o.height = 36;
    qilin::host::Display d(o);
    const auto forward_copy = vkCmdCopyImageToBuffer;
    vkCmdCopyImageToBuffer = count_early_readback;
    const auto blank = d.read_back();
    vkCmdCopyImageToBuffer = forward_copy;
    if (early_readbacks || blank.size() != 64 * 36 * 4 || d.frame_times().size() != 0) {
        std::printf("vktest: capture before presentation read an uninitialized image (%u GPU copies) or created a frame sample\n", early_readbacks);
        return 1;
    }
    for (size_t i = 0; i < blank.size(); ++i)
        if (blank[i] != (i % 4 == 3 ? 255 : 0)) {
            std::puts("vktest: capture before presentation is not opaque black");
            return 1;
        }
    d.present_again();  // the black bootstrap is a redraw, not a game frame
    std::vector<uint8_t> frame(8 * 4 * 4);
    for (size_t i = 0; i < frame.size(); i += 4) frame[i] = 255, frame[i + 1] = 0, frame[i + 2] = 0, frame[i + 3] = 255;  // red
    d.present(8, 4, frame.data(), 2.0f, 4);  // 64x32 inside 64x36: bars of 2 rows
    if (d.frame_times().size() != 0) {
        std::puts("vktest: the black bootstrap polluted the first frame interval");
        return 1;
    }
    forward_allocate = vkAllocateMemory;
    forward_readback_copy = vkCmdCopyImageToBuffer;
    vkAllocateMemory = count_allocation;
    vkCmdCopyImageToBuffer = count_readback_copy;
    const std::vector<uint8_t> px = d.read_back();
    const auto repeated_px = d.read_back();
    vkCmdCopyImageToBuffer = forward_readback_copy;
    vkAllocateMemory = forward_allocate;
    auto at = [&](int x, int y) { return &px[static_cast<size_t>(y * 64 + x) * 4]; };
    int failures = 0;
    if (readback_allocations != 1 || readback_copies != 1 || repeated_px != px) {
        std::printf("vktest: two headless readbacks used %u allocations and %u GPU copies or changed the pixels\n",
                    readback_allocations, readback_copies);
        ++failures;
    }
    if (cached_readback_available(d.gpu(), px.size()) &&
        (readback_memory_type >= d.gpu().memory.memoryTypeCount ||
         !(d.gpu().memory.memoryTypes[readback_memory_type].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))) {
        std::printf("vktest: readback chose uncached memory type %u despite an available cached type\n", readback_memory_type);
        ++failures;
    }
    auto expect = [&](int x, int y, uint8_t r, const char* what) {
        if (at(x, y)[0] != r || at(x, y)[1] != 0 || at(x, y)[2] != 0) {
            std::printf("vktest: %s at (%d,%d) is %u,%u,%u\n", what, x, y, at(x, y)[0], at(x, y)[1], at(x, y)[2]);
            ++failures;
        }
    };
    expect(32, 0, 0, "the top bar");
    expect(32, 35, 0, "the bottom bar");
    expect(32, 18, 255, "the frame");
    expect(0, 2, 255, "the frame's corner");

    // Fill the window: no bars.
    qilin::host::Picture pic;
    pic.scaling = qilin::host::Scaling::stretch;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> s = d.read_back();
        if (s[0] != 255 || s[(35 * 64 + 32) * 4] != 255) {
            std::puts("vktest: stretched, the picture doesn't reach the corners");
            ++failures;
        }
    }
    // A larger picture brought down: each pixel is the mean, in linear light, of all it covers, each texel by how much of it
    // is covered. At 2.5 to 1 a white line one texel wide is .4 of one pixel, or .2 of each of two, and as bright either way.
    for (const int line : {0, 2}) {
        std::vector<uint8_t> lines(size_t{160} * 90 * 4, 0);
        for (size_t i = 0; i < size_t{160} * 90; ++i)
            for (size_t c = 0; c < 4; ++c) lines[i * 4 + c] = c == 3 || static_cast<int>(i % 160 % 5) == line ? 255 : 0;
        d.present(160, 90, lines.data(), 16.0f / 9.0f, 90);
        const std::vector<uint8_t> s = d.read_back();
        const int first = s[(17 * 64 + 30) * 4], second = s[(17 * 64 + 31) * 4];
        const int want_first = line ? 114 : 161, want_second = line ? 114 : 0;
        if (std::abs(first - want_first) > 2 || std::abs(second - want_second) > 2) {
            std::printf("vktest: a thin line in a picture 2.5 times the window's size is %d and %d in two pixels, not %d and %d\n", first, second, want_first, want_second);
            ++failures;
        }
    }
    // The window made another size, and back: the last picture at it.
    d.resize_headless(40, 50);
    d.present(8, 4, frame.data(), 2.0f, 4);
    if (d.read_back().size() != size_t{40} * 50 * 4 || d.read_back()[(25 * 40 + 20) * 4 + 3] != 255) std::puts("vktest: another window size: no picture at it"), ++failures;
    d.resize_headless(64, 36);
    // Whole multiples: a 4-line, 2:1 picture is 8x4; 64x36 holds it 8 times (64x32), so it's
    // 64x32 again; with 6 lines (12x6), 5 times: 60x30, from (2,3).
    pic.scaling = qilin::host::Scaling::integer;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 6);
    {
        const std::vector<uint8_t> s = d.read_back();
        auto red = [&](int x, int y) { return s[static_cast<size_t>(y * 64 + x) * 4] == 255; };
        if (red(1, 18) || !red(2, 18) || !red(61, 18) || red(62, 18) || red(32, 2) || !red(32, 3) || !red(32, 32) || red(32, 33)) {
            std::puts("vktest: whole multiples: the picture isn't at 60x30 from (2,3)");
            ++failures;
        }
    }
    // A CRT: mid grey on 4 raster lines into 36 rows (9 a line, enough for the
    // gaps to show): a line's centre is bright, the gap between two dark.
    // (Bright lines spread to nearly fill their gaps, as a tube's do.)
    pic.scaling = qilin::host::Scaling::stretch;
    pic.look = qilin::host::Look::crt;
    pic.scanlines = 1.0f;
    pic.mask = 0.0f;
    d.set_picture(pic);
    std::vector<uint8_t> grey(8 * 4 * 4, 128);
    d.present(8, 4, grey.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> s = d.read_back();
        auto g = [&](int y) { return int(s[static_cast<size_t>(y * 64 + 32) * 4 + 1]); };
        // 36 rows, 9 a line: centres at 4.5, 13.5 ...; the gap at 9.
        // crt.frag's beams worked out by hand for grey 128: 148 at a centre, 103 in the gap.
        if (std::abs(g(4) - 148) > 3 || std::abs(g(13) - 148) > 3 || std::abs(g(9) - 103) > 3) {
            std::printf("vktest: CRT: line centre %d, gap %d, next centre %d\n", g(4), g(9), g(13));
            ++failures;
        }
    }
    // The player's own colours: worked out here by picture.hpp's numbers, shown by the GPU; at their defaults, exactly
    // the picture.
    {
        std::vector<uint8_t> flat(8 * 4 * 4);
        for (size_t i = 0; i < flat.size(); i += 4) flat[i] = 200, flat[i + 1] = 90, flat[i + 2] = 40, flat[i + 3] = 255;
        const auto shown = [&](const qilin::host::Picture& p) {
            d.set_picture(p);
            d.present(8, 4, flat.data(), 2.0f, 4);
            const std::vector<uint8_t> screen = d.read_back();
            const uint8_t* middle = &screen[(18 * 64 + 32) * 4];
            return std::array<int, 3>{middle[0], middle[1], middle[2]};
        };
        qilin::host::Picture own;
        own.scaling = qilin::host::Scaling::stretch;
        if (qilin::host::colours_of(own).own || shown(own) != std::array<int, 3>{200, 90, 40}) {
            std::puts("vktest: the default colours aren't the picture's own");
            ++failures;
        }
        for (int test = 0; test < 6; ++test) {
            qilin::host::Picture p = own;
            if (test == 0) p.brightness = 0.1f;
            if (test == 1) p.contrast = 1.4f, p.gamma = 1.5f;
            if (test == 2) p.saturation = 0;
            if (test >= 3) p.colour_aid = qilin::host::ColourAid(test - 2);
            const qilin::host::Colours c = qilin::host::colours_of(p);
            const std::array<int, 3> got = shown(p);
            for (size_t k = 0; k < 3; ++k) {
                const float x = (c.rows[k][0] * 200 + c.rows[k][1] * 90 + c.rows[k][2] * 40) / 255 + c.rows[k][3];
                const int want = int(std::lround(std::pow(std::clamp(x, 0.0f, 1.0f), c.power) * 255));
                if (std::abs(got[k] - want) > 1) {
                    std::printf("vktest: colours, case %d channel %d: %d where %d is right\n", test, int(k), got[k], want);
                    ++failures;
                }
            }
            if (test == 2 && (got[0] != got[1] || got[1] != got[2] || std::abs(got[0] - 110) > 1)) {
                std::printf("vktest: no saturation gives %d %d %d, not grey 110\n", got[0], got[1], got[2]);
                ++failures;
            }
            if (test >= 3)  // a grey is grey to every eye
                for (size_t k = 0; k < 3; ++k)
                    if (std::abs(c.rows[k][0] + c.rows[k][1] + c.rows[k][2] - 1) > 1e-4f) {
                        std::printf("vktest: colour aid %d tints greys\n", test - 2);
                        ++failures;
                    }
        }
        // Over the CRT look too.
        qilin::host::Picture tube = own;
        tube.look = qilin::host::Look::crt, tube.saturation = 0;
        const std::array<int, 3> grey_tube = [&] { tube.mask = 0; return shown(tube); }();
        if (grey_tube[0] != grey_tube[1] || grey_tube[1] != grey_tube[2]) {
            std::puts("vktest: the CRT look leaves the player's colours out");
            ++failures;
        }
    }
    // Two pictures: red stretched over the window, green (the second,
    // 854:480) half its width in the bottom-right corner: 32x18 at (31,17),
    // the margin rounded away. Not drawn while the inset is 0.
    pic = {};
    pic.scaling = qilin::host::Scaling::stretch;
    d.set_picture(pic);
    std::vector<uint8_t> green(4 * 4 * 4);
    for (size_t i = 0; i < green.size(); i += 4) green[i] = 0, green[i + 1] = 255, green[i + 2] = 0, green[i + 3] = 255;
    const qilin::host::Display::Frame tv{8, 4, frame.data(), 2.0f, 4}, pad{4, 4, green.data(), 854.0f / 480.0f, 480};
    d.set_inset(0.5f);
    d.present_pair(tv, pad);
    const auto count_writes = [&](auto present) {
        forward_descriptor_update = vkUpdateDescriptorSets;
        descriptor_writes = descriptor_calls = 0;
        vkUpdateDescriptorSets = count_descriptor_update;
        present();
        vkUpdateDescriptorSets = forward_descriptor_update;
        return descriptor_writes;
    };
    const auto repeat_writes = [&] { return count_writes([&] { d.present_again(); }); };
    for (int pass = 0; pass < 2; ++pass) {  // presented, then shown again (present_again)
        const std::vector<uint8_t> s = d.read_back();
        auto px2 = [&](int x, int y) { return &s[static_cast<size_t>(y * 64 + x) * 4]; };
        auto is = [&](int x, int y, uint8_t r, uint8_t g) { return px2(x, y)[0] == r && px2(x, y)[1] == g; };
        if (!is(10, 10, 255, 0) || !is(30, 30, 255, 0) || !is(31, 16, 255, 0) || !is(32, 18, 0, 255) || !is(62, 34, 0, 255)) {
            std::printf("vktest: the inset (pass %d): (10,10) %u,%u (30,30) %u,%u (31,16) %u,%u (32,18) %u,%u (62,34) %u,%u\n",
                        pass, px2(10, 10)[0], px2(10, 10)[1], px2(30, 30)[0], px2(30, 30)[1], px2(31, 16)[0], px2(31, 16)[1],
                        px2(32, 18)[0], px2(32, 18)[1], px2(62, 34)[0], px2(62, 34)[1]);
            ++failures;
        }
        if (const unsigned writes = repeat_writes(); writes != 0) {
            std::printf("vktest: unchanged repeated picture wrote %u descriptors\n", writes);
            ++failures;
        }
    }
    pic.smooth = !pic.smooth;
    d.set_picture(pic);
    if (repeat_writes() != 2 || repeat_writes() != 0) {
        std::puts("vktest: a changed picture sampler did not refresh the repeated pair once");
        ++failures;
    }
    pic.smaa = true;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 4);
    const auto antialiased = d.read_back();
    if (const unsigned writes = repeat_writes(); writes != 0 || d.read_back() != antialiased) {
        std::printf("vktest: repeating SMAA wrote %u descriptors or changed the output\n", writes);
        ++failures;
    }
    auto green_frame = frame;
    for (size_t i = 0; i < green_frame.size(); i += 4) std::swap(green_frame[i], green_frame[i + 1]);
    if (count_writes([&] { d.present(8, 4, green_frame.data(), 2.0f, 4); }) != 0 || descriptor_calls != 0 || d.read_back() == antialiased) {
        std::puts("vktest: a same-size SMAA upload did not retain descriptors and refresh its pixels");
        ++failures;
    }
    const std::vector<uint8_t> smaller_frame(4 * 4 * 4, 64);
    if (count_writes([&] { d.present(4, 4, smaller_frame.data(), 1.0f, 4); }) != 10 || descriptor_calls != 2) {
        std::puts("vktest: resizing an uploaded source did not update its SMAA descriptors");
        ++failures;
    }
    d.present(8, 4, frame.data(), 2.0f, 4);
    pic.smaa = false;
    if (d.fsr_available()) {
        pic.fsr = true;
        d.set_picture(pic);
        d.present(8, 4, frame.data(), 2.0f, 4);
        const auto upscaled = d.read_back();
        if (const unsigned writes = repeat_writes(); writes != 0 || d.read_back() != upscaled) {
            std::printf("vktest: repeating FSR wrote %u descriptors or changed the output\n", writes);
            ++failures;
        }
        pic.scaling = qilin::host::Scaling::fit;
        d.set_picture(pic);
        if (repeat_writes() != 5 || descriptor_calls != 2 || d.read_back() == upscaled || repeat_writes() != 0) {
            std::puts("vktest: a resized FSR target did not refresh its bindings once");
            ++failures;
        }
        pic.smaa = true;
        d.set_picture(pic);
        if (repeat_writes() != 1 || descriptor_calls != 1 || repeat_writes() != 0) {
            std::puts("vktest: enabling SMAA did not refresh the FSR input bindings once");
            ++failures;
        }
        pic.scaling = qilin::host::Scaling::stretch;
        pic.smaa = pic.fsr = false;
    }
    {
        // Off for long, their images are given back (post.cpp); on again, they are made anew and draw the same.
        const auto plain = pic;
        auto both = pic;
        both.smaa = true, both.fsr = d.fsr_available();
        std::vector<uint8_t> stairs(size_t{32} * 18 * 4, 255);  // (a slanted edge: something for SMAA to smooth)
        for (size_t y = 0; y < 18; ++y)
            for (size_t x = 0; x < 32; ++x)
                if (x > y / 2 + 8) stairs[(y * 32 + x) * 4] = stairs[(y * 32 + x) * 4 + 1] = stairs[(y * 32 + x) * 4 + 2] = 0;
        d.set_picture(both);
        d.present(32, 18, stairs.data(), 16.0f / 9.0f, 18);
        const auto before = d.read_back();
        d.set_picture(plain);
        for (int i = 0; i < 310; ++i) d.present_again();
        const auto without = d.read_back();
        d.set_picture(both);
        const unsigned writes = repeat_writes();
        const bool same = d.read_back() == before, seen = without != before;
        const unsigned again = repeat_writes();
        if (writes == 0 || !same || !seen || again != 0) {
            std::printf("vktest: SMAA and FSR after a long time off: %u descriptors written, then %u, the picture %s, their effect %s\n", writes, again,
                        same ? "the same" : "another", seen ? "seen" : "not seen");
            ++failures;
        }
    }
    d.set_picture(pic);
    d.set_inset(0);
    d.present_pair(tv, pad);
    if (d.read_back()[(30 * 64 + 50) * 4 + 1] != 0) {
        std::puts("vktest: the inset is drawn while it's set to 0");
        ++failures;
    }
    d.set_inset(0.5f);
    if (repeat_writes() != 2) {
        std::puts("vktest: showing the second picture did not refresh the repeated pair");
        ++failures;
    }
    if (d.read_back()[(30 * 64 + 50) * 4 + 1] != 255) {
        std::puts("vktest: showing the inset again lost the last second picture");
        ++failures;
    }
    d.set_inset(std::numeric_limits<float>::quiet_NaN());
    d.present_pair(tv, pad);
    const auto main_only = d.read_back();
    if (main_only[(30 * 64 + 50) * 4 + 1] != 0) {
        std::puts("vktest: a nonfinite inset setting did not disable the inset");
        ++failures;
    }
    d.set_inset(0.5f);
    d.present_pair(tv, {4, 4, nullptr, 1.0f, 4});
    if (d.read_back() != main_only) {
        std::puts("vktest: malformed inset altered the main frame");
        ++failures;
    }
    d.present(0, 4, green.data(), 1.0f, 4);
    d.present(UINT32_MAX, 4, green.data(), 1.0f, 4);
    d.present(4, 4, nullptr, 1.0f, 4);
    d.present_image(VK_NULL_HANDLE, VK_NULL_HANDLE, 4, 4, 1.0f, 4);
    d.present_again();
    if (d.read_back() != main_only) {
        std::puts("vktest: malformed frames replaced the last good frame");
        ++failures;
    }
    {
        using namespace qilin::host;
        const Gpu& gpu = d.gpu();
        Image ready = Image::create(gpu, 8, 4, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.queueFamilyIndex = gpu.family;
        check(vkCreateCommandPool(gpu.device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBuffer upload = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocation.commandPool = pool;
        allocation.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(gpu.device, &allocation, &upload), "vkAllocateCommandBuffers");
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(upload, &begin), "vkBeginCommandBuffer");
        transition(upload, ready.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkClearColorValue red{{1.0f, 0.0f, 0.0f, 1.0f}};
        vkCmdClearColorImage(upload, ready.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &color);
        transition(upload, ready.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        check(vkEndCommandBuffer(upload), "vkEndCommandBuffer");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &upload;
        check(vkQueueSubmit(gpu.queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");

        counted_image = ready.image;
        counted_transitions = 0;
        forward_barrier = vkCmdPipelineBarrier2;
        vkCmdPipelineBarrier2 = count_barrier;
        d.present_image(ready.image, ready.view, 8, 4, 2.0f, 4, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        const auto first = d.read_back();
        d.present_again();
        const auto repeated = d.read_back();
        const size_t frame_samples = d.frame_times().size();
        d.present_image(ready.image, ready.view, 8, 4, 2.0f, 4, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false);
        const auto refreshed = d.read_back();
        if (refreshed != first || d.frame_times().size() != frame_samples) {
            std::puts("vktest: refreshing an external image changed output or counted a new game frame");
            ++failures;
        }
        // Shown another way from here on: what was measured before says nothing of it, nor does the time until the next picture.
        d.forget_frame_times();
        d.present_image(ready.image, ready.view, 8, 4, 2.0f, 4, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (frame_samples == 0 || d.frame_times().size() != 0) {
            std::puts("vktest: the frame times of before are still counted after a setting changed");
            ++failures;
        }
        vkCmdPipelineBarrier2 = forward_barrier;
        if (counted_transitions != 0) {
            std::puts("vktest: display changed an already shader-readable layout");
            ++failures;
        }
        if (first != main_only || repeated != first) {
            std::puts("vktest: a shader-readable source changed on presentation or repeat");
            ++failures;
        }
        d.present(8, 4, frame.data(), 2.0f, 4);  // drop the display's reference to the external image
        check(vkQueueWaitIdle(gpu.queue), "vkQueueWaitIdle");
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        ready.destroy(gpu);
    }
    pic.scaling = qilin::host::Scaling::fit;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), std::numeric_limits<float>::quiet_NaN(), 4);
    if (d.read_back() != px) {
        std::puts("vktest: invalid aspect did not fall back to the frame dimensions");
        ++failures;
    }
    pic.scaling = qilin::host::Scaling::integer;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), std::numeric_limits<float>::max(), UINT32_MAX);
    const auto thin = d.read_back();
    if (thin[(17 * 64 + 32) * 4] != 255 || thin[(16 * 64 + 32) * 4] != 0 || thin[(18 * 64 + 32) * 4] != 0) {
        std::puts("vktest: an extreme aspect did not fit a drawable row");
        ++failures;
    }
    if (d.fsr_available()) {
        pic = {};
        pic.scaling = qilin::host::Scaling::stretch;
        pic.smooth = false;
        for (const auto& [w, h] : {std::pair{32u, 48u}, {96u, 24u}, {32u, 36u}}) {
            std::vector<uint8_t> stripes(size_t{w} * h * 4);
            for (size_t i = 0; i < size_t{w} * h; ++i) {
                stripes[4 * i] = (i / w) % 2 ? 255 : 0;
                stripes[4 * i + 1] = (i % w) % 2 ? 255 : 0;
                stripes[4 * i + 3] = 255;
            }
            pic.fsr = false;
            d.set_picture(pic);
            d.present(w, h, stripes.data(), 16.0f / 9.0f, h);
            const auto plain = d.read_back();
            pic.fsr = true;
            d.set_picture(pic);
            dispatched = 0;
            forward_dispatch = vkCmdDispatch;
            vkCmdDispatch = count_dispatch;
            d.present_again();
            vkCmdDispatch = forward_dispatch;
            const bool downscales = w > 64 || h > 36;
            const auto scaled = d.read_back();
            if ((downscales && (dispatched != 0 || scaled != plain)) ||
                (!downscales && (dispatched != 2 || scaled == plain))) {
                std::printf("vktest: FSR scaling %ux%u to 64x36 used %u dispatches, pixels %s plain\n",
                            w, h, dispatched, scaled == plain ? "match" : "differ from");
                ++failures;
            }
        }
    }
    std::printf("vktest: %s on %s\n", failures ? "FAILED" : "passed", d.device_name().c_str());
    return failures ? 1 : 0;
}
