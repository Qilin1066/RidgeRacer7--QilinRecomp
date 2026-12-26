// SHA-256 (FIPS 180-4), to recognise the one build of the game this port supports.
// Runtime code: no std::format (see CMakeLists.txt on macOS 10.15).
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace qilin {

// A hash of bytes given a piece at a time.
class Sha256 {
public:
    static constexpr std::array<uint32_t, 8> kStart = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    void update(std::span<const uint8_t> data);
    std::array<uint8_t, 32> finish();  // once, at the end

private:
    std::array<uint32_t, 8> h_ = kStart;
    uint64_t size_ = 0;
    uint8_t block_[64] = {};
};

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data);
// The same without the processor's own instructions, for the tests to compare the two.
std::array<uint8_t, 32> sha256_plain(std::span<const uint8_t> data);
std::string to_hex(const std::array<uint8_t, 32>& hash);       // lower-case hex
std::string sha256_hex(std::span<const uint8_t> data);  // lower-case hex

}  // namespace qilin
