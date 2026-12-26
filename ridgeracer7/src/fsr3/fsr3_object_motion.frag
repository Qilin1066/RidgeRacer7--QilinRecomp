#version 450
// FSR 3's motion of a thing that moved (renderer.cpp, fsr3_draw_moved):
// drawn again into the motion image with its vertex program's motion form
// (rsx_spirv.hpp), run on this frame's constants and the last frame's,
// which passes both clip positions. The
// motion is last frame's place less this one's, in render pixels.
// Compiled to SPIR-V by tools/gen/fsr3_motion_spirv.sh.
// (Past the vertex program's own 32 bytes, as the pipeline's layout has it: at 0 it read the first two of those.)
layout(push_constant) uniform Object {
    layout(offset = 32) vec2 half_size;  // half the scene's viewport, render pixels
} pc;
layout(location = 0) in vec4 now;
layout(location = 1) in vec4 before;
layout(location = 0) out vec2 motion;
void main() {
    motion = before.w > 1e-6 && now.w > 1e-6 ? (before.xy / before.w - now.xy / now.w) * pc.half_size : vec2(0.0);
}
