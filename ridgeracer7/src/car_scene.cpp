// The scene of the menus' cars, set aside while it waits to be destroyed (car_scene.hpp).
#include "car_scene.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "disturb.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {

using qilin::rt::Cpu;
using qilin::rt::GuestFn;

// What the scene's destruction reads and clears; what lies after is the viewer's own settings, which stay.
constexpr uint32_t kSceneBytes = 0x30;
constexpr uint32_t kCountdown = 4;  // as 000C7224 sets it
constexpr uint32_t kModelBytes = 28 * 4;
struct Scene {
    std::array<uint8_t, kSceneBytes> bytes{};
    std::array<uint8_t, kModelBytes> models{};  // its cars' part of the table every scene shares
};

constinit std::mutex g_mutex;
std::vector<Scene> g_aside;                // under g_mutex
constinit std::atomic<size_t> g_count;     // its size, looked at every frame
constinit std::atomic<uint32_t> g_scene;   // where the game's scene is, and the shared models: known once used
constinit std::atomic<uint32_t> g_models;
thread_local Scene* t_aside = nullptr;     // the scene set aside this thread runs the game's code on

// A development aid: RR7_CAR_SCENE=0 leaves the game's own way, which ends it, and =unknown too, with what is done for a
// disc whose program isn't known (load_hold.hpp).
bool off() {
    static const bool is = [] {
        const char* const v = std::getenv("RR7_CAR_SCENE");
        return v && (std::string_view(v) == "0" || std::string_view(v) == "unknown");
    }();
    return is;
}

// For the log of a run with the timing disturbed: how many frames the game has counted since a car was let go of, and when.
constinit std::atomic<int> g_since;
constinit std::atomic<int64_t> g_let_go;  // (0: none was yet)
int64_t ms_now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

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

// The scene at `at` and, with `models`, the shared ones: set aside, and nothing left in their places.
void set_aside(uint8_t* m, uint8_t* at, bool models) {
    Scene old;
    std::memcpy(old.bytes.data(), at, kSceneBytes);
    std::memset(at, 0, kSceneBytes);
    if (const uint32_t shared = g_models.load(std::memory_order_acquire); models && shared) {
        std::memcpy(old.models.data(), m + shared, kModelBytes);
        std::memset(m + shared, 0, kModelBytes);
    }
    put(old);
    const int32_t left = load(old.bytes.data());
    static std::atomic<int> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 3)
        qilin::rt::log("(cars) the next car is here %d frames before the last one is gone: the last one is set aside", left);
}

// The game's function on a scene set aside, which lies in a stack frame of its own meanwhile (the ABI's: the caller's stack
// pointer at its start, room for the callee's saves, then the scene). The caller's registers are as they were after it.
template <typename Run>
void run_on(Cpu& c, Scene& scene, const Run& run) {
    constexpr uint32_t kFrame = 0xA0, kAt = 0x70;
    static_assert(kAt + kSceneBytes == kFrame);
    const uint64_t stack = c.r[1], own = c.r[3], link = c.lr;
    const uint32_t frame = static_cast<uint32_t>(stack) - kFrame;
    store(c.mem + frame, static_cast<uint32_t>(stack >> 32));
    store(c.mem + frame + 4, static_cast<uint32_t>(stack));
    std::memcpy(c.mem + frame + kAt, scene.bytes.data(), kSceneBytes);
    c.r[1] = frame, c.r[3] = frame + kAt;
    {
        struct Aside {
            explicit Aside(Scene& s) { t_aside = &s; }
            ~Aside() { t_aside = nullptr; }
        } const aside(scene);
        run();
    }
    std::memcpy(scene.bytes.data(), c.mem + frame + kAt, kSceneBytes);
    c.r[1] = stack, c.r[3] = own, c.lr = link;
}

}  // namespace

void car_models_set(uint8_t* m, uint64_t models) {
    if (off()) return;
    g_models.store(static_cast<uint32_t>(models), std::memory_order_release);
    const uint32_t scene = g_scene.load(std::memory_order_acquire);
    if (!scene) return;
    uint8_t* const at = m + scene;
    if (load(at) > 0 && parts(at) > 0) set_aside(m, at, true);
}

void car_scene_create(uint8_t* m, uint64_t scene) {
    if (off()) return;
    g_scene.store(static_cast<uint32_t>(scene), std::memory_order_release);
    uint8_t* const at = m + static_cast<uint32_t>(scene);
    const int32_t left = load(at);
    if (left <= 0) return;
    if (parts(at) <= 0) return store(at, 0);  // (destroyed at once since: only the countdown was left)
    set_aside(m, at, true);
}

void car_viewer_create(uint8_t* m, uint64_t scene) {
    uint8_t* const at = m + static_cast<uint32_t>(scene);
    if (disturb::g_on)
        qilin::rt::log("(cars) a viewer puts its car in %d frames (%lld ms) after the last one was let go of: %d until that is destroyed, which has %d parts; %zu aside", g_since.load(),
                       static_cast<long long>(g_let_go.load() ? ms_now() - g_let_go.load() : -1), load(at), parts(at), car_scenes_aside());
    if (off()) return;
    if (load(at) > 0 || parts(at) <= 0) return;
    store(at, kCountdown);
    set_aside(m, at, false);
}

void car_scene_frame(Cpu& c, GuestFn lifted) {
    if (disturb::g_on) {
        g_since.fetch_add(1, std::memory_order_relaxed);
        if (load(c.mem + static_cast<uint32_t>(c.r[3])) == static_cast<int32_t>(kCountdown)) g_since = 1, g_let_go = ms_now();
    }
    if (off()) return lifted(c);
    // (Said once, so a player's log shows that this disc's functions were found.)
    static std::atomic_flag said;
    if (!said.test(std::memory_order_relaxed) && !said.test_and_set())
        qilin::rt::log("(cars) a car taken away is kept aside until the graphics chip is done with it");
    g_scene.store(static_cast<uint32_t>(c.r[3]), std::memory_order_release);
    for (Scene& scene : take()) {
        run_on(c, scene, [&] { lifted(c); });
        if (load(scene.bytes.data()) > 0) put(scene);
    }
    lifted(c);
}

void car_scene_destroy(Cpu& c, GuestFn lifted) {
    if (!t_aside) {
        if (off()) return lifted(c);
        for (Scene& scene : take()) run_on(c, scene, [&] { car_scene_destroy(c, lifted); });
        // (Nothing is in the scene any more, and the game may give its memory back: not looked at again until it is next used.)
        g_scene.store(0, std::memory_order_release);
        return lifted(c);
    }
    // (It empties the shared table: that has the old car's models in it for the while, and then the new one's again.)
    const uint32_t shared = g_models.load(std::memory_order_acquire);
    if (!shared) return lifted(c);
    std::array<uint8_t, kModelBytes> now;
    std::memcpy(now.data(), c.mem + shared, kModelBytes);
    std::memcpy(c.mem + shared, t_aside->models.data(), kModelBytes);
    lifted(c);
    std::memcpy(c.mem + shared, now.data(), kModelBytes);
}

uint64_t car_part_place(uint64_t index, uint64_t place, uint64_t stack) {
    if (static_cast<int32_t>(index) >= 0 || off()) return place;
    static std::atomic<int> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 3) qilin::rt::log("(cars) a part more than the scene has room for: its material is not noted");
    return stack + 0x60;  // (the callees' parameters' room, which no call follows to use)
}

size_t car_scenes_aside() { return g_count.load(std::memory_order_acquire); }

}  // namespace rr7
