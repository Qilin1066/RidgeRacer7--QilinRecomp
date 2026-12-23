#version 450
// The frame as it is, scaled by the sampler (bilinear when smooth, else nearest). Shown smaller than it is drawn (a
// render resolution above the window's), each pixel is the mean of up to 4 x 4 taps spread over the frame's texels it
// covers: one tap a pixel skipped most of them, and the picture shimmered and aliased, the supersampling paid for lost.
#extension GL_GOOGLE_include_directive : require
#include "present.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

void main() {
    const vec2 size = vec2(textureSize(frame, 0));
    // The frame's coordinates a window pixel spans, across and down (constant over the picture).
    const vec2 step = vec2(length(vec2(dFdx(uv.x), dFdy(uv.x))), length(vec2(dFdx(uv.y), dFdy(uv.y))));
    const vec2 footprint = step * size;  // the frame's texels a window pixel covers
    if (max(footprint.x, footprint.y) <= 1.25) {
        colour = vec4(textureLod(frame, uv, 0.0).rgb, 1.0);
        return;
    }
    const ivec2 taps = ivec2(clamp(ceil(footprint), vec2(1.0), vec2(4.0)));
    vec3 sum = vec3(0.0);
    for (int y = 0; y < taps.y; ++y)
        for (int x = 0; x < taps.x; ++x) sum += textureLod(frame, uv + ((vec2(x, y) + 0.5) / vec2(taps) - 0.5) * step, 0.0).rgb;
    colour = vec4(sum / float(taps.x * taps.y), 1.0);
}
