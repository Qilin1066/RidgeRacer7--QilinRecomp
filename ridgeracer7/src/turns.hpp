// What turns between two of the game's frames (renderer.cpp's interpolated frames).
//
// The game's vertex programs place a model by whole matrices at fixed constants, a column each (mWV at c[0], mWVP at c[4],
// mWorld at c[8], mWIT at c[12], mShadow at c[16], mLight at c[20]: the names are the programs' own). Halfway number by
// number is right for what moves and for what hardly turns, but what turns by an angle shrinks to the cosine of half of it:
// a wheel to 0.71 of its size at 90 degrees a frame, to nothing at 180. The turn is found without taking the matrix apart
// into camera, lens and model: with M0 and M1 the two frames' 3x3 parts, inverse(M0) M1 is the turn as the model sees it (a
// scale only changes the axes it is told in), and half of it after M0 is the matrix halfway.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace rr7 {

struct Turn {
    double cosine = 1;              // of the angle turned between the frames
    std::array<double, 9> axis{};   // cross product with the rotation axis, by rows
    std::array<double, 9> end{};      // the newer orientation for an ambiguous half revolution
};

using Matrix3 = std::array<double, 9>;  // by rows

inline Matrix3 times(const Matrix3& a, const Matrix3& b) {
    Matrix3 m{};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j) m[3 * i + j] = a[3 * i] * b[j] + a[3 * i + 1] * b[3 + j] + a[3 * i + 2] * b[6 + j];
    return m;
}

// False for a flat matrix.
inline bool invert(const Matrix3& m, Matrix3& out) {
    const double c0 = m[4] * m[8] - m[5] * m[7], c1 = m[5] * m[6] - m[3] * m[8], c2 = m[3] * m[7] - m[4] * m[6];
    const double det = m[0] * c0 + m[1] * c1 + m[2] * c2;
    double size = 1;
    for (size_t i = 0; i < 3; ++i) size *= std::sqrt(m[3 * i] * m[3 * i] + m[3 * i + 1] * m[3 * i + 1] + m[3 * i + 2] * m[3 * i + 2]);
    if (!(std::fabs(det) > 1e-4 * size) || !std::isfinite(det)) return false;
    out = {c0 / det, (m[2] * m[7] - m[1] * m[8]) / det, (m[1] * m[5] - m[2] * m[4]) / det,
           c1 / det, (m[0] * m[8] - m[2] * m[6]) / det, (m[2] * m[3] - m[0] * m[5]) / det,
           c2 / det, (m[1] * m[6] - m[0] * m[7]) / det, (m[0] * m[4] - m[1] * m[3]) / det};
    return true;
}

// The turn from `before` to `now` (four columns of four each, as the constants hold them), where they differ by a turn of
// more than four degrees. False otherwise: less, no matrices at all, flat ones, or a change of size as well.
inline bool turn_between(const float* before, const float* now, Turn& t) {
    Matrix3 a, b, inverse;
    for (size_t row = 0; row < 3; ++row)
        for (size_t column = 0; column < 3; ++column)
            a[3 * row + column] = double{before[4 * column + row]}, b[3 * row + column] = double{now[4 * column + row]};
    if (a == b || !invert(a, inverse)) return false;
    const Matrix3 turn = times(inverse, b);
    Matrix3 back;
    if (!invert(turn, back)) return false;
    // A turn's determinant is 1, and its trace, 1 + 2 cos, is its inverse's: together no other change has both.
    const double det = turn[0] * (turn[4] * turn[8] - turn[5] * turn[7]) - turn[1] * (turn[3] * turn[8] - turn[5] * turn[6]) +
                       turn[2] * (turn[3] * turn[7] - turn[4] * turn[6]);
    const double trace = turn[0] + turn[4] + turn[8];
    if (!(std::fabs(det - 1) < 0.02) || !(std::fabs(trace - (back[0] + back[4] + back[8])) < 0.02)) return false;
    t.cosine = std::clamp((trace - 1) / 2, -1.0, 1.0);
    if (t.cosine > 0.99756) return false;  // (four degrees: number by number loses 0.06% of the size)
    const double sine = std::sqrt(1 - t.cosine * t.cosine);
    if (sine < 5e-3) {
        // Half a revolution: either way round is as near, and which one is lost in the rounding. As this frame has it.
        t.axis = {};
        t.end = turn;
        return true;
    }
    // With k the turn's axis as a matrix (k v = axis x v): turn(angle) = 1 + sin k + (1 - cos) k k.
    for (size_t i = 0; i < 9; ++i) t.axis[i] = (turn[i] - back[i]) / (2 * sine);
    t.end = turn;
    return true;
}

// The matrix halfway: `halfway` holds it number by number, and has its turning part put right. The model's own origin (the
// last column) goes on moving in a straight line. A row that didn't turn with the others (the last of an inverse
// transpose, which holds the translation) is left as it is.
inline void turn_at(const float* before, const float* now, const Turn& t, float phase, float* blended) {
    Matrix3 partial = t.end;
    if (t.axis != Matrix3{}) {
        const double angle = std::acos(t.cosine) * phase;
        const double sine = std::sin(angle), one_minus_cosine = 1.0 - std::cos(angle);
        const Matrix3 squared = times(t.axis, t.axis);
        for (size_t i = 0; i < partial.size(); ++i)
            partial[i] = (i % 4 == 0 ? 1.0 : 0.0) + sine * t.axis[i] + one_minus_cosine * squared[i];
    }
    Matrix3 a, b, inverse;
    for (size_t row = 0; row < 3; ++row)
        for (size_t column = 0; column < 3; ++column)
            a[3 * row + column] = double{before[4 * column + row]}, b[3 * row + column] = double{now[4 * column + row]};
    if (!invert(a, inverse)) return;
    const Matrix3 turn = times(inverse, b);
    for (size_t row = 0; row < 4; ++row) {
        const double x = double{before[row]}, y = double{before[4 + row]}, z = double{before[8 + row]};
        double off = 0, size = 0;
        for (size_t column = 0; column < 3; ++column) {
            const double is = double{now[4 * column + row]};
            off = std::max(off, std::fabs(x * turn[column] + y * turn[3 + column] + z * turn[6 + column] - is));
            size = std::max(size, std::fabs(is));
        }
        if (row == 3 && off > 0.02 * size) continue;
        for (size_t column = 0; column < 3; ++column)
            blended[4 * column + row] = static_cast<float>(x * partial[column] + y * partial[3 + column] + z * partial[6 + column]);
    }
}


inline void turn_halfway(const float* before, const float* now, const Turn& t, float* halfway) {
    turn_at(before, now, t, 0.5f, halfway);
}

}  // namespace rr7
