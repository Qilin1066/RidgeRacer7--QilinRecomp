// How the window shows the picture (display.hpp), apart from the display so
// the settings can name it without Vulkan's headers.
#pragma once

#include <cstdint>

namespace qilin::host {

// How the picture fills the window: whole multiples of the console's picture
// (the sharpest), the largest that keeps its shape, or the whole window.
enum class Scaling : uint8_t { integer, fit, stretch };
// What it's drawn through: as it is, or a CRT television's raster lines and
// phosphor stripes.
enum class Look : uint8_t { plain, crt };
// For eyes that tell some colours apart badly: what they lose of a colour is
// shown in the ones they do see (weak in red, in green, or in blue).
enum class ColourAid : uint8_t { off, red, green, blue };

struct Picture {
    Scaling scaling = Scaling::fit;
    bool smooth = true;       // bilinear; off: nearest pixel
    // Before the look (post.hpp): SMAA 1x anti-aliasing at the picture's own
    // size, then AMD FSR 1 (EASU, and RCAS at `sharpness`, 0..1) up to the
    // size it's shown at, where that is larger and the scaling isn't integer.
    bool smaa = false, fsr = false;
    float sharpness = 0.8f;
    Look look = Look::plain;
    float scanlines = 0.6f;   // CRT: how dark the gaps between raster lines are, 0..1
    float mask = 0.3f;        // CRT: the phosphor stripes' strength, 0..1
    // The player's own colours, the picture's alone (not the menu's): brightness is added (-0.5..0.5), contrast (0.5..1.5)
    // is about mid grey, saturation 0 (grey) .. 2, gamma over 1 lightens the dark parts (0.5..2).
    float brightness = 0, contrast = 1, saturation = 1, gamma = 1;
    ColourAid colour_aid = ColourAid::off;
    bool vsync = true;        // at the display's refresh, no tearing; off: the lowest latency
    // With vsync, where the GPU can wait for a frame to reach the screen
    // (VK_KHR_present_wait): at most one frame waiting behind the one shown.
    bool low_latency = true;
    // Fullscreen on a display whose refresh isn't a whole multiple of 60 Hz
    // (75, 144, 165 Hz): switch to the highest mode at the same resolution
    // that is (120 Hz on a 144 Hz monitor), so every frame is shown alike.
    bool match_refresh = true;
    // A G-Sync, FreeSync or VRR display with it on in the driver: no mode
    // switch and no locking to the refresh; the display follows the game's
    // 60 Hz. (No program can see the driver's setting, so it's a switch.)
    bool variable_refresh = false;
    bool operator==(const Picture&) const = default;
};

// The colours above as one step for the last pass: each output is the row's weights of red, green and blue plus its
// fourth number, clamped, then raised to `power`.
struct Colours {
    float rows[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    float power = 1;
    bool own = false;  // false: the picture as it is, the step left out
};
inline Colours colours_of(const Picture& p) {
    Colours c;
    if (p.brightness == 0 && p.contrast == 1 && p.saturation == 1 && p.gamma == 1 && p.colour_aid == ColourAid::off) return c;
    c.own = true;
    c.power = p.gamma > 0.1f ? 1 / p.gamma : 10;
    // What such eyes see of a colour (Machado, Oliveira and Fernandes 2009, at full strength)...
    constexpr float kSeen[3][3][3] = {
        {{0.152286f, 1.052583f, -0.204868f}, {0.114503f, 0.786281f, 0.099216f}, {-0.003882f, -0.048116f, 1.051998f}},
        {{0.367322f, 0.860646f, -0.227968f}, {0.280085f, 0.672501f, 0.047413f}, {-0.011820f, 0.042940f, 0.968881f}},
        {{1.255528f, -0.076749f, -0.178779f}, {-0.078411f, 0.930809f, 0.147602f}, {0.004733f, 0.691367f, 0.303900f}}};
    // ... and where the rest goes: red's and green's to the other two, blue's to red and green. Greys stay grey.
    constexpr float kMoved[2][3][3] = {{{0, 0, 0}, {0.7f, 1, 0}, {0.7f, 0, 1}}, {{1, 0, 0.7f}, {0, 1, 0.7f}, {0, 0, 0}}};
    float aid[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    if (p.colour_aid != ColourAid::off) {
        const auto& seen = kSeen[p.colour_aid == ColourAid::red ? 0 : p.colour_aid == ColourAid::green ? 1 : 2];
        const auto& moved = kMoved[p.colour_aid == ColourAid::blue];
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                for (int k = 0; k < 3; ++k) aid[row][col] += moved[row][k] * ((k == col ? 1.0f : 0.0f) - seen[k][col]);
    }
    constexpr float kLight[3] = {0.2126f, 0.7152f, 0.0722f};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            float sum = 0;
            for (int k = 0; k < 3; ++k) sum += (kLight[k] * (1 - p.saturation) + (k == row ? p.saturation : 0.0f)) * aid[k][col];
            c.rows[row][col] = sum * p.contrast;
        }
        c.rows[row][3] = 0.5f * (1 - p.contrast) + p.brightness;
    }
    return c;
}

}  // namespace qilin::host
