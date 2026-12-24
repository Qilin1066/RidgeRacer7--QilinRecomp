// What the launcher's own file chooser (file_browser.hpp) lists of a folder.
// Without Dear ImGui, for the tests.
#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "desktop_text.hpp"
#include "kit.hpp"
#include "platform.hpp"

namespace qilin::launcher {

struct FolderEntry {
    std::string name;
    bool folder = false;
};

// The folders in `at`, then its files (`files`; of `extensions`, or all without any), each by name in any
// case: every one of them, as the player has no other way to one that is left out. Hidden ones aren't
// listed, as in a file manager. `problem`: why it couldn't be read, or empty.
inline std::vector<FolderEntry> list_folder(const std::filesystem::path& at, const std::vector<std::string>& extensions, bool files, std::string& problem) {
    namespace fs = std::filesystem;
    std::vector<FolderEntry> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_path(at), ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = show(it->path().filename());
        if (name.empty() || name.front() == '.') continue;
        std::error_code each;
        const bool folder = it->is_directory(each);
        if (!folder && (!files || !it->is_regular_file(each) || !(extensions.empty() || has_extension(name, extensions)))) continue;
        out.push_back({std::move(name), folder});
    }
    problem = ec ? ec.message() : std::string();
    std::ranges::sort(out, [](const FolderEntry& a, const FolderEntry& b) {
        if (a.folder != b.folder) return a.folder;
        return std::ranges::lexicographical_compare(a.name, b.name, [](char x, char y) { return small_letter(x) < small_letter(y); });
    });
    return out;
}

}  // namespace qilin::launcher
