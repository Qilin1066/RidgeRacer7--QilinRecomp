// The Vulkan check before a build (vulkan_check.hpp).
#include "vulkan_check.hpp"

#include <atomic>

#include <volk.h>

#include <fstream>
#include <iterator>
#include <vector>

#if defined(__linux__)
#include <filesystem>
#include <system_error>

#include <unistd.h>
#endif

#include "desktop_text.hpp"

namespace qilin::launcher {

#if !defined(__APPLE__)
namespace {

std::string version_text(uint32_t v) { return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)); }

#if defined(__linux__)
// The board's name from the device tree ("Raspberry Pi 4 Model B Rev 1.4").
bool raspberry_pi() {
    for (const char* file : {"/proc/device-tree/model", "/sys/firmware/devicetree/base/model"}) {
        std::ifstream f(file, std::ios::binary);
        const std::string model{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        if (model.find("Raspberry Pi") != std::string::npos) return true;
    }
    return false;
}

std::string text_of(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The distribution, the graphics cards the kernel sees, and whether this account may use them.
GraphicsFacts graphics_facts() {
    namespace fs = std::filesystem;
    GraphicsFacts facts;
    facts.system = system_family(text_of(fs::exists("/etc/os-release") ? "/etc/os-release" : "/usr/lib/os-release"));
    std::error_code ec;
    std::error_code ostree;
    facts.image_based = fs::exists("/run/ostree-booted", ostree);  // (Fedora Atomic, Bazzite: rpm-ostree's mark)
    for (fs::directory_iterator it("/sys/class/drm", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string maker = text_of(it->path() / "device" / "vendor");
        facts.nvidia = facts.nvidia || maker.starts_with("0x10de");
        facts.amd = facts.amd || maker.starts_with("0x1002");
        facts.intel = facts.intel || maker.starts_with("0x8086");
    }
    int cards = 0, open = 0;
    for (fs::directory_iterator it("/dev/dri", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->path().filename().string().starts_with("renderD")) continue;
        ++cards;
        if (access(it->path().c_str(), R_OK | W_OK) == 0) ++open;
    }
    facts.refused = cards > 0 && open == 0;
    return facts;
}
#endif

// What to do about it, for this computer.
std::string advice([[maybe_unused]] DriverFault fault) {
#if defined(_WIN32)
    return "Update your graphics driver: any recent NVIDIA, AMD or Intel driver has Vulkan 1.3.";
#else
#if defined(__linux__)
    if (raspberry_pi()) return "Update Raspberry Pi OS: Trixie or later has Vulkan 1.3 for the Raspberry Pi 4 and 5.";
    return driver_advice(graphics_facts(), fault);
#else
    return driver_advice({}, fault);
#endif
#endif
}

}  // namespace
#endif

std::expected<std::string, std::string> check_vulkan() {
#if defined(__APPLE__)
    return {};  // the Mac download carries MoltenVK in the app, where the game (not this check) finds it
#else
    const std::string needs = "The game needs a graphics driver with Vulkan 1.3. ";
    // Once it has worked: volkInitialize loads the Vulkan loader again at each call (each build), and
    // never lets it go. (Asked again until then: a driver installed while the launcher is open.)
    static std::atomic<bool> loaded{false};
    if (!loaded) loaded = volkInitialize() == VK_SUCCESS;
    if (!loaded) return std::unexpected(needs + "This computer has no Vulkan driver at all. " + advice(DriverFault::NoLoader));
    const uint32_t loader = volkGetInstanceVersion();
    if (loader < VK_API_VERSION_1_3)
        return std::unexpected(needs + "This computer's Vulkan is version " + version_text(loader) + ". " + advice(DriverFault::TooOld));

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "QilinRecomp launcher";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS)
        return std::unexpected(needs + "Vulkan doesn't start on this computer. " + advice(DriverFault::NoDriver));
    volkLoadInstanceOnly(instance);
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    if (count) vkEnumeratePhysicalDevices(instance, &count, devices.data());
    devices.resize(count);

    // A graphics processor with 1.3; or, where there's none at all (a
    // virtual machine), a software device with 1.3.
    bool hardware = false, hardware_ok = false, software_ok = false;
    std::string best_name;
    uint32_t best = 0;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(d, &p);
        const bool software = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        const bool ok = p.apiVersion >= VK_API_VERSION_1_3;
        if (software) {
            software_ok = software_ok || ok;
            continue;
        }
        hardware = true;
        hardware_ok = hardware_ok || ok;
        if (p.apiVersion >= best) {
            best = p.apiVersion;
            best_name = p.deviceName;
        }
    }
    vkDestroyInstance(instance, nullptr);
    if (hardware_ok) return {};
    if (!hardware && software_ok) {
        // It plays, but slowly: said, with what to do where there is a card after all.
        std::string note = "Vulkan finds no graphics card here, so the game would be drawn by the processor, which is very slow.";
#if defined(__linux__)
        if (const GraphicsFacts facts = graphics_facts(); facts.nvidia || facts.amd || facts.intel || facts.refused)
            note += " " + driver_advice(facts, DriverFault::NoDriver);
#elif defined(_WIN32)
        note += " " + advice(DriverFault::NoDriver);
#endif
        return note;
    }
    if (hardware)
        return std::unexpected(needs + "This computer's graphics (" + best_name + ") has Vulkan " + version_text(best) + ". " + advice(DriverFault::TooOld));
    return std::unexpected(needs + "Vulkan finds no graphics device on this computer. " + advice(DriverFault::NoDriver));
#endif
}

}  // namespace qilin::launcher
