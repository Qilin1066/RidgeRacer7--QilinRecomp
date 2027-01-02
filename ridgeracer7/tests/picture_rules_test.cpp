// Rules behind the picture, without a GPU or the game: where a program keeps its cameras' 16:9 and depth limit
// (camera_constants.hpp), the render resolution and width a GPU takes, the pixels a depth surface is made larger and smaller
// by, the camera's movement (camera_motion.hpp), the HUD's groups (hud_groups.hpp), and what is remembered of a
// graphics driver that stopped (graphics_care.hpp); and how far the log reads around a spoiled heap mark (heap_guard.hpp). With a program's file (an ELF of the
// player's own) as the argument: where its cameras' constants are.
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "banner.hpp"
#include "blit_down.hpp"
#include "camera_constants.hpp"
#include "camera_motion.hpp"
#include "camera_width.hpp"
#include "elf.hpp"
#include "graphics_care.hpp"
#include "heap_guard.hpp"
#include "interpolation_cadence.hpp"
#include "hud_groups.hpp"
#include "left_out.hpp"
#include "picture_memory.hpp"
#include "picture_schedule.hpp"
#include "render_formats.hpp"
#include "renderer_pipelines.hpp"
#include "spare_memory.hpp"

namespace {
int g_failures = 0;
void check(bool right, const char* what) {
    if (!right) std::printf("FAIL: %s\n", what), ++g_failures;
}

// A table of constants of eight bytes each, as the compiler lays them out: the number, then zeros.
std::vector<uint8_t> table(std::initializer_list<float> numbers) {
    std::vector<uint8_t> bytes;
    for (const float f : numbers) {
        const auto w = std::bit_cast<uint32_t>(f);
        for (const int shift : {24, 16, 8, 0}) bytes.push_back(static_cast<uint8_t>(w >> shift));
        bytes.resize(bytes.size() + 4);
    }
    return bytes;
}
std::vector<uint8_t> joined(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> all;
    for (const auto& p : parts) all.insert(all.end(), p.begin(), p.end()), all.resize(all.size() + 256);
    return all;
}

void cameras() {
    constexpr float k16By9 = 16.0f / 9.0f, k32By9 = 32.0f / 9.0f;
    // The race's, a view's defaults, and two others that hold 16:9 (one of them beside 10,000 too).
    const auto race = table({1000.0f, 10000.0f, 1000.0f / 216.0f, 2.7222223f, k16By9, k32By9, 96.0f});
    const auto defaults = table({1.0f, std::bit_cast<float>(0x3F567744u), k16By9, 0.3f, 10000.0f, -1.0f});
    const auto mirror = table({1000.0f, 10000.0f, 1000.0f / 216.0f, 2.7222223f, k16By9, 180.0f, 45.0f, 0.3f});
    const auto other = table({4.0f / 3.0f, k16By9, 0.5f, -0.5f});
    const auto look = [](uint32_t at, const std::vector<uint8_t>& bytes) {
        const std::array<rr7::ProgramPart, 1> parts{rr7::ProgramPart{at, bytes}};
        return rr7::find_camera_constants(parts);
    };
    const auto found = look(0x4a0000, joined({other, race, defaults, mirror}));
    const auto race_at = static_cast<uint32_t>(0x4a0000 + other.size() + 256), defaults_at = static_cast<uint32_t>(race_at + race.size() + 256);
    check(found.known && found.aspects[0] == race_at + 4 * 8 && found.aspects[1] == defaults_at + 2 * 8, "the cameras' 16:9 is found wherever a build has it");
    check(found.distances[0] == race_at + 8 && found.distances[1] == defaults_at + 4 * 8, "and the depth limits beside them");
    check(found.candidates.size() == 4, "each place that holds 16:9 is named");
    check(!look(0x4a0000, joined({race, mirror, other})).known, "a program without a view's defaults isn't known");
    check(!look(0x4a0000, joined({race, defaults, race})).known, "nor one with two that could be the race's");
    check(!look(0x4a0000, {}).known && !look(0, {0x3f}).known, "nor one with nothing in it");
}

void sizes() {
    const auto is = [](rr7::PictureSize p, uint32_t scale, float wide) { return p.scale == scale && p.wide == wide; };
    check(is(rr7::fitting_picture(2, 4.0f / 3.0f, 16384), 2, 4.0f / 3.0f), "2x at 21:9 is as asked");
    check(is(rr7::fitting_picture(4, 2.0f, 16384), 4, 2.0f), "4x at 32:9 just fits images of 16,384");
    check(is(rr7::fitting_picture(4, 2.0f, 8192), 2, 2.0f), "what doesn't fit is made as large as does, the width kept");
    check(is(rr7::fitting_picture(4, 1.0f, 4096), 2, 1.0f), "at 16:9 too");
    check(is(rr7::fitting_picture(2, 4.0f, 4096), 2, 1.0f), "a width no image takes is given up");
    check(is(rr7::fitting_picture(1, 1.0f, 4096), 1, 1.0f), "nothing asked, nothing changed");
}

void memory() {
    constexpr uint64_t kMb = 1 << 20;
    const auto fits = [&](uint32_t asked, uint64_t may, uint64_t used, uint64_t held, bool first, float wide = 1.0f, rr7::PictureExtras extras = {}) {
        return rr7::scale_that_fits(asked, wide, extras, held, {may * kMb, used * kMb, true}, first);
    };
    check(fits(4, 11000, 0, 0, true) == 4, "a card with 12 GB draws 4x");
    check(fits(4, 1500, 0, 0, true) < 4 && fits(4, 1500, 0, 0, true) > 1, "one with 2 GB draws less, but more than 1x");
    check(fits(4, 100, 0, 0, true) == 1 && fits(4, 0, 0, 0, true) == 1, "without memory for anything it is 1x");
    check(fits(1, 0, 0, 0, true) == 1, "which is never refused");
    check(fits(4, 6000, 5900, 0, false) == 1, "what else is in use counts");
    check(fits(2, 2000, 1900, rr7::picture_bytes(4, 1.0f, {}), false) == 2, "but not the picture there is now, which goes");
    for (const uint64_t may : {1000u, 2000u, 3000u, 4000u, 6000u}) {
        check(fits(4, may, 0, 0, true, 2.0f) <= fits(4, may, 0, 0, true), "a wider picture never fits where a narrower doesn't");
        check(fits(4, may, 0, 0, true, 1.0f, {true, true}) <= fits(4, may, 0, 0, true, 1.0f, {true, false}) &&
                  fits(4, may, 0, 0, true, 1.0f, {true, false}) <= fits(4, may, 0, 0, true), "nor one with FSR 3 where one without doesn't");
        check(fits(4, may, 0, 0, true, 1.0f, {false, false, 2}) <= fits(4, may, 0, 0, true, 1.0f, {false, false, 1}) &&
                  fits(4, may, 0, 0, true, 1.0f, {false, false, 1}) <= fits(4, may, 0, 0, true), "nor one with pictures between the game's");
    }
}

void memory_kinds() {
    constexpr uint64_t kMb = 1 << 20;
    using Heaps = std::vector<rr7::MemoryHeap>;
    // A chip in the processor, whose system calls 512 MB the device's and the rest the computer's: what is drawn there today is.
    const Heaps chip{{512 * kMb, 460 * kMb, 400 * kMb, true}, {15000 * kMb, 14000 * kMb, 300 * kMb, false}};
    const rr7::GraphicsMemory shared = rr7::graphics_memory_of(chip, true);
    check(shared.told && shared.may == 14460 * kMb && shared.used == 700 * kMb, "a chip in the processor has all of the computer's memory");
    check(rr7::scale_that_fits(4, 1.0f, {}, 0, shared, true) == 4, "and draws what fits in it");
    // A card's pictures belong in its own memory, however much the computer has.
    const Heaps card{{32000 * kMb, 31000 * kMb, 0, false}, {2048 * kMb, 1600 * kMb, 100 * kMb, true}, {256 * kMb, 256 * kMb, 0, true}};
    const rr7::GraphicsMemory own = rr7::graphics_memory_of(card, false);
    check(own.told && own.may == 1600 * kMb && own.used == 100 * kMb, "a card has its own memory alone");
    // Not told how much of it: a part is left for the others.
    const rr7::GraphicsMemory guessed = rr7::graphics_memory_of(Heaps{{8000 * kMb, 0, 0, true}}, true);
    check(!guessed.told && guessed.may == 6000 * kMb, "a driver that tells nothing is taken to share");
    check(rr7::graphics_memory_of(Heaps{}, true).may == UINT64_MAX, "without any told, nothing is refused");
}

void camera_widths() {
    constexpr float k16By9 = 16.0f / 9.0f;
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
    check(near(rr7::camera_aspect(k16By9, 1920, 1080, 2.0f), 2 * k16By9), "the whole screen's camera is made wider");
    check(near(rr7::camera_aspect(2 * k16By9, 1920, 1080, 4.0f / 3.0f), k16By9 * 4 / 3), "and another width again");
    check(near(rr7::camera_aspect(2 * k16By9, 1920, 1080, 1.0f), k16By9), "and the game's own");
    check(near(rr7::camera_aspect(2 * k16By9, 1920, 540, 2.0f), 4 * k16By9), "one of two players' is as much wider");
    check(rr7::camera_aspect(1.0f, 1920, 1080, 2.0f) == 1.0f && rr7::camera_aspect(1.0f, 256, 256, 2.0f) == 1.0f, "a reflection's side stays square");
    check(rr7::camera_aspect(4.0f, 512, 128, 2.0f) == 4.0f, "and the mirror its shape");
    const float now = rr7::camera_aspect(k16By9, 1920, 1080, 2.0f);
    check(rr7::camera_aspect(now, 1920, 1080, 2.0f) == now, "one already so isn't touched");
}

void depth_rows() {
    // Made larger and smaller again, each pixel is itself: by 2 to 4, and by those and a third or twice wider.
    for (const uint32_t width : {2u, 640u, 1920u})
        for (const uint32_t large : {width * 2, width * 3, width * 4, width * 4 / 3, width * 8 / 3, width * 16 / 3, width * 8, width * 39 / 32}) {
            if (large < width) continue;
            std::vector<uint32_t> row(width), up(large), down(width);
            for (uint32_t x = 0; x < width; ++x) row[x] = x * 0x9e3779b1u;
            rr7::resample_row(row.data(), width, up.data(), large), rr7::resample_row(up.data(), large, down.data(), width);
            check(row == down, "a row of depths made larger, then smaller, is the same");
        }
    check(rr7::nearest_texel(0, 4, 2) == 0 && rr7::nearest_texel(1, 4, 2) == 0 && rr7::nearest_texel(3, 4, 2) == 1 && rr7::nearest_texel(1, 2, 8) == 6,
          "the texel a centre falls in");
    std::array<uint8_t, 4> part{9, 9, 9, 9};
    const std::array<uint8_t, 8> from{0, 1, 2, 3, 4, 5, 6, 7};
    rr7::resample_row(from.data(), 8, part.data(), 4, 1, 3);
    check(part == std::array<uint8_t, 4>{9, 3, 5, 9}, "only the pixels asked for");
}

void care() {
    const rr7::GraphicsCare c{0x5143, 0x44050001u, 0x8032002du, 2};
    check(rr7::care_from_text(rr7::to_text(c)) == c, "a card and its driver, written and read");
    for (const char* bad : {"", "# only a comment", "1 2 3", "1 2 3 0\n", "1 2 3 9\n", "a b c d\n", "99999999999 1 1 1\n"})
        check(!rr7::care_from_text(bad), "a damaged file is nothing");
    check(rr7::scale_after_shortage(4) == 2 && rr7::scale_after_shortage(3) == 1 && rr7::scale_after_shortage(2) == 1 && rr7::scale_after_shortage(1) == 1, "half the size after the memory ran out");
    check(rr7::next_care(0, 1) == 1 && rr7::next_care(1, 2) == 2 && rr7::next_care(2, 1) == 2 && rr7::next_care(0, 0) == 0, "a step more careful with each loss, never less");
    unsigned tried = 0, level = 0;
    for (size_t losses = 1; losses < rr7::kLossesTooMany; ++losses) level = rr7::next_care(level, losses), tried += level == 2;
    check(tried == 2, "the most careful way is tried twice before the game gives up");
    const auto less = rr7::less_careful(c);
    check(less && less->level == 1 && less->device == c.device && !rr7::less_careful(*less), "held for long enough, a step less careful a start, then as usual: never for good");
}

void banner() {
    rr7::Banner b;
    check(!b.any(0), "nothing said, nothing shown");
    b.say("the save wasn't written", 1000, 20'000), b.pause("paused");
    check(b.note(5000) == "the save wasn't written" && std::string(b.paused()) == "paused", "a pause beside another word, which stays");
    b.pause("");
    check(b.note(5000) == "the save wasn't written" && !*b.paused() && b.any(5000) && !b.any(21'000), "the game goes on: the word is there for its time");
    b.say("the settings were damaged", 1000, 20'000), b.say("sound off", 1000, 3000), b.say("sound on", 2000, 3000);
    check(b.note(3000) == "the save wasn't written\nthe settings were damaged\nsound on", "two things to know beside each other, and the last answer alone");
    b.say("sound on", 3000, 3000);
    check(b.note(4000) == "the save wasn't written\nthe settings were damaged\nsound on" && b.note(10'000) == "the save wasn't written\nthe settings were damaged", "the same words once, and each for its time");
    check(b.said().size() == 4 && b.said().back() == "sound on", "what was said can be read again");
    b.pause("paused");
    check(b.any(uint64_t{1} << 50), "a pause is said for as long as it lasts");
    rr7::Banner over;
    over.say("it stands still", 1000, 600'000), over.say("the save wasn't written", 2000, 20'000), over.unsay("it stands still");
    check(over.note(5000) == "the save wasn't written", "a word that is over takes no other with it");
    over.unsay("the save wasn't written");
    check(!over.any(7000), "and goes itself");
}

// The camera's movement from a still thing's matrices: a point of the road seen by the camera of one frame and of the next.
void camera_moves() {
    using rr7::Matrix4;
    const auto lens = [](double wide) { return Matrix4{1.5 / wide, 0, 0, 0, 0, 1.5 * 16 / 9, 0, 0, 0, 0, 1.0001, -0.5, 0, 0, 1, 0}; };
    const auto camera = [](double x, double z, double turn) {
        const double c = std::cos(turn), s = std::sin(turn);
        return Matrix4{c, 0, -s, -(c * x - s * z), 0, 1, 0, -1.2, s, 0, c, -(s * x + c * z), 0, 0, 0, 1};
    };
    const auto columns = [](const Matrix4& m) {
        std::array<float, 16> out{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t c = 0; c < 4; ++c) out[4 * c + r] = static_cast<float>(m[4 * r + c]);
        return out;
    };
    // As the renderer has a picture: y down, the depth 0 to 1.
    const rr7::ClipToPicture to{1, -1, 0, 0, 1, 0, 1920, 1080, 0, 1};
    const Matrix4 view_before = camera(0, 0, 0), view_now = camera(0.3, 1.5, 0.02);  // (1.5 m a frame: 320 km/h)
    const auto see = [&](const Matrix4& view, const std::array<double, 4>& p) {
        const Matrix4 all = rr7::times(to.matrix(), rr7::times(lens(1), view));
        std::array<double, 4> q{};
        for (size_t r = 0; r < 4; ++r)
            for (size_t k = 0; k < 4; ++k) q[r] += all[4 * r + k] * p[k];
        return std::array<double, 3>{q[0] / q[3], q[1] / q[3], q[2] / q[3]};
    };
    bool right = true, gave = true;
    double least = 1e9;
    for (const double place : {0.0, 40.0, 900.0}) {
        const Matrix4 world{1, 0, 0, place, 0, 1, 0, 0, 0, 0, 1, 2 * place, 0, 0, 0, 1};
        const auto before = columns(rr7::times(lens(1), rr7::times(view_before, world))), now = columns(rr7::times(lens(1), rr7::times(view_now, world)));
        std::array<float, 16> rows{};
        gave = gave && rr7::camera_rows(before.data(), now.data(), to, rows);
        for (const auto& p : {std::array{-3.0, 0.0, 12.0, 1.0}, std::array{4.0, 0.0, 30.0, 1.0}, std::array{-30.0, 20.0, 200.0, 1.0}}) {
            const auto was = see(view_before, p), is = see(view_now, p);
            const auto told = rr7::moved_to(rows, is[0], is[1], is[2]);
            right = right && std::hypot(told[0] - was[0], told[1] - was[1]) < 0.5;
            least = std::min(least, std::hypot(is[0] - was[0], is[1] - was[1]));
        }
        check(!rr7::camera_cut(rows, 1920, 1080), "a fast car's camera is no cut");
    }
    check(gave && right, "any still thing's matrices tell where each pixel of the still world was");
    check(least > 5, "(and they were elsewhere)");
    const auto a = columns(rr7::times(lens(1), view_before)), b = columns(rr7::times(lens(1), camera(50, -20, 2.5)));
    std::array<float, 16> rows{};
    check(rr7::camera_rows(a.data(), b.data(), to, rows) && rr7::camera_cut(rows, 1920, 1080), "another camera's view is a cut");
    const std::array<float, 16> none{};
    check(!rr7::camera_rows(a.data(), none.data(), to, rows), "no matrix, no movement");
}

// Which surfaces FSR 3 may take for the race's scene.
void scenes() {
    check(rr7::may_be_scene(1920, 1080, 1920, 1080) && rr7::may_be_scene(1280, 720, 1920, 1080) && rr7::may_be_scene(1920, 1080, 0, 0), "a picture of the screen's size may be the scene");
    check(!rr7::may_be_scene(512, 512, 1920, 1080) && !rr7::may_be_scene(512, 128, 1920, 1080) && !rr7::may_be_scene(256, 256, 1280, 720), "the shadows, the mirror and the reflections never are");
}

// The race's HUD in a wide picture: the course map at the left, and the banner that comes to touch it.
void hud_groups() {
    rr7::HudGroups hud;
    const rr7::HudRect map_low{-0.9f, -0.6f, -0.8f, -0.5f}, map_high{-0.8f, -0.5f, -0.6f, -0.3f}, banner{-0.55f, 0.55f, -0.35f, -0.1f}, rank{0.6f, 0.9f, -0.9f, -0.7f};
    const auto frame = [&](bool warned, float map_moved = 0) {
        rr7::HudRect a = map_low, b = map_high;
        a.x0 += map_moved, a.x1 += map_moved, b.x0 += map_moved, b.x1 += map_moved;
        hud.now = {a, b, rank};
        if (warned) hud.now.push_back(banner);
        hud.turn();
    };
    const auto across = [&](const rr7::HudRect& r) {
        int x = 9, y = 9;
        hud.side(r, x, y);
        return x;
    };
    for (int i = 0; i < 100; ++i) frame(false);
    check(across(map_low) == -1 && across(map_high) == -1 && across(rank) == 1, "the parts at the sides go to the sides");
    bool stayed = true;
    for (int i = 0; i < 100; ++i) frame(true), stayed = stayed && across(map_low) == -1 && across(map_high) == -1 && across(banner) == 0 && across(rank) == 1;
    check(stayed, "the course map stays at its side while \"WRONG WAY\" touches it, and the banner is in the middle");
    for (int i = 0; i < 100; ++i) frame(false);
    check(across(map_low) == -1, "and after it");
    // The pause's menu over it, as the renderer asks: its title, drawn in the map's place after the shade, stays in the middle.
    hud.drew(), hud.shade();
    check(hud.over(), "what comes after a shade over the race is a menu's");
    hud.now = {map_low, map_high, rank}, hud.turn();
    check(!hud.over() && across(map_low) == -1, "until the next frame, whose HUD is at its sides");
    hud.shade(), hud.drew();
    check(!hud.over(), "a shade with nothing under it is a menu's own backdrop, or a fade");
    hud.begin();
    check(!hud.on_backdrop(0), "no backdrop yet");
    hud.backdrop(0xc0000000);
    check(hud.on_backdrop(0xc0000000) && !hud.on_backdrop(0xc0880000), "a menu's car ends where the backdrop under it does; another surface's 3D doesn't");
    for (int i = 0; i < 3; ++i) frame(false, 0.6f);
    check(!hud.on_backdrop(0xc0000000), "nor a later frame's");
    check(across({-0.3f, 0.0f, -0.8f, -0.5f}) == 0, "what goes to the middle is the middle's again");
    // A split screen's passes, as the game draws them: one large triangle, or a quad, over one player's half.
    const rr7::HudRect triangle{-1.0f, 3.0f, -1.0f, 3.0f}, quad{-1.0f, 1.0f, -1.0f, 1.0f};
    const rr7::HudWindow upper{0, 0, 1920, 540}, lower{0, 540, 1920, 1080}, whole{0, 0, 1920, 1080}, left{0, 0, 960, 540};
    check(rr7::split_pass(upper, 1920, 1080, triangle, 3, false) && rr7::split_pass(lower, 1920, 1080, triangle, 3, true) && rr7::split_pass(lower, 1920, 1080, quad, 4, false) &&
              rr7::split_pass({0, 64, 256, 128}, 256, 128, triangle, 3, false),
          "a pass over one player's half reaches from side to side");
    check(!rr7::split_pass(whole, 1920, 1080, triangle, 3, false) && !rr7::split_pass(left, 1920, 1080, quad, 4, false) && !rr7::split_pass(upper, 1920, 1080, quad, 3, false) &&
              !rr7::split_pass(lower, 1920, 1080, {-0.25f, 0.25f, 0.4f, 0.8f}, 4, false) && !rr7::split_pass(upper, 1920, 1080, quad, 0, false) &&
              !rr7::split_pass(upper, 1920, 1080, quad, 4, true),
          "and nothing else is one: the whole picture's, a quarter's, a triangle over part of it, the mirror, a mesh, a picture from the game's files");

    // The nitrous' streaks, the screen drawn again by a mesh past its edges, go over all of a wider picture (issue 57).
    check(rr7::screen_again(true, {-1.37f, 1.37f, -1.43f, 1.31f}) && rr7::screen_again(true, quad) && !rr7::screen_again(true, {-1.0f, 0.5f, -1.0f, 1.0f}) &&
              !rr7::screen_again(true, {-1.0f, 1.0f, -0.9f, 1.0f}) && !rr7::screen_again(false, quad),
          "the screen drawn again over all of the picture, a part of it, and a file's picture");

    // The pause's shade and the introduction's bands, from side to side; and what only looks like one.
    check(rr7::side_to_side({-1.015f, 1.015f, -1, 1}, 4, 1920) && rr7::side_to_side({-1.0f, 0.9995f, 0.6f, 1}, 4, 1920), "a shade and a band reach from side to side");
    check(!rr7::side_to_side({-1, 0.99f, -1, 1}, 4, 1920) && !rr7::side_to_side({-0.9f, 1, -1, 1}, 4, 1920) && !rr7::side_to_side({-1, 1, -1, 1}, 3, 1920), "a panel, and a triangle, don't");
    check(rr7::top_to_bottom({-1, 1, -1, 1}, 1080) && !rr7::top_to_bottom({-1, 1, 0.5f, 1}, 1080), "the shade is as high as the picture, a band isn't");
    std::vector<uint8_t> band(16 * 8 * 4);
    for (size_t i = 0; i < band.size(); ++i) band[i] = static_cast<uint8_t>(i / 64 * 20 + (i / 4 % 16 == 15 ? 90 : 0) + i / 4 % 16 * 4);
    check(rr7::smooth_along_rows(band.data(), 16, 8, 0, 0.9f, 0, 1), "a band that passes from one colour to another can be made wider, whatever lies beside what it shows");
    check(!rr7::smooth_along_rows(band.data(), 16, 8, 0, 1, 0, 1) && !rr7::smooth_along_rows(band.data(), 16, 8, 0, 3, 0, 1) && !rr7::smooth_along_rows(band.data(), 0, 0, 0, 1, 0, 1),
          "a picture isn't, nor is a texture said again and again");

    // The split screen's HUD, a player's half drawn by a quad as the frame before left it, each half in turn: that quad is a pass and
    // none of the HUD, whose parts then stay at their sides in every frame.
    rr7::HudGroups both;
    const rr7::HudRect parts[] = {{-0.9f, -0.5f, -0.95f, -0.6f}, {-0.9f, -0.45f, -0.3f, 0.2f}, {-0.9f, -0.5f, 0.5f, 0.9f}, {0.45f, 1.0f, -0.95f, -0.05f}, {0.45f, 1.0f, 0.0f, 0.9f}};
    bool sides = true;
    for (int i = 0; i < 90; ++i) {
        for (const rr7::HudRect& p : parts) {
            int x = 9, y = 9;
            both.side(p, x, y);
            sides = sides && (i == 0 || x == (p.x0 < 0 ? -1 : 1));
            both.now.push_back(p);
        }
        both.turn();
    }
    check(sides, "both players' parts are at the sides of the picture, in every frame");
}

// A picture the game copied off the screen, told from one of its files.
void screen_copies() {
    std::vector<uint8_t> memory(1 << 20);
    for (size_t i = 0; i < memory.size(); ++i) memory[i] = static_cast<uint8_t>(i * 7 + (i >> 9));
    rr7::ScreenCopies copies;
    // The game's two strips of a half: 1,024 pixels across and what is left, from a screen of 1,792 by 128 (pitch 8,192) at 0x1000.
    const auto off_screen = [](uint32_t across, uint32_t down, uint32_t bytes, uint32_t rows) {
        return rr7::strip_of_screen(0x1000 + down * 8192 + across, 8192, bytes, rows, 0x1000, 8192, 7168, 128);
    };
    const rr7::ScreenCopies::Picture half{0x10000, 7168, 7168, 64}, other{0x90000, 7168, 7168, 64}, left{0x10000, 7168, 4096, 64}, right{0x11000, 7168, 3072, 64};
    const auto copy_half = [&](uint32_t down, float wide) {
        copies.copied(memory.data(), left, off_screen(0, down, 4096, 64).value(), wide), copies.copied(memory.data(), right, off_screen(4096, down, 3072, 64).value(), wide);
    };
    check(!copies.holds(memory.data(), half, 1.0f), "a picture nobody saw copied is the game's own");
    copies.copied(memory.data(), left, off_screen(0, 0, 4096, 64).value(), 1.5f);
    check(!copies.holds(memory.data(), half, 1.5f) && !copies.holds(memory.data(), left, 1.5f), "one strip isn't yet the screen's width");
    copies.copied(memory.data(), right, off_screen(4096, 0, 3072, 64).value(), 1.5f);
    check(copies.holds(memory.data(), half, 1.5f) && !copies.holds(memory.data(), other, 1.5f) && !copies.holds(memory.data(), left, 1.5f),
          "one copied off the screen in two strips is the screen's, and no other");
    check(!copies.holds(memory.data(), half, 1.0f) && !copies.holds(memory.data(), half, 2.0f), "but not on a screen of another width than it was taken from");
    std::fill_n(memory.begin() + 0x10000, 64 * 7168, uint8_t{0x55});
    check(!copies.holds(memory.data(), half, 1.5f), "nor once the game has loaded another there");
    copy_half(64, 1.5f);
    check(copies.holds(memory.data(), half, 1.5f), "the other player's half the same");
    copies.forget({0x10000 + 63 * 7168, 1024, 1024, 4});
    check(!copies.holds(memory.data(), half, 1.5f), "nor once something else was copied over its end");
    copies.copied(memory.data(), left, off_screen(0, 0, 4096, 64).value(), 1.5f), copies.copied(memory.data(), right, off_screen(4096, 64, 3072, 64).value(), 1.5f);
    check(!copies.holds(memory.data(), half, 1.5f), "nor of two strips from different rows");
    for (uint32_t i = 0; i < 20; ++i) copies.copied(memory.data(), other, off_screen(0, 0, 7168, 64).value(), 1.5f), copy_half(i % 2 * 64, 1.5f);
    check(copies.holds(memory.data(), half, 1.5f) && copies.holds(memory.data(), other, 1.5f), "two of them in turn are both kept");
    check(!off_screen(0, 65, 7168, 64) && !off_screen(4096, 0, 4096, 64) && !rr7::strip_of_screen(0x800, 8192, 7168, 64, 0x1000, 8192, 7168, 128) &&
              !rr7::strip_of_screen(0x1000, 7168, 7168, 64, 0x1000, 8192, 7168, 128),
          "and what runs past the screen's rows, or is from somewhere else, is none of it");
    const auto of_half = [&](uint32_t down, uint32_t rows) { return rr7::strip_of_half(off_screen(4096, down, 3072, rows).value(), rows, 0x1000, 8192, 128); };
    check(of_half(0, 64) && of_half(64, 64), "a strip of either player's half is one");
    check(!of_half(0, 128) && !of_half(32, 64) && !of_half(0, 32) && !of_half(64, 32), "and of the whole screen, or of other rows, none");
}
// The log's words around a spoiled mark never leave the 64 KB page the mark is in.
void mark_words() {
    const auto is = [](uint32_t at, uint32_t from, uint32_t count) {
        const rr7::MarkWords w = rr7::words_around(at);
        return w.from == from && w.count == count;
    };
    check(is(0x10020100, 0x100200e0, 24), "32 bytes before a mark and 64 from it");
    check(is(0x10020008, 0x10020000, 18) && is(0x10020000, 0x10020000, 16), "none of the page before");
    check(is(0x1002fff8, 0x1002ffd8, 10) && is(0xfffffff8, 0xffffffd8, 10), "none of the page after");
}
// A picture made smaller is never so by more than half at a time; at 2x it is one blit, as ever.
void halves() {
    check(rr7::half_steps(2560, 1440, 1280, 720).count == 0 && rr7::half_steps(1280, 720, 1280, 720).count == 0, "twice the size at once");
    for (const uint32_t k : {3u, 4u, 5u, 8u}) {
        const rr7::HalfSteps s = rr7::half_steps(1280 * k * 4 / 3, 720 * k, 1280, 720);
        uint32_t w = 1280 * k * 4 / 3, h = 720 * k;
        bool right = s.count > 0;
        for (uint32_t i = 0; i < s.count; ++i) right = right && 2 * s.size[i][0] >= w && 2 * s.size[i][1] >= h, w = s.size[i][0], h = s.size[i][1];
        check(right && 2 * 1280 >= w && 2 * 720 >= h, "larger ones by halves");
    }
}
// The pieces of a button's frame, which end and begin between the middles of two of the game's pixels, meet at any resolution.
void seams() {
    const auto quad = [](float x0, float x1, float y0, float y1) { return rr7::HudRect{x0 / 960 - 1, x1 / 960 - 1, y0 / 540 - 1, y1 / 540 - 1}; };
    const auto px = [](float ndc) { return (ndc + 1) * 960; };
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-2f; };
    rr7::HudSeams s;
    const auto met = [&](const rr7::HudRect& r) { return s.met(r, 1920, 1080); };
    const rr7::HudRect left = quad(664.0f, 709.0f, 432, 516), middle = quad(709.35f, 1211.0f, 432, 516);
    const rr7::HudRect first = met(left), second = met(middle);
    check(first.x0 == left.x0 && first.x1 == left.x1 && second.x0 == left.x1 && second.x1 == middle.x1 && second.y0 == middle.y0, "two pieces that no pixel's middle parts meet");
    check(near(px(met(quad(1210.8f, 1256, 432, 516)).x0), 1211), "and two that lie over each other by as little");
    check(near(px(met(quad(1256.6f, 1300, 432, 516)).x0), 1256.6f), "a gap the game itself shows stays");
    check(near(px(met(quad(709.35f, 900, 470, 480)).x0), 709.35f), "what doesn't stand in one row with it stays");
    const rr7::HudRect under = quad(664, 709, 516.3f, 560);
    check(near((met(under).y0 + 1) * 540, 516), "one under another too");
    s.begin();
    check(met(middle).x0 == middle.x0, "another frame's pieces are forgotten");
    // By the viewport, as it is drawn: in the picture's own shape, and narrowed into the middle of a wider one.
    for (const float narrowed : {1.0f, 4.0f / 3}) {
        const rr7::EdgeFit fit = rr7::HudSeams::fit(middle, second, narrowed);
        const auto shown = [&](float ndc) { return fit.move_x + (1 + ndc / narrowed) / 2 * fit.scale_x; };
        check(fit.scale_y == 1 && fit.move_y == 0 && std::fabs(shown(middle.x0) - (1 + second.x0 / narrowed) / 2) < 1e-5f && std::fabs(shown(middle.x1) - (1 + second.x1 / narrowed) / 2) < 1e-5f,
              "the viewport puts the piece where it is to lie");
    }
}
// A film's picture, three quarters of a pixel to the right and up, reaches the screen's edges; what isn't a whole picture stays.
void whole_pictures() {
    const float x = 0.75f / 960, y = 0.75f / 540;
    const rr7::HudRect film{-1 + x, 1 + x, -1 - y, 1 - y};
    const rr7::EdgeFit fit = rr7::whole_picture_fit(film, 4, 1920, 1080);
    const auto at = [](float ndc, float scale, float move, float size) { return move * size + (1 + ndc) / 2 * size * scale; };
    check(fit.any() && std::fabs(at(film.x0, fit.scale_x, fit.move_x, 1920)) < 1e-2f && std::fabs(at(film.x1, fit.scale_x, fit.move_x, 1920) - 1920.75f) < 1e-2f &&
              std::fabs(at(film.y0, fit.scale_y, fit.move_y, 1080) + 0.75f) < 1e-2f && std::fabs(at(film.y1, fit.scale_y, fit.move_y, 1080) - 1080) < 1e-2f,
          "a film reaches the screen's edges");
    const rr7::HudRect backdrop{-1.0148f, 1.0148f, -1.02f, 1 - y};
    const rr7::EdgeFit down = rr7::whole_picture_fit(backdrop, 4, 1920, 1080);
    check(down.scale_x == 1 && down.move_x == 0 && std::fabs(at(backdrop.y0, down.scale_y, down.move_y, 1080) + 10.8f) < 1e-2f &&
              std::fabs(at(backdrop.y1, down.scale_y, down.move_y, 1080) - 1080) < 1e-2f,
          "a backdrop larger than the picture, but short of its bottom edge, reaches that");
    check(!rr7::whole_picture_fit({-1, 1, -1, 1}, 4, 1920, 1080).any() && !rr7::whole_picture_fit({-1.2f, 1.2f, -1.2f, 1.2f}, 4, 1920, 1080).any() &&
              !rr7::whole_picture_fit({-1 + x, 0.4f, -1 - y, 1 - y}, 4, 1920, 1080).any() && !rr7::whole_picture_fit({-1 + x, 1 + x, 0.5f, 1 - y}, 4, 1920, 1080).any() &&
              !rr7::whole_picture_fit({-1 + 3 * x, 1 + x, -1, 1}, 4, 1920, 1080).any() && !rr7::whole_picture_fit(film, 3, 1920, 1080).any(),
          "a whole picture that fits already, a part of one, and a triangle stay as they are");
}
// What is given back first where the graphics memory is short.
void short_memory() {
    const std::array<rr7::UnusedTexture, 3> unused{rr7::UnusedTexture{900, 100}, {800, 50}, {700, 1000}};
    check(rr7::textures_to_let_go(unused, 0, 0) == 0 && rr7::textures_to_let_go(unused, 2, 0) == 2 && rr7::textures_to_let_go(unused, 0, 120) == 2 && rr7::textures_to_let_go(unused, 1, 5000) == 3,
          "textures long unused, by their number and by their bytes");
    rr7::GraphicsMemory card{};
    card.may = uint64_t{8} << 30;
    check(rr7::most_texture_bytes(card, false) == uint64_t{4} << 30, "half of a card's memory for textures");
    card.may = uint64_t{100} << 20;
    check(rr7::most_texture_bytes(card, false) == uint64_t{256} << 20, "and no less than 256 MB");
    check(rr7::most_texture_bytes(card, true) == uint64_t{1} << 30, "decoded ones, up to eight times as large, have 1 GB");
    using enum rr7::MemoryStep;
    check(rr7::memory_step(0, true) == none && rr7::memory_step(1, true) == textures && rr7::memory_step(4, true) == textures && rr7::memory_step(5, true) == smaller &&
              rr7::memory_step(5, false) == say && rr7::memory_step(6, false) == none, "textures first, then the picture's size, or said once");
    // The pictures kept for the window, at a display's rates, changing from one to another, with the game's frames early and late: none is
    // made where one is that is shown or still to be.
    {
        using Cadence = rr7::InterpolationCadence;
        using Clock = std::chrono::steady_clock;
        check(Cadence::pictures(60) == 3 && Cadence::pictures(75) == 6 && Cadence::pictures(90) == 7 && Cadence::pictures(119.88) == 6 && Cadence::pictures(144) == 11 && Cadence::pictures(165) == 12 &&
                  Cadence::pictures(240) == 12 && Cadence::pictures(360) == 12, "as many pictures as three flips show, or four and one that isn't shown");
        const auto at = [](double flips) { return Clock::time_point{} + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(flips * 16.683)); };
        std::array<uint64_t, Cadence::kMostPictures> made{};
        Cadence cadence;
        Cadence::Kept keeps;
        rr7::PictureSchedule<size_t> schedule;
        rr7::FlipPeriod flips;
        double turn = 0;
        size_t shown = 99, highest = 0;
        bool over = false, more = false;
        uint64_t flip = 0, made_in_all = 0;
        for (const double hz : {144.0, 165.0, 240.0, 120.0, 240.0, 60.0, 240.0, 75.0, 144.0, 90.0, 240.0, 144.0, 100.0, 175.0, 180.0, 230.0, 155.0}) {
            for (uint32_t n = 0; n < 200; ++n) {
                ++flip, highest = n < 8 ? 0 : highest;
                // (A flip up to a fifth of a frame early or late; its pictures are made from a quarter of one before it on. Some forty at
                // half the rate, as a film's, and some at a third, and back.)
                turn += n >= 60 && n < 90 ? 2 : n >= 130 && n < 160 ? 3 : 1;
                const double when = turn + 0.2 * std::sin(static_cast<double>(flip) * 1.7);
                schedule.take_due(at(when - 0.25), [&](size_t picture) { shown = picture; });
                const auto take = [&](bool kept) {
                    const size_t picture = Cadence::next_picture(made, flip, keeps.at(hz, flip));
                    over = over || picture == shown;
                    auto waiting = schedule;
                    waiting.take_due(Clock::time_point::max(), [&](size_t other) { over = over || other == picture; });
                    made[picture] = Cadence::kept_from(flip, kept, keeps.at(hz, flip)), highest = std::max(highest, picture), ++made_in_all;
                    return picture;
                };
                const auto samples = cadence.next(hz);
                std::array<size_t, Cadence::kMaxExtraFrames> between{};
                for (size_t i = 0; i < samples.count; ++i) between[i] = take(true);
                const size_t game = take(samples.native || !samples.count);
                const double lead = double{Cadence::lead(hz)};
                schedule.take_due(at(when), [&](size_t picture) { shown = picture; });
                flips.flip(at(when));
                const auto period = flips.period();
                if (samples.count) {
                    for (size_t i = 0; i < samples.count; ++i) schedule.add(between[i], at(when), period, double{samples.phases[i]}, lead);
                    if (samples.native) schedule.add(game, at(when), period, 1.0, lead);
                } else if (hz > 60.5) {
                    schedule.add(game, at(when), period, 1.0, lead);
                } else {
                    schedule.clear(), shown = game;
                }
            }
            more = more || highest + 1 > Cadence::pictures(hz);
        }
        check(!over && made_in_all > 5000, "a picture shown or still to be shown is never drawn over");
        check(!more, "and no more are used than a rate takes");
        rr7::PictureExtras at_144, at_240;
        at_144.between = 11, at_240.between = 12;
        check(rr7::picture_bytes(4, 1.0f, at_240) - rr7::picture_bytes(4, 1.0f, at_144) == uint64_t{1} * 7680 * 4320 * 4, "the memory reckoned is that of the pictures there are");
    }
    rr7::OffFor off;
    uint32_t turns = 0;
    for (int i = 0; i < 1000; ++i) turns += off.turn(true);
    check(turns == 0, "what was never on isn't given back");
    off.turn(false);
    for (int i = 0; i < 299; ++i) turns += off.turn(true);
    check(turns == 0 && off.turn(true) && !off.turn(true), "what is off is given back once, after 300 flips");
    off.turn(false);
    for (uint32_t i = 0; i < 1000; ++i) turns += off.turn(true, rr7::OffFor::kFlipsEased);
    check(turns == 0 && off.turn(true), "off by itself it is kept for minutes, and given back as the player turns it off");
    rr7::PackRoom room;
    uint32_t up = 0;
    for (int i = 0; i < 100; ++i)
        if (room.holds(7, 4 << 20)) room.add(4 << 20), ++up;
    check(up == 8 && room.holds(8, 100 << 20), "32 MB of a texture pack's pictures a frame, and any one of them");
    room.add(100 << 20);
    check(!room.holds(8, 1) && room.holds(9, 1), "after a large one none, until the next frame");
}
void left_out() {
    for (int i = 0; i < 20; ++i) rr7::note_left_out("a thing of kind %d", 1);
    for (int i = 0; i < 30; ++i) rr7::note_left_out("another, number %d", i);
    rr7::note_left_out("a third");
    const auto counts = rr7::left_out_counts(2);
    check(counts.size() == 2 && counts[0].first == 30 && counts[0].second == "another, number 0" && counts[1].first == 20, "what was left out, and how often, most often first");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        const auto elf = qilin::Elf::load(argv[1]);
        if (!elf) return std::printf("%s\n", elf.error().c_str()), 1;
        std::vector<rr7::ProgramPart> parts;
        for (const qilin::ElfSegment& s : elf->segments())
            if (s.type == qilin::kPtLoad && s.file_size) parts.push_back({static_cast<uint32_t>(s.address), elf->bytes_at(s.address, s.file_size)});
        const auto found = rr7::find_camera_constants(parts);
        std::printf("known %d: 16:9 at %08x and %08x, depth limits at %08x and %08x; %zu places hold 16:9\n", found.known, found.aspects[0], found.aspects[1], found.distances[0],
                    found.distances[1], found.candidates.size());
        return found.known ? 0 : 1;
    }
    cameras(), sizes(), memory(), memory_kinds(), camera_widths(), depth_rows(), care(), banner(), camera_moves(), scenes(), hud_groups(), screen_copies(), mark_words(), halves(), seams(), whole_pictures(), short_memory(), left_out();
    if (!g_failures) std::printf("the picture's rules hold\n");
    return g_failures ? 1 : 0;
}
