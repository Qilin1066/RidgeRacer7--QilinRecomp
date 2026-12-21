#include "qilin/host/image.hpp"

#include <cstdio>
#include <random>

int main() {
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
