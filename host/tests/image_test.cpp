#include "qilin/host/image.hpp"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

// The fast reader and writer of PNG files (png_read.cpp, png_write.cpp) against SDL's own; the number that failed.
static unsigned fast_png() {
    namespace fs = std::filesystem;
    using namespace qilin::host;
    const fs::path root = fs::temp_directory_path() / ("qilin-image-test-" + std::to_string(std::random_device{}()));
    fs::create_directory(root);
    std::string error;
    unsigned failures = 0;
    const auto check = [&](bool ok, const char* message) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", message);
        if (!ok) std::fprintf(stderr, "%s\n", error.c_str()), ++failures;
    };
    const auto bytes_of = [](const std::vector<uint32_t>& pixels) {
        std::vector<uint8_t> out(pixels.size() * 4);
        if (!out.empty()) std::memcpy(out.data(), pixels.data(), out.size());
        return out;
    };
    // The fast reader against SDL's own, on every filter, in RGB and RGBA, whole and damaged.
    const auto by_sdl = [&](const fs::path& file, uint32_t& sw, uint32_t& sh) {
        std::vector<uint8_t> all;
        SDL_Surface* read = SDL_LoadPNG(file.string().c_str());
        SDL_Surface* as = read ? SDL_ConvertSurface(read, SDL_PIXELFORMAT_RGBA32) : nullptr;
        if (as) {
            sw = uint32_t(as->w), sh = uint32_t(as->h);
            for (int y = 0; y < as->h; ++y) {
                const auto* row = static_cast<const uint8_t*>(as->pixels) + size_t(y) * size_t(as->pitch);
                all.insert(all.end(), row, row + size_t(as->w) * 4);
            }
        }
        SDL_DestroySurface(as);
        SDL_DestroySurface(read);
        return all;
    };
    std::minstd_rand noise(5);
    for (const size_t channels : {size_t{3}, size_t{4}}) {
        constexpr uint32_t kW = 37, kH = 23;
        std::vector<uint8_t> raw;
        for (uint32_t y = 0; y < kH; ++y) {
            raw.push_back(uint8_t((y + 4) % 5));  // (the first row's is Paeth's)
            for (size_t i = 0; i < kW * channels; ++i) raw.push_back(uint8_t(noise() >> 8));
        }
        std::vector<uint8_t> made{137, 80, 78, 71, 13, 10, 26, 10};
        const auto put32 = [&](uint32_t v) { for (int i = 24; i >= 0; i -= 8) made.push_back(uint8_t(v >> i)); };
        const auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
            put32(uint32_t(data.size()));
            const size_t from = made.size();
            made.insert(made.end(), type, type + 4);
            made.insert(made.end(), data.begin(), data.end());
            uint32_t crc = SDL_crc32(0, made.data() + from, made.size() - from);
            put32(crc);
        };
        chunk("IHDR", {0, 0, 0, uint8_t(kW), 0, 0, 0, uint8_t(kH), 8, uint8_t(channels == 4 ? 6 : 2), 0, 0, 0});
        std::vector<uint8_t> z{0x78, 0x01, 1, uint8_t(raw.size()), uint8_t(raw.size() >> 8), uint8_t(~raw.size()), uint8_t(~raw.size() >> 8)};
        z.insert(z.end(), raw.begin(), raw.end());
        uint32_t a = 1, b = 0;
        for (const uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
        for (const uint32_t v : {b >> 8, b, a >> 8, a}) z.push_back(uint8_t(v));
        const auto half = z.begin() + 400;
        chunk("IDAT", {z.begin(), half});
        chunk("IDAT", {half, z.end()});
        chunk("IEND", {});
        const auto file = root / (channels == 4 ? "rgba.png" : "rgb.png");
        const auto put = [&](const fs::path& to, const std::vector<uint8_t>& data) {
            std::ofstream(to, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        };
        put(file, made);
        uint32_t sw = 0, sh = 0, lw = 0, lh = 0;
        std::vector<uint32_t> got;
        const auto expected = by_sdl(file, sw, sh);
        check(load_png(file, lw, lh, got, error) && lw == kW && lh == kH && sw == kW && bytes_of(got) == expected,
              channels == 4 ? "every filter, RGBA, as SDL reads it" : "every filter, RGB, as SDL reads it");
    }
    {   // Packed: long and short copies, noise and flat parts.
        constexpr uint32_t kW = 301, kH = 211;
        std::vector<uint8_t> picture(size_t{kW} * kH * 4);
        for (size_t i = 0; i < picture.size(); ++i)
            picture[i] = i < 60000 ? uint8_t(noise() >> 9) : i < 120000 ? uint8_t(i / 4 % 7) : i < 180000 ? uint8_t(i >> 9) : uint8_t{9};
        const auto file = root / "packed.png", bad = root / "bad.png";
        uint32_t lw = 0, lh = 0;
        std::vector<uint32_t> got;
        check(save_png(file, kW, kH, reinterpret_cast<const uint32_t*>(picture.data()), error) && load_png(file, lw, lh, got, error) && bytes_of(got) == picture, "a packed picture");
        std::vector<char> whole(static_cast<size_t>(fs::file_size(file)));
        std::ifstream(file, std::ios::binary).read(whole.data(), std::streamsize(whole.size()));
        bool sane = true;
        for (int round = 0; round < 60; ++round) {  // (whatever comes of it: no crash, and never pixels of another size)
            auto damaged = whole;
            if (round % 3 == 0) damaged.resize(33 + noise() % (damaged.size() - 33));
            else for (int n = 0; n < 1 + round % 4; ++n) damaged[33 + noise() % (round < 30 ? 200 : damaged.size() - 33)] = char(noise() >> 7);
            std::ofstream(bad, std::ios::binary).write(damaged.data(), std::streamsize(damaged.size()));
            got.assign(1, 0);
            if (load_png(bad, lw, lh, got, error)) sane = sane && got.size() * 4 == picture.size();
        }
        check(sane, "damaged pictures do no harm");
    }
#if defined(_WIN32)
    {
        const auto deep = root / std::wstring(180, L'a') / std::wstring(180, L'b');
        auto native_dir = deep;
        native_dir.make_preferred();
        const fs::path extended(L"\\\\?\\" + native_dir.native());
        const auto image = deep / fs::path(u8"long-\u4fdd\u5b58.png");
        std::error_code setup;
        fs::create_directories(extended, setup);
        const std::vector<uint32_t> sample{0x7f332211u};
        std::vector<uint32_t> came;
        std::string why;
        uint32_t w = 0, h = 0;
        const bool roundtrip = !setup && save_png(image, 1, 1, sample.data(), why) &&
            load_png(image, w, h, came, why) && w == 1 && h == 1 && came == sample;
        if (!roundtrip) std::fprintf(stderr, "long PNG: %s\n", why.c_str());
        check(roundtrip, "PNG round trip past the Windows path limit");
        fs::remove_all(extended.parent_path(), setup);
    }
#endif
    std::error_code ec;
    fs::remove_all(root, ec);
    return failures;
}

int main() {
    if (fast_png() != 0) return 1;
    using namespace qilin::host;
    namespace fs = std::filesystem;
    const fs::path file = fs::temp_directory_path() / ("qilin-image-test-" + std::to_string(std::random_device{}()) + ".png");
    const uint32_t pixel = 0xff334455;
    std::string error;
    if (save_new_png(file, 1, 1, &pixel, error) != NewPng::written) {
        std::fprintf(stderr, "fixture PNG: %s\n", error.c_str());
        return 1;
    }
    auto name = file.native();
    name.push_back(fs::path::value_type{});
    name += fs::path("suffix").native();
    const fs::path invalid(name);
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> pixels;
    const bool loaded = load_png(file, width, height, pixels, error) &&
        width == 1 && height == 1 && pixels.size() == 1 && pixels.front() == pixel;
    const bool rejects_read = !load_png(invalid, width, height, pixels, error) && !error.empty();
    const bool rejects_write = save_new_png(invalid, 1, 1, &pixel, error) == NewPng::failed && !error.empty();
#ifdef _WIN32
    const fs::path unrepresentable = file.parent_path() / std::wstring(1, static_cast<wchar_t>(0xd800));
    const bool reports_bad_encoding = !load_png(unrepresentable, width, height, pixels, error) && !error.empty();
#else
    const bool reports_bad_encoding = true;
#endif
    std::error_code cleanup;
    fs::remove(file, cleanup);
    if (loaded && rejects_read && rejects_write && reports_bad_encoding && !cleanup) return 0;
    std::fprintf(stderr, "PNG round trip %d, rejected truncated read %d and dump %d, reported encoding error %d, cleanup %d\n",
        loaded, rejects_read, rejects_write, reports_bad_encoding, !cleanup);
    return 1;
}
