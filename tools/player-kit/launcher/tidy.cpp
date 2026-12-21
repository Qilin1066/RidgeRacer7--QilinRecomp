// Keeping the download's folder as the release made it (tidy.hpp).
#include "tidy.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <set>
#include <system_error>

#include "kit_text.hpp"
#include "platform.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

// Use the manifest's separators and Windows' Unicode filename comparison.
#if defined(_WIN32)
using PathKey = std::wstring;
using PathKeys = std::set<PathKey, WindowsFilenameLess>;

PathKey key(const fs::path& relative) {
    auto value = relative.generic_wstring();
    if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr))
        return {};
    return value;
}
#else
using PathKey = std::string;
using PathKeys = std::set<PathKey>;

PathKey key(const fs::path& relative) {
    std::u8string text;
    try {
        text = relative.generic_u8string();
    } catch (const std::system_error&) {
        return {};
    }
    std::string s(text.begin(), text.end());
#if defined(__APPLE__)
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    return s;
}
#endif


// Cleanup paths must remain below the download and must not traverse links.
bool cleanup_path(const fs::path& top, const fs::path& path) {
    std::error_code ec;
    const auto base = fs::absolute(top, ec).lexically_normal();
    if (ec) return false;
    const auto candidate = fs::absolute(path, ec).lexically_normal();
    if (ec) return false;
    const auto relative = candidate.lexically_relative(base);
    if (relative.empty() || relative == ".") return false;
    for (const auto& part : relative) if (part == "..") return false;
    const auto ordinary = [&](const fs::path& item) {
        const auto status = fs::symlink_status(long_path(item), ec);
        if (ec || !fs::exists(status) || fs::is_symlink(status)) return false;
#if defined(_WIN32)
        const DWORD attributes = GetFileAttributesW(long_path(item).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#endif
        return true;
    };
    fs::path current = base;
    if (!ordinary(current)) return false;
    for (const auto& part : relative) {
        current /= part;
        if (!ordinary(current)) return false;
    }
    return true;
}

std::string_view remembered_line(std::string_view text) {
    text = trim(text);
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    return trim(text.substr(0, text.find('\n')));
}

// Only remove a legacy record after a successful migration or after confirming
// that a regular destination already holds a remembered path.
bool migrate_disc(const Kit& kit, const fs::path& old, Tidied& out) {
    if (!cleanup_path(kit.top, old)) return false;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(long_path(old), ec)) || ec) return false;
    const auto destination = kit.disc_file();
    const auto status = fs::symlink_status(long_path(destination), ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        out.problems.push_back("cannot inspect remembered disc: " + ec.message()); return false;
    }
    if (fs::exists(status)) {
        if (!fs::is_regular_file(status)) { out.problems.push_back("remembered disc destination is not a regular file"); return false; }
        if (fs::equivalent(long_path(old), long_path(destination), ec)) return false;
        const auto remembered = read_file(destination, 64 * 1024);
        if (!remembered) { out.problems.push_back(remembered.error()); return false; }
        if (parse_remembered_disc(*remembered)) return true;
    }
    const auto text = read_file(old, 64 * 1024);
    if (!text) { out.problems.push_back(text.error()); return false; }
    const auto line = remembered_line(*text);
    if (line.empty()) return true;
    if (!parse_remembered_disc(line)) {
        out.problems.push_back(show(old) + ": invalid remembered disc path");
        return false;
    }
    if (const auto result = write_file(destination, line); !result) {
        out.problems.push_back(result.error()); return false;
    }
    return true;
}

void remove_file(const fs::path& top, const fs::path& p, Tidied& out) {
    if (!cleanup_path(top, p)) return;
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(long_path(p), ec);
    if (ec || !fs::is_regular_file(st)) return;  // missing, a folder or a link: left alone
    if (fs::remove(long_path(p), ec)) out.removed.push_back(p);
    else if (ec) out.problems.push_back(show(p) + ": " + ec.message());
}

// Removes what files.txt doesn't name under top\<folder>, then the folders
// left empty.
void keep_listed(const fs::path& top, const fs::path& folder, const PathKeys& listed, Tidied& out) {
    std::error_code ec;
    if (!cleanup_path(top, folder) || !fs::is_directory(fs::symlink_status(long_path(folder), ec))) return;
    std::vector<fs::path> files, folders;
    const auto native = long_path(folder);
    for (fs::recursive_directory_iterator it(native, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::file_status st = it->symlink_status(ec);
        if (ec) break;
        bool link = fs::is_symlink(st);
#if defined(_WIN32)
        const auto attributes = GetFileAttributesW(it->path().c_str());
        link = link || attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#endif
        if (link) {
            it.disable_recursion_pending();  // never into a link
            continue;
        }
        const auto path = folder / it->path().lexically_relative(native);
        if (fs::is_directory(st)) folders.push_back(path);
        else if (fs::is_regular_file(st)) {
            const auto entry = key(path.lexically_relative(top));
            if (!entry.empty() && !listed.contains(entry)) files.push_back(path);
        }
    }
    for (const fs::path& f : files) remove_file(top, f, out);
    // Deepest first, so a folder emptied by its children goes too.
    std::ranges::sort(folders, [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
    for (const fs::path& d : folders) {
        std::error_code e;
        if (cleanup_path(top, d) && fs::is_empty(long_path(d), e) && !e && fs::remove(long_path(d), e)) out.removed.push_back(d);
    }
}

// What older downloads of one game left behind (below).
void tidy_game(const Kit& kit, const PathKeys& listed, Tidied& out);

}  // namespace

Tidied tidy_folder(const Kit& kit) { return tidy_folder(std::vector<Kit>{kit}); }

Tidied tidy_folder(const std::vector<Kit>& kits) {
    Tidied out;
    if (kits.empty()) return out;
    const Kit& kit = kits.front();  // the download's folder and kit, the same for every game

    // kit\ and LICENSES\: exactly what this release holds.
    PathKeys listed;
    if (const auto text = read_file(kit.kit / "files.txt")) {
        bool valid = true;
        std::string_view rest = *text;
        if (rest.starts_with("\xEF\xBB\xBF")) rest.remove_prefix(3);
        while (!rest.empty()) {
            const size_t end = std::min(rest.find('\n'), rest.size());
            auto line = rest.substr(0, end);
            rest.remove_prefix(end < rest.size() ? end + 1 : end);
            if (line.ends_with('\r')) line.remove_suffix(1);
            if (line.empty()) continue;
            const auto path = from_utf8(line);
            if (line.contains('\0') || path.empty() || show(path) != line || path.has_root_path() ||
                std::ranges::any_of(path, [](const fs::path& part) { return part == ".."; })) {
                valid = false;
                break;
            }
            listed.insert(key(path.lexically_normal()));
        }
        // A list that doesn't name the files the launcher is reading from is
        // the wrong one (or damaged): then nothing is removed. Paths are the
        // download's (macOS: the app's), so the kit is Contents/Resources/kit
        // there; LICENSES is beside the kit.
        const fs::path kit_rel = kit.kit.lexically_relative(kit.top);
        if (valid && listed.contains(key(kit_rel / "game.txt")) && listed.contains(key(kit_rel / "files.txt")) &&
            listed.contains(key(kit_rel / from_utf8("qilin" + std::string(executable_suffix()))))) {
            keep_listed(kit.top, kit.kit, listed, out);
            keep_listed(kit.top, kit.kit.parent_path() / "LICENSES", listed, out);
        } else {
            listed.clear();
        }
    }

    // Then each game's own.
    for (const Kit& game : kits) tidy_game(game, listed, out);
    return out;
}

namespace {

void tidy_game(const Kit& kit, const PathKeys& listed, Tidied& out) {
    PathKeys retained;
    const auto absolute_key = [](const fs::path& path) {
        std::error_code ec;
        const auto absolute = fs::absolute(path, ec);
        return ec ? PathKey{} : key(absolute.lexically_normal());
    };
    const PathKeys protected_disc{absolute_key(kit.disc_file())};
    const auto protected_file = [&](const fs::path& file) {
        const auto absolute = absolute_key(file);
        return absolute.empty() || protected_disc.contains(absolute) ||
               listed.contains(key(file.lexically_normal().lexically_relative(kit.top.lexically_normal())));
    };
    const auto remove_legacy = [&](const fs::path& file) {
        if (!protected_file(file) && !retained.contains(absolute_key(file))) remove_file(kit.top, file, out);
    };
#if defined(_WIN32)
    std::error_code ec;
    // The top: what older Windows downloads kept there.
    const fs::path old_game = kit.top / from_utf8(kit.exe);
    for (const fs::path& p : {kit.top / from_utf8("Play " + kit.download_title + ".bat"), old_game, fs::path(old_game).concat(".previous"),
                              fs::path(old_game).concat(".new"), kit.top / "run.log", kit.top / "run-errors.log"})
        remove_legacy(p);

    // work\: Ninja's files, and play.ps1's remembered disc, kept if the
    // launcher has none yet.
    const fs::path old_disc = kit.work / "disc.txt";
    if (protected_file(old_disc) || !migrate_disc(kit, old_disc, out)) retained.insert(absolute_key(old_disc));
    for (const char* name : {"disc.txt", "disc.txt.tmp", "build.ninja", ".ninja_log", ".ninja_deps"}) {
        const auto path = kit.work / name;
        remove_legacy(path);
    }
    const auto objects = kit.work / "obj";
    for (fs::directory_iterator it(long_path(objects), ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".d") remove_legacy(objects / it->path().filename());  // Ninja's dependency files
#endif

    // This project's own leftovers, as its game.txt names them: where an
    // older download remembered the player's data (taken over if the
    // launcher remembers none yet), then the files themselves.
    for (const std::string& rel : kit.old_input_files) {
        const auto old = kit.top / from_utf8(rel);
        if (!protected_file(old) && migrate_disc(kit, old, out)) remove_legacy(old);
        else retained.insert(absolute_key(old));
    }
    for (const std::string& rel : kit.old_files) {
        const auto old = kit.top / from_utf8(rel);
        remove_legacy(old);
    }
}

}  // namespace

}  // namespace qilin::launcher
