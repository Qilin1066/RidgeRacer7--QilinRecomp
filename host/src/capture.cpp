// PNG and tar, the little of each a capture needs (capture.hpp).
#include "qilin/host/capture.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <fstream>
#include <initializer_list>

namespace qilin::host {

namespace {
uint32_t crc32(const uint8_t* p, size_t n) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}
void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32(png, uint32_t(data.size()));
    const size_t from = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, crc32(png.data() + from, png.size() - from));
}
}  // namespace

std::vector<uint8_t> png_rgb(const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || !rgba) return {};
    std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};  // "\x89PNG", CR LF, ^Z, LF
    std::vector<uint8_t> header;
    put32(header, width), put32(header, height);
    header.insert(header.end(), {8, 2, 0, 0, 0});  // 8 bits a channel, RGB, deflate, the one filter set, not interlaced
    chunk(png, "IHDR", header);
    // Write the stored zlib blocks directly into IDAT, buffering one RGB row
    // rather than keeping both a full unfiltered image and a second zlib stream.
    const size_t stride = size_t{width} * 3 + 1;
    constexpr size_t kBlock = 65535, kAdlerBatch = 5552;
    size_t remaining = stride * height, block_left = 0;
    const size_t idat_size = remaining + ((remaining + kBlock - 1) / kBlock) * 5 + 6;
    png.reserve(png.size() + idat_size + 24);  // IDAT overhead and IEND
    put32(png, static_cast<uint32_t>(idat_size));
    const size_t idat = png.size();
    png.insert(png.end(), {'I', 'D', 'A', 'T', 0x78, 0x01});
    std::vector<uint8_t> row(stride);
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* line = rgba + size_t{y} * width * 4;
        uint8_t* out = row.data() + 1;  // first byte is filter 0
        for (uint32_t x = 0; x < width; ++x, out += 3, line += 4) out[0] = line[0], out[1] = line[1], out[2] = line[2];
        for (size_t i = 0; i < stride;) {
            if (!block_left) {
                block_left = std::min(remaining, kBlock);
                remaining -= block_left;
                png.insert(png.end(), {uint8_t(remaining == 0), uint8_t(block_left), uint8_t(block_left >> 8),
                                       uint8_t(~block_left), uint8_t(~block_left >> 8)});
            }
            const size_t count = std::min({stride - i, block_left, kAdlerBatch});
            png.insert(png.end(), row.data() + i, row.data() + i + count);
            block_left -= count;
            const size_t end = i + count;
            for (; i < end; ++i) a += row[i], b += a;
            a %= 65521, b %= 65521;
        }
    }
    put32(png, b << 16 | a);
    put32(png, crc32(png.data() + idat, png.size() - idat));
    chunk(png, "IEND", {});
    return png;
}

TarWriter::TarWriter(const std::filesystem::path& file) : file_(file) {
#if defined(_WIN32)
    out_ = _wfopen(file.c_str(), L"wbx");
#else
    out_ = std::fopen(file.c_str(), "wbx");
#endif
    ok_ = out_ != nullptr;
}

TarWriter::~TarWriter() {
    if (!out_) return;
    std::fclose(out_);
    std::error_code ignored;
    std::filesystem::remove(file_, ignored);
}

bool TarWriter::header(const std::string& name, uint64_t size) {
    constexpr uint64_t max_size = (uint64_t{1} << 33) - 1;  // eleven octal digits
    if (name.empty() || name.size() > 99 || name.find('\0') != std::string::npos || size > max_size) return false;
    char h[512] = {};
    std::memcpy(h, name.data(), name.size());
    std::snprintf(h + 100, 8, "%07o", 0644u);
    std::snprintf(h + 108, 8, "%07o", 0u);
    std::snprintf(h + 116, 8, "%07o", 0u);
    std::snprintf(h + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    const auto utc = std::time(nullptr);
    const auto stamp = utc > 0 ? std::min(static_cast<uint64_t>(utc), max_size) : 0;
    std::snprintf(h + 136, 12, "%011llo", static_cast<unsigned long long>(stamp));
    std::memset(h + 148, 0x20, 8);  // the checksum's own field counts as spaces
    h[156] = 0x30;                  // "0": a file
    std::memcpy(h + 257, "ustar", 6);
    h[263] = h[264] = 0x30;
    unsigned sum = 0;
    for (const char c : h) sum += static_cast<unsigned char>(c);
    std::snprintf(h + 148, 7, "%06o", sum);
    h[155] = 0x20;
    return std::fwrite(h, 1, sizeof h, out_) == sizeof h;
}

bool TarWriter::pad(uint64_t size) {
    static const char zeros[512] = {};
    const size_t bytes = static_cast<size_t>((512 - size % 512) % 512);
    return bytes == 0 || std::fwrite(zeros, 1, bytes, out_) == bytes;
}

void TarWriter::add(const std::string& name, const void* data, size_t size) {
    ok_ = ok_ && (!size || data) && header(name, size) && (!size || std::fwrite(data, 1, size, out_) == size) && pad(size);
}

bool TarWriter::add_file(const std::string& name, const std::filesystem::path& file) {
    if (!ok_) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    if (length < 0 || !in.seekg(0)) return false;
    const auto size = static_cast<uint64_t>(length);
    if (!header(name, size)) return ok_ = false;
    char block[65536];
    for (uint64_t remaining = size; remaining;) {
        const size_t bytes = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof block));
        if (!in.read(block, static_cast<std::streamsize>(bytes)) || std::fwrite(block, 1, bytes, out_) != bytes) return ok_ = false;
        remaining -= bytes;
    }
    return ok_ = pad(size);
}

bool TarWriter::close() {
    if (!out_) return false;
    static const char zeros[1024] = {};
    ok_ = ok_ && std::fwrite(zeros, 1, sizeof zeros, out_) == sizeof zeros;
    ok_ = std::fclose(out_) == 0 && ok_;
    out_ = nullptr;
    if (!ok_) {
        std::error_code ignored;
        std::filesystem::remove(file_, ignored);
    }
    return ok_;
}

}  // namespace qilin::host
