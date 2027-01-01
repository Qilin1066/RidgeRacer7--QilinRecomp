// The usual kinds of PNG (8-bit RGB and RGBA, not interlaced: what paint programs and texture packs write), read
// fast. Anything else, or a file with something wrong in it, is left to SDL's reader (image.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

// Bytes that must be readable (whatever they hold) after the file's own in `file`'s memory.
inline constexpr size_t kPngPadding = 32;

// The width x height RGBA pixels of the file, whose header gave that size. False: not one of those kinds, or damaged:
// `rgba` then holds nothing of use. Throws std::bad_alloc without memory.
bool png_pixels(std::span<const uint8_t> file, uint32_t width, uint32_t height, std::vector<uint32_t>& rgba);

// A deflated stream without a wrapper (RFC 1951; a zip's entries) into `out`, exactly `size` bytes. kPngPadding as above.
// False: damaged, or another size.
bool inflate_raw(std::span<const uint8_t> packed, std::string& out, size_t size);

}  // namespace qilin::host
