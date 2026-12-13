#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace qilin::host {

struct PixelViewport {
    uint32_t x, y, w, h;
};

inline float picture_aspect(float aspect, uint32_t width, uint32_t height) {
    if (std::isfinite(aspect) && aspect > 0.0f) return aspect;
    return width && height ? float(width) / float(height) : 1.0f;
}

inline bool picture_size_fits(uint32_t width, uint32_t height, uint32_t limit) {
    return width && height && width <= limit && height <= limit &&
           uint64_t{width} * height <= std::numeric_limits<std::size_t>::max() / 4;
}

inline double rounded_raster_width(uint32_t lines, float aspect) {
    return std::round(double(lines) * aspect);
}

// Fit a picture inside the target, optionally using the largest whole scale
// that fits. Round the extent before centering the actual drawn pixels.
inline PixelViewport picture_viewport(uint32_t width, uint32_t height, float aspect, uint32_t lines) {
    if (!width || !height) return {};
    aspect = picture_aspect(aspect, width, height);
    if (lines && lines <= height) {
        const double base = rounded_raster_width(lines, aspect);
        if (base >= 1.0 && base <= width) {
            const auto native_width = static_cast<uint32_t>(base);
            const auto scale = std::min(width / native_width, height / lines);
            const auto w = native_width * scale, h = lines * scale;
            return {(width - w) / 2, (height - h) / 2, w, h};
        }
    }
    double fitted_w = width;
    double fitted_h = fitted_w / aspect;
    if (fitted_h > height) {
        fitted_h = height;
        fitted_w = fitted_h * aspect;
    }
    const auto w = static_cast<uint32_t>(std::clamp(std::round(fitted_w), 1.0, double(width)));
    const auto h = static_cast<uint32_t>(std::clamp(std::round(fitted_h), 1.0, double(height)));
    return {(width - w) / 2, (height - h) / 2, w, h};
}

}  // namespace qilin::host
