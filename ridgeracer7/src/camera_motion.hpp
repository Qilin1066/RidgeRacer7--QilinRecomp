// Where the camera's own movement takes a still thing between two frames, for FSR 3's motion vectors (renderer.cpp; fsr3/
// fsr3_motion.comp). The game's vertex programs place things by one matrix that holds the thing's place, the camera's and the
// lens (mWVP, constants 4 to 7, a column each). For a thing whose place in the world didn't change, the last frame's matrix after
// the inverse of this frame's is the camera's movement alone, the same for all that stands still. Apart from the renderer, so
// that a test can go through it (picture_rules_test).
#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace rr7 {
using Matrix4 = std::array<double, 16>;  // row by row

inline Matrix4 times(const Matrix4& a, const Matrix4& b) {
    Matrix4 out{};
    for (size_t r = 0; r < 4; ++r)
        for (size_t c = 0; c < 4; ++c)
            for (size_t k = 0; k < 4; ++k) out[4 * r + c] += a[4 * r + k] * b[4 * k + c];
    return out;
}
inline Matrix4 matrix_of_columns(const float* constants) {
    Matrix4 out;
    for (size_t r = 0; r < 4; ++r)
        for (size_t c = 0; c < 4; ++c) out[4 * r + c] = double{constants[4 * c + r]};
    return out;
}
// False where it has none (or none worth having in a float's digits).
inline bool inverse(Matrix4 m, Matrix4& out) {
    out = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (size_t c = 0; c < 4; ++c) {
        size_t best = c;
        double size = 0;
        for (size_t k = 0; k < 4; ++k) size = std::fmax(size, std::fabs(m[4 * c + k]));
        for (size_t r = c + 1; r < 4; ++r)
            if (std::fabs(m[4 * r + c]) > std::fabs(m[4 * best + c])) best = r;
        if (!(std::fabs(m[4 * best + c]) > 1e-12 * size) || !(std::fabs(m[4 * best + c]) > 1e-30)) return false;
        for (size_t k = 0; k < 4 && best != c; ++k) {
            const double a = m[4 * c + k], b = out[4 * c + k];
            m[4 * c + k] = m[4 * best + k], m[4 * best + k] = a;
            out[4 * c + k] = out[4 * best + k], out[4 * best + k] = b;
        }
        const double by = 1.0 / m[4 * c + c];
        for (size_t k = 0; k < 4; ++k) m[4 * c + k] *= by, out[4 * c + k] *= by;
        for (size_t r = 0; r < 4; ++r) {
            const double off = m[4 * r + c];
            if (r == c || off == 0) continue;
            for (size_t k = 0; k < 4; ++k) m[4 * r + k] -= off * m[4 * c + k], out[4 * r + k] -= off * out[4 * c + k];
        }
    }
    for (const double v : out)
        if (!std::isfinite(v)) return false;
    return true;
}

// How the draw's clip space goes to the picture: the vertex programs' push constants (scale x y, offset x y, scale and offset z)
// and the viewport, without the jitter.
struct ClipToPicture {
    double scale_x, scale_y, offset_x, offset_y, scale_z, offset_z;
    double width, height, depth_min, depth_max;
    // (x, y in pixels, depth as stored, times w; and w) of a clip position.
    Matrix4 matrix() const {
        const double range = depth_max - depth_min;
        return {scale_x * width / 2, 0, 0, (offset_x + 1) * width / 2,
                0, scale_y * height / 2, 0, (offset_y + 1) * height / 2,
                0, 0, scale_z * range, offset_z * range + depth_min,
                0, 0, 0, 1};
    }
};

// The camera's movement from a still thing's two matrices (four columns each, as the constants hold them): the rows that take
// (x, y, depth, 1) in this frame's picture to the same in the last one's, times its w. False where they give none.
inline bool camera_rows(const float* before, const float* now, const ClipToPicture& to, std::array<float, 16>& rows) {
    Matrix4 back, unmapped;
    const Matrix4 map = to.matrix();
    if (!inverse(matrix_of_columns(now), back) || !inverse(map, unmapped)) return false;
    const Matrix4 all = times(times(map, times(matrix_of_columns(before), back)), unmapped);
    for (size_t i = 0; i < 16; ++i) {
        if (!std::isfinite(all[i])) return false;
        rows[i] = static_cast<float>(all[i]);
    }
    return true;
}
// Where a pixel at `depth` was in the last frame's picture; where it is where it was behind that camera (`behind` set).
inline std::array<double, 2> moved_to(const std::array<float, 16>& rows, double x, double y, double depth, bool* behind = nullptr) {
    const auto row = [&](size_t r) { return double{rows[4 * r]} * x + double{rows[4 * r + 1]} * y + double{rows[4 * r + 2]} * depth + double{rows[4 * r + 3]}; };
    const double w = row(3);
    if (behind) *behind = !(w > 1e-6);
    return w > 1e-6 ? std::array<double, 2>{row(0) / w, row(1) / w} : std::array<double, 2>{x, y};
}
// Whether a surface may hold the scene, by its size and the display's (0 until the game sets it): at least half as large each way.
// (The shadows', 512 by 512, take more 3D draws than the scene in some frames, in the display buffer's own memory.)
constexpr bool may_be_scene(uint32_t width, uint32_t height, uint32_t display_width, uint32_t display_height) {
    return width * 2 >= (display_width ? display_width : 1280) && height * 2 >= (display_height ? display_height : 720) && width > height;
}
// Whether the camera looks somewhere else altogether (a cut to another view): the far distance moved by more than a third of the
// picture in one frame, in the middle and at both sides. (The hardest drift turns by a few degrees a frame.)
inline bool camera_cut(const std::array<float, 16>& rows, double width, double height) {
    for (const double at : {0.25, 0.5, 0.75}) {
        bool behind = false;
        const auto [x, y] = moved_to(rows, at * width, height / 2, 1.0, &behind);
        if (!behind && std::hypot(x - at * width, y - height / 2) < width / 3) return false;
    }
    return true;
}
}  // namespace rr7
