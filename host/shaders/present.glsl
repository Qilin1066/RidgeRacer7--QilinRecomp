// What the window's picture shaders share: the frame, and the look's numbers.
layout(set = 0, binding = 0) uniform sampler2D frame;  // filtered or not, as the settings say

layout(push_constant) uniform Push {
    vec2 lines;       // the console's picture in its own pixels (640 x 480 at 60 Hz): the CRT's raster
    float scanlines;  // CRT: how dark the gaps between raster lines are, 0..1
    float mask;       // CRT: the phosphor stripes' strength, 0..1
    // The player's own colours (picture.hpp, colours_of): what red, green and blue each are made of, and what is added;
    // then the power each is raised to.
    vec4 red, green, blue;
    float gamma;
} push;

// Off, the picture is shown bit for bit: the pipeline is built without this.
layout(constant_id = 0) const bool own_colours = false;

vec4 shown(vec3 c) {
    if (own_colours) {
        const vec4 from = vec4(c, 1.0);
        c = clamp(vec3(dot(push.red, from), dot(push.green, from), dot(push.blue, from)), 0.0, 1.0);
        if (push.gamma != 1.0) c = pow(c, vec3(push.gamma));
    }
    return vec4(c, 1.0);
}
