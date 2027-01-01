#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "disc_files.hpp"
#include "hash.hpp"
#include "kit.hpp"
#include "platform.hpp"

namespace qilin::launcher::ios {

struct TransferFile {
    std::filesystem::path source;
    std::string destination;  // relative to Documents
    std::uint64_t size = 0;
    std::filesystem::file_time_type modified;
    bool extra = false;  // from the folder beside the game's (ios_extra)
};

struct TransferPlan {
    std::vector<TransferFile> files;  // the game's, then the extra ones
    std::uint64_t total = 0;
    std::string fingerprint;        // of the game's
    std::string extra_fingerprint;  // of the extra ones; "" without any
};

// `extra`: a folder of files the game reads too that isn't in `selected` (game.txt's ios_extra), copied as `extra_as` in it.
// A file the selected folder has there itself is the one copied.
inline std::expected<TransferPlan, std::string> plan_transfer(const std::filesystem::path& selected, const std::filesystem::path& extra = {},
                                                              std::string_view extra_as = {}) {
    namespace fs = std::filesystem;
    if (selected.empty()) return std::unexpected("Choose the game files before installing.");
    std::error_code ec;
    auto source = fs::absolute(selected, ec).lexically_normal();
    if (ec) return std::unexpected("Can't resolve " + show(selected) + ": " + ec.message() + ".");
    if (source.filename().empty() && source != source.root_path()) source = source.parent_path();
    const auto status = fs::status(long_path(source), ec);
    if (ec) return std::unexpected("Can't inspect " + show(source) + ": " + ec.message() + ".");
    if (!fs::is_directory(status) && !fs::is_regular_file(status))
        return std::unexpected(show(source) + " is not a regular file or folder.");
    const auto local_root = fs::canonical(long_path(fs::is_directory(status) ? source : source.parent_path()), ec);
    if (ec) return std::unexpected("Can't resolve the folder for " + show(source) + ": " + ec.message() + ".");
    const auto top = show(source.filename());
    TransferPlan plan;
    Sha256 fingerprint;
    const auto add = [&](const fs::path& full, std::string name, const fs::path& root) -> std::expected<void, std::string> {
        if (name.empty() || name.starts_with('/') || name.find('\\') != std::string::npos ||
            name.find(':') != std::string::npos || std::ranges::any_of(name, [](unsigned char c) { return c < 32; }))
            return std::unexpected("Can't copy " + show(full) + ": invalid Documents path.");
        const auto real = fs::canonical(long_path(full), ec);
        if (ec) return std::unexpected("Can't open " + show(full) + ": " + ec.message() + ".");
        const auto relative = real.lexically_relative(root);
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
            return std::unexpected("Can't copy " + show(full) + ": it points outside the game folder.");
        if (!fs::is_regular_file(real, ec))
            return std::unexpected("Can't copy " + show(full) + ": expected a regular file.");
        const auto length = fs::file_size(real, ec);
        if (ec) return std::unexpected("Can't inspect " + show(full) + ": " + ec.message() + ".");
        const auto modified = fs::last_write_time(real, ec);
        if (ec) return std::unexpected("Can't inspect " + show(full) + ": " + ec.message() + ".");
        if (length > std::numeric_limits<std::uint64_t>::max() - plan.total ||
            plan.files.size() == std::numeric_limits<int>::max())
            return std::unexpected("The game data is too large to transfer.");
        plan.files.push_back({real, std::move(name), length, modified});
        plan.total += length;
        return {};
    };

    if (fs::is_directory(status)) {
        if (top.empty()) return std::unexpected("Choose the game's folder instead of a whole drive.");
        const auto native_source = long_path(source);
        for (fs::recursive_directory_iterator it(native_source, ec), end; !ec && it != end; it.increment(ec)) {
            const auto entry = it->status(ec);
            if (ec) break;
            if (!fs::is_regular_file(entry)) continue;
            const auto relative = it->path().lexically_relative(native_source).generic_u8string();
            if (auto saved = add(it->path(), top + "/" + std::string(relative.begin(), relative.end()), local_root); !saved)
                return std::unexpected(saved.error());
        }
        if (ec) return std::unexpected("Can't read " + show(source) + ": " + ec.message() + ".");
        if (plan.files.empty()) return std::unexpected("The game folder has no files to copy.");
        if (!extra.empty()) {
            const auto extra_root = fs::canonical(long_path(extra), ec);
            if (ec) return std::unexpected("Can't read " + show(extra) + ": " + ec.message() + ".");
            const std::size_t own = plan.files.size();
            for (fs::directory_iterator it(extra_root, ec), end; !ec && it != end; it.increment(ec)) {
                const auto entry = it->status(ec);
                if (ec) break;
                if (!fs::is_regular_file(entry)) continue;
                const std::string name = top + "/" + std::string(extra_as) + "/" + show(it->path().filename());
                if (std::any_of(plan.files.begin(), plan.files.begin() + static_cast<std::ptrdiff_t>(own), [&](const TransferFile& f) { return f.destination == name; })) continue;
                if (auto saved = add(it->path(), name, extra_root); !saved) return std::unexpected(saved.error());
                plan.files.back().extra = true;
            }
            if (ec) return std::unexpected("Can't read " + show(extra) + ": " + ec.message() + ".");
        }
        std::ranges::sort(plan.files, {}, [](const TransferFile& file) { return std::pair(file.extra, std::string_view(file.destination)); });
    } else {
        std::string extension = show(source.extension());
        for (char& c : extension)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        std::string descriptor;
        if (extension == ".cue" || extension == ".gdi") {
            auto text = read_file(source, 1 << 20);
            if (!text) return std::unexpected(text.error());
            descriptor = std::move(*text);
        }
        fingerprint.add(sha256_hex(descriptor));
        const auto names = disc_files(top, descriptor);
        if (!names) return std::unexpected("Can't list " + show(source) + ": " + names.error() + ".");
        for (const auto& name : *names) {
            const auto file = resolve_disc_track(long_path(source.parent_path() / from_utf8(name)));
            if (!file) return std::unexpected(file.error());
            if (auto saved = add(*file, name, local_root); !saved) return std::unexpected(saved.error());
        }
    }
    Sha256 extras;
    bool any_extra = false;
    for (const auto& file : plan.files) {
        Sha256& into = file.extra ? extras : fingerprint;
        any_extra = any_extra || file.extra;
        into.add(sha256_hex(file.destination));
        into.add(sha256_hex(show(file.source)));
        into.add(std::to_string(file.size) + ":" + file_timestamp(file.modified.time_since_epoch()) + "\n");
    }
    plan.fingerprint = fingerprint.hex();
    if (any_extra) plan.extra_fingerprint = extras.hex();
    return plan;
}

// Layout and timestamps alone cannot tell whether an existing device copy
// is current. Stream the contents through the same hash used by desktop builds.
// `extra`: of the extra files instead of the game's ("" without any).
inline std::expected<std::string, std::string> transfer_contents(
    const TransferPlan& plan, const std::atomic<bool>* cancel = nullptr, bool extra = false) {
    if (extra && plan.extra_fingerprint.empty()) return std::string();
    Sha256 fingerprint;
    fingerprint.add(extra ? plan.extra_fingerprint : plan.fingerprint);
    for (const auto& file : plan.files) {
        if (file.extra != extra) continue;
        const auto contents = sha256_file(file.source, cancel);
        if (!contents) return std::unexpected(contents.error());
        fingerprint.add(*contents);
    }
    return fingerprint.hex();
}

// The plan's files copied, but for those copied before that `present` finds on the device. The game's files and the extra ones
// have a fingerprint each in `record`: taken out (and `keep` called) before the first file of theirs is written, as a copy cut
// short leaves part of one, and the game's put in once all of its files are there. So changed fonts, or a copy that broke off in
// them, don't copy a game of gigabytes again. The extra files' is the caller's to put in, once all is looked at again.
// `copy` and `keep` answer why not; `unchanged`: whether the game's files are still those of the plan.
template <typename Present, typename Copy, typename Keep, typename Unchanged>
std::expected<void, std::string> copy_transfer(const TransferPlan& plan, const std::string& game, const std::string& extra, const std::string& disc,
                                               const Install* before, Install& record, Present present, Copy copy, Keep keep, Unchanged unchanged) {
    const bool game_before = before && matches_transfer(*before, game);
    const bool extra_before = before && !extra.empty() && before->extra_fingerprint == extra;
    for (std::size_t i = 0; i < plan.files.size(); ++i) {
        const TransferFile& file = plan.files[i];
        if (!(file.extra ? extra_before : game_before) || !present(file)) {
            std::string& noted = file.extra ? record.extra_fingerprint : record.transfer_fingerprint;
            if (!noted.empty() || (!file.extra && !record.disc.empty())) {
                noted.clear();
                if (!file.extra) record.disc.clear();
                if (auto kept = keep(); !kept) return kept;
            }
            if (auto copied = copy(file); !copied) return copied;
        }
        const bool games_last = !file.extra && i + 1 < plan.files.size() && plan.files[i + 1].extra;
        if (games_last && !matches_transfer(record, game) && unchanged()) {
            record.disc = disc;
            record.transfer_fingerprint = game;
            if (auto kept = keep(); !kept) return kept;
        }
    }
    return {};
}

}  // namespace qilin::launcher::ios
