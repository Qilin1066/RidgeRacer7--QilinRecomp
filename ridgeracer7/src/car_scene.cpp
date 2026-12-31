// The scene of the menus' cars, set aside while it waits to be destroyed (car_scene.hpp).
#include "car_scene.hpp"

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {

using qilin::rt::Cpu;
using qilin::rt::GuestFn;

// What the scene's destruction reads and clears; what lies after is the viewer's own settings, which stay.
constexpr uint32_t kSceneBytes = 0x30;
constexpr uint32_t kCountdown = 4;  // as 000C7224 sets it
using Scene = std::array<uint8_t, kSceneBytes>;

constinit std::mutex g_mutex;
std::vector<Scene> g_aside;             // under g_mutex
constinit std::atomic<size_t> g_count;  // its size, looked at every frame
thread_local bool t_aside = false;      // this thread runs the game's code on a scene set aside

int32_t load(const uint8_t* p) {
    return static_cast<int32_t>(uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]);
}
void store(uint8_t* p, uint32_t value) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(value >> (24 - 8 * i));
}
int32_t parts(const uint8_t* scene) { return static_cast<int16_t>(uint16_t{scene[4]} << 8 | scene[5]); }

std::vector<Scene> take() {
    if (!g_count.load(std::memory_order_acquire)) return {};
    const std::lock_guard lock(g_mutex);
    g_count.store(0, std::memory_order_relaxed);
    return std::exchange(g_aside, {});
}
void put(const Scene& scene) {
    const std::lock_guard lock(g_mutex);
    g_aside.push_back(scene);
    g_count.store(g_aside.size(), std::memory_order_release);
}

// The game's function on a scene set aside, which lies in a stack frame of its own meanwhile (the ABI's: the caller's stack
// pointer at its start, room for the callee's saves, then the scene). The caller's registers are as they were after it.
void run_on(Cpu& c, GuestFn lifted, Scene& scene) {
    constexpr uint32_t kFrame = 0xA0, kAt = 0x70;
    static_assert(kAt + kSceneBytes == kFrame);
    const uint64_t stack = c.r[1], own = c.r[3], link = c.lr;
    const uint32_t frame = static_cast<uint32_t>(stack) - kFrame;
    store(c.mem + frame, static_cast<uint32_t>(stack >> 32));
    store(c.mem + frame + 4, static_cast<uint32_t>(stack));
    std::memcpy(c.mem + frame + kAt, scene.data(), kSceneBytes);
    c.r[1] = frame, c.r[3] = frame + kAt;
    {
        struct Aside {
            Aside() { t_aside = true; }
            ~Aside() { t_aside = false; }
        } const aside;
        lifted(c);
    }
    std::memcpy(scene.data(), c.mem + frame + kAt, kSceneBytes);
    c.r[1] = stack, c.r[3] = own, c.lr = link;
}

}  // namespace

void car_scene_create(uint8_t* m, uint64_t scene) {
    uint8_t* const at = m + static_cast<uint32_t>(scene);
    const int32_t left = load(at);
    if (left <= 0) return;
    if (parts(at) <= 0) return store(at, 0);  // (destroyed at once since: only the countdown was left)
    Scene old;
    std::memcpy(old.data(), at, kSceneBytes);
    put(old);
    std::memset(at, 0, kSceneBytes);
    static std::atomic<int> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 3)
        qilin::rt::log("(cars) the next car is here %d frames before the last one is gone: the last one is set aside", left);
}

void car_viewer_create(uint8_t* m, uint64_t scene) {
    uint8_t* const at = m + static_cast<uint32_t>(scene);
    if (load(at) <= 0 && parts(at) > 0) store(at, kCountdown);
}

void car_scene_frame(Cpu& c, GuestFn lifted) {
    // (Said once, so a player's log shows that this disc's functions were found.)
    static std::atomic_flag said;
    if (!said.test(std::memory_order_relaxed) && !said.test_and_set())
        qilin::rt::log("(cars) a car taken away is kept aside until the graphics chip is done with it");
    for (Scene& scene : take()) {
        run_on(c, lifted, scene);
        if (load(scene.data()) > 0) put(scene);
    }
    lifted(c);
}

void car_scene_destroy(Cpu& c, GuestFn lifted) {
    if (!t_aside)
        for (Scene& scene : take()) run_on(c, lifted, scene);
    lifted(c);
}

uint64_t car_part_place(uint64_t index, uint64_t place, uint64_t stack) {
    if (static_cast<int32_t>(index) >= 0) return place;
    static std::atomic<int> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 3) qilin::rt::log("(cars) a part more than the scene has room for: its material is not noted");
    return stack + 0x60;  // (the callees' parameters' room, which no call follows to use)
}

size_t car_scenes_aside() { return g_count.load(std::memory_order_acquire); }

}  // namespace rr7
