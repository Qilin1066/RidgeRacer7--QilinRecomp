// Keeping the download's folder as the release made it (tidy.hpp).
#include "tidy.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>

#include "extras.hpp"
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
    std::string s = generic_name(relative);
#if defined(_WIN32) || defined(__APPLE__)
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    return s;
}


// Cleanup paths must remain below the download and must not traverse links.
bool cleanup_path(const fs::path& top, const fs::path& path) {
    std::error_code ec;
    const auto base = spelled_out(top, ec);
    if (ec) return false;
    const auto candidate = spelled_out(path, ec);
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
        const auto remembered = read_file(destination);
        if (!remembered) { out.problems.push_back(remembered.error()); return false; }
        if (!remembered_line(*remembered).empty()) return true;
    }
    const auto text = read_file(old);
    if (!text) { out.problems.push_back(text.error()); return false; }
    const auto line = remembered_line(*text);
    if (line.empty()) return true;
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

// The files this release holds (kit\files.txt), by key(). A list that doesn't
// name the files the launcher is reading from is the wrong one (or damaged):
// then none, and nothing is removed. Paths are the download's (macOS: the
// app's), so the kit is Contents/Resources/kit there; LICENSES is beside the kit.
std::set<std::string> release_files(const Kit& kit) {
    std::set<std::string> listed;
    const auto text = read_file(kit.kit / "files.txt");
    if (!text) return listed;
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
            std::ranges::any_of(path, [](const fs::path& part) { return part == ".."; }))
            return {};
        listed.insert(key(path.lexically_normal()));
    }
    const fs::path kit_rel = kit.kit.lexically_relative(kit.top);
    for (const fs::path& needed : {fs::path("game.txt"), fs::path("files.txt"), from_utf8("qilin" + std::string(executable_suffix()))})
        if (!listed.contains(key(kit_rel / needed))) return {};
    return listed;
}

// A disc the player keeps in a folder of the release's.
std::optional<std::vector<fs::path>> kept_discs(const std::vector<Kit>& kits, const fs::path& folder, const std::set<std::string>& listed) {
    const fs::path& top = kits.front().top;
    return discs_kept_in(kits, folder, [&](const fs::path& path) { return listed.contains(key(path.lexically_relative(top))); });
}

// Removes what files.txt doesn't name under top\<folder> and isn't part of the
// player's discs, then the folders left empty.
void keep_listed(const std::vector<Kit>& kits, const fs::path& folder, const std::set<std::string>& listed, Tidied& out) {
    const fs::path& top = kits.front().top;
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
        else if (fs::is_regular_file(st) && !listed.contains(key(path.lexically_relative(top)))) files.push_back(path);
    }
    // (With nothing to remove, a disc there needn't be looked for.)
    const auto discs = files.empty() ? std::optional(std::vector<fs::path>{}) : kept_discs(kits, folder, listed);
    if (!discs) return;  // which disc is in use can't be read: at the next start
    const auto of_a_disc = [&discs](const fs::path& p) { return std::ranges::any_of(*discs, [&p](const fs::path& disc) { return part_of_disc(p, disc); }); };
    for (const fs::path& f : files)
        if (!of_a_disc(f)) remove_file(top, f, out);
    // Deepest first, so a folder emptied by its children goes too.
    std::ranges::sort(folders, [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
    for (const fs::path& d : folders) {
        std::error_code e;
        if (of_a_disc(d / "any")) continue;  // an extracted disc's own empty folder
        if (cleanup_path(top, d) && fs::is_empty(long_path(d), e) && !e && fs::remove(long_path(d), e)) out.removed.push_back(d);
    }
}

// What older downloads of one game left behind (below).
void tidy_game(const Kit& kit, const std::set<std::string>& games, const std::set<std::string>& listed, Tidied& out);

}  // namespace

std::string disc_in_kit(const Kit& kit) {
    const auto discs = kept_discs({kit}, kit.kit, release_files(kit));
    if (!discs) return "It can't be read which disc a game uses: try again in a moment.";
    if (discs->empty()) return {};
    return "Your " + kit.input_noun + " " + show(discs->front()) + " is inside " + show(kit.kit) + ", which an update replaces: move it somewhere else first.";
}

bool remove_stale_folder(const fs::path& folder, std::chrono::seconds idle) {
    std::error_code ec;
    const auto native = long_path(folder);
    const auto plain = [](const fs::path& p, const fs::file_status& st) {
        if (fs::is_symlink(st)) return false;
#if defined(_WIN32)
        const DWORD attributes = GetFileAttributesW(p.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#else
        (void)p;
#endif
        return true;
    };
    const fs::file_status top = fs::symlink_status(native, ec);
    if (ec || !fs::is_directory(top) || !plain(native, top)) return false;
    const auto now = fs::file_time_type::clock::now();
    const auto recent = [&](const fs::path& p) {
        std::error_code e;
        const auto when = fs::last_write_time(p, e);
        return e || now - when < idle;  // (unreadable: taken as in use)
    };
    if (recent(native)) return false;
    for (fs::recursive_directory_iterator it(native, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        const fs::file_status st = it->symlink_status(e);
        if (e || !plain(it->path(), st) || recent(it->path())) return false;  // a link in it, or written lately: left
    }
    if (ec) return false;
    fs::remove_all(native, ec);
    return !ec;
}

size_t sweep_stale(const fs::path& parent, std::string_view prefix, std::chrono::seconds idle, bool files) {
    size_t gone = 0;
    std::error_code ec;
    std::vector<fs::path> found;
    for (fs::directory_iterator it(long_path(parent), ec), end; !ec && it != end; it.increment(ec))
        if (show(it->path().filename()).starts_with(prefix)) found.push_back(parent / it->path().filename());
    const auto now = fs::file_time_type::clock::now();
    for (const fs::path& p : found) {
        std::error_code e;
        const fs::file_status st = fs::symlink_status(long_path(p), e);
        if (e) continue;
        if (!files) {
            if (fs::is_directory(st) && remove_stale_folder(p, idle)) ++gone;
            continue;
        }
        if (!fs::is_regular_file(st)) continue;
        const auto when = fs::last_write_time(long_path(p), e);
        if (e || now - when < idle) continue;
        if (fs::remove(long_path(p), e)) ++gone;
    }
    return gone;
}

Tidied tidy_folder(const Kit& kit) { return tidy_folder(std::vector<Kit>{kit}); }

Tidied tidy_folder(const std::vector<Kit>& kits) {
    Tidied out;
    if (kits.empty()) return out;
    const Kit& kit = kits.front();  // the download's folder and kit, the same for every game

    // kit\ and LICENSES\: exactly what this release holds, and a disc the player put there.
    const std::set<std::string> listed = release_files(kit);
    if (!listed.empty())
        for (const fs::path& folder : {kit.kit, kit.kit.parent_path() / "LICENSES"})
            keep_listed(kits, folder, listed, out);

    // Then each game's own.
    std::set<std::string> games;  // (every one's: what one game's list names can be another's)
    for (const Kit& game : kits) {
        std::error_code ec;
        if (const auto absolute = spelled_out(game.game_exe(), ec); !ec) games.insert(key(absolute));
    }
    for (const Kit& game : kits) tidy_game(game, games, listed, out);
    return out;
}

namespace {

void tidy_game(const Kit& kit, const std::set<std::string>& games, const std::set<std::string>& listed, Tidied& out) {
    std::set<std::string> retained;
    const auto absolute_key = [](const fs::path& path) {
        std::error_code ec;
        const auto absolute = spelled_out(path, ec);
        return ec ? std::string{} : key(absolute);
    };
    const auto disc = absolute_key(kit.disc_file());
    const auto protected_file = [&](const fs::path& file) {
        const auto absolute = absolute_key(file);
        std::error_code ec;
        return absolute.empty() || absolute == disc || games.contains(absolute) || listed.contains(key(spelled_out(file, ec).lexically_relative(spelled_out(kit.top, ec))));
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
    for (fs::directory_iterator it(kit.work / "obj", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".d") remove_legacy(it->path());  // Ninja's dependency files
#endif

    // This project's own leftovers, as its game.txt names them: where an
    // older download remembered the player's data (taken over if the
    // launcher remembers none yet), then the files themselves.
    for (const std::string& rel : kit.old_input_files) {
        const auto old = kit.top / from_utf8(rel);
        if (!protected_file(old) && migrate_disc(kit, old, out)) remove_legacy(old);
        else retained.insert(absolute_key(old));
    }
    // (Never the launcher's own records, wherever the list names them, in another game's folder too: without
    // built-with.txt the game was built again at every start.)
    const auto own_record = [](const fs::path& file) {
        return std::ranges::contains(std::array<std::string_view, 10>{"built-with.txt", "launcher-disc.txt", "launcher-disc-nearby.txt", "launcher-settings.txt",
                                                                     "launcher-files-folder.txt", "launcher-build-time.txt", "input-hashes.txt", "file-hashes.txt",
                                                                     "identify-cache.txt", "dolphin-tool.txt"},
                                     key(file.filename()));
    };
    for (const std::string& rel : kit.old_files) {
        const auto old = kit.top / from_utf8(rel);
        if (own_record(old)) continue;
        remove_legacy(old);
    }

    // Scratch an earlier launcher made and never removed (it was killed, or the power went): shader
    // preparation's scratch disks in work, and write_file's temporaries (<name>.tmp.<pid>.<n>) in
    // work and the data folder. Only what nothing has written for an hour: another launcher's,
    // still at work, is left alone.
    constexpr auto kIdle = std::chrono::hours(1);
    const size_t scratch = sweep_stale(kit.work, "shader-prep-", kIdle, false);
    if (scratch) out.removed.push_back(kit.work / ("shader-prep-* (" + std::to_string(scratch) + ")"));
    const auto temporary = [](const std::string& name) {
        // <name>.tmp.<digits>.<digits>
        const size_t last = name.rfind('.');
        if (last == std::string::npos || last + 1 == name.size()) return false;
        const size_t middle = name.rfind('.', last - 1);
        if (middle == std::string::npos || middle + 1 == last || middle < 4 || name.compare(middle - 4, 4, ".tmp") != 0) return false;
        const auto digits = [&](size_t from, size_t to) {
            for (size_t i = from; i < to; ++i)
                if (!std::isdigit(static_cast<unsigned char>(name[i]))) return false;
            return true;
        };
        return digits(middle + 1, last) && digits(last + 1, name.size());
    };
    for (const fs::path& folder : {kit.work, kit.user}) {
        std::error_code e;
        std::vector<fs::path> stale;
        const auto now = fs::file_time_type::clock::now();
        for (fs::directory_iterator it(long_path(folder), e), end; !e && it != end; it.increment(e)) {
            std::error_code f;
            if (!temporary(show(it->path().filename())) || !fs::is_regular_file(it->symlink_status(f)) || f) continue;
            const auto when = it->last_write_time(f);
            if (!f && now - when >= kIdle) stale.push_back(folder / it->path().filename());
        }
        for (const fs::path& p : stale) {
            std::error_code f;
            if (fs::remove(long_path(p), f)) out.removed.push_back(p);
        }
    }
}

}  // namespace

}  // namespace qilin::launcher
