// The PNG writer of captures, screenshots and dumped textures (capture.cpp, image.cpp): made for speed, with
// nothing but the standard library. Its files are about as small as zlib's at its quicker levels.
#pragma once

#include <cstdint>
#include <vector>

namespace qilin::host {

// `rgba`: width x height pixels, each at most 16384. `alpha`: kept (8-bit RGBA), else dropped (8-bit RGB).
// `srgb`: the file says its colours are sRGB's. Throws std::bad_alloc without memory for it.
std::vector<uint8_t> png_file(const uint8_t* rgba, uint32_t width, uint32_t height, bool alpha, bool srgb = false);

}  // namespace qilin::host
