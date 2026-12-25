// The host layer's small rules, with no window and no GPU: names told apart, Linux's list of input devices, the watch over
// frames that don't reach the window, a turned phone screen's size, and what FSR 3's passes need of a device.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "fsr3/device_rules.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/show_watch.hpp"
#include "swapchain.hpp"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "host_rules_test: %s\n", what);
    ++failures;
}
}  // namespace

int main() {
    using namespace qilin::host;
    {
        std::vector<std::string> names = {"DELL", "DELL", "", "DELL (2)", "DELL"};
        number_display_names(names);
        check(names == std::vector<std::string>{"DELL", "DELL (3)", "Display", "DELL (2)", "DELL (4)"}, "equal names are numbered, past one so named already");
    }
    {
        const auto pads = listed_pads(
            "I: Bus=0003 Vendor=045e Product=028e Version=0114\nN: Name=\"Microsoft X-Box 360 pad\"\nH: Handlers=event7 js0 \n"
            "B: EV=20000b\nB: KEY=7cdb000000000000 0 0 0 0\n\n"
            "I: Bus=0003 Vendor=1b1c Product=1b13 Version=0111\nN: Name=\"A \"gaming\" keyboard\"\nH: Handlers=sysrq kbd event3 js1 \n"
            "B: KEY=1000000000007 ff9f207ac14057ff febeffdfffefffff fffffffffffffffe\n\n"
            "I: Bus=0003 Vendor=046d Product=c52b Version=0111\nN: Name=\"A mouse\"\nH: Handlers=mouse0 event5 \nB: KEY=ffff0000 0 0 0 0\n");
        check(pads.size() == 1 && pads[0].name == "Microsoft X-Box 360 pad" && pads[0].event == "event7", "the controller, and neither keyboard nor mouse");
        check(listed_pads("").empty(), "an empty list");
    }
    {
        const auto at = [](int ms) { return ShowWatch::Time{} + std::chrono::hours(1) + std::chrono::milliseconds(ms); };
        ShowWatch w;
        check(w.shown(at(0)).empty() && w.missed(at(10), "x").empty() && w.shown(at(20)).empty(), "one frame missed is nothing");
        check(w.missed(at(100), "x").empty() && !w.remake(at(2000)) && w.remake(at(2100)) && !w.remake(at(2200)), "made again after two seconds");
        check(!w.missed(at(3200), "x").empty() && w.missed(at(3300), "x").empty() && !w.remake(at(6000)) && w.remake(at(6100)), "said once after three");
        check(w.shown(at(7100)) == "frames reach the window again, after 7.0 s", "said when they are back");
        (void)w.missed(at(8000), "x"), w.idle();
        check(w.missed(at(20000), "x").empty(), "minimised meanwhile: counted from here");
        int said = 0;
        for (int i = 0; i < 60; ++i) said += !w.made_again(at(30000 + i * 16), "out of date").empty();
        for (int i = 0; i < 60; ++i) said += !w.made_again(at(60000 + i * 1000), "ok").empty();
        check(said == 1, "made again over and over: said once");
    }
    {
        using std::chrono::milliseconds;
        const auto at = [](int ms) { return std::chrono::steady_clock::time_point{} + std::chrono::hours(1) + milliseconds(ms); };
        detail::FailingFor f;
        check(f.failed(at(0)) == milliseconds(0) && f.failed(at(1500)) == milliseconds(1500), "the window's images refused: the time they have been");
        check(f.failed(at(60000)) == milliseconds(0), "a minute away from the game isn't a minute of refusals");
        f.worked();
        check(f.failed(at(60500)) == milliseconds(0), "given once: from the start");
        check(detail::swapchain_refused_for_now(VK_ERROR_INITIALIZATION_FAILED) && detail::swapchain_refused_for_now(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) &&
                  !detail::swapchain_refused_for_now(VK_ERROR_DEVICE_LOST) && !detail::swapchain_refused_for_now(VK_SUCCESS),
              "refusals that pass, and those that don't");
    }
    {
        VkSurfaceCapabilitiesKHR caps{};
        caps.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
        caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
        caps.maxImageExtent = {4096, 4096};
        const auto is = [&](VkExtent2D extent, VkExtent2D window, uint32_t w, uint32_t h) {
            const VkExtent2D got = detail::unturned_extent(caps, extent, window);
            return got.width == w && got.height == h;
        };
        check(is({1080, 2400}, {2400, 1080}, 2400, 1080), "a turned screen's portrait size becomes the window's landscape");
        check(is({2400, 1080}, {2400, 1080}, 2400, 1080), "a size already the window's way round stays");
        caps.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        check(is({1080, 2400}, {2400, 1080}, 1080, 2400), "an unturned screen's stays");
    }
    {
        // At Vulkan 1.3's least, a pass of FSR 3's shape has too many storage images or too large a workgroup.
        const auto pass = [](uint32_t x, uint32_t y, uint32_t z, uint32_t capability) {
            return std::vector<uint32_t>{0x07230203, 0x10300, 0, 9, 0, 2u << 16 | 17, 1, 2u << 16 | 17, capability, 6u << 16 | 16, 1, 17, x, y, z};
        };
        using rr7::fsr3::compute_lacks;
        VkPhysicalDeviceLimits least{};
        least.maxPerStageDescriptorStorageImages = 4, least.maxComputeWorkGroupInvocations = 128;
        least.maxComputeWorkGroupSize[0] = least.maxComputeWorkGroupSize[1] = 128, least.maxComputeWorkGroupSize[2] = 64;
        check(compute_lacks(pass(8, 8, 1, 1), 4, least, 0).empty(), "a small pass runs anywhere");
        check(!compute_lacks(pass(8, 8, 1, 1), 5, least, 0).empty(), "too many storage images");
        check(!compute_lacks(pass(256, 1, 1, 1), 1, least, 0).empty(), "too wide a workgroup");
        check(!compute_lacks(pass(16, 16, 1, 1), 1, least, 0).empty(), "too large a workgroup in all");
        check(!compute_lacks(pass(8, 8, 1, 63), 1, least, VK_SUBGROUP_FEATURE_BASIC_BIT).empty(), "no subgroup arithmetic");
        check(compute_lacks(pass(8, 8, 1, 63), 1, least, VK_SUBGROUP_FEATURE_ARITHMETIC_BIT).empty(), "subgroup arithmetic");
        least.maxPerStageDescriptorStorageImages = 12, least.maxComputeWorkGroupInvocations = least.maxComputeWorkGroupSize[0] = 256;
        check(compute_lacks(pass(256, 1, 1, 1), 12, least, 0).empty(), "a device with FSR 3's limits");
    }
    if (failures) return 1;
    std::puts("host_rules_test: ok");
    return 0;
}
