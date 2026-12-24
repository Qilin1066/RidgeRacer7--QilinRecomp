// A capture's files (capture.hpp): the PNG's structure and checksums read
// back, and the tar's headers, by an independent reading of each format.
#include <thread>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "qilin/host/capture.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
// CRC-32 bit by bit (the writer uses a table).
uint32_t crc_slow(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
}  // namespace

int main() {
    using namespace qilin::host;
    // 300x250: more than one stored block (225,250 bytes of lines).
    const uint32_t w = 300, h = 250;
    std::vector<uint8_t> rgba(size_t{w} * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* p = &rgba[(size_t{y} * w + x) * 4];
            p[0] = uint8_t(x), p[1] = uint8_t(y), p[2] = uint8_t(x ^ y), p[3] = 7;
        }
    const std::vector<uint8_t> png = png_rgb(rgba, w, h);
    const uint8_t signature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    check(png_rgb({}, w, h).empty() && png_rgb(rgba, 0, h).empty() && png_rgb(rgba, UINT32_MAX, h).empty(),
          "invalid dimensions or missing pixels cannot create a PNG");
    check(png_rgb(std::span(rgba).first(rgba.size() - 1), w, h).empty() && png_rgb(rgba, 1, 1).empty(),
          "source pixels must match the dimensions");
    check(png.size() > 8 && std::memcmp(png.data(), signature, 8) == 0, "the PNG signature");
    // Walk the chunks: lengths, CRCs, and the image data inflated by hand (stored blocks).
    std::vector<uint8_t> z;
    bool chunks_ok = true, saw_end = false, saw_srgb = false;
    uint32_t pw = 0, ph = 0;
    for (size_t at = 8; at + 12 <= png.size();) {
        const uint32_t len = be32(&png[at]);
        if (at + 12 + len > png.size()) {
            chunks_ok = false;
            break;
        }
        chunks_ok = chunks_ok && crc_slow(&png[at + 4], len + 4) == be32(&png[at + 8 + len]);
        const std::string type(reinterpret_cast<const char*>(&png[at + 4]), 4);
        if (type == "IHDR") {
            pw = be32(&png[at + 8]), ph = be32(&png[at + 12]);
            chunks_ok = chunks_ok && len == 13 && png[at + 16] == 8 && png[at + 17] == 2;
        }
        if (type == "IDAT") z.insert(z.end(), png.begin() + std::ptrdiff_t(at + 8), png.begin() + std::ptrdiff_t(at + 8 + len));
        if (type == "IEND") saw_end = at + 12 == png.size();
        if (type == "sRGB") saw_srgb = len == 1 && png[at + 8] == 0;
        at += 12 + len;
    }
    check(chunks_ok && saw_end && pw == w && ph == h, "chunks: IHDR, IDAT, IEND, each CRC right");
    check(saw_srgb, "the picture says its colours are sRGB's");
    // The zlib stream inflated by an independent reader (stored and fixed-code blocks, as RFC 1951 gives them).
    std::vector<uint8_t> raw;
    bool z_ok = z.size() > 6 && z[0] == 0x78 && (z[0] * 256 + z[1]) % 31 == 0 && !(z[1] & 0x20);
    size_t bit = 16;
    const auto take = [&](unsigned count) {
        uint32_t v = 0;
        for (unsigned i = 0; i < count; ++i, ++bit) {
            if (bit / 8 >= z.size()) { z_ok = false; return 0u; }
            v |= uint32_t((z[bit / 8] >> (bit % 8)) & 1) << i;
        }
        return v;
    };
    const auto fixed_symbol = [&]() -> unsigned {  // the fixed literal/length code, read a bit at a time
        uint32_t code = 0;
        for (unsigned length = 1; length <= 9 && z_ok; ++length) {
            code = code << 1 | take(1);
            if (length == 7 && code <= 0x17) return 256 + code;
            if (length == 8 && code >= 0x30 && code <= 0xBF) return code - 0x30;
            if (length == 8 && code >= 0xC0 && code <= 0xC7) return 280 + code - 0xC0;
            if (length == 9 && code >= 0x190) return 144 + code - 0x190;
        }
        z_ok = false;
        return 0;
    };
    static const unsigned length_base[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const unsigned length_extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    for (bool last = false; z_ok && !last;) {
        last = take(1) == 1;
        const uint32_t type = take(2);
        if (type == 0) {
            bit = (bit + 7) / 8 * 8;
            const uint32_t n = take(16), inv = take(16);
            z_ok = z_ok && (n ^ inv) == 0xFFFF && bit / 8 + n <= z.size();
            if (z_ok) raw.insert(raw.end(), z.begin() + std::ptrdiff_t(bit / 8), z.begin() + std::ptrdiff_t(bit / 8 + n));
            bit += size_t{n} * 8;
        } else if (type == 1) {
            for (;;) {
                const unsigned symbol = fixed_symbol();
                if (!z_ok || symbol == 256) break;
                if (symbol < 256) { raw.push_back(uint8_t(symbol)); continue; }
                if (symbol > 285) { z_ok = false; break; }
                const unsigned length = length_base[symbol - 257] + take(length_extra[symbol - 257]);
                uint32_t dcode = 0;
                for (int i = 0; i < 5; ++i) dcode = dcode << 1 | take(1);
                if (dcode > 29) { z_ok = false; break; }
                unsigned distance = 1, extra = dcode < 4 ? 0 : (dcode - 2) / 2;
                for (uint32_t c = 0; c < dcode; ++c) distance += 1u << (c < 4 ? 0 : (c - 2) / 2);
                distance += take(extra);
                if (distance > raw.size()) { z_ok = false; break; }
                for (unsigned i = 0; i < length; ++i) raw.push_back(raw[raw.size() - distance]);
            }
        } else {
            z_ok = false;
        }
    }
    const size_t at = (bit + 7) / 8;
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    check(z_ok && at + 4 == z.size() && be32(&z[at]) == (b << 16 | a), "the zlib stream: deflate blocks and Adler-32");
    check(z.size() * 2 < raw.size(), "the picture's lines are compressed, not stored");
    // The lines' filters undone (PNG's five, three bytes a pixel).
    const size_t stride = size_t{w} * 3 + 1;
    bool pixels = raw.size() == stride * h;
    std::vector<uint8_t> image(size_t{w} * 3 * h);
    for (uint32_t y = 0; pixels && y < h; ++y) {
        const uint8_t* in = &raw[y * stride];
        uint8_t* row = &image[size_t{y} * w * 3];
        const uint8_t* up = y ? row - size_t{w} * 3 : nullptr;
        pixels = in[0] <= 4;
        for (size_t i = 0; pixels && i < size_t{w} * 3; ++i) {
            const int left = i >= 3 ? row[i - 3] : 0, above = up ? up[i] : 0, corner = up && i >= 3 ? up[i - 3] : 0;
            const int p = left + above - corner, pa = std::abs(p - left), pb = std::abs(p - above), pc = std::abs(p - corner);
            const int predicted = in[0] == 0 ? 0 : in[0] == 1 ? left : in[0] == 2 ? above : in[0] == 3 ? (left + above) / 2
                                : pa <= pb && pa <= pc ? left : pb <= pc ? above : corner;
            row[i] = uint8_t(in[1 + i] + predicted);
        }
    }
    for (uint32_t y = 0; pixels && y < h; ++y)
        for (uint32_t x = 0; pixels && x < w; ++x) {
            const uint8_t* p = &image[(size_t{y} * w + x) * 3];
            pixels = p[0] == uint8_t(x) && p[1] == uint8_t(y) && p[2] == uint8_t(x ^ y);
        }
    check(pixels, "every pixel read back through the filters: RGB, as given");

    // Named for this run: the sister projects' tests, run at once, wrote and removed one file of that name.
    const std::filesystem::path file =
        std::filesystem::temp_directory_path() / ("qilin_capture_test-" + std::to_string(std::random_device{}()) + ".tar");
    bool encoded = false;
    check(!replace_capture(file.parent_path(), [&](std::FILE*) {
              encoded = true;
              return false;
          }) && !encoded,
          "a directory is rejected before encoding a replacement");
    {
        TarWriter tar(file);
        tar.add("capture/info.txt", "hello\n", 6);
        tar.add("capture/empty", "", 0);
        const std::vector<uint8_t> block(512, 0x55);
        tar.add("capture/block.bin", block.data(), block.size());
        check(!std::filesystem::exists(file), "a capture is hidden until it is complete");
        check(tar.close(), "a tar is written");
        const bool closed = tar.close();
        check(closed, "closing a completed archive confirms the earlier result");
        if (closed) {
            tar.add("capture/late", "x", 1);
            check(!tar.add_file("capture/late-file", file) && tar.ok() && tar.close(),
                  "adding to a closed archive preserves the completed result");
        }
    }
    std::string t;
    {
        std::ifstream in(file, std::ios::binary);
        std::stringstream buf;
        buf << in.rdbuf();
        t = buf.str();
    }
    // 512 + 512, 512, 512 + 512, and the two empty blocks at the end.
    check(t.size() == 512 * 7, "headers, contents padded to 512, two empty blocks at the end");
    const auto header_ok = [&](size_t from, const char* name, unsigned long size) {
        if (from + 512 > t.size()) return false;
        const char* hd = t.data() + from;
        unsigned sum = 0;
        for (int i = 0; i < 512; ++i) sum += i >= 148 && i < 156 ? 0x20u : static_cast<unsigned char>(hd[i]);
        return std::strcmp(hd, name) == 0 && std::strtoul(hd + 124, nullptr, 8) == size && std::strtoul(hd + 148, nullptr, 8) == sum &&
               hd[156] == 0x30 && std::memcmp(hd + 257, "ustar", 6) == 0 && hd[263] == 0x30 && hd[264] == 0x30;
    };
    check(header_ok(0, "capture/info.txt", 6) && t.compare(512, 6, "hello\n") == 0, "the first file's header, checksum and contents");
    check(header_ok(1024, "capture/empty", 0) && header_ok(1536, "capture/block.bin", 512), "an empty file and one of exactly a block");
    const auto rejected = file.parent_path() / (file.filename().string() + ".rejected");
    {
        TarWriter tar(file);
        check(!tar.ok() && !tar.close(), "an existing capture is kept");
    }
    check(std::filesystem::exists(file) && std::filesystem::file_size(file) == t.size(),
          "refusing an existing capture preserves its bytes");

    auto invalid = file;
    invalid += ".invalid";
    {
        TarWriter tar(invalid);
        tar.add(std::string(101, 'n'), "x", 1);
        check(!tar.ok() && !tar.close(), "a name too long for the header is refused, not cut short");
    }
    check(!std::filesystem::exists(invalid), "failed captures are removed");
    {
        TarWriter tar(invalid);
        tar.add(std::string("x\0y", 3), "x", 1);
        check(!tar.ok() && !tar.close(), "an embedded NUL is refused");
    }
    for (const char* name : {"/absolute", "capture//empty", "capture/../above", "capture/./dot", "C:/drive", "a\\b", "control\n"}) {
        TarWriter tar(invalid);
        tar.add(name, "x", 1);
        check(!tar.ok() && !tar.close(), "ambiguous member paths are refused");
    }
    {
        TarWriter tar(invalid);
        tar.add("invalid", nullptr, 1);
        check(!tar.ok() && !tar.close(), "a missing data buffer is refused");
    }
    if constexpr (sizeof(size_t) >= 8) {
        TarWriter tar(invalid);
        tar.add("oversize", "x", static_cast<size_t>(uint64_t{1} << 33));
        check(!tar.ok() && !tar.close(), "a size too large for ustar is refused");
    }
    {
        TarWriter tar(invalid);
        check(!tar.add_file("directory", file.parent_path()) && tar.ok(), "a directory is skipped");
        check(tar.add_file("input.tar", file), "the source file is copied into the archive");
    }
    check(!std::filesystem::exists(invalid), "unfinished captures are removed");
    {
        TarWriter first(invalid), second(invalid);
        check(first.ok() && second.ok(), "two captures can stage independently");
        first.add("first", "x", 1);
        second.add("second", "y", 1);
        check(first.close() && !second.close(), "only the first publisher can claim the filename");
        std::ifstream in(invalid, std::ios::binary);
        char name[7]{};
        in.read(name, 6);
        check(in && std::strcmp(name, "first") == 0, "the second publisher preserves the completed archive");
    }
    {
        auto with_prefix = file;
        with_prefix += ".prefix";
        const std::string basename(100, 'n'), prefix(155, 'd');
        TarWriter arch(with_prefix);
        arch.add(basename, "x", 1);
        arch.add(prefix + "/" + basename, "y", 1);
        check(arch.close(), "ustar accepts full-length name and prefix fields");
        std::ifstream in(with_prefix, std::ios::binary);
        char header[512];
        in.read(header, sizeof header);
        check(in && std::string_view(header, 100) == basename && header[345] == '\0',
              "a full filename occupies the entire name field");
        in.seekg(1024);
        in.read(header, sizeof header);
        check(in && std::string_view(header, 100) == basename && std::string_view(header + 345, 155) == prefix,
              "the directory prefix and final name are written in their separate fields");
        in.close();
        std::filesystem::remove(with_prefix);
    }
    {
        auto parent = file.parent_path();
#ifdef _WIN32
        const auto native = parent.native();
        if (!native.starts_with(L"\\\\?\\"))
            parent = native.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + native.substr(2) : L"\\\\?\\" + native;
#endif
        auto name = file.stem().string();
        name.resize(250, 'z');
        const auto long_output = parent / (name + ".tar");
        TarWriter arch(long_output);
        arch.add("frame", "x", 1);
        check(arch.close() && std::filesystem::is_regular_file(long_output), "a valid long basename leaves space for staging");
        std::filesystem::remove(long_output);
    }
    {
        const auto original = std::filesystem::current_path();
        auto directory = file;
        directory += ".cwd";
        const auto first = directory / "first";
        const auto second = directory / "second";
        std::filesystem::create_directories(first);
        std::filesystem::create_directories(second);
        std::filesystem::current_path(first);
        TarWriter relative("capture.tar");
        {
            TarWriter unfinished("unfinished.tar");
            check(relative.ok() && unfinished.ok(), "relative captures stage in the starting directory");
            std::filesystem::current_path(second);
        }
        relative.add("frame", "x", 1);
        check(relative.close() && std::filesystem::is_regular_file(first / "capture.tar") &&
                  std::filesystem::is_empty(second),
              "a working-directory change preserves the intended archive destination");
        check(std::distance(std::filesystem::directory_iterator(first), std::filesystem::directory_iterator{}) == 1,
              "a working-directory change leaves no abandoned staging files");
        std::filesystem::current_path(original);
        std::filesystem::remove_all(directory);
    }
    {
        // F9's pictures kept raw and made into PNGs on the file thread (CaptureFrames): the archive is
        // byte for byte what encoding each picture as it was taken (the old way) wrote, past the raw
        // limit too, and the thread that presents spends next to nothing on a picture.
        const uint32_t fw = 1920, fh = 1080;
        std::vector<std::vector<uint8_t>> pictures(4);
        for (size_t n = 0; n < pictures.size(); ++n) {
            pictures[n].resize(size_t{fw} * fh * 4);
            for (size_t i = 0; i < pictures[n].size(); ++i) pictures[n][i] = uint8_t(i * 7 + n * 31 + (i >> 12));
        }
        const auto tar_bytes = [](const std::filesystem::path& archive, const std::vector<std::vector<uint8_t>>& pngs) {
            {
                TarWriter tar(archive);
                for (size_t i = 0; i < pngs.size(); ++i) tar.add("c/frame_" + std::to_string(i + 1) + ".png", pngs[i].data(), pngs[i].size());
                tar.add_text("c/info.txt", "the same\n");
                if (!tar.close()) return std::vector<uint8_t>{};
            }
            std::ifstream in(archive, std::ios::binary);
            std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            in.close();
            std::error_code gone;
            std::filesystem::remove(archive, gone);
            // Each header's time (and so its checksum) is when it was written: left out of the comparison.
            for (size_t at_header = 0; at_header + 512 <= bytes.size() && bytes[at_header];) {
                const uint64_t size = std::strtoull(std::string(reinterpret_cast<const char*>(&bytes[at_header + 124]), 11).c_str(), nullptr, 8);
                std::fill(bytes.begin() + std::ptrdiff_t(at_header + 136), bytes.begin() + std::ptrdiff_t(at_header + 156), uint8_t(0));
                at_header += 512 + (size + 511) / 512 * 512;
            }
            return bytes;
        };
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const std::string tag = std::to_string(std::random_device{}());
        std::vector<std::vector<uint8_t>> old_pngs;
        for (const auto& picture : pictures) old_pngs.push_back(png_rgb(picture, fw, fh));
        const std::vector<uint8_t> old_tar = tar_bytes(dir / ("qilin_capture_old-" + tag + ".tar"), old_pngs);
        for (const size_t limit : {CaptureFrames::kRawLimit, size_t{fw} * fh * 4 * 2 + 1}) {
            CaptureFrames frames(limit);
            std::vector<CaptureFrames::Kept> kept;
            for (const auto& picture : pictures) kept.push_back(frames.add(std::vector<uint8_t>(picture), fw, fh));
            const bool none_refused = frames.size() == pictures.size();
            const bool bounded = frames.raw_bytes() <= limit;
            std::vector<std::vector<uint8_t>> new_pngs;
            std::thread writer([&] { new_pngs = frames.take_pngs(); });  // (as the file thread does)
            writer.join();
            const std::vector<uint8_t> new_tar = tar_bytes(dir / ("qilin_capture_new-" + tag + ".tar"), new_pngs);
            const bool spilled = limit == CaptureFrames::kRawLimit
                                     ? kept == std::vector<CaptureFrames::Kept>(4, CaptureFrames::Kept::raw)
                                     : kept == std::vector<CaptureFrames::Kept>{CaptureFrames::Kept::raw, CaptureFrames::Kept::raw,
                                                                                CaptureFrames::Kept::first_encoded, CaptureFrames::Kept::encoded};
            check(none_refused && bounded && spilled && frames.empty() && frames.raw_bytes() == 0,
                  limit == CaptureFrames::kRawLimit ? "capture frames: all four 1080p pictures kept raw within the limit"
                                                    : "capture frames: past the raw limit the rest are encoded at once, said the first time");
            check(new_pngs == old_pngs && !old_tar.empty() && new_tar == old_tar,
                  limit == CaptureFrames::kRawLimit ? "capture frames: the PNGs made on the writer thread give the same archive bytes"
                                                    : "capture frames: with some encoded at once, the same archive bytes");
        }
        CaptureFrames refused;
        check(refused.add(std::vector<uint8_t>(15), 2, 2) == CaptureFrames::Kept::none &&
                  refused.add(std::vector<uint8_t>(16), 0, 4) == CaptureFrames::Kept::none && refused.empty(),
              "capture frames: what png_rgb would refuse isn't kept (no frame left out later)");
        // The main thread's time per capture: four PNGs made (before) against four pictures kept (now).
        double before_ms = 1e9, now_ms = 1e9;
        for (int round = 0; round < 3; ++round) {
            auto start = std::chrono::steady_clock::now();
            size_t made = 0;
            for (const auto& picture : pictures) made += png_rgb(picture, fw, fh).size();
            before_ms = std::min(before_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            std::vector<std::vector<uint8_t>> copies = pictures;  // (read back already, in the game: not timed)
            CaptureFrames frames;
            start = std::chrono::steady_clock::now();
            for (auto& copy : copies) frames.add(std::move(copy), fw, fh);
            now_ms = std::min(now_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            if (made == 0) before_ms = 0;
        }
        std::printf("note: four 1920x1080 F9 pictures on the presenting thread: %.2f ms encoded there, %.3f ms kept raw (best of 3)\n",
                    before_ms, now_ms);
    }
    std::error_code ec;
    std::filesystem::remove(file, ec);
    std::filesystem::remove(invalid, ec);
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
