#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

namespace qilin::host {

struct DisplayRefresh {
    uint32_t num = 0, den = 0;
    double hz() const { return den ? double(num) / double(den) : 0; }
};

// Some display drivers give only a floating-point refresh rate. Preserve the
// exact fraction when available, otherwise use a bounded millihertz fallback.
inline DisplayRefresh display_refresh(int32_t num, int32_t den, double hz) {
    if (num > 0 && den > 0) return {static_cast<uint32_t>(num), static_cast<uint32_t>(den)};
    const double millihertz = hz * 1000.0;
    if (!std::isfinite(millihertz) || millihertz < 0.5) return {};
    const double rounded = std::round(millihertz);
    if (rounded > std::numeric_limits<uint32_t>::max()) return {};
    return {static_cast<uint32_t>(rounded), 1000};
}

}  // namespace qilin::host
