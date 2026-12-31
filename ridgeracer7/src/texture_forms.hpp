// Which form of a fragment program a draw takes, by the kinds of the textures bound (renderer.cpp's fragment_shader).
//
// The RSX samples a unit as the kind bound there, 2D or cube, whatever the program was compiled for. A SPIR-V program has the
// kind in it, so qilin shaders translates each program again for one unit of the other kind at a time, and once with every
// unit 2D. A draw whose kinds have no form of their own (two units changed at once, or a program that can't be a cube's,
// because it gives the unit two coordinates only) takes the nearest whose cubes are all bound as cubes, and the other
// cube maps give it their first face: a face is a 2D texture at the cube map's address.
#pragma once

#include <bit>
#include <cstdint>
#include <optional>

namespace rr7 {

// The cube units of the form to draw with: `sampled` the units the program samples, `own` those it was compiled for as
// cubes, `bound` those bound as cubes, `has(cubes)` whether there is such a form. Empty if none can do.
template <typename Has>
std::optional<uint32_t> texture_form(uint32_t sampled, uint32_t own, uint32_t bound, const Has& has) {
    if (bound == own || has(bound)) return bound;
    std::optional<uint32_t> best;
    const auto offer = [&](uint32_t cubes) {
        if ((cubes & ~bound) || (best && std::popcount(cubes) <= std::popcount(*best))) return;
        if (cubes == own || has(cubes)) best = cubes;
    };
    offer(own);
    for (uint32_t units = sampled; units; units &= units - 1) offer(own ^ (units & (0u - units)));
    offer(0);
    return best;
}

}  // namespace rr7
