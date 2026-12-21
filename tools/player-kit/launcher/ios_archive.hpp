#pragma once

#include <algorithm>
#include <chrono>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "hash.hpp"
#include "kit.hpp"
#include "platform.hpp"

namespace qilin::launcher::ios {

inline std::expected<std::string, std::string> archive_tree_digest(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto native = long_path(root);
    fs::recursive_directory_iterator it(native, ec), end;
    if (ec == std::errc::no_such_file_or_directory) return std::string();
    std::vector<std::pair<std::string, fs::path>> files;
    for (; !ec && it != end; it.increment(ec)) {
        const auto entry = it->status(ec);
        if (ec) break;
        if (!fs::is_regular_file(entry)) continue;
        auto relative = generic_path_text(it->path().lexically_relative(native));
        if (!relative) return std::unexpected("Can't list " + show(root) + ": a filename has no UTF-8 spelling.");
        files.emplace_back(std::move(*relative), it->path());
    }
    if (ec) return std::unexpected("Can't list " + show(root) + ": " + ec.message() + ".");
    if (files.empty()) return std::string();
    std::ranges::sort(files);
    Sha256 tree;
    for (const auto& [name, path] : files) {
        const auto digest = sha256_file(path);
        if (!digest) return std::unexpected(digest.error());
        tree.add(sha256_hex(name));
        tree.add(*digest);
    }
    return tree.hex();
}

inline std::filesystem::path lifted_archive_stamp(const std::filesystem::path& archive) {
    auto path = archive;
    path += ".stamp";
    return path;
}

inline bool reusable_lifted_archive(const std::filesystem::path& archive, std::string_view recipe,
                                   std::string_view sources, bool allow_missing_sources) {
    const auto stamp = read_file(lifted_archive_stamp(archive), 196);
    if (!stamp || stamp->size() != 195 || (*stamp)[64] != '\n' || (*stamp)[129] != '\n' || (*stamp)[194] != '\n') return false;
    const std::string_view record(*stamp);
    if (record.substr(0, 64) != recipe) return false;
    if (sources.empty() ? !allow_missing_sources : record.substr(65, 64) != sources) return false;
    const auto contents = sha256_file(archive);
    return contents && *contents == record.substr(130, 64);
}

inline std::expected<void, std::string> publish_lifted_archive(const std::filesystem::path& staged,
                                                               const std::filesystem::path& archive,
                                                               std::string_view recipe, std::string_view sources) {
    std::error_code ec;
    const auto path = long_path(staged);
    const bool complete = std::filesystem::is_regular_file(path, ec) && std::filesystem::file_size(path, ec) > 8 && !ec;
    if (!complete) return std::unexpected("libtool produced no usable iOS archive.");
    const auto contents = sha256_file(path);
    if (!contents) return std::unexpected(contents.error());
    const auto publication = rename_over(path, long_path(archive));
    if (!publication) return std::unexpected("Can't replace the iOS archive: " + publication.error() + ".");
    return write_file(lifted_archive_stamp(archive), std::string(recipe) + "\n" + std::string(sources) + "\n" + *contents + "\n");
}

struct ArchiveStage {
    std::filesystem::path directory;
    ~ArchiveStage() {
        std::error_code ignored;
        if (!directory.empty()) std::filesystem::remove_all(long_path(directory), ignored);
    }
};

inline std::expected<std::filesystem::path, std::string> reserve_archive_stage(const std::filesystem::path& work) {
    const auto clock = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto path = work / (".ios-archive-" + std::to_string(clock) + "-" + std::to_string(attempt));
        std::error_code ec;
        if (std::filesystem::create_directory(long_path(path), ec)) return path;
        if (ec && ec != std::errc::file_exists) return std::unexpected(ec.message());
    }
    return std::unexpected("all temporary archive names are occupied");
}

}  // namespace qilin::launcher::ios
