#include "qilin/host/image.hpp"
#include "qilin/host/capture.hpp"
#include "qilin/path.hpp"
#include "png_read.hpp"
#include "png_write.hpp"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <memory>
#include <optional>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace qilin::host {

namespace {

std::filesystem::path png_path(const std::filesystem::path& file) {
#if defined(_WIN32)
    const auto& name = file.native();
    if (name.starts_with(L"\\\\?\\") || name.starts_with(L"\\\\.\\")) return file;
    std::error_code ec;
    auto absolute = std::filesystem::absolute(file, ec).lexically_normal().make_preferred();
    if (ec || absolute.native().size() < 248) return file;
    const auto& full = absolute.native();
    if (full.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
#else
    return file;
#endif
}

bool valid_path(const std::filesystem::path& path) {
    return !path.empty() && path.native().find(std::filesystem::path::value_type{}) == std::filesystem::path::string_type::npos;
}

std::optional<std::string> utf8(const std::filesystem::path& path) {
    try {
        const auto name = path.u8string();
        return std::string(name.begin(), name.end());
    } catch (const std::runtime_error&) {  // (libc++ throws no more than this for text it can't convert)
        return std::nullopt;
    }
}

}  // namespace

static bool save_png_impl(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint32_t* rgba, std::string& error, bool create) {
    if (width == 0 || height == 0 || width > 16384 || height > 16384) return error = "an empty or too large picture", false;
    if (!rgba) return error = "missing picture pixels", false;
    error.clear();
    std::vector<uint8_t> png;
    try {
        png = png_file(reinterpret_cast<const uint8_t*>(rgba), width, height, true);
    } catch (const std::bad_alloc&) {
        return error = "no memory for the PNG file", false;
    }
    const auto encode = [&](std::FILE* staged) {
        const bool written = std::fwrite(png.data(), 1, png.size(), staged) == png.size();
        if (!written) error = "Could not write complete PNG data";
        return written;
    };
    const bool ok = create ? write_new_capture(file, encode) : replace_capture(file, encode);
    if (!ok && error.empty()) error = "Could not publish PNG: " + utf8(file).value_or("filename has no UTF-8 spelling");
    return ok;
}

bool save_png(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint32_t* rgba, std::string& error) {
    if (!valid_path(file)) return error = "Invalid PNG destination path", false;
    return save_png_impl(png_path(file), width, height, rgba, error, false);
}

NewPng save_new_png(const std::filesystem::path& requested, uint32_t width, uint32_t height, const uint32_t* rgba, std::string& error) {
    if (!valid_path(requested)) {
        error = "Invalid PNG path";
        return NewPng::failed;
    }
    const auto file = png_path(requested);
    const auto existing = [&]() -> std::optional<NewPng> {
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(file, ec);
        if (status.type() == std::filesystem::file_type::not_found) return std::nullopt;
        if (std::filesystem::is_regular_file(status) ||
            (std::filesystem::is_symlink(status) && std::filesystem::is_regular_file(file, ec))) {
            error.clear();
            return NewPng::kept;
        }
        error = "PNG destination is not a regular file: " + utf8(file).value_or("filename has no UTF-8 spelling");
        return NewPng::failed;
    };
    if (const auto result = existing()) return *result;
    if (save_png_impl(file, width, height, rgba, error, true)) return NewPng::written;
    if (const auto result = existing()) return *result;
    return NewPng::failed;
}

bool load_png(const std::filesystem::path& requested, uint32_t& width, uint32_t& height, std::vector<uint32_t>& rgba, std::string& error) {
    if (!valid_path(requested)) return error = "Invalid PNG path", false;
    const auto file = png_path(requested);
    const auto name = utf8(file);
    if (!name) return error = "PNG filename has no UTF-8 spelling", false;
    std::error_code file_error;
    if (!std::filesystem::is_regular_file(file, file_error))
        return error = "Cannot read PNG file: " + *name, false;
    // The whole file in one go (a stream of small reads and seeks took a system call each).
    std::vector<uint8_t> bytes;
    size_t size = 0;
    {
        const auto close_file = [](std::FILE* stream) { std::fclose(stream); };
        const std::unique_ptr<std::FILE, decltype(close_file)> input(qilin::open_file(file, "rb"), close_file);
        if (!input) return error = "Cannot open PNG file: " + *name, false;
        const auto there = std::filesystem::file_size(file, file_error);
        if (file_error || there < 24) return error = "invalid PNG file", false;
        if (there > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) return error = "a PNG file of more than 2 GB", false;
        size = static_cast<size_t>(there);
        try {
            bytes.resize(size + kPngPadding);
        } catch (const std::bad_alloc&) {
            return error = "no memory for the PNG file", false;
        }
        if (std::fread(bytes.data(), 1, size, input.get()) != size) return error = "Could not read PNG data", false;
    }
    const uint8_t* const header = bytes.data();
    constexpr uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    if (std::memcmp(header, signature, sizeof signature) != 0) return error = "invalid PNG header", false;
    const auto be32 = [&](size_t i) {
        return uint32_t{header[i]} << 24 | uint32_t{header[i + 1]} << 16 | uint32_t{header[i + 2]} << 8 | header[i + 3];
    };
    const auto w = be32(16), h = be32(20);
    if (!w || !h || w > 16384 || h > 16384) return error = "an empty or too large picture", false;
    if (w > static_cast<uint32_t>(std::numeric_limits<int>::max() / 4) ||
        h > static_cast<uint32_t>(std::numeric_limits<int>::max()) || uint64_t{w} * h > rgba.max_size())
        return error = "PNG dimensions exceed the pixel buffer limits", false;
    // The usual kinds by the reader made for them, the rest by SDL's.
    try {
        std::vector<uint32_t> pixels;
        if (png_pixels({bytes.data(), size}, w, h, pixels)) {
            rgba = std::move(pixels);
            width = w;
            height = h;
            error.clear();
            return true;
        }
    } catch (const std::bad_alloc&) {
        return error = "Cannot allocate PNG pixels", false;
    }
    const std::unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)> stream(SDL_IOFromConstMem(bytes.data(), size), SDL_CloseIO);
    if (!stream) return error = SDL_GetError(), false;
    using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
    Surface loaded(SDL_LoadPNG_IO(stream.get(), false), SDL_DestroySurface);
    if (!loaded) return error = SDL_GetError(), false;
    if (loaded->w != static_cast<int>(w) || loaded->h != static_cast<int>(h))
        return error = "PNG dimensions differ from header", false;
    // SDL_ConvertSurface makes a copy even if the format already matches.
    if (loaded->format != SDL_PIXELFORMAT_RGBA32 || SDL_SurfaceHasColorKey(loaded.get())) {
        Surface converted(SDL_ConvertSurface(loaded.get(), SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
        if (!converted) return error = SDL_GetError(), false;
        loaded = std::move(converted);
    }
    if (!SDL_LockSurface(loaded.get())) return error = SDL_GetError(), false;
    const std::unique_ptr<SDL_Surface, decltype(&SDL_UnlockSurface)> locked(loaded.get(), SDL_UnlockSurface);
    const size_t row_bytes = size_t{w} * sizeof(uint32_t);
    if (!loaded->pixels || loaded->pitch < static_cast<int>(row_bytes))
        return error = "PNG decoder returned an invalid pixel buffer", false;
    try {
        rgba.resize(size_t{w} * h);
    } catch (const std::bad_alloc&) {
        return error = "Cannot allocate PNG pixels", false;
    }
    const auto* row = static_cast<const uint8_t*>(loaded->pixels);
    for (uint32_t y = 0; y < h; ++y)
        std::memcpy(rgba.data() + size_t{y} * w, row + size_t{y} * static_cast<size_t>(loaded->pitch), row_bytes);
    width = w;
    height = h;
    error.clear();
    return true;
}


}  // namespace qilin::host
