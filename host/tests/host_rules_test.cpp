// The host layer's small rules, with no window and no GPU: names told apart, Linux's list of input devices, the watch over
// frames that don't reach the window, a turned phone screen's size, and what FSR 3's passes need of a device.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "fsr3/device_rules.hpp"
#include "fsr3/image_memory.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/linux_pads.hpp"
#include "qilin/host/show_watch.hpp"
#include "qilin/host/vulkan.hpp"
#include "pause.hpp"
#include "phone.hpp"
#include "qilin/host/window_place.hpp"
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
        check(pads[0].vendor == 0x045e && pads[0].product == 0x028e, "its maker's numbers");
        check(!read_another_way(pads[0], {{0x046d, 0xc24f}}), "a wheel SDL reads says nothing of the controller it may not");
        check(read_another_way(pads[0], {{0x045e, 0x028e}}) && read_another_way(pads[0], {{0x28de, 0x11ff}}), "read through another device, or given by Steam: it is there");
    }
    {
        // AMD's list: its types for finding faults have the properties asked for too, and may not be used without a feature.
        VkPhysicalDeviceMemoryProperties m{};
        constexpr VkMemoryPropertyFlags kLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kSeen = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        m.memoryTypeCount = 4;
        m.memoryTypes[0].propertyFlags = kLocal | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
        m.memoryTypes[1].propertyFlags = kLocal, m.memoryTypes[2].propertyFlags = kSeen;
        m.memoryTypes[3].propertyFlags = kLocal | VK_MEMORY_PROPERTY_PROTECTED_BIT;
        leave_out_memory(m);
        check(!(m.memoryTypes[0].propertyFlags & kLocal) && !(m.memoryTypes[3].propertyFlags & kLocal), "memory that needs a feature of its own is found by no search");
        check(m.memoryTypes[1].propertyFlags == kLocal && m.memoryTypes[2].propertyFlags == kSeen, "the rest is as it was");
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
    {
        // The same picture is presented again only where that shows something, or a twentieth of a second later.
        using std::chrono::milliseconds;
        using detail::OverlayUse;
        const auto at = [](int ms) { return detail::Repeats::Clock::time_point{} + std::chrono::hours(1) + milliseconds(ms); };
        const milliseconds refresh(10);
        detail::Repeats r;
        const auto wait = [&](int ms, bool same, OverlayUse overlay, bool paced) { return r.wait(at(ms), same, overlay, paced, refresh); };
        check(wait(0, true, OverlayUse::none, true) == milliseconds(0), "nothing in the window yet: presented");
        r.presented(at(0), OverlayUse::none);
        check(wait(1, true, OverlayUse::none, true) == milliseconds(4) && wait(48, true, OverlayUse::none, false) == milliseconds(2), "in the window: waits");
        check(wait(50, true, OverlayUse::none, true) == milliseconds(0), "now and then all the same");
        check(wait(1, false, OverlayUse::none, true) == milliseconds(0), "another picture or setting: presented");
        check(wait(1, true, OverlayUse::always, true) == milliseconds(0) && wait(1, true, OverlayUse::with_pictures, true) == milliseconds(0),
              "a menu opened over it: presented");
        r.presented(at(100), OverlayUse::always);
        check(wait(101, true, OverlayUse::always, true) == milliseconds(0), "a menu with vsync: the display paces it");
        check(wait(103, true, OverlayUse::always, false) == milliseconds(4) && wait(108, true, OverlayUse::always, false) == milliseconds(2) &&
                  wait(110, true, OverlayUse::always, false) == milliseconds(0),
              "a menu without vsync: once a refresh");
        check(wait(101, true, OverlayUse::none, false) == milliseconds(0), "the menu closed: presented without it");
        r.lost();
        check(wait(101, true, OverlayUse::always, false) == milliseconds(0), "the window uncovered: presented");
        detail::PresentWait shown;
        check(shown.left(1, at(0)) == milliseconds(50) && shown.left(1, at(16)) == milliseconds(34) && shown.left(1, at(70)) == milliseconds(0),
              "a picture on its way to the screen is waited for 50 ms in all, in however many waits");
        check(shown.left(2, at(71)) == milliseconds(50) && shown.left(2, at(80)) == milliseconds(41), "and the next one as long");
    }
    {
        // FSR 3's images in a few blocks: in order, aligned, apart, by memory type, none past a block's size but one larger.
        VkPhysicalDeviceMemoryProperties memory{};
        memory.memoryTypeCount = 3;
        memory.memoryTypes[1].propertyFlags = memory.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const VkMemoryRequirements wants[] = {{100, 64, 0b111}, {10, 256, 0b010}, {30, 16, 0b100}, {700, 256, 0b110}, {5000, 1, 0b010}, {50, 8, 0b001}};
        std::vector<rr7::fsr3::ImageBlock> blocks;
        const auto places = rr7::fsr3::place_images(wants, memory, blocks, 1000);
        check(places.size() == 6 && places[0].block == 0 && places[0].offset == 0 && places[1].block == 0 && places[1].offset == 256, "one after the other, aligned");
        check(places[2].block == 1 && blocks[1].type == 2, "another memory type: another block");
        check(places[3].block == 2 && places[3].offset == 0 && blocks[0].size == 266, "a full block: the next");
        check(places[4].block == 3 && blocks[3].size == 5000, "a larger image: a block of its own");
        check(blocks[places[5].block].type == 0, "no device-local memory allowed: the first there is");
    }
    {
        // Where a window opens: a laptop's screen with a larger one to its right (the usable areas, without the taskbar).
        const std::vector<WindowArea> screens = {{0, 0, 1366, 720}, {1366, 0, 2560, 1400}};
        using Corner = std::optional<std::pair<int, int>>;
        const auto opens = [&](size_t wanted, bool named, Corner corner, int w, int h, bool players) { return open_window(screens, {}, wanted, named, corner, w, h, players); };
        auto o = opens(0, false, {}, 1280, 720, false);
        check(o.display == 0 && !o.at_corner && o.height == 648 && o.width == 1152, "the program's own size: nine tenths of a small screen");
        o = opens(0, false, Corner({1400, 40}), 2400, 1350, true);
        check(o.display == 1 && o.at_corner && o.width == 2400 && o.height == 1350, "left large on the second screen: as large there, not fitted to the first");
        o = opens(0, false, Corner({20, 35}), 1200, 675, true);
        check(o.at_corner && o.width == 1200 && o.height == 675, "the player's size, nearly the screen's: kept");
        o = opens(0, false, Corner({-8, 31}), 960, 540, true);
        check(o.display == 0 && o.at_corner, "a corner a few pixels off the screen: kept");
        o = opens(0, false, Corner({1000, 31}), 1280, 680, true);
        check(o.display == 1 && o.at_corner, "over both screens: kept");
        check(!opens(0, false, Corner({5000, 31}), 960, 540, true).at_corner && !opens(0, false, Corner({-900, 31}), 960, 540, true).at_corner &&
                  !opens(0, false, Corner({100, -400}), 960, 540, true).at_corner && !opens(0, false, Corner({100, 715}), 960, 540, true).at_corner,
              "its title bar out of reach: centred");
        o = opens(0, true, Corner({1400, 40}), 2400, 1350, true);
        check(o.display == 0 && !o.at_corner && o.width <= 1366 && o.height <= 680, "the settings name another display: centred on it, and fitted");
        check(!opens(2, false, {}, 1280, 720, false).at_corner, "no display at all");
    }
    {
        const auto at = [](int ms) { return WindowNormal::Time{} + std::chrono::hours(1) + std::chrono::milliseconds(ms); };
        const WindowArea own{100, 100, 1280, 720}, all{0, 0, 2560, 1400};
        WindowNormal n;
        n.look(at(0), true, own), n.look(at(200), true, own);
        check(!n.kept(), "a place counts once it has settled");
        n.look(at(600), true, own);
        check(n.kept() == own, "the window's own place");
        n.look(at(800), true, all), n.look(at(1000), false, all), n.look(at(9000), false, all);
        check(n.kept() == own, "maximised: the size on the way there isn't its own");
        n.look(at(9200), true, own), n.look(at(9400), true, {300, 100, 1280, 720}), n.look(at(9800), true, {300, 100, 1280, 720});
        check(n.kept()->x == 300, "moved: the new place");
    }
    {
        const auto at = [](int s) { return ScreenReturn::Time{} + std::chrono::hours(1) + std::chrono::seconds(s); };
        ScreenReturn s;
        s.on(7, "TV", at(0), true);
        check(!s.back("TV"), "full screen where it was put");
        s.gone(7, at(100)), s.on(3, "Laptop", at(101), false);
        check(!s.back("Other") && s.back("TV"), "its display went and came back");
        s.on(8, "TV", at(200), true);
        check(!s.back("TV"), "there again: once");
        s.on(3, "Laptop", at(300), false), s.gone(8, at(301));
        check(s.back("TV"), "moved off it before its going was told");
        s.on(3, "Laptop", at(302), true);
        check(!s.back("TV"), "the player chose another meanwhile");
        s.on(8, "TV", at(400), false), s.gone(3, at(500));
        check(!s.back("Laptop"), "moved by the player long before the other went");
        s.gone(8, at(501)), s.left();
        check(!s.back("TV"), "full screen left");
    }
    {
        // The first window on scaled displays (the usable areas of a 4K screen and a 1080p one to its right, in pixels).
        const std::vector<WindowArea> screens = {{0, 0, 3840, 2064}, {3840, 0, 1920, 1040}};
        const auto first = [&](const char* system, double scale, size_t wanted, bool players) {
            return open_window(screens, std::vector<double>{window_units(system, scale), window_units(system, 1.0)}, wanted, false, {}, 1280, 720, players);
        };
        const auto is = [](const WindowOpening& o, int w, int h) { return o.width == w && o.height == h; };
        check(is(first("windows", 2.0, 0, false), 2560, 1440) && is(first("x11", 2.0, 0, false), 2560, 1440), "4K at 200%: as large to the eye as 1280 by 720 at 100%");
        check(is(first("windows", 1.0, 0, false), 1280, 720) && is(first("windows", 2.0, 1, false), 1280, 720), "at 100% as ever, also beside a scaled display");
        const auto large = first("windows", 3.0, 0, false);
        check(large.height == 1857 && large.width <= 3456 && large.width > 3290, "at 300%: fitted to nine tenths of the screen, its shape kept");
        check(is(first("windows", 2.0, 0, true), 1280, 720), "the size the player left: untouched");
        for (const char* points : {"cocoa", "wayland", "android", "uikit", ""})
            check(is(first(points, 2.0, 0, false), 1280, 720), "a window system that counts in points: not scaled twice");
        check(window_units("windows", 0.0) == 1.0 && window_units("x11", NAN) == 1.0, "a scale that can't be told");
    }
    {
        // Closed maximised: where the window opens once it isn't, with what is known of its place.
        const WindowArea first{0, 0, 1920, 1040}, second{1920, 0, 2560, 1400};
        constexpr int kNone = INT32_MIN;
        int x = kNone, y = kNone;
        centre_on_other(first, x, y, 0, 0);
        check(x == kNone && y == kNone, "maximised from the first start on: no corner made up, the next window is centred");
        x = 100, y = 120, centre_on_other(first, x, y, 1280, 720);
        check(x == 100 && y == 120, "maximised where it was: its place stays");
        centre_on_other(second, x, y, 1280, 720);
        check(x == 2560 && y == 340, "maximised on another display: the middle of that one");
        centre_on_other({}, x, y, 1280, 720);
        check(x == 2560 && y == 340, "a display that can't be asked");
    }
    {
        using namespace rr7::phone;
        check(computer_spares(true, true) && !computer_spares(true, false) && !computer_spares(false, true), "a computer spares with its saver on, on the battery");
        check(spares(false, true, false) && !spares(false, true, true) && spares(true, false, true) && !spares(false, false, false), "a player may keep the pictures in between with the saver on, not on a hot phone");
    }
    {
        bool left = false;
        check(!rr7::pause_for_it(left, true, false, false), "nothing happened");
        left = true;
        check(rr7::pause_for_it(left, true, false, false) && !left && !rr7::pause_for_it(left, true, false, false), "locked in a race: paused, once");
        left = true;
        check(!rr7::pause_for_it(left, false, false, false) && !left, "the setting is off: nothing, later neither");
        left = true;
        check(!rr7::pause_for_it(left, true, true, true) && !left, "the player's own pause is there: no second one");
        left = true;
        check(!rr7::pause_for_it(left, true, false, true) && left && rr7::pause_for_it(left, true, false, false), "the graphics device is gone: paused once it is back");
    }
    if (failures) return 1;
    std::puts("host_rules_test: ok");
    return 0;
}
