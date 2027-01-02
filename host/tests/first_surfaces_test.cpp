// A window's surface lost before a graphics card is chosen (the screen changes its mode as the game starts): another is
// made, and the card is found. No card could show the lost one, which ended the start. The window stays hidden.
#include "qilin/host/vulkan.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
int g_made = 0;
VkSurfaceKHR make(VkInstance instance, void* window) {
    ++g_made;
    VkSurfaceKHR s = VK_NULL_HANDLE;
    if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, &s)) std::printf("no surface: %s\n", SDL_GetError());
    return s;
}
// (Gpu::create ends the program where there is none.)
bool card_here() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, ici.pApplicationInfo = &app;
    VkInstance instance;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    volkLoadInstance(instance);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> cards(n);
    vkEnumeratePhysicalDevices(instance, &n, cards.data());
    bool here = false;
    for (VkPhysicalDevice card : cards) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(card, &p);
        here |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(instance, nullptr);
    return here;
}
int skip(const char* why) {
    std::printf("first_surfaces_test: %s (%s): skipped\n", why, SDL_GetError());
    SDL_Quit();
    return 77;
}
}  // namespace

int main() {
    if (!SDL_Init(SDL_INIT_VIDEO)) return skip("no screen here");
    SDL_Window* const window = SDL_CreateWindow("first surfaces", 320, 240, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
    if (!window) return skip("no Vulkan window here");
    Uint32 n = 0;
    const char* const* ext = SDL_Vulkan_GetInstanceExtensions(&n);
    if (!ext || !card_here()) return skip("no device here that shows windows");
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    qilin::host::Gpu gpu = qilin::host::Gpu::create({ext, n}, true, make, window, &surface);
    VkBool32 shows = VK_FALSE;
    const bool ok = g_made == 4 && gpu.device && surface &&
                    vkGetPhysicalDeviceSurfaceSupportKHR(gpu.physical, gpu.family, surface, &shows) == VK_SUCCESS && shows;
    std::printf("%s the first three surfaces are lost: the fourth is used, and a card shows it (%d made)\n", ok ? "ok" : "FAIL", g_made);
    vkDestroySurfaceKHR(gpu.instance, surface, nullptr);
    gpu.destroy();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return ok ? 0 : 1;
}
