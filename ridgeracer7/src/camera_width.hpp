// The shape a camera of the game's is given when the picture is wider than 16:9 (machine.cpp). The game makes its cameras for their
// part of a screen of 1920 by 1080: the whole, a half above the other for two players, a quarter for four. Each of those is
// that much wider in a wide picture. Cameras for anything else (the reflections' six sides, the mirror) keep their own.
#pragma once
#include <cmath>
#include <cstdint>

namespace rr7 {
// `had`: the camera's aspect; `width` and `height`: its part of the screen, in the game's pixels; `wide`: the picture's width now,
// times 16:9's. The aspect to have: `had` itself where the camera isn't one of those. One made for another width of this
// program's is told by being wider than its part of the screen, by no more than any picture is (4 times).
inline float camera_aspect(float had, uint32_t width, uint32_t height, float wide) {
    if ((width != 1920 && width != 960) || (height != 1080 && height != 540)) return had;
    const float own = static_cast<float>(width) / static_cast<float>(height);
    if (!(had >= own * 0.999f) || !(had <= own * 4.004f)) return had;
    const float wanted = own * wide;
    return std::fabs(had - wanted) <= wanted * 1e-5f ? had : wanted;
}
}  // namespace rr7
