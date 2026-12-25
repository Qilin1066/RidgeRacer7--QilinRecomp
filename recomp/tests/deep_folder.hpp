#pragma once
// A folder deep enough that its files' names pass Windows' 260 characters, named there as the launcher names one to the
// tools and the game: \\?\C:\..., where only '\' separates folders and a '/' makes the name invalid.
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace deep {
struct Folder {
    std::filesystem::path top, path;
    explicit Folder(std::string_view name) {
        top = std::filesystem::absolute(std::filesystem::temp_directory_path()) /
              (std::string(name) + "-" + std::to_string(std::random_device{}()));
#if defined(_WIN32)
        const std::wstring whole = top.make_preferred().native();
        if (!whole.starts_with(L"\\\\")) top = std::filesystem::path(L"\\\\?\\" + whole);
#endif
        path = top;
        for (int i = 0; i < 4; ++i) path /= std::string(60, 'd');
        std::filesystem::create_directories(path);
    }
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(top, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};
}  // namespace deep
