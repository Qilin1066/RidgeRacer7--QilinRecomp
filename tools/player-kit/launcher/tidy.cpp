// Keeping the download's folder as the release made it (tidy.hpp).
#include "tidy.hpp"

#include <algorithm>
#include <cctype>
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

// A path as files.txt writes it ('/' separators), compared without case
// where the system's file names have none (Windows, macOS).
std::string key(const fs::path& relative) {
    const std::u8string text = relative.generic_u8string();
    std::string s(text.begin(), text.end());
#if defined(_WIN32) || defined(__APPLE__)
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    return s;
}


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
        const auto status = fs::symlink_status(item, ec);
        if (ec || !fs::exists(status) || fs::is_symlink(status)) return false;
#if defined(_WIN32)
        const DWORD attributes = GetFileAttributesW(item.c_str());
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

// Only remove a legacy record after a successful migration or after confirming
// that a regular destination already holds a remembered path.
bool migrate_disc(const Kit& kit, const fs::path& old, Tidied& out) {
    if (!cleanup_path(kit.top, old)) return false;
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(old, ec)) || ec) return false;
    const auto destination = kit.disc_file();
    const auto status = fs::symlink_status(destination, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        out.problems.push_back("cannot inspect remembered disc: " + ec.message()); return false;
    }
    if (fs::exists(status)) {
        if (!fs::is_regular_file(status)) { out.problems.push_back("remembered disc destination is not a regular file"); return false; }
        if (fs::equivalent(old, destination, ec)) return false;
        const auto remembered = read_file(destination);
        if (!remembered) { out.problems.push_back(remembered.error()); return false; }
        if (!trim(*remembered).empty()) return true;
    }
    const auto text = read_file(old);
    if (!text) { out.problems.push_back(text.error()); return false; }
    std::string_view line = trim(*text);
    if (line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3);
    line = trim(line.substr(0, line.find('\n')));
    if (line.empty()) return true;
    if (const auto result = write_file(destination, line); !result) {
        out.problems.push_back(result.error()); return false;
    }
    return true;
}

void remove_file(const fs::path& top, const fs::path& p, Tidied& out) {
    if (!cleanup_path(top, p)) return;
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec || !fs::is_regular_file(st)) return;  // missing, a folder or a link: left alone
    if (fs::remove(p, ec)) out.removed.push_back(p);
    else if (ec) out.problems.push_back(show(p) + ": " + ec.message());
}

// Removes what files.txt doesn't name under top\<folder>, then the folders
// left empty.
void keep_listed(const fs::path& top, const fs::path& folder, const std::set<std::string>& listed, Tidied& out) {
    std::error_code ec;
    if (!cleanup_path(top, folder) || !fs::is_directory(fs::symlink_status(folder, ec))) return;
    std::vector<fs::path> files, folders;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::file_status st = it->symlink_status(ec);
        if (ec) break;
        if (fs::is_symlink(st)) {
            it.disable_recursion_pending();  // never into a link
            continue;
        }
        if (fs::is_directory(st)) folders.push_back(it->path());
        else if (fs::is_regular_file(st) && !listed.contains(key(it->path().lexically_relative(top)))) files.push_back(it->path());
    }
    for (const fs::path& f : files) remove_file(top, f, out);
    // Deepest first, so a folder emptied by its children goes too.
    std::ranges::sort(folders, [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
    for (const fs::path& d : folders) {
        std::error_code e;
        if (cleanup_path(top, d) && fs::is_empty(d, e) && !e && fs::remove(d, e)) out.removed.push_back(d);
    }
}

// What older downloads of one game left behind (below).
void tidy_game(const Kit& kit, Tidied& out);

}  // namespace

Tidied tidy_folder(const Kit& kit) { return tidy_folder(std::vector<Kit>{kit}); }

Tidied tidy_folder(const std::vector<Kit>& kits) {
    Tidied out;
    if (kits.empty()) return out;
    const Kit& kit = kits.front();  // the download's folder and kit, the same for every game

    // kit\ and LICENSES\: exactly what this release holds.
    if (const auto text = read_file(kit.kit / "files.txt")) {
        std::set<std::string> listed;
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
            if (line.contains('\0') || path.empty() || path.has_root_path() ||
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
        }
    }

    // Then each game's own.
    for (const Kit& game : kits) tidy_game(game, out);
    return out;
}

namespace {

void tidy_game(const Kit& kit, Tidied& out) {
    std::set<std::string> retained;
#if defined(_WIN32)
    std::error_code ec;
    // The top: what older Windows downloads kept there.
    const fs::path old_game = kit.top / from_utf8(kit.exe);
    for (const fs::path& p : {kit.top / from_utf8("Play " + kit.download_title + ".bat"), old_game, fs::path(old_game).concat(".previous"),
                              fs::path(old_game).concat(".new"), kit.top / "run.log", kit.top / "run-errors.log"})
        remove_file(kit.top, p, out);

    // work\: Ninja's files, and play.ps1's remembered disc, kept if the
    // launcher has none yet.
    const fs::path old_disc = kit.work / "disc.txt";
    if (!migrate_disc(kit, old_disc, out)) retained.insert(key(fs::absolute(old_disc).lexically_normal()));
    for (const char* name : {"disc.txt", "disc.txt.tmp", "build.ninja", ".ninja_log", ".ninja_deps"}) {
        const auto path = kit.work / name;
        if (!retained.contains(key(fs::absolute(path).lexically_normal()))) remove_file(kit.top, path, out);
    }
    for (fs::directory_iterator it(kit.work / "obj", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".d") remove_file(kit.top, it->path(), out);  // Ninja's dependency files
#endif

    // This project's own leftovers, as its game.txt names them: where an
    // older download remembered the player's data (taken over if the
    // launcher remembers none yet), then the files themselves.
    for (const std::string& rel : kit.old_input_files) {
        const auto old = kit.top / from_utf8(rel);
        if (migrate_disc(kit, old, out)) remove_file(kit.top, old, out);
        else retained.insert(key(fs::absolute(old).lexically_normal()));
    }
    for (const std::string& rel : kit.old_files) {
        const auto old = kit.top / from_utf8(rel);
        if (!retained.contains(key(fs::absolute(old).lexically_normal()))) remove_file(kit.top, old, out);
    }
}

}  // namespace

}  // namespace qilin::launcher
