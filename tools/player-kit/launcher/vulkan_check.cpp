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
    std::error_code ec;
    // (In a container, a Flatpak's or Steam's, /etc has the container's: the packages are the computer's.)
    std::string release = text_of("/run/host/os-release");
    if (release.empty()) release = text_of(fs::exists("/etc/os-release", ec) ? "/etc/os-release" : "/usr/lib/os-release");
    facts.system = system_family(release);
    facts.flatpak = fs::exists("/.flatpak-info", ec);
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

// Once it has worked: volkInitialize loads the Vulkan loader again at each call (each build), and
// never lets it go. (Asked again until then: a driver installed while the launcher is open.)
bool vulkan_loaded() {
    static std::atomic<bool> loaded{false};
    if (!loaded) loaded = volkInitialize() == VK_SUCCESS;
    return loaded;
}

// Vulkan started, and its devices.
struct Devices {
    VkInstance instance = VK_NULL_HANDLE;
    std::vector<VkPhysicalDevice> all;
    VkResult started = VK_SUCCESS, listed = VK_SUCCESS;

    Devices() {
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = "QilinRecomp launcher";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        info.pApplicationInfo = &app;
        started = vkCreateInstance(&info, nullptr, &instance);
        if (started != VK_SUCCESS) return;
        volkLoadInstanceOnly(instance);
        uint32_t count = 0;
        listed = vkEnumeratePhysicalDevices(instance, &count, nullptr);
        all.resize(listed == VK_SUCCESS ? count : 0);
        if (!all.empty()) listed = vkEnumeratePhysicalDevices(instance, &count, all.data());
        if (listed == VK_INCOMPLETE) listed = VK_SUCCESS;  // (one more since it was asked)
        all.resize(listed == VK_SUCCESS ? count : 0);
    }
    Devices(const Devices&) = delete;
    Devices& operator=(const Devices&) = delete;
    ~Devices() {
        if (started == VK_SUCCESS) vkDestroyInstance(instance, nullptr);
    }
};

}  // namespace
#endif

std::string describe_graphics() {
#if defined(__APPLE__)
    return {};  // (the app's MoltenVK, over the system's own Metal: the system's line says it)
#else
    if (!vulkan_loaded()) return "Graphics: no Vulkan loader\n";
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) return "Graphics: the Vulkan loader is " + version_text(volkGetInstanceVersion()) + "\n";
    const Devices devices;
    if (devices.started != VK_SUCCESS) return "Graphics: Vulkan doesn't start (" + vulkan_result_name(devices.started) + ")\n";
    if (devices.listed != VK_SUCCESS) return "Graphics: the devices can't be listed (" + vulkan_result_name(devices.listed) + ")\n";
    std::string out;
    for (const VkPhysicalDevice device : devices.all) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(device, &p);
        std::string driver = std::to_string(p.driverVersion);
        if (p.apiVersion >= VK_API_VERSION_1_2) {
            VkPhysicalDeviceDriverProperties named{};
            named.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
            VkPhysicalDeviceProperties2 both{};
            both.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            both.pNext = &named;
            vkGetPhysicalDeviceProperties2(device, &both);
            if (named.driverName[0]) driver = std::string(named.driverName) + " " + named.driverInfo;
        }
        out += graphics_line(p.deviceName, p.apiVersion, driver, p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    }
    return out.empty() ? "Graphics: Vulkan finds no device\n" : out;
#endif
}

std::expected<std::string, std::string> check_vulkan() {
#if defined(__APPLE__)
    return {};  // the Mac download carries MoltenVK in the app, where the game (not this check) finds it
#else
    const std::string needs = "The game needs a graphics driver with Vulkan 1.3. ";
    if (!vulkan_loaded()) return std::unexpected(needs + "This computer has no Vulkan driver at all. " + advice(DriverFault::NoLoader));
    const uint32_t loader = volkGetInstanceVersion();
    if (loader < VK_API_VERSION_1_3)
        return std::unexpected(needs + "This computer's Vulkan is version " + version_text(loader) + ". " + advice(DriverFault::TooOld));

    const Devices devices;
    if (devices.started != VK_SUCCESS)
        return std::unexpected(needs + "Vulkan doesn't start on this computer (" + vulkan_result_name(devices.started) + "). " + advice(DriverFault::NoDriver));
    // (Not "no graphics device": there may be one whose driver failed.)
    if (devices.listed != VK_SUCCESS)
        return std::unexpected(needs + "Vulkan can't list this computer's graphics cards (" + vulkan_result_name(devices.listed) + "). " +
                               advice(DriverFault::NoDriver));

    // A graphics processor with 1.3; or, where there's none at all (a
    // virtual machine), a software device with 1.3.
    bool hardware = false, hardware_ok = false, software_ok = false;
    std::string best_name;
    uint32_t best = 0;
    for (const VkPhysicalDevice d : devices.all) {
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
