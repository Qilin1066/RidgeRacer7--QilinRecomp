// The scene of the menus' cars (ridgeracer7/src/car_scene.hpp; GitHub issues 49 and 54). What the game's functions do to
// it is written out here, with the calls qilin lift puts in at the same places: a scene of one part is let go of and the
// next car put in after so many frames. Memory comes from a heap that marks every block as the C library's does and knows
// when a mark was written over. Without the calls the marks are spoiled, as in the reports.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#include "car_scene.hpp"
#include "qilin/rt/cpu.hpp"

namespace {

using qilin::rt::Cpu;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "car_scene_test: %s\n", message);
    std::exit(1);
}

constexpr uint32_t kScene = 0x100, kModels = 0x200, kStack = 0xF000, kMark = 0x5A5A0013;
bool g_mended = true;
bool g_spoiled = false;  // a freed block's mark was written over: where the C library calls abort()
int g_made = 0, g_destroyed = 0, g_ticks = 0;
uint32_t g_next = 0x1000;
std::map<uint32_t, bool> g_blocks;  // by address: still held
std::vector<uint8_t> g_memory(0x100000);

uint32_t load(uint32_t a) {
    const uint8_t* const p = &g_memory[a];
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
}
void store(uint32_t a, uint32_t v) {
    for (uint32_t i = 0; i < 4; ++i) g_memory[a + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}
uint32_t parts() { return load(kScene + 4) >> 16; }

uint32_t take(uint32_t bytes) {
    const uint32_t at = g_next + 16;
    store(at - 4, kMark);
    for (uint32_t i = 0; i < bytes; i += 4) store(at + i, 0);
    g_next = (at + bytes + 15) & ~15u;
    g_blocks[at] = true;
    return at;
}
void give(uint32_t at) {
    const auto it = g_blocks.find(at);
    check(it != g_blocks.end() && it->second, "a block is given back that isn't held");
    it->second = false;
    if (load(at - 4) != kMark) g_spoiled = true;
}
int held() {
    int n = 0;
    for (const auto& [at, is] : g_blocks) n += is;
    return n;
}

// 002C27F0: refused while one is there or waits to be destroyed.
bool create(uint32_t count) {
    if (g_mended) rr7::car_scene_create(g_memory.data(), kScene);
    if (static_cast<int32_t>(load(kScene)) > 0 || parts() > 0) return false;
    store(kScene + 4, count << 16 | count);
    store(kScene + 8, take(0x30 * count));
    for (uint32_t v = 0; v < 4; ++v) store(kScene + 0x18 + 4 * v, take(4 * count));
    const uint32_t table = take(8 * count + 4);
    store(table, count);
    store(kScene + 0x28, table + 4);
    ++g_made;
    return true;
}
// 002C2F90 with 002C0D70: the part's material in the table's first free place, the part in the cell.
void put_in(uint32_t index) {
    if (parts() <= index) return;
    const uint32_t table = load(kScene + 0x28), material = take(4);
    uint32_t place = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < parts() && place == 0xFFFFFFFFu; ++i)
        if (!load(table + 8 * i)) place = i;
    uint64_t at = table + 8 * place;
    if (g_mended) at = rr7::car_part_place(place, at, kStack - 0x200);
    store(static_cast<uint32_t>(at) + 4, 1);
    store(static_cast<uint32_t>(at), material);
    store(load(kScene + 8) + 0x30 * index + 4, material);
}
// 002BFAC4: a model in the table all scenes share.
void set_model(uint32_t which) {
    if (g_mended) rr7::car_models_set(g_memory.data(), kModels);
    if (!load(kModels + 4 * which)) store(kModels + 4 * which, take(4));
}
bool has_wheels() {
    const uint32_t wheel = load(kModels + 4 * 24);
    return wheel && g_blocks[wheel];
}
// 000B7160 and 000C7188: the wheels, then the scene, whose answer isn't looked at.
void viewer_puts_in() {
    set_model(24), set_model(25);
    if (g_mended) rr7::car_viewer_create(g_memory.data(), kScene);
    create(1);
    put_in(0);
}
void viewer_lets_go() { store(kScene, 4); }  // 000C7224

void destroy_body(Cpu& c) {  // 002C2A90
    const uint32_t s = static_cast<uint32_t>(c.r[3]);
    c.r[4] = c.r[5] = 0xDEAD;  // (the volatile registers are lost)
    if (load(s + 8)) give(load(s + 8)), ++g_destroyed;
    store(s + 8, 0), store(s + 4, 0), store(s + 0xC, 0);
    for (uint32_t v = 0; v < 4; ++v) {
        if (const uint32_t list = load(s + 0x18 + 4 * v)) give(list);
        store(s + 0x18 + 4 * v, 0);
    }
    if (const uint32_t table = load(s + 0x28)) {
        for (uint32_t i = 0; i < load(table - 4) && i < 16; ++i)
            if (load(table + 8 * i)) give(load(table + 8 * i));
        give(table - 4);
    }
    store(s + 0x28, 0);
    for (uint32_t i = 0; i < 28; ++i) {
        if (const uint32_t model = load(kModels + 4 * i)) give(model);
        store(kModels + 4 * i, 0);
    }
}
void destroy(Cpu& c) {
    if (g_mended) rr7::car_scene_destroy(c, destroy_body);
    else destroy_body(c);
}
void frame_body(Cpu& c) {  // 002C2C70
    const uint32_t s = static_cast<uint32_t>(c.r[3]);
    ++g_ticks;
    if (static_cast<int32_t>(load(s)) <= 0) return;
    store(s, load(s) - 1);
    if (!load(s)) destroy(c);
}
void frame(Cpu& c) {
    c.r[3] = kScene;
    if (g_mended) rr7::car_scene_frame(c, frame_body);
    else frame_body(c);
    check(c.r[1] == kStack, "the stack pointer is as it was");
}

void start(bool mended) {
    g_mended = mended, g_spoiled = false;
    g_made = g_destroyed = g_ticks = 0;
    g_next = 0x1000;
    g_blocks.clear();
    std::fill(g_memory.begin(), g_memory.end(), uint8_t{0});
}

}  // namespace

int main() {
    Cpu c;
    c.mem = g_memory.data();
    c.r[1] = kStack;
    // As the reports have it: the next car is there before the last one is gone.
    for (int wait = 0; wait < 4; ++wait) {
        start(false);
        viewer_puts_in(), viewer_lets_go();
        for (int i = 0; i < wait; ++i) frame(c);
        viewer_puts_in();
        for (int i = 0; i < 8; ++i) frame(c);
        check(g_spoiled, "without the mend the C library's mark is written over (or this test shows nothing)");
    }
    // The game has run frames before the first car: the scene's place is known.
    start(true);
    frame(c);
    // Mended, however soon, for many cars one after another.
    for (int wait = 0; wait < 7; ++wait) {
        start(true);
        for (int car = 0; car < 40; ++car) {
            viewer_puts_in();
            check(g_made == car + 1, "every car gets a scene of its own at once");
            check(parts() == 1 && !load(kScene), "and it isn't counted down with the last one");
            viewer_lets_go();
            for (int i = 0; i < wait; ++i) frame(c);
            check(!wait || g_destroyed >= car - 4, "the last ones are destroyed in their time");
            check(g_destroyed <= car + (wait >= 4), "and not before it");
            check(wait >= 4 || has_wheels(), "the car keeps its wheels when the last one is destroyed");
        }
        for (int i = 0; i < 4; ++i) frame(c);
        check(!g_spoiled, "no mark is written over");
        check(g_destroyed == 40 && held() == 0 && !rr7::car_scenes_aside(), "everything is given back");
    }
    // One set aside is destroyed after its four frames, not sooner: the graphics chip may still draw it.
    start(true);
    viewer_puts_in(), viewer_lets_go(), frame(c), viewer_puts_in();
    check(rr7::car_scenes_aside() == 1, "it is set aside");
    frame(c), frame(c);
    check(g_destroyed == 0, "three frames after it was let go of it is still there");
    frame(c);
    check(g_destroyed == 1 && parts() == 1 && has_wheels(), "and gone after the fourth, the new one kept with its wheels");
    // A car put in where one stands that nobody let go of.
    start(true);
    viewer_puts_in(), viewer_puts_in();
    for (int i = 0; i < 5; ++i) frame(c);
    check(!g_spoiled && g_made == 2 && g_destroyed == 1 && parts() == 1 && has_wheels(), "it takes its place");
    // The menus left (000C7964 destroys at once): those set aside go too, and a countdown left over refuses nobody.
    start(true);
    viewer_puts_in(), viewer_lets_go(), viewer_puts_in(), viewer_lets_go();
    c.r[3] = kScene;
    destroy(c);
    check(c.r[1] == kStack && g_destroyed == 2 && held() == 0 && !rr7::car_scenes_aside(), "all are destroyed at once");
    check(create(8), "the race's scene is made, though the countdown wasn't over");
    for (int i = 0; i < 5; ++i) frame(c);
    check(parts() == 8 && g_destroyed == 2, "and stays");
    // The race's scene asked for twice (000C7864): the second is refused as it always was.
    check(!create(8) && parts() == 8, "a scene in use is kept");
    // A part more than there is room for.
    for (uint32_t i = 0; i < 8; ++i) put_in(i);
    put_in(3);
    c.r[3] = kScene;
    destroy(c);
    check(!g_spoiled, "a part too many writes over nothing");
    // The scene's memory given back after it was destroyed, and used for something else: nothing there is taken for a scene.
    start(true);
    frame(c), viewer_puts_in();
    c.r[3] = kScene;
    destroy(c);
    for (uint32_t i = 0; i < 0x30; i += 4) store(kScene + i, 0x00010001);
    set_model(3);
    check(load(kScene) == 0x00010001 && load(kScene + 0x2C) == 0x00010001 && !rr7::car_scenes_aside(), "memory that is a scene no more is let be");
    // Hundreds of cars, each after another wait, with the menus left and entered again now and then: nothing kept.
    start(true);
    g_next = 0x20000;
    uint32_t seed = 7;
    for (int car = 0; car < 500; ++car) {
        viewer_puts_in();
        check(parts() == 1 && has_wheels(), "each of hundreds of cars is there, with its wheels");
        seed = seed * 1103515245u + 12345u;
        const uint32_t wait = seed >> 16 & 7;
        if ((seed >> 20 & 15) == 0) {
            c.r[3] = kScene;
            destroy(c);
        } else {
            viewer_lets_go();
        }
        for (uint32_t i = 0; i < wait; ++i) frame(c);
        check(rr7::car_scenes_aside() <= 4 || wait == 0, "no more are aside than the last frames'");
    }
    for (int i = 0; i < 4; ++i) frame(c);
    check(!g_spoiled && g_destroyed == 500 && held() == 0 && !rr7::car_scenes_aside(), "and all are given back");
    std::puts("car scene: ok");
}
