// Vulkan 1.3 device setup (vulkan.hpp).
#include "device_objects.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/host/display_names.hpp"
#include "vulkan_list.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <vulkan/vulkan_beta.h>  // (the portability subset, which MoltenVK has)
#endif

namespace qilin::host {

namespace {
std::atomic<void (*)(const char*)> g_fatal{nullptr};
}  // namespace

void set_fatal_handler(void (*handler)(const char* message)) { g_fatal.store(handler, std::memory_order_release); }

namespace {
std::atomic<void (*)(const char*)> g_log{nullptr};
}  // namespace

void set_log_handler(void (*handler)(const char* line)) { g_log.store(handler, std::memory_order_release); }

void note(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (const auto handler = g_log.load(std::memory_order_acquire)) handler(text);
    else std::fprintf(stderr, "%s\n", text);
}

#if defined(QILIN_IOS)
PFN_vkGetInstanceProcAddr moltenvk_loader();  // moltenvk.cpp
#endif

namespace {
thread_local bool t_attempt = false;
}
Attempt::Attempt() { t_attempt = true; }
Attempt::~Attempt() { t_attempt = false; }

void die(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (t_attempt) throw NoDevice{text};
    if (const auto handler = g_fatal.load(std::memory_order_acquire)) handler(text);  // (doesn't return)
    std::fprintf(stderr, "ridgeracer7: %s\n", text);
    std::fflush(nullptr);
#if defined(QILIN_IOS)
    ios::show_fatal(text);
#endif
    std::_Exit(70);
}

const char* result_name(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_INCOMPLETE: return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
    default: return "an unknown result";
    }
}

namespace {
std::atomic<const char* (*)()> g_memory_out{nullptr};
}
void set_memory_out_handler(const char* (*handler)()) { g_memory_out.store(handler, std::memory_order_release); }

namespace {
std::atomic<bool> g_recover{false}, g_lost{false}, g_lose{false}, g_short{false};
// The moments, in seconds after the program can go on, that an environment variable lists for a test.
struct TestMoments {
    std::mutex lock;
    std::vector<double> at;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    bool any = false;
    explicit TestMoments(const char* name) {
        const char* v = std::getenv(name);
        for (char* end = nullptr; v && *v; v = *end == ',' ? end + 1 : end) {
            const double s = std::strtod(v, &end);
            if (end == v || !(s >= 0)) {
                note("%s is seconds, with commas between them", name);
                break;
            }
            at.push_back(s);
        }
        any = !at.empty();
    }
    bool due() {
        if (!any) return false;
        const std::lock_guard l(lock);
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return std::erase_if(at, [now](double s) { return now >= s; }) > 0;
    }
};
// Whether this submission is to find the device lost (a test: lose_device, QILIN_TEST_DEVICE_LOST), or its memory used up (QILIN_TEST_MEMORY_OUT).
bool lose_now() {
    static TestMoments moments("QILIN_TEST_DEVICE_LOST");
    if (g_lose.load(std::memory_order_relaxed) && g_lose.exchange(false)) return true;
    return moments.due();
}
bool short_now() {
    static TestMoments moments("QILIN_TEST_MEMORY_OUT");
    return moments.due();
}
}  // namespace
void recover_lost_devices(bool on) { g_recover = on; }
bool device_lost() { return g_lost.load(); }
bool lost_to_memory() { return g_short.load(); }
void device_made_again() { g_lost = g_short = false; }
void lose_device() { g_lose = true; }

void check(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return;
    if (r == VK_ERROR_DEVICE_LOST && g_recover.load()) {
        if (!g_lost.exchange(true))
            note("Vulkan: %s: VK_ERROR_DEVICE_LOST: the graphics driver stopped or reset the GPU (a driver crash, timeout or update, the GPU removed, "
                 "or the PC woken from sleep)", what);
        throw DeviceLost{};
    }
    // No memory left, after all that asks again or does without has: the program lets go of everything on the device, which is
    // most of what it holds, and begins again with a smaller picture, as after a loss. It ended here.
    if (out_of_memory(r) && g_recover.load()) {
        if (!g_lost.exchange(true)) {
            g_short = true;
            note("Vulkan: %s: %s: no memory left, so everything drawn with is let go of and made again", what, result_name(r));
        }
        throw DeviceLost{};
    }
    // What a player can do about the commonest: a driver that stopped is the driver's (or the
    // GPU's) failure, not something a restart of this program alone prevents next time.
    const char* hint = r == VK_ERROR_DEVICE_LOST
                           ? ": the graphics driver stopped or reset the GPU (a driver crash or timeout, the GPU removed, or "
                             "the PC woken from sleep with a driver that loses its devices). Start the game again; if it "
                             "happens again, update the graphics driver"
                       : r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY
                           ? ": out of memory (a lower render resolution in the settings, F1, needs less)"
                           : "";
    const char* done = nullptr;
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
        if (const auto handler = g_memory_out.exchange(nullptr, std::memory_order_acq_rel)) done = handler();
    die("Vulkan: %s failed with %s (%d)%s%s%s", what, result_name(r), static_cast<int>(r), hint, done ? ". " : "", done ? done : "");
}

VkResult when_memory_is_short(const std::function<VkResult()>& allocate, int tries) {
    VkResult r = allocate();
    for (int k = 1; k < tries && out_of_memory(r); ++k) {
        if (k == 1) note("Vulkan: the graphics card has no memory left just now: asked again for a second");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        r = allocate();
    }
    return r;
}

namespace {
std::atomic<bool> g_software{false};  // (Gpu::create: the processor draws)

template <typename Submit>
void submit_or_wait(const Gpu& gpu, const std::function<void()>& give_back, const char* what, Submit&& submit) {
    constexpr int kTries = 60;
    if (g_recover.load(std::memory_order_relaxed) && lose_now()) check(VK_ERROR_DEVICE_LOST, "a submission (a test)");
    if (g_recover.load(std::memory_order_relaxed) && short_now()) check(VK_ERROR_OUT_OF_DEVICE_MEMORY, "a submission (a test)");
    VkResult r = submit();
    for (int tried = 0; tried < kTries && (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY); ++tried) {
        if (tried == 0) {
            static std::atomic<int64_t> said{INT64_MIN};  // (once a minute at most)
            const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (int64_t last = said.load(); (last == INT64_MIN || now - last >= 60) && said.compare_exchange_strong(last, now))
                note("Vulkan: %s failed with %s: memory is short, tried again for some three seconds", what, result_name(r));
            // (What the queue runs holds memory: done first. A device lost meanwhile is told by the next try.)
            (void)vkQueueWaitIdle(gpu.queue);
            if (give_back) give_back();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = submit();
    }
    check(r, what);
}
}  // namespace

void queue_submit(const Gpu& gpu, const VkSubmitInfo& work, VkFence fence, const std::function<void()>& give_back) {
    submit_or_wait(gpu, give_back, "vkQueueSubmit", [&] { return vkQueueSubmit(gpu.queue, 1, &work, fence); });
}
void queue_submit(const Gpu& gpu, const VkSubmitInfo2& work, VkFence fence, const std::function<void()>& give_back) {
    submit_or_wait(gpu, give_back, "vkQueueSubmit2", [&] { return vkQueueSubmit2(gpu.queue, 1, &work, fence); });
}

void wait_fence(VkDevice device, VkFence fence, const char* what) {
    // In one-second waits, counted (not the clock: a PC asleep part way through isn't the GPU's time).
    constexpr unsigned kSaid = 5, kGiveUp = 30;
    for (unsigned waited = 0;; ++waited) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) {
            if (waited >= kSaid) note("Vulkan: the GPU finished %s after %u s", what, waited);
            return;
        }
        if (r != VK_TIMEOUT) check(r, what);
        if (waited + 1 == kSaid) note("Vulkan: the GPU hasn't finished %s in %u s (still waiting)", what, kSaid);
        if (waited + 1 == kGiveUp && !g_software.load(std::memory_order_relaxed))
            die("Vulkan: the GPU hasn't finished %s in %u s: the graphics driver has hung, or a Vulkan layer of another "
                "program's (an overlay or recorder: Steam's, OBS's, RivaTuner's...; the log lists them) holds the GPU. "
                "Start the game again; if it happens again, close those programs or start the game with "
                "QILIN_VULKAN_LAYERS=off, and update the graphics driver",
                what, kGiveUp);
    }
}

namespace {

// Other programs' implicit layers: overlays, recorders and shader caches that load into every Vulkan program (by their
// names' starts, any case), and the switches their makers give to keep them out of one (older loaders don't know
// VK_LOADER_LAYERS_DISABLE). Steam's are in by Steam, OBS's and RivaTuner's by their installers, and so on.
constexpr const char* kOverlayLayers[] = {
    "VK_LAYER_VALVE_steam_overlay", "VK_LAYER_VALVE_steam_fossilize", "VK_LAYER_OBS_HOOK",        "VK_LAYER_RTSS",
    "VK_LAYER_OW_OVERLAY",          "VK_LAYER_OW_OBS_HOOK",           "VK_LAYER_bandicam_helper", "VK_LAYER_reshade",
    "VK_LAYER_EOS_Overlay",         "VK_LAYER_MANGOHUD_overlay",
};
constexpr const char* kOverlaySwitches[] = {
    "DISABLE_VK_LAYER_VALVE_steam_overlay_1", "DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "DISABLE_VULKAN_OBS_CAPTURE",
    "DISABLE_RTSS_LAYER", "DISABLE_MANGOHUD",
};
bool g_overlays_left_out = false;

void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);  // (the C library's copy and the process's, which the loader reads)
#else
    setenv(name, value, 1);
#endif
}

bool has_extension(VkPhysicalDevice pd, const char* name) {
    std::vector<VkExtensionProperties> ext;
    if (detail::vulkan_list(ext, [&](uint32_t* count, VkExtensionProperties* entries) {
            return vkEnumerateDeviceExtensionProperties(pd, nullptr, count, entries);
        }) != VK_SUCCESS) return false;
    for (const auto& e : ext)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

// The devices whose drivers refused vkCreateDevice this run, by name, with what they answered (Gpu::create).
std::vector<std::pair<std::string, std::string>> g_not_starting;

// Why a device below 1.3 can't be used, for the message: its version, and which of what the renderer takes from 1.3 the
// driver doesn't offer as an extension either. ("Vulkan older than 1.3" alone didn't say whether a newer driver could help.)
std::string older_than_1_3(VkPhysicalDevice device, uint32_t version) {
    std::string why = "its driver has Vulkan " + std::to_string(VK_API_VERSION_MAJOR(version)) + "." + std::to_string(VK_API_VERSION_MINOR(version)) +
                      "." + std::to_string(VK_API_VERSION_PATCH(version)) + ", older than 1.3";
    std::vector<VkExtensionProperties> extensions;
    if (detail::vulkan_list(extensions, [&](uint32_t* count, VkExtensionProperties* entries) {
            return vkEnumerateDeviceExtensionProperties(device, nullptr, count, entries);
        }) != VK_SUCCESS)
        return why;
    std::string missing;
    for (const char* name : {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME}) {
        const bool there = std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
        if (!there) missing += (missing.empty() ? "" : ", ") + std::string(name);
    }
    return why + (missing.empty() ? " (a newer graphics driver may have it)" : " and without " + missing);
}

// What the renderer requires beyond 1.3's mandatory features: each is in
// v3dv's set on a Pi 4. Missing one names it.
struct Requirement {
    const char* name;
    VkBool32 VkPhysicalDeviceVulkan13Features::* f13;
};
constexpr Requirement kRequired13[] = {
    {"dynamicRendering", &VkPhysicalDeviceVulkan13Features::dynamicRendering},
    {"synchronization2", &VkPhysicalDeviceVulkan13Features::synchronization2},
};

}  // namespace

namespace {
std::string g_preferred;
}  // namespace
void Gpu::prefer(const std::string& name) { g_preferred = name; }
namespace {
struct {
    uint32_t vendor = 0, device = 0, driver = 0;
    unsigned level = 0;
} g_careful;
}  // namespace
void Gpu::careful_with(uint32_t vendor, uint32_t device, uint32_t driver, unsigned level) { g_careful = {vendor, device, driver, level}; }

std::string device_fault(const Gpu& gpu) {
    if (!gpu.fault_reports || !vkGetDeviceFaultInfoEXT) return {};
    VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (vkGetDeviceFaultInfoEXT(gpu.device, &counts, nullptr) != VK_SUCCESS) return {};
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    info.pAddressInfos = addresses.data(), info.pVendorInfos = vendor.data();
    const VkResult r = vkGetDeviceFaultInfoEXT(gpu.device, &counts, &info);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return {};
    // (Its strings end within their arrays, or a driver's fault is one more.)
    const auto text = [](const char (&from)[VK_MAX_DESCRIPTION_SIZE]) { return std::string(from, strnlen(from, sizeof from)); };
    std::string said = text(info.description);
    for (size_t i = 0; i < std::min<size_t>(counts.addressInfoCount, 8); ++i) {
        static constexpr const char* kKinds[] = {"no address", "an invalid read", "an invalid write", "an invalid execution", "the instruction pointer", "the instruction pointer (invalid)", "the instruction pointer (fault)"};
        const auto kind = static_cast<size_t>(addresses[i].addressType);
        char line[128];
        std::snprintf(line, sizeof line, "; %s at %016llx (to within %llu)", kind < std::size(kKinds) ? kKinds[kind] : "an address",
                      static_cast<unsigned long long>(addresses[i].reportedAddress), static_cast<unsigned long long>(addresses[i].addressPrecision));
        said += line;
    }
    for (size_t i = 0; i < std::min<size_t>(counts.vendorInfoCount, 8); ++i) {
        char line[64];
        std::snprintf(line, sizeof line, " (%llx, %llx)", static_cast<unsigned long long>(vendor[i].vendorFaultCode), static_cast<unsigned long long>(vendor[i].vendorFaultData));
        said += "; " + text(vendor[i].description) + line;
    }
    return said;
}

bool Gpu::overlay_layer(const std::string& name) {
    for (const char* start : kOverlayLayers) {
        const size_t n = std::strlen(start);
        if (name.size() < n) continue;
        bool same = true;
        for (size_t i = 0; i < n && same; ++i)
            same = std::tolower(static_cast<unsigned char>(name[i])) == std::tolower(static_cast<unsigned char>(start[i]));
        if (same) return true;
    }
    return false;
}

void Gpu::leave_out_overlays() {
    // The loader's filter (1.3.234 and later): each name's start with a star after it, added to what is set already.
    std::string filter;
    if (const char* set = std::getenv("VK_LOADER_LAYERS_DISABLE"); set && *set) filter = set;
    for (const char* start : kOverlayLayers) {
        if (!filter.empty()) filter += ',';
        filter += start;
        filter += '*';
    }
    set_environment("VK_LOADER_LAYERS_DISABLE", filter.c_str());
    for (const char* name : kOverlaySwitches) set_environment(name, "1");
    g_overlays_left_out = true;
}

bool Gpu::overlays_left_out() { return g_overlays_left_out; }

// An instance done with. It stays until the next one is: NVIDIA's driver is unloaded with the last instance,
// also while a thread of its own is still busy with a device just ended, and the game crashed there.
static void let_go_of_instance(VkInstance instance) {
    static std::mutex lock;
    static VkInstance kept = VK_NULL_HANDLE;
    const std::lock_guard l(lock);
    if (const VkInstance before = std::exchange(kept, instance)) vkDestroyInstance(before, nullptr);
}

#if defined(__linux__) && !defined(__ANDROID__)
namespace {
// A card is there, but this account may not use it: a driver installed once more wouldn't help. (As the launcher looks.)
bool cards_refused() {
    std::error_code ec;
    bool refused = false;
    for (std::filesystem::directory_iterator it("/dev/dri", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->path().filename().string().starts_with("renderD")) continue;
        if (access(it->path().c_str(), R_OK | W_OK) == 0) return false;
        refused |= errno == EACCES || errno == EPERM;
    }
    return refused;
}
}  // namespace
#endif

std::string no_driver(const std::string& why) {
#if defined(__linux__) && !defined(__ANDROID__)
    if (why.empty() && cards_refused())
        return "This account may not use the graphics card: add it to the groups \"render\" and \"video\", then sign out and in again.";
#endif
    return "This computer has no working graphics driver with Vulkan" + (why.empty() ? std::string() : " (" + why + ")") +
           ", which the game draws with. "
#if defined(_WIN32)
           "Install the newest driver for your graphics card from its maker (NVIDIA, AMD, Intel or Qualcomm), restart the computer and start the game again."
#elif defined(__APPLE__)
           "MoltenVK, which comes with the game, is missing or damaged: download the game's files again."
#elif defined(__ANDROID__)
           "An update of the phone's system may bring one."
#else
           "Install your distribution's Vulkan driver (Mesa's Vulkan drivers for AMD and Intel, NVIDIA's own for its cards) and start the game again."
#endif
        ;
}

void Gpu::forget_refusals() { g_not_starting.clear(); }

namespace {
// The window's surface, and another while it is lost already: the screen can change its mode as the game starts, and
// then no card can show the window, which ended the start. Asked for again for ten seconds at most.
// QILIN_LOSE_FIRST_SURFACES=N (the tests): the first N are lost.
VkSurfaceKHR kept_surface(VkInstance instance, VkSurfaceKHR (*make_surface)(VkInstance, void*), void* arg) {
    std::vector<VkPhysicalDevice> cards;
    check(detail::vulkan_list(cards, [&](uint32_t* n, VkPhysicalDevice* out) { return vkEnumeratePhysicalDevices(instance, n, out); }),
          "vkEnumeratePhysicalDevices");
    const char* const e = std::getenv("QILIN_LOSE_FIRST_SURFACES");
    int lose = e ? std::atoi(e) : 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (bool told = false;;) {
        VkSurfaceKHR surface = make_surface(instance, arg);
        const bool lost = lose > 0 ? lose-- > 0 : std::any_of(cards.begin(), cards.end(), [&](VkPhysicalDevice card) {
            VkBool32 presents = VK_FALSE;
            return surface && vkGetPhysicalDeviceSurfaceSupportKHR(card, 0, surface, &presents) == VK_ERROR_SURFACE_LOST_KHR;
        });
        if (!lost || std::chrono::steady_clock::now() > until) return surface;
        if (!std::exchange(told, true)) note("the window's surface was lost before a graphics card was chosen: made again");
        vkDestroySurfaceKHR(instance, surface, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
}  // namespace

Gpu Gpu::create(std::span<const char* const> instance_extensions, bool want_swapchain,
                VkSurfaceKHR (*make_surface)(VkInstance, void*), void* surface_arg, VkSurfaceKHR* surface_out) {
#if defined(QILIN_IOS)
    volkInitializeCustom(moltenvk_loader());  // linked in: nothing to look for
#else
    if (volkInitialize() != VK_SUCCESS)
        die("%s", no_driver("no Vulkan loader was found").c_str());
#endif
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        die("the Vulkan loader is older than 1.3: update your GPU driver");

    Gpu g;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    // (An attempt that comes to nothing, once a second while there is no device, leaves nothing behind.)
    struct Undo {
        Gpu& g;
        VkSurfaceKHR& surface;
        VkSurfaceKHR* out;
        bool made = false;
        ~Undo() {
            if (made) return;
            if (surface) vkDestroySurfaceKHR(g.instance, surface, nullptr);
            if (out) *out = VK_NULL_HANDLE;
            if (g.device) vkDestroyDevice(g.device, nullptr);
            if (g.instance) let_go_of_instance(g.instance);
        }
    } undo{g, surface, surface_out};
    // The layers the loader offers, for the log: another program's implicit layer comes into the game unasked, and one
    // that misbehaves can stop it starting with nothing said (GitHub issue 2's log had Steam's Fossilize in it).
    {
        uint32_t count = 0;
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> offered(count);
        if (count && vkEnumerateInstanceLayerProperties(&count, offered.data()) >= VK_SUCCESS) offered.resize(count);
        else offered.clear();
        for (const VkLayerProperties& l : offered)
            g.layers.push_back(std::string(l.layerName) + " (" + l.description + (overlay_layer(l.layerName) ? "; another program's overlay or recorder" : "") + ")");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Ridge Racer 7 (RidgeRacer7--QilinRecomp)";
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<const char*> ext(instance_extensions.begin(), instance_extensions.end());
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
#if defined(__APPLE__)
    // MoltenVK is a portability implementation: through the Vulkan loader
    // it's only listed if asked for. MoltenVK on its own (the macOS
    // download's app, which carries its dylib and no loader; linked in on
    // iPadOS) may not offer the loader's extension: asked for only if offered
    // (as Toy Commander's, Punch-Out's and Mario Kart Double Dash's).
    {
        std::vector<VkExtensionProperties> offered;
        check(detail::vulkan_list(offered, [](uint32_t* count, VkExtensionProperties* entries) {
            return vkEnumerateInstanceExtensionProperties(nullptr, count, entries);
        }), "vkEnumerateInstanceExtensionProperties");
        const auto offers = [&](const char* wanted) {
            for (const VkExtensionProperties& e : offered)
                if (std::strcmp(e.extensionName, wanted) == 0) return true;
            return false;
        };
#if defined(QILIN_IOS)
        // A missing extension is named, not a bare VK_ERROR_EXTENSION_NOT_PRESENT.
        for (const char* wanted : ext)
            if (!offers(wanted)) die("Vulkan: the instance has no %s, which the window needs", wanted);
#endif
        if (offers(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            ext.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
    }
#endif
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(ext.size());
    ici.ppEnabledExtensionNames = ext.data();
    const VkResult instance = vkCreateInstance(&ici, nullptr, &g.instance);
    if (instance == VK_ERROR_INCOMPATIBLE_DRIVER) die("%s", no_driver("").c_str());  // (the loader found none that starts)
    check(instance, "vkCreateInstance");
    volkLoadInstance(g.instance);

    if (make_surface) {
        surface = kept_surface(g.instance, make_surface, surface_arg);
        if (surface_out) *surface_out = surface;
    }

    // The first device with 1.3, the features, a queue for graphics (and the
    // surface), preferring a discrete GPU, then an integrated one.
    std::vector<VkPhysicalDevice> devices;
    check(detail::vulkan_list(devices, [&](uint32_t* count, VkPhysicalDevice* entries) {
        return vkEnumeratePhysicalDevices(g.instance, count, entries);
    }), "vkEnumeratePhysicalDevices");
    std::string rejected;
    int best_score = -1;
    // (Two cards of one model are told apart, "(2)" after the second's name: the second couldn't be chosen.)
    std::vector<std::string> names;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        names.emplace_back(p.deviceName);
    }
    number_display_names(names, "Graphics device");
    for (size_t index = 0; index < devices.size(); ++index) {
        const VkPhysicalDevice pd = devices[index];
        const std::string& device_name = names[index];
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        auto reject = [&](const char* why) {
            rejected += "\n  " + device_name + ": " + why;
        };
        if (p.apiVersion < VK_API_VERSION_1_3) {
            reject(older_than_1_3(pd, p.apiVersion).c_str());
            continue;
        }
        if (const auto it = std::find_if(g_not_starting.begin(), g_not_starting.end(), [&](const auto& d) { return d.first == device_name; });
            it != g_not_starting.end()) {
            reject(("its driver wouldn't start (" + it->second + ")").c_str());
            continue;
        }
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        const Requirement* missing = nullptr;
        for (const auto& r : kRequired13)
            if (!(f13.*r.f13)) missing = &r;
        if (missing) {
            reject((std::string("no ") + missing->name).c_str());
            continue;
        }
        if (want_swapchain && !has_extension(pd, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            reject("no swapchain");
            continue;
        }
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qs.data());
        int family = -1;
        for (uint32_t i = 0; i < qn && family < 0; ++i) {
            if (!(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            // (A query that fails is "can't present": its output was left at true, and a GPU that couldn't show the window
            // was chosen, to stop later when the swapchain was made.)
            VkBool32 present = VK_TRUE;
            if (surface && vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present) != VK_SUCCESS) present = VK_FALSE;
            if (present) family = static_cast<int>(i);
        }
        if (family < 0) {
            reject("no queue that draws and presents");
            continue;
        }
        g.usable.push_back(device_name);
        const int score = !g_preferred.empty() && g_preferred == device_name            ? 10
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU   ? 3
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                          // (A software renderer last: llvmpipe or SwiftShader listed before a virtual machine's GPU
                          // was chosen, at a few frames a second.)
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0
                                                                        : 1;
        if (score > best_score) {
            best_score = score;
            g.physical = pd;
            g.family = static_cast<uint32_t>(family);
            g.properties = p;
            g.name = device_name;
        }
    }
    if (devices.empty()) die("%s", no_driver("").c_str());
    if (!g.physical)
        die("no GPU here has what the renderer needs (Vulkan 1.3 with dynamic rendering and synchronization2)%s",
            rejected.c_str());
    {
        // The driver as its maker numbers it ("NVIDIA 566.36"), the Vulkan it gives, and the loader's.
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
        vkGetPhysicalDeviceProperties2(g.physical, &p2);
        const uint32_t api = g.properties.apiVersion, loader = volkGetInstanceVersion(), v = g.properties.driverVersion;
        // The names are the driver's own (up to 256 bytes each): no fixed buffer to cut them short.
        std::string text = dp.driverName[0] ? std::string(dp.driverName) : std::string("a driver");
        if (dp.driverInfo[0]) text += std::string(" ") + dp.driverInfo;
        char numbers[128];
        std::snprintf(numbers, sizeof numbers, " (driver version %#x), Vulkan %u.%u.%u, loader %u.%u.%u", v, VK_API_VERSION_MAJOR(api),
                      VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api), VK_API_VERSION_MAJOR(loader), VK_API_VERSION_MINOR(loader),
                      VK_API_VERSION_PATCH(loader));
        g.driver = text + numbers;
    }
    // (Said in the log, and why when it is here but can't be used: it was told to standard error only, as not here.)
    g.software = g.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    g_software.store(g.software, std::memory_order_relaxed);
    if (g.software)
        note("%s is a software renderer: the processor draws everything, slowly. The graphics card's own Vulkan 1.3 driver is missing%s", g.name.c_str(),
             rejected.empty() ? "" : (", or can't be used:" + rejected).c_str());
    if (!g_preferred.empty() && g.name != g_preferred) {
        const std::string prefix = "\n  " + g_preferred + ": ";
        if (const size_t at = rejected.find(prefix); at != std::string::npos) {
            const size_t end = rejected.find('\n', at + 1);
            const std::string why = rejected.substr(at + prefix.size(), end == std::string::npos ? std::string::npos : end - at - prefix.size());
            note("the settings' graphics device \"%s\" is here but can't be used (%s): using %s", g_preferred.c_str(), why.c_str(), g.name.c_str());
            g.not_preferred = g_preferred + " is here but can't be used: " + why + ".";
        } else {
            note("the settings' graphics device \"%s\" isn't here: using %s", g_preferred.c_str(), g.name.c_str());
            g.not_preferred = g_preferred + " isn't connected, or its driver doesn't offer it.";
        }
    }
    vkGetPhysicalDeviceMemoryProperties(g.physical, &g.memory);
    leave_out_memory(g.memory);

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    for (const auto& r : kRequired13) f13.*r.f13 = VK_TRUE;
    {
        // SMAA's first pass, compiled for 1.3, ends a discarded pixel with OpTerminateInvocation, a feature every 1.3 device has.
        VkPhysicalDeviceVulkan13Features has13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has13};
        vkGetPhysicalDeviceFeatures2(g.physical, &has);
        f13.shaderTerminateInvocation = has13.shaderTerminateInvocation;
    }
    // Optional features: on where the device has them.
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(g.physical, &have);
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    if (g_careful.level && (!g_careful.vendor || (g_careful.vendor == g.properties.vendorID && g_careful.device == g.properties.deviceID &&
                                                  g_careful.driver == g.properties.driverVersion)))
        g.care = g_careful.level;
    f2.features.robustBufferAccess = g.care ? VK_TRUE : VK_FALSE;
    f2.features.logicOp = have.logicOp;
    f2.features.wideLines = have.wideLines;
    f2.features.largePoints = have.largePoints;
    f2.features.samplerAnisotropy = have.samplerAnisotropy;
    f2.features.depthBounds = have.depthBounds;
    g.depth_bounds = have.depthBounds;
    f2.features.fillModeNonSolid = have.fillModeNonSolid;
    g.fill_non_solid = have.fillModeNonSolid;
    f2.features.shaderClipDistance = have.shaderClipDistance;
    f2.features.depthClamp = have.depthClamp;
    g.depth_clamp = have.depthClamp;
    {
        const char* off = std::getenv("QILIN_NO_BC");
        const bool allowed = !(off && *off && *off != '0');
        g.texture_bc = have.textureCompressionBC && allowed;
        f2.features.textureCompressionBC = g.texture_bc ? VK_TRUE : VK_FALSE;
        const auto sampled = [&](VkFormat format) {
            VkFormatProperties p{};
            vkGetPhysicalDeviceFormatProperties(g.physical, format, &p);
            constexpr VkFormatFeatureFlags needs =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            return allowed && (p.optimalTilingFeatures & needs) == needs;
        };
        g.texture_bc1 = g.texture_bc || sampled(VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
        g.texture_bc2 = g.texture_bc || sampled(VK_FORMAT_BC2_UNORM_BLOCK);
        g.texture_bc3 = g.texture_bc || sampled(VK_FORMAT_BC3_UNORM_BLOCK);
    }
    g.clip_distance = have.shaderClipDistance;
    g.storage_without_format = have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat;
    f2.features.shaderStorageImageReadWithoutFormat = f2.features.shaderStorageImageWriteWithoutFormat = g.storage_without_format ? VK_TRUE : VK_FALSE;
    if (have.samplerAnisotropy) g.max_anisotropy = g.properties.limits.maxSamplerAnisotropy;
    g.logic_op = have.logicOp;
    g.wide_lines = have.wideLines;
    g.large_points = have.largePoints;
    if (g.wide_lines) g.max_line_width = g.properties.limits.lineWidthRange[1];
    if (g.large_points) g.max_point_size = g.properties.limits.pointSizeRange[1];
    std::vector<const char*> dext;
    if (want_swapchain) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    // Optional: waiting for a frame to reach the screen (see Gpu::present_wait).
    // QILIN_NO_PRESENT_WAIT=1 leaves it off (a driver that misbehaves with it).
    // Optional: blend state set per draw (see Gpu::dynamic_blend).
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT feds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT feds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    {
        const char* off = std::getenv("QILIN_NO_DYNAMIC_BLEND");
        if (!g.care && !(off && *off && *off != '0') && has_extension(g.physical, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
            const bool has2 = has_extension(g.physical, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
            feds3.pNext = has2 ? &feds2 : nullptr;
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &feds3};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (feds3.extendedDynamicState3ColorBlendEnable && feds3.extendedDynamicState3ColorBlendEquation &&
                feds3.extendedDynamicState3ColorWriteMask) {
                g.dynamic_blend = true;
                g.dynamic_logic = g.logic_op && has2 && feds2.extendedDynamicState2LogicOp && feds3.extendedDynamicState3LogicOpEnable;
                // Enable only what's used.
                VkPhysicalDeviceExtendedDynamicState3FeaturesEXT on3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
                on3.extendedDynamicState3ColorBlendEnable = on3.extendedDynamicState3ColorBlendEquation =
                    on3.extendedDynamicState3ColorWriteMask = VK_TRUE;
                on3.extendedDynamicState3LogicOpEnable = g.dynamic_logic;
                feds3 = on3;
                dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
                if (g.dynamic_logic) {
                    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT on2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
                    on2.extendedDynamicState2LogicOp = VK_TRUE;
                    feds2 = on2;
                    feds2.pNext = f13.pNext;
                    feds3.pNext = &feds2;
                    dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
                } else {
                    feds3.pNext = f13.pNext;
                }
                f13.pNext = &feds3;
            }
        }
    }
    VkPhysicalDevicePresentIdFeaturesKHR fid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR fwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    {
        const char* off = std::getenv("QILIN_NO_PRESENT_WAIT");
        if (want_swapchain && !(off && *off && *off != '0') && has_extension(g.physical, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
            has_extension(g.physical, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
            fid.pNext = &fwait;
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fid};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (fid.presentId && fwait.presentWait) {
                g.present_wait = true;
                dext.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
                dext.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
                fwait.pNext = f13.pNext;
                f13.pNext = &fid;  // into the device's feature chain
            }
        }
    }
    // Optional: a depth bias counted in units of 2^-24 on a float depth attachment (see Gpu::depth_bias_unorm).
    VkPhysicalDeviceDepthBiasControlFeaturesEXT fbias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    {
        const char* off = std::getenv("QILIN_NO_DEPTH_BIAS_CONTROL");
        if (!(off && *off && *off != '0') && has_extension(g.physical, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fbias};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (fbias.depthBiasControl && fbias.leastRepresentableValueForceUnormRepresentation) {
                g.depth_bias_unorm = true;
                g.depth_bias_exact = fbias.depthBiasExact == VK_TRUE;
                // Enable only what's used.
                fbias.floatRepresentation = VK_FALSE;
                fbias.pNext = f13.pNext;
                f13.pNext = &fbias;
                dext.push_back(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
            }
        }
    }
    // Optional: points whose vertex program writes no size are drawn 1 pixel wide (see Gpu::maintenance5). The game's
    // point lists come from programs that write none, which Vulkan otherwise leaves undefined (a validation error).
    VkPhysicalDeviceMaintenance5FeaturesKHR fm5{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    if (has_extension(g.physical, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fm5};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (fm5.maintenance5) {
            g.maintenance5 = true;
            fm5.pNext = f13.pNext;
            f13.pNext = &fm5;
            dext.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        }
    }
    // Optional: what the driver knows of a lost device (device_fault).
    VkPhysicalDeviceFaultFeaturesEXT ffault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (has_extension(g.physical, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ffault};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (ffault.deviceFault) {
            g.fault_reports = true;
            ffault.deviceFaultVendorBinary = VK_FALSE;
            ffault.pNext = f13.pNext;
            f13.pNext = &ffault;
            dext.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        }
    }
    // Optional: a texture's border in any colour (see Gpu::custom_border_samplers).
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fborder{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (has_extension(g.physical, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fborder};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (fborder.customBorderColors && fborder.customBorderColorWithoutFormat) {
            VkPhysicalDeviceCustomBorderColorPropertiesEXT most{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &most};
            vkGetPhysicalDeviceProperties2(g.physical, &p);
            g.custom_border_samplers = most.maxCustomBorderColorSamplers;
            fborder.pNext = f13.pNext;
            f13.pNext = &fborder;
            dext.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        }
    }
#if defined(__APPLE__)
    // What of Vulkan this driver has is to be asked for with the device: unasked, all of it counts as off.
    VkPhysicalDevicePortabilitySubsetFeaturesKHR fsubset{};
    fsubset.sType = static_cast<VkStructureType>(1000163000);  // (its name is only there with the beta extensions on)
    if (has_extension(g.physical, "VK_KHR_portability_subset")) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fsubset};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        g.sampler_lod_bias = fsubset.samplerMipLodBias == VK_TRUE;
        fsubset.pNext = f13.pNext;
        f13.pNext = &fsubset;
        dext.push_back("VK_KHR_portability_subset");
    }
#endif
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(dext.size());
    dci.ppEnabledExtensionNames = dext.data();
    if (const VkResult made = vkCreateDevice(g.physical, &dci, nullptr, &g.device); made != VK_SUCCESS) {
        // A driver that lists its card but won't start it (a broken install, a card handed to a virtual machine) ended the
        // game though another card would have done: it is left out, and the choice made again without it.
        if (!t_attempt) note("Vulkan: %s's driver wouldn't start (vkCreateDevice: %s): trying another graphics device", g.name.c_str(), result_name(made));
        g_not_starting.emplace_back(g.name, result_name(made));
        if (surface) vkDestroySurfaceKHR(g.instance, surface, nullptr);
        if (surface_out) *surface_out = VK_NULL_HANDLE;
        let_go_of_instance(g.instance);
        undo.made = true;  // (nothing left to undo: the next try has its own)
        return create(instance_extensions, want_swapchain, make_surface, surface_arg, surface_out);
    }
    volkLoadDevice(g.device);
    detail::DeviceObjects::wrap();
    vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    undo.made = true;
    return g;
}

void Gpu::destroy() {
    if (device) detail::DeviceObjects::let_go(device), vkDestroyDevice(device, nullptr);
    if (instance) let_go_of_instance(instance);
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
}

uint32_t Gpu::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
    die("Vulkan: no memory type with properties %#x", static_cast<unsigned>(want));
}

namespace {

// `may_fail`: without memory for it, a buffer of nothing instead of the end.
Buffer mapped_buffer(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage, bool* readback_coherent, bool may_fail = false) {
    Buffer b;
    b.size = size;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    check(vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    constexpr VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t chosen = UINT32_MAX;
    if (readback_coherent) {
        for (const auto want : {visible | cached | coherent, visible | cached}) {
            for (uint32_t i = 0; i < gpu.memory.memoryTypeCount && chosen == UINT32_MAX; ++i)
                if ((req.memoryTypeBits & (1u << i)) && (gpu.memory.memoryTypes[i].propertyFlags & want) == want) chosen = i;
            if (chosen != UINT32_MAX) break;
        }
    }
    if (chosen == UINT32_MAX) chosen = gpu.memory_type(req.memoryTypeBits, visible | coherent);
    if (readback_coherent) *readback_coherent = (gpu.memory.memoryTypes[chosen].propertyFlags & coherent) != 0;
    mai.memoryTypeIndex = chosen;
    const VkResult given = when_memory_is_short([&] { return vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory); }, may_fail ? 1 : 20);
    if (may_fail && out_of_memory(given)) return b.memory = VK_NULL_HANDLE, b.destroy(gpu), Buffer{};
    check(given, "vkAllocateMemory");
    check(vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    check(vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
    return b;
}

}  // namespace

Buffer Buffer::host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage) {
    return mapped_buffer(gpu, size, usage, nullptr);
}

Buffer Buffer::readback(const Gpu& gpu, VkDeviceSize size, bool& coherent, VkBufferUsageFlags extra_usage) {
    return mapped_buffer(gpu, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | extra_usage, &coherent);
}

Buffer Buffer::try_readback(const Gpu& gpu, VkDeviceSize size, bool& coherent, VkBufferUsageFlags extra_usage) {
    return mapped_buffer(gpu, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | extra_usage, &coherent, true);
}

void transfer_to_host(VkCommandBuffer cmd) {
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
}

void Buffer::destroy(const Gpu& gpu) {
    if (buffer) vkDestroyBuffer(gpu.device, buffer, nullptr);
    if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

bool is_depth(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D16_UNORM ||
           f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

VkResult image_memory(const Gpu& gpu, const VkMemoryRequirements& need, VkDeviceMemory& memory) {
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = need.size;
    VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    constexpr VkMemoryPropertyFlags kNotOurs = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT;
    for (const bool local : {true, false}) {
        for (uint32_t i = 0; i < gpu.memory.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags has = gpu.memory.memoryTypes[i].propertyFlags;
            if (!(need.memoryTypeBits & (1u << i)) || (has & kNotOurs) || ((has & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) != local) continue;
            mai.memoryTypeIndex = i;
            result = vkAllocateMemory(gpu.device, &mai, nullptr, &memory);
            if (result == VK_SUCCESS) {
                static std::atomic<bool> said{false};
                if (!local && !said.exchange(true))
                    note("Vulkan: the graphics device's memory is full: some of the game's pictures are kept in the computer's, which is slower "
                         "(a lower render resolution, or another program closed, needs less)");
                return result;
            }
            if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY) return result;
        }
    }
    memory = VK_NULL_HANDLE;
    return result;
}

Image Image::create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels) {
    Image im;
    check(when_memory_is_short([&] { return try_create(im, gpu, width, height, format, usage, levels) ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY; }),
          "vkAllocateMemory for an image");
    return im;
}

bool Image::try_create(Image& out, const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels) {
    out = {};
    Image im;
    im.format = format;
    im.width = width;
    im.height = height;
    im.levels = levels;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = levels;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const auto refused = [&](VkResult r, const char* what) {
        if (r == VK_SUCCESS) return false;
        if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_OUT_OF_HOST_MEMORY) check(r, what);
        im.destroy(gpu);
        return true;
    };
    if (refused(vkCreateImage(gpu.device, &ici, nullptr, &im.image), "vkCreateImage")) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(gpu.device, im.image, &req);
    if (refused(image_memory(gpu, req, im.memory), "vkAllocateMemory")) return false;
    if (refused(vkBindImageMemory(gpu.device, im.image, im.memory, 0), "vkBindImageMemory")) return false;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {is_depth(format) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, levels, 0, 1};
    if (refused(vkCreateImageView(gpu.device, &vci, nullptr, &im.view), "vkCreateImageView")) return false;
    out = im;
    return true;
}

void Image::destroy(const Gpu& gpu) {
    if (view) vkDestroyImageView(gpu.device, view, nullptr);
    if (image) vkDestroyImage(gpu.device, image, nullptr);
    if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

}  // namespace qilin::host
