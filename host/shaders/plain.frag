#version 450
// The frame as it is, scaled by the sampler (bilinear when smooth, else nearest). Shown smaller than it is drawn (a
// render resolution above the window's), each pixel is the mean of all of the frame's texels it covers, each by how much
// of it is covered, whatever the factor, and in linear light, so that a thin bright line and a bright edge keep their
// weight as they move: one tap a pixel skipped most of the texels, and the picture shimmered, the supersampling paid for
// lost; a few evenly spread ones counted some twice where the factor isn't whole.
#extension GL_GOOGLE_include_directive : require
#include "present.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

const int most = 9;  // texels a side: an 8 times larger frame, wherever it falls

void main() {
    const vec2 size = vec2(textureSize(frame, 0));
    // The frame's coordinates a window pixel spans, across and down (constant over the picture).
    const vec2 step = vec2(length(vec2(dFdx(uv.x), dFdy(uv.x))), length(vec2(dFdx(uv.y), dFdy(uv.y))));
    vec2 footprint = step * size;  // the frame's texels a window pixel covers
    if (max(footprint.x, footprint.y) <= 1.001) {
        colour = shown(textureLod(frame, uv, 0.0).rgb);
        return;
    }
    // (One side can be larger as the other is smaller: a texel's width there, which is what bilinear does.)
    footprint = clamp(footprint, vec2(1.0), vec2(8.0));
    const vec2 from = uv * size - 0.5 * footprint, to = from + footprint;
    // (A hair of a texel is none: at a whole factor the edges fall between two texels, give or take a rounding.)
    const ivec2 first = ivec2(floor(from + 0.01)), count = min(ivec2(ceil(to - 0.01)) - first, ivec2(most));
    const ivec2 last_texel = ivec2(size) - 1;
    vec3 sum = vec3(0.0);
    float all = 0.0;
    for (int y = 0; y < count.y; ++y) {
        const float down = min(to.y, float(first.y + y + 1)) - max(from.y, float(first.y + y));
        for (int x = 0; x < count.x; ++x) {
            const float part = down * (min(to.x, float(first.x + x + 1)) - max(from.x, float(first.x + x)));
            const vec3 c = texelFetch(frame, clamp(first + ivec2(x, y), ivec2(0), last_texel), 0).rgb;
            sum += part * c * c;
            all += part;
        }
    }
    colour = shown(sqrt(sum / all));
}
