// Vulkan 1.3: the instance, the one device we draw with, and small helpers.
//
// The baseline (docs/roadmap-and-design-targets.md, "Vulkan baseline"): 1.3
// core, and of its optional features only what Mesa's v3dv driver gives a
// Raspberry Pi 4. Anything required is checked when the device is created, and
// a missing piece stops the program with its name: there are no fallbacks.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <volk.h>

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

[[noreturn]] void die(const char* format, ...);
void check(VkResult r, const char* what);  // dies with the call's name and the error, by name (a lost device: below)

// The memory types nothing may be allocated in without a feature of their own turned on (AMD's coherent and uncached ones,
// for finding faults; protected ones), marked so that no search by a type's properties finds them.
inline void leave_out_memory(VkPhysicalDeviceMemoryProperties& memory) {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if (memory.memoryTypes[i].propertyFlags &
            (VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD | VK_MEMORY_PROPERTY_PROTECTED_BIT))
            memory.memoryTypes[i].propertyFlags = VK_MEMORY_PROPERTY_PROTECTED_BIT;
}

constexpr bool out_of_memory(VkResult r) { return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY; }
// An allocation asked for again while the card's memory is short (another program's window opening, a game starting beside
// this one): `tries`, 50 ms apart. The last answer.
VkResult when_memory_is_short(const std::function<VkResult()>& allocate, int tries = 20);
// ---- The graphics device lost (VK_ERROR_DEVICE_LOST: the driver stopped or reset the GPU, or the card is gone) ----
// Once the program says it can go on after one (recover_lost_devices), check notes the loss and throws DeviceLost instead of
// ending the program: whoever drives the device from a thread takes it there, draws nothing more while device_lost() says so,
// and the window's thread lets go of all that is on the device and has it made again (device_made_again).
struct DeviceLost {};
void recover_lost_devices(bool on);
bool device_lost();
// Whether it is the memory that ran out, not the device that went: what is made again is to need less.
bool lost_to_memory();
void device_made_again();
// Tests: the next submission finds the device lost. So does the first one so many seconds after the program can go on that
// QILIN_TEST_DEVICE_LOST says (several: with commas between them); QILIN_TEST_MEMORY_OUT: finds no memory left.
void lose_device();
// While one of these is there, what would end the program on this thread (die) throws NoDevice instead: for trying whether
// there is a device again.
struct NoDevice {
    std::string why;
};
class Attempt {
public:
    Attempt();
    ~Attempt();
    Attempt(const Attempt&) = delete;
    Attempt& operator=(const Attempt&) = delete;
};
// What a player is told who has no graphics driver to draw with, and what to do; `why`: what was missing, if known.
std::string no_driver(const std::string& why);
const char* result_name(VkResult r);       // "VK_ERROR_DEVICE_LOST", or "an unknown result"
// Where die's message goes instead of only stderr: the program's own fatal
// path (its log), which doesn't return. Unset, die writes to stderr and exits.
void set_fatal_handler(void (*handler)(const char* message));
// Where note's lines go (the program's log); unset, to stderr.
void set_log_handler(void (*handler)(const char* line));
void note(const char* format, ...);
// Asked (once) when the graphics memory has run out and the program is about to stop for it: what it did about the next
// start, as a sentence added to the message, or null.
void set_memory_out_handler(const char* (*handler)());
// Memory for an image: the GPU's own, or where that is full any other the image may be in (the computer's: slower, but
// the game goes on). VK_SUCCESS, or what refused the last try.
struct Gpu;
VkResult image_memory(const Gpu& gpu, const VkMemoryRequirements& need, VkDeviceMemory& memory);
// Waits for a fence the program submitted, as vkWaitForFences with no time limit would, but a GPU that never finishes
// is said: in the log after 5 s, and after 30 s the program stops with a message naming the wait (`what`) and what to
// do (a hung driver, or a Vulkan layer of another program's that holds the queue), instead of a window that never
// changes again. A device lost stops it at once, as check does.
// (A software renderer, the processor drawing, is only slow: it is waited for as long as it takes.)
void wait_fence(VkDevice device, VkFence fence, const char* what);
// Submits to gpu.queue (the caller holds its lock, where it is shared). Memory short for a moment (another program's, the
// frames under way) refuses a submission that works a moment later: what runs is waited for, `give_back` (may be null)
// lets go of memory kept in reserve, and it is tried again for some three seconds before the program stops for it.
void queue_submit(const Gpu& gpu, const VkSubmitInfo& work, VkFence fence, const std::function<void()>& give_back = {});
void queue_submit(const Gpu& gpu, const VkSubmitInfo2& work, VkFence fence, const std::function<void()>& give_back = {});

// After a lost device: what the driver says went wrong, a line; empty where it doesn't say.
std::string device_fault(const Gpu& gpu);

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;  // graphics, transfer and (with a surface) present
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory{};
    std::string name;
    // Optional features, enabled where the device has them (the renderer
    // approximates without them, and says so once): GX's logic ops, its line
    // widths and its point sizes.
    bool logic_op = false, wide_lines = false, large_points = false;
    float max_line_width = 1.0f, max_point_size = 1.0f;
    // The optional depth bounds test compares the depth already stored.
    bool depth_bounds = false;
    // Polygons drawn as lines or points (fillModeNonSolid): a game that draws them stops without it.
    bool fill_non_solid = false;
    // Clip distances written by shaders (shaderClipDistance), for user clip planes: likewise.
    bool clip_distance = false;
    // Depth clamping (depthClamp): primitives not clipped at the near and far planes, their depth clamped to the range.
    bool depth_clamp = false;
    // Storage images read and written without a format in the shader (shaderStorageImageReadWithoutFormat and
    // ...WriteWithoutFormat, both): AMD FSR 3's compute passes need them.
    bool storage_without_format = false;
    // VK_KHR_present_id + VK_KHR_present_wait: the display can wait until a
    // frame is on screen, to keep at most one queued behind it (latency).
    bool present_wait = false;
    // VK_EXT_extended_dynamic_state3's blend enable, equation and write mask:
    // one pipeline serves every blend state, set per draw instead of compiled
    // in (no pipeline to build when the game uses a new one). dynamic_logic:
    // the logic op too (with VK_EXT_extended_dynamic_state2's). QILIN_NO_DYNAMIC_BLEND=1: off.
    bool dynamic_blend = false, dynamic_logic = false;
    // VK_EXT_depth_bias_control's forced UNORM representation: a depth bias's constant counted in units of 2^-24 on a
    // D32_SFLOAT attachment too (where Vulkan's own unit follows each primitive's largest depth exponent: half of it below
    // 0.5, a quarter below 0.25). depth_bias_exact: exactly 2^-24 (otherwise at most twice that). QILIN_NO_DEPTH_BIAS_CONTROL=1: off.
    bool depth_bias_unorm = false, depth_bias_exact = false;
    // VK_KHR_maintenance5: a point drawn by a vertex program that writes no point size is 1 pixel (the RSX's own size
    // when nothing sets one); without it Vulkan leaves that size undefined.
    bool maintenance5 = false;
    // VK_EXT_custom_border_color with colours given without a format: how many samplers may have one; 0: none.
    uint32_t custom_border_samplers = 0;
    // A sampler's mip bias counts. (Not so on a Mac whose driver doesn't offer it: VK_KHR_portability_subset.)
    bool sampler_lod_bias = true;
    // How carefully it was made (careful_with): 1, reads of a buffer checked against its end (robustBufferAccess, which every
    // device has: one past it is otherwise a page fault, which some drivers answer by resetting the GPU) and without
    // dynamic_blend's extension; 2, what the renderer leaves out besides.
    unsigned care = 0;
    bool fault_reports = false;  // VK_EXT_device_fault (device_fault)
    // Anisotropic texture filtering: the most the device allows, or 1 without it.
    float max_anisotropy = 1.0f;
    // BC1-7 compressed images sampled by the device (textureCompressionBC: every desktop GPU, few phones'). QILIN_NO_BC=1: off.
    bool texture_bc = false;
    // BC1, BC2 and BC3 each (DXT1, 3 and 5: all this game has): sampled, filtered and copied to. All three with texture_bc;
    // a device that has these without BC4 to 7 can't claim the feature (the Raspberry Pi's), and says so format by format.
    bool texture_bc1 = false, texture_bc2 = false, texture_bc3 = false;
    // Every device here that could draw (the settings menu offers them).
    std::vector<std::string> usable;
    // The processor draws (llvmpipe, SwiftShader): no graphics card's driver was found. Slow; said in the log and on screen.
    bool software = false;
    // Why the graphics device the settings name isn't the one in use, as a sentence; empty when it is, or none is named.
    std::string not_preferred;
    // For the start-up log: the driver ("NVIDIA 566.36, Vulkan 1.3.289, loader 1.4.304") and every Vulkan layer the
    // loader offers, "<name> (<what it says it is>)". Another program's implicit layer (an overlay, a recorder, a
    // shader cache: Steam's, OBS's, RivaTuner's...) is loaded into the game without being asked for.
    std::string driver;
    std::vector<std::string> layers;

    // `instance_extensions`: what the window system needs (none when headless).
    // `surface`: if given, the queue must be able to present to it.
    static Gpu create(std::span<const char* const> instance_extensions, bool want_swapchain,
                      VkSurfaceKHR (*make_surface)(VkInstance, void*) = nullptr, void* surface_arg = nullptr,
                      VkSurfaceKHR* surface_out = nullptr);
    // (With whatever was made on the device and is still there: device_objects.hpp.)
    void destroy();

    // The devices whose driver wouldn't start this run are tried again (after a lost device).
    static void forget_refusals();
    // The device to use when it's there (by its name; empty: the best one).
    // Set before create.
    static void prefer(const std::string& name);
    // How carefully the next devices are made (Gpu::care): for one card and version of its driver, or (all three 0) any.
    static void careful_with(uint32_t vendor, uint32_t device, uint32_t driver, unsigned level);
    // Other programs' overlay and capture layers (Steam's overlay and Fossilize, OBS, RivaTuner, Overwolf, Bandicam,
    // ReShade, Epic's overlay, MangoHud) left out of the game, through the loader's own switches, for when one stops
    // the game starting. Set before create (it sets the loader's environment variables for this process).
    static void leave_out_overlays();
    static bool overlays_left_out();
    // Whether a layer's name is one of those (any case).
    static bool overlay_layer(const std::string& name);

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
};

// A buffer or image with its own memory (the renderer will pool these).
struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
    static Buffer host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage);
    // Prefer CPU-cached memory. Noncoherent allocations need invalidation after the transfer has completed.
    static Buffer readback(const Gpu& gpu, VkDeviceSize size, bool& coherent, VkBufferUsageFlags extra_usage = 0);
    // The same, or nothing (`buffer` null) where the memory is short: for what can be left out, a screenshot.
    static Buffer try_readback(const Gpu& gpu, VkDeviceSize size, bool& coherent, VkBufferUsageFlags extra_usage = 0);
    void destroy(const Gpu& gpu);
};
void transfer_to_host(VkCommandBuffer cmd);
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, levels = 1;
    // Depth formats get a depth view; others a colour view of every level.
    static Image create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                        uint32_t levels = 1);
    // The same, but false (and nothing made) where there is no memory for it: for what the game can go on without.
    static bool try_create(Image& out, const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format,
                           VkImageUsageFlags usage, uint32_t levels = 1);
    void destroy(const Gpu& gpu);
};

// One layout transition with synchronization2, for everything the image needs
// (and an execution and memory dependency on all earlier work on the queue).
void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT);
bool is_depth(VkFormat format);

}  // namespace qilin::host
