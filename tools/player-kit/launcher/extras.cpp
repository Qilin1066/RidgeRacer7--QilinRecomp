// The launcher's settings, disk use, saves copy and removal (extras.hpp).
#include "extras.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <system_error>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#endif

#include "build.hpp"
#include "desktop_text.hpp"
#include "input.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "shortcut.hpp"
#include "update.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

fs::path settings_file(const Kit& kit) { return kit.shared_user() / "launcher-settings.txt"; }

[[maybe_unused]] std::string ascii_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

}  // namespace

// Whether `path` is `folder` or in it: by their text (Windows and macOS: any
// case), else by what is there. One folder has several names (a short 8.3
// one, a junction or a link to it, a drive letter made for it, another case
// of a letter outside ASCII), and a disc in use must never look unused.
bool same_or_inside(const fs::path& path, const fs::path& folder) {
    std::error_code ec;
    const auto text = [&](const fs::path& p) {
        std::string s = generic_name(spelled_out(p, ec));
        while (s.size() > 1 && s.ends_with('/')) s.pop_back();
#if defined(_WIN32) || defined(__APPLE__)
        s = ascii_lower(std::move(s));
#endif
        return s;
    };
    const std::string inner = text(path), outer = text(folder);
    if (outer.empty()) return false;
    if (inner.starts_with(outer) && (inner.size() == outer.size() || inner[outer.size()] == '/')) return true;
    const fs::path named = spelled_out(path, ec);
    if (ec || !fs::exists(long_path(folder), ec)) return false;
    const auto below = [&](fs::path at) {
        for (;; at = at.parent_path()) {
            std::error_code same;
            if (fs::equivalent(long_path(at), long_path(folder), same) && !same) return true;
            if (!at.has_relative_path() || at == at.parent_path()) return false;
        }
    };
    if (below(named)) return true;
    // A link on the way that leads into the folder from outside it: by where it really is.
    const fs::path real = fs::weakly_canonical(long_path(named), ec);
    return !ec && below(plain_path(real));
}

namespace {

bool within(const fs::path& path, const fs::path& folder) { return same_or_inside(path, folder); }

void remove_all_of(const fs::path& path, std::string& problem) {
    std::error_code ec;
    remove_tree(path, ec);
    if (ec && problem.empty()) problem = show(path) + ": " + ec.message();
}

// Discs in use whose file couldn't be written (remember_disc), by the game's data folder.
std::mutex g_unwritten_lock;
std::map<fs::path, fs::path> g_unwritten;

// Every disc a game is set up from: these kits', and (the folder that holds
// several downloads' data folders) any other's there. Nothing when a record
// is there but can't be read (an antivirus or a backup has it open): which
// disc is in use isn't known then, so none may be called unused.
std::optional<std::vector<fs::path>> remembered_discs(const std::vector<Kit>& kits) {
    std::vector<fs::path> out;
    const auto unreadable = [](const fs::path& record) {
        std::error_code ec;
        return fs::status(long_path(record), ec).type() != fs::file_type::not_found && !read_file(record, 64 * 1024);
    };
    for (const Kit& kit : kits) {
        if (const auto disc = read_remembered_disc(kit)) {
            out.push_back(*disc);
            // Where it is played from after the download's folder was moved with the disc in it.
            if (const auto found = find_remembered_disc(kit); found && *found != *disc) out.push_back(*found);
        } else if (unreadable(kit.disc_file())) return std::nullopt;
    }
    {
        const std::lock_guard hold(g_unwritten_lock);
        for (const auto& [user, disc] : g_unwritten) out.push_back(disc);
    }
    if (!kits.empty() && kits.front().one_of_several()) {
        std::error_code ec;
        for (fs::directory_iterator it(long_path(kits.front().shared_user()), ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path record = it->path() / "launcher-disc.txt";
            if (const auto text = read_file(record, 64 * 1024)) {
                if (const std::string_view line = trim(*text); !line.empty()) out.push_back(from_utf8(line));
            } else if (unreadable(record)) {
                return std::nullopt;
            }
        }
        if (ec) return std::nullopt;
    }
    return out;
}

// The unpacked discs in the data folder's discs that no game uses (`used`:
// those one does): only folders the launcher made (each has its
// <folder>.source.txt beside it).
std::vector<fs::path> unpacked_discs(const std::vector<Kit>& kits, bool used) {
    std::vector<fs::path> out;
    if (kits.empty()) return out;
    const auto remembered = remembered_discs(kits);
    if (!remembered) return out;
    const fs::path discs = kits.front().discs();
    constexpr std::string_view marker = ".source.txt";
    std::error_code ec;
    for (fs::directory_iterator it(long_path(discs), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = show(it->path().filename());
        if (name.size() <= marker.size() || !name.ends_with(marker)) continue;
        const fs::path folder = discs / from_utf8(std::string_view(name).substr(0, name.size() - marker.size()));
        std::error_code status;
        if (fs::symlink_status(long_path(folder), status).type() != fs::file_type::directory) continue;
        if (std::ranges::any_of(*remembered, [&](const fs::path& disc) { return within(disc, folder); }) == used) out.push_back(folder);
    }
    return out;
}
std::vector<fs::path> unused_discs(const std::vector<Kit>& kits) { return unpacked_discs(kits, false); }

fs::path build_time_file(const Kit& kit) { return kit.user / "launcher-build-time.txt"; }

void remove_disc(const fs::path& disc, std::string& problem) {
    // Out of its place first, in one rename (as disc_image.cpp's forget_folder): half removed under
    // its own name and without its notes it would be taken for a whole disc when the image is chosen
    // again. What a cut leaves of it goes at a later unpacking (remove_stale_stages, by this name).
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path aside = disc.parent_path() / (".extract-" + std::to_string(tick) + "-removed");
    std::error_code ec;
    fs::rename(long_path(disc), long_path(aside), ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {  // (gone already: its notes go)
        if (problem.empty()) problem = show(disc) + ": " + ec.message();
        return;
    }
    for (const char* suffix : {".source.txt", ".image.txt", ".files.txt"}) {
        fs::path note = disc;
        note += suffix;
        remove_all_of(note, problem);
    }
    remove_all_of(aside, problem);
}

// The folder the launcher unpacked `disc` to beside its image, the data
// folder's drive having been too full (disc_places), or "".
fs::path unpacked_beside(const fs::path& disc) {
    for (fs::path p = disc; p.has_relative_path() && p.has_parent_path(); p = p.parent_path()) {
        if (show(p.parent_path().filename()) != "QilinRecomp discs") continue;
        fs::path marker = p;
        marker += ".source.txt";
        std::error_code ec, status;
        if (fs::exists(long_path(marker), ec) && fs::symlink_status(long_path(p), status).type() == fs::file_type::directory) return p;
        break;
    }
    return {};
}

}  // namespace

void remove_unpacked_disc(const fs::path& disc, std::string& problem) { remove_disc(disc, problem); }

LauncherSettings load_settings(const Kit& kit) {
    LauncherSettings s;
    const auto text = read_file(settings_file(kit), 64 * 1024);
    if (!text) return s;
    const auto values = parse_settings(*text);
    const auto on = [&](std::string_view key) {
        const auto it = values.find(key);
        return it != values.end() && it->second == "1";
    };
    if (const auto it = values.find("text_size"); it != values.end())
        if (const auto percent = positive_megabytes(it->second)) s.text_percent = static_cast<int>(std::clamp<std::uint64_t>(*percent, 80, 250));
    s.high_contrast = on("high_contrast");
    s.start_game = on("start_game");
    s.look_for_updates = on("look_for_updates");
    s.read_aloud = on("read_aloud");
    if (const auto it = values.find("skip_update"); it != values.end()) s.skip_update = it->second;
    constexpr std::string_view options = "run_options.";
    for (const auto& [key, value] : values)
        if (key.starts_with(options) && !value.empty()) s.run_options[key.substr(options.size())] = value;
    if (const auto it = values.find("language"); it != values.end()) s.language = it->second;
    return s;
}

std::expected<void, std::string> save_settings(const Kit& kit, const LauncherSettings& s) {
    std::string text = "# Play " + kit.download_title + "'s own settings (its More page).\n";
    if (s.text_percent) text += "text_size=" + std::to_string(s.text_percent) + "\n";
    for (const auto& [key, on] : {std::pair<const char*, bool>{"high_contrast", s.high_contrast},
                                  {"start_game", s.start_game},
                                  {"look_for_updates", s.look_for_updates},
                                  {"read_aloud", s.read_aloud}})
        text += std::string(key) + (on ? "=1\n" : "=0\n");
    if (!s.skip_update.empty()) text += "skip_update=" + s.skip_update + "\n";
    for (const auto& [game, options] : s.run_options)
        if (!options.empty()) text += "run_options." + game + "=" + options + "\n";
    if (!s.language.empty()) text += "language=" + s.language + "\n";
    // What a newer launcher keeps here and this one doesn't know stays: two downloads of a game, of two
    // versions, share the file, and the older one's More page took the newer one's settings away.
    if (const auto before = read_file(settings_file(kit), 64 * 1024))
        for (const auto& [key, value] : parse_settings(*before))
            if (!key.starts_with("run_options.") && std::ranges::none_of(std::array<std::string_view, 7>{"text_size", "high_contrast", "start_game", "look_for_updates",
                                                                                                         "read_aloud", "skip_update", "language"},
                                                                         [&](std::string_view known) { return key == known; }))
                text += key + "=" + value + "\n";
    return write_file(settings_file(kit), text);
}

bool game_taken(const Kit& kit) {
    std::error_code ec;
    return fs::exists(long_path(kit.work / "built-with.txt"), ec) &&
           fs::status(long_path(kit.game_exe()), ec).type() == fs::file_type::not_found;
}

namespace {

// The release's files as kit/files.txt names them; none without the list.
std::vector<std::string> listed_files(const Kit& kit) {
    std::vector<std::string> out;
    const auto list = read_file(kit.kit / "files.txt", 64 << 20);
    if (!list) return out;
    for (std::string_view rest = *list; !rest.empty();) {
        const std::size_t end = std::min(rest.find('\n'), rest.size());
        std::string_view line = trim(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (line.starts_with("\xEF\xBB\xBF")) line.remove_prefix(3);
        if (!line.empty()) out.emplace_back(line);
    }
    return out;
}

}  // namespace

std::vector<std::string> missing_files(const Kit& kit) {
    std::vector<std::string> out;
    for (const std::string& line : listed_files(kit)) {
        // The licences and the README aren't needed to build or play.
        if (line.find("LICENSES/") != std::string::npos || line.ends_with("README.txt")) continue;
        std::error_code ec;
        const auto status = fs::status(long_path(kit.top / from_utf8(line)), ec);
        if (status.type() == fs::file_type::not_found) out.emplace_back(line);
    }
    return out;
}

std::string missing_files_note(const Kit& kit) {
    const auto missing = missing_files(kit);
    if (missing.empty()) return {};
    std::string names;
    for (std::size_t i = 0; i < missing.size() && i < 3; ++i) names += (i ? ", " : "") + missing[i];
    if (missing.size() > 3) names += "...";
    return (missing.size() == 1 ? std::string(" A file of this download is missing (") : " " + std::to_string(missing.size()) + " of this download's files are missing (") +
           names + "): an antivirus may have taken it, or not everything was unpacked. "
           "Repair this download (More), or unpack it again, and let the antivirus leave its folder alone.";
}

#if defined(__APPLE__)
std::string app_place_note(const Kit& kit) {
    const std::string top = show(kit.top);
    if (!translocated_app(top) && !app_on_disk_image(top)) return {};
    // (An external drive is in /Volumes too: only one that can't be written to is meant.)
    struct statfs where{};
    if (!translocated_app(top) && (::statfs(top.c_str(), &where) != 0 || !(where.f_flags & MNT_RDONLY))) return {};
    return "macOS runs this app from a read-only copy, where it can't be updated. Quit it, drag it onto Applications in the Finder and open it there.";
}
#endif

std::string folder_note(const Kit& kit) {
    constexpr const char* kElsewhere =
#if defined(_WIN32)
        "Close this window and move the folder somewhere else first, such as C:\\Games.";
#else
        "Close this window and move the folder somewhere else first, such as your home folder.";
#endif
    std::error_code ec;
#if defined(__APPLE__)
    if (const std::string place = app_place_note(kit); !place.empty()) return place;
#endif
    fs::create_directories(long_path(kit.work), ec);
    // (Asked by writing, as the build will: a folder's permissions, a read-only
    // drive and an antivirus that guards it all answer the same way.)
    const fs::path probe = kit.work / "write-test.tmp";
    if (ec || !write_file(probe, "x")) {
        // (The download's folder, or the data folder where that holds work: a Mac, a frontend's setup.)
        const fs::path& place = within(kit.work, kit.top) ? kit.top : kit.user;
        if (room_at(place) < (std::uintmax_t{1} << 20)) return {};  // (full, which room_note says)
        return "This folder (" + show(place) + ") can't be written to, and the game is built in it. " + kElsewhere;
    }
    fs::remove(long_path(probe), ec);
#if defined(_WIN32)
    // The compiler starts its own programs by their paths, which Windows' old limit of 260 characters stops:
    // measured with the kit's toolchain, it compiles and links with work at 218 characters, and not at 230.
    // (Its headers and the build's files may be further down: the compiler opens those all the same.)
    if (const std::size_t length = fs::absolute(kit.work, ec).native().size(); !ec && length > 210)
        return "This folder's path is " + std::to_string(length) + " characters long, which can be too long for the compiler. " + kElsewhere;
#endif
    const auto synced = [&](std::string_view service) {
        return "This folder is in " + std::string(service) + ", which would upload the gigabyte or more a build writes here. " + kElsewhere;
    };
    for (const char* name : {"OneDrive", "OneDriveConsumer", "OneDriveCommercial"})
        if (const std::string folder = environment(name); !folder.empty() && within(kit.work, from_utf8(folder))) return synced("OneDrive");
    // The others name no variable, but their folders have their own names in the home folder or on a drive of
    // theirs ("Dropbox (Work)", "Google Drive", "iCloudDrive"). Only the folder's start counts: a player's own
    // folder may be called "My Dropbox games".
    for (const fs::path& part : kit.work) {
        const std::string name = ascii_lower(show(part));
        for (const auto& [starts, service] : {std::pair<std::string_view, std::string_view>{"onedrive", "OneDrive"}, {"dropbox", "Dropbox"},
                                              {"google drive", "Google Drive"}, {"googledrive", "Google Drive"}, {"iclouddrive", "iCloud Drive"},
                                              {"com~apple~clouddocs", "iCloud Drive"}, {"nextcloud", "Nextcloud"}, {"owncloud", "ownCloud"}})
            if (name == starts || (name.starts_with(starts) && std::string_view(" (-").find(name[starts.size()]) != std::string_view::npos))
                return synced(service);
    }
    if (on_network(kit.work))
        return "This folder is on another computer or a network drive: building there can take many times longer, and fails if the connection "
               "breaks. Copy the folder to this computer first.";
    return {};
}

std::string room_note(const Kit& kit) {
    const std::uintmax_t left = room_at(kit.work);
    const std::uintmax_t have = folder_size(kit.work / "gen") + folder_size(kit.work / "obj");
    const std::uintmax_t want = kit.build_space_mb << 20;
    const std::uintmax_t need = want > have ? want - have : 0;
    if (left >= need) return {};
    return "Building the game needs about " + show_bytes(need) + " free where this folder is, and there are " + show_bytes(left) +
           ". Free some space first, or close this window and move the folder to a drive with more.";
}

std::string refusal_note() {
    if (!smart_app_control_on()) return {};
    return "Windows' Smart App Control is on: it refuses programs it doesn't know, and will most likely refuse the game once it is built here. " +
           std::string(kAboutSmartAppControl);
}

std::optional<std::int64_t> last_build_time(const Kit& kit) {
    const auto text = read_file(build_time_file(kit), 64);
    if (!text) return std::nullopt;
    const auto seconds = positive_megabytes(trim(*text));  // (a plain number above 0)
    if (!seconds || *seconds > 7 * 24 * 3600) return std::nullopt;
    return static_cast<std::int64_t>(*seconds);
}

bool disc_gone(const fs::path& disc) {
    std::error_code ec;
    return fs::status(long_path(disc), ec).type() == fs::file_type::not_found;
}

Storage measure_storage(const std::vector<Kit>& kits) {
    Storage out;
    for (const Kit& kit : kits) {
        out.cache += folder_size(kit.cache()) + folder_size(kit.ios_cache());
        const std::uintmax_t reports = folder_size(kit.work / "crash-reports");
        out.reports += reports;
        out.builds += folder_size(kit.work) - reports;
    }
    if (!kits.empty()) {
        // (By the release's list: the player's own files beside the kit aren't the download's.)
        const Kit& first = kits.front();
        for (const std::string& line : listed_files(first)) {
            std::error_code ec;
            if (const auto size = fs::file_size(long_path(first.top / from_utf8(line)), ec); !ec) out.download += size;
        }
        for (const fs::path& folder : update_leftovers(first)) out.update_leftovers += folder_size(folder);
    }
    for (const fs::path& disc : unused_discs(kits)) out.unused_discs += folder_size(disc);
    for (const fs::path& disc : unpacked_discs(kits, true)) out.used_discs += folder_size(disc);
    return out;
}

std::string remove_reports(const std::vector<Kit>& kits) {
    std::string problem;
    for (const Kit& kit : kits) remove_all_of(kit.work / "crash-reports", problem);
    return problem;
}

std::string clear_cache(const std::vector<Kit>& kits) {
    std::string problem;
    for (const Kit& kit : kits)
        for (const fs::path& cache : {kit.cache(), kit.ios_cache()}) remove_all_of(cache, problem);
    return problem;
}

std::string remove_unused_discs(const std::vector<Kit>& kits) {
    std::string problem;
    for (const fs::path& disc : unused_discs(kits)) {
        std::string this_one;
        remove_disc(disc, this_one);
        if (problem.empty()) problem = this_one;
    }
    return problem;
}

std::optional<std::vector<fs::path>> discs_kept_in(const std::vector<Kit>& kits, const fs::path& folder, const std::function<bool(const fs::path&)>& own) {
    const auto in_use = remembered_discs(kits);
    if (!in_use) return std::nullopt;
    std::vector<fs::path> out;
    const auto add = [&out](const fs::path& disc) {
        if (std::ranges::find(out, disc) == out.end()) out.push_back(disc);
    };
    std::error_code ec;
    for (const fs::path& used : *in_use)
        if (within(used, folder) && fs::exists(long_path(used), ec)) add(used);
    const fs::path native = long_path(folder);
    for (fs::recursive_directory_iterator it(native, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path path = folder / it->path().lexically_relative(native);
        std::error_code status;
        if (own(path)) {
            if (it->is_directory(status)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(status)) continue;
        for (const Kit& kit : kits) {
            const std::string name = show(path.filename());
            if (has_extension(name, kit.disc_images) || (kit.input != InputKind::Folder && has_extension(name, kit.input_extensions))) add(path);
            else if (const auto disc = input_folder_for(kit, path)) add(*disc);
        }
    }
    // A listing broken off may have missed one: that isn't "no disc here".
    if (std::error_code gone; ec && fs::exists(fs::symlink_status(native, gone))) return std::nullopt;
    return out;
}

bool part_of_disc(const fs::path& file, const fs::path& disc) {
    std::error_code ec;
    return within(file, disc) || (file.parent_path() == disc.parent_path() && !fs::is_directory(long_path(disc), ec));
}

fs::path build_behind_link(const Kit& kit) {
    for (const fs::path& p : {kit.work, kit.cache(), kit.ios_cache()}) {
        std::error_code ec, parent;
        const fs::path real = fs::canonical(long_path(p), ec);
        const fs::path folder = fs::canonical(long_path(p.parent_path()), parent);
        if (ec || parent) continue;  // (not there)
        if (ascii_lower(show(real)) != ascii_lower(show(folder / p.filename()))) return plain_path(real);
    }
    return {};
}

std::string remove_build(const Kit& kit, const std::vector<Kit>& kits) {
    std::string problem;
    const auto disc = find_remembered_disc(kit);
    // The player's own disc kept in a folder that goes with the build (the download's work folder looks like a place
    // for it): deleted with it, it would be gone for good. Another game's of the download too.
    // (What the build and the launcher make in work isn't looked at.)
    const auto made_here = [&kit](const fs::path& path) {
        const std::string name = show(path.filename());
        return path == kit.game_exe() ||
               (path.parent_path() == kit.work && (name == "gen" || name == "obj" || name == "logs" || name == "ios" || name == "crash-reports" || name.starts_with("shader-prep-")));
    };
    for (const fs::path& p : {kit.work, kit.cache(), kit.ios_cache()}) {
        const auto discs = discs_kept_in(kits, p, made_here);
        if (!discs) return "it can't be read which disc a game uses: try again in a moment";
        if (!discs->empty())
            return "your " + kit.input_noun + " " + show(discs->front()) + " is inside " + show(p) + ", which would be deleted: move it somewhere else first";
    }
    const fs::path beside = disc ? unpacked_beside(*disc) : fs::path{};
    const auto tidy_big_files = [&] {  // the player's folder for them: only what is empty (the choice itself stays, as a setting does)
        if (kit.files.empty()) return;
        std::error_code ec;
        for (const fs::path& p : {kit.discs(), kit.files}) fs::remove(long_path(p), ec);
    };
    if (has_desktop_shortcut(kit)) remove_desktop_shortcut(kit);
    for (const fs::path& p : {kit.work, kit.cache(), kit.ios_cache()}) remove_all_of(p, problem);
    for (const char* name : {"launcher-disc.txt", "launcher-disc-nearby.txt", "launcher-build-time.txt", "file-hashes.txt", "input-hashes.txt"}) remove_all_of(kit.user / name, problem);
    {
        const std::lock_guard hold(g_unwritten_lock);
        g_unwritten.erase(kit.user);
    }
    // (The other games of the download keep theirs.)
    const auto left = remembered_discs(kits);
    if (!beside.empty() && left && std::ranges::none_of(*left, [&](const fs::path& used) { return within(used, beside); })) {
        remove_disc(beside, problem);
        std::error_code ec;
        fs::remove(long_path(beside.parent_path()), ec);  // (only if nothing else is in it)
    }
    const std::string discs = remove_unused_discs(kits);
    tidy_big_files();
    return problem.empty() ? discs : problem;
}

std::expected<fs::path, std::string> back_up_saves(const Kit& kit, const fs::path& into) {
    std::error_code ec;
    if (into.empty() || !fs::is_directory(long_path(into), ec)) return std::unexpected(std::string("there is no folder to put it in"));
    // Not what the launcher and the build can make again, nor pictures and logs.
    std::set<std::string> skip = {"build-cache", "build-cache-ios", "discs", "work", "data", "file-hashes.txt", "input-hashes.txt", "tidy.log", "update.log", "update-cleanup.log"};
    if (!kit.crash_captures.empty()) skip.insert(show(*from_utf8(kit.crash_captures).begin()));
    const auto wanted = [&](const fs::path& name) {
        const std::string text = show(name);
        return !skip.contains(text) && !text.starts_with("launcher-") && !text.ends_with(".lock");
    };
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path stage = into / (".qilin-saves-" + std::to_string(tick) + ".tmp");
    if (!fs::create_directories(long_path(stage / "saves"), ec)) return std::unexpected("can't write in " + show(into) + (ec ? ": " + ec.message() : ""));
    struct Cleanup {
        const fs::path& path;
        ~Cleanup() {
            std::error_code ignored;
            remove_tree(path, ignored);
        }
    } const cleanup{stage};
    std::size_t copied = 0;
    for (fs::directory_iterator it(long_path(kit.user), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path name = it->path().filename();
        if (!wanted(name)) continue;
        fs::copy(it->path(), long_path(stage / "saves" / name), fs::copy_options::recursive | fs::copy_options::skip_symlinks, ec);
        if (ec) return std::unexpected("can't copy " + show(name) + ": " + ec.message());
        ++copied;
    }
    if (ec) return std::unexpected("can't read " + show(kit.user) + ": " + ec.message());
    if (!copied) return std::unexpected(std::string("there are no saves or settings yet"));
    const fs::path packed = stage / "saves.tar.gz";
    if (const auto done = pack_staged(packed, stage / "saves"); !done) return std::unexpected("packing them failed: " + done.error());

    // (Taken in between by something else: the next name.)
    for (int n = 1; n <= 100; ++n) {
        const fs::path archive = saves_copy_path(kit, into, ".tar.gz");
        if (archive.empty()) break;
        const auto published = publish_new_file(long_path(packed), long_path(archive));
        if (!published) return std::unexpected(published.error());
        if (*published) return archive;
    }
    return std::unexpected(std::string("there are a hundred copies from today already"));
}

fs::path saves_copy_path(const Kit& kit, const fs::path& into, std::string_view extension) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    const bool have_time = localtime_s(&local, &now) == 0;
#else
    const bool have_time = localtime_r(&now, &local) != nullptr;
#endif
    char when[32] = "copy";
    if (have_time) std::strftime(when, sizeof when, "%Y-%m-%d", &local);
    for (int n = 1; n <= 100; ++n) {
        const fs::path name = into / from_utf8(shortcut_file_name(kit.title, kit.game) + " saves " + when +
                                               (n > 1 ? " (" + std::to_string(n) + ")" : "") + std::string(extension));
        std::error_code ec;
        if (fs::symlink_status(long_path(name), ec).type() == fs::file_type::not_found) return name;
    }
    return {};
}

std::expected<std::string, std::string> run_saves_command(const Kit& kit, std::vector<std::string> args) {
    auto command = game_command(kit, {});  // for its folders and environment: the saves the game itself uses
    if (!command) return std::unexpected(command.error());
    const fs::path logs = kit.work / "logs";
    std::error_code ec;
    fs::create_directories(long_path(logs), ec);
    command->args = std::move(args);
    command->out = logs / "saves.txt";
    command->err = logs / "saves-errors.txt";
    // Not stopped by closing the window: it takes a second, and is better done than half done.
    const auto code = run(*command);
    if (!code) return std::unexpected("the game didn't start (" + code.error() + ")");
    if (*code == 0) return read_file(command->out, 4 * 1024 * 1024);
    std::string why(trim(tail(command->err, 1)));
    // "qilin_run: there are no saves": without the program's name.
    if (const std::size_t colon = why.find(": "); colon != std::string::npos && why.find(' ') > colon) why.erase(0, colon + 2);
    return std::unexpected(why.empty() ? describe_exit(*code) : why);
}

namespace {

// A game.txt command (content_check, content_unlock) as build.cpp runs its steps: the program in the kit, run in work/,
// all it prints to `name` in work/logs.
std::expected<Command, std::string> content_command(const Kit& kit, std::string_view text, const fs::path& input, std::string_view name) {
    const auto words = expand_command(kit, text, input);
    if (!words) return std::unexpected(words.error());
    fs::path exe = from_utf8(words->front());
    if (exe.is_relative()) exe = kit.kit / exe;
    const fs::path logs = kit.work / "logs";
    std::error_code ec;
    fs::create_directories(long_path(logs), ec);
    return for_build(tool(exe, {words->begin() + 1, words->end()}, kit.work, logs / from_utf8(name)));
}

}  // namespace

fs::path ios_extra(const Kit& kit, const fs::path& input) {
    if (kit.ios_extra.empty()) return {};
    const auto command = content_command(kit, kit.ios_extra, input, "ios-extra.txt");
    if (!command) return {};
    const auto code = run(*command);
    if (!code || *code != 0) return {};
    const fs::path folder = from_utf8(trim(tail(command->out, 1)));
    std::error_code ec;
    return folder.is_absolute() && fs::is_directory(long_path(folder), ec) ? folder : fs::path();
}

std::string content_note(const Kit& kit, const fs::path& input) {
    if (kit.content_check.empty()) return {};
    const auto command = content_command(kit, kit.content_check, input, "content-check.txt");
    if (!command) return {};
    const auto code = run(*command);
    if (!code || *code != 0) return {};
    return std::string(trim(tail(command->out, 1)));
}

ContentUnlock unlock_content(const Kit& kit, const fs::path& input, const std::function<void(const std::string&)>& progress) {
    const auto command = content_command(kit, kit.content_unlock, input, "content-unlock.txt");
    if (!command) return {false, "It can't be started: " + command.error() + "."};
    std::string shown;
    auto looked = std::chrono::steady_clock::now();
    const auto code = run_until(*command, [&] {
        if (const auto now = std::chrono::steady_clock::now(); progress && now - looked > std::chrono::milliseconds(250)) {
            looked = now;
            if (std::string line(trim(tail(command->out, 1))); !line.empty() && line != shown) progress(shown = std::move(line));
        }
        return false;
    });
    if (!code) return {false, "It can't be started: " + code.error() + "."};
    std::string last(trim(tail(command->out, 1)));
    if (last.empty()) last = "It ended with " + describe_exit(*code) + ".";
    return {*code == 0, std::move(last)};
}

std::expected<void, std::string> remember_disc(const Kit& kit, const fs::path& disc) {
    {
        auto saved = write_file(kit.disc_file(), show(disc));
        const std::lock_guard hold(g_unwritten_lock);
        if (!saved) {
            g_unwritten[kit.user] = disc;  // in use all the same: not one to remove as unused
            return saved;
        }
        g_unwritten.erase(kit.user);
    }
    std::error_code ec;
    const fs::path nearby = kit.user / "launcher-disc-nearby.txt";
    // By where each really is: one folder has two names where a link leads to it (Fedora Atomic's
    // and Bazzite's /home is a link to /var/home, and this launcher knows its own folder by the second),
    // and a disc beside the download, named by the first, was "../../../home/...", which led
    // nowhere once the download folder moved.
    const auto real = [](const fs::path& p) {
        std::error_code e;
#if !defined(_WIN32)  // (Windows: as before, by the names given; a junction there stays as named)
        if (fs::path r = fs::weakly_canonical(p, e); !e) return r;
#endif
        return spelled_out(p, e);
    };
    // (The disc's own name kept: a link to a disc is found by its name, as its tracks are.)
    const fs::path named = spelled_out(disc, ec);
    const fs::path relative = (real(named.parent_path()) / named.filename()).lexically_relative(real(kit.top));
    // (Nothing for another drive, or a disc unpacked in the data folder, which doesn't move with the download.)
    if (relative.empty() || relative.is_absolute() || within(disc, kit.user) || within(disc, kit.discs())) fs::remove(nearby, ec);
    else (void)write_file(nearby, show(relative));
    return {};
}

std::optional<fs::path> find_remembered_disc(const Kit& kit) {
    const auto disc = read_remembered_disc(kit);
    if (!disc) return disc;
    std::error_code ec;
    if (fs::exists(long_path(*disc), ec)) return disc;
    const auto text = read_file(kit.user / "launcher-disc-nearby.txt", 64 * 1024);
    if (!text || trim(*text).empty()) return disc;
    const fs::path nearby = spelled_out(kit.top / from_utf8(trim(*text)), ec);
    return fs::exists(long_path(nearby), ec) ? nearby : *disc;
}

void keep_failed_build(const Kit& kit) {
    std::error_code ec;
    fs::copy_file(long_path(kit.build_log()), long_path(kit.work / "build-failed.log"), fs::copy_options::overwrite_existing, ec);
}

void keep_failed_run(const Kit& kit) {
    for (const auto& [from, name] : {std::pair{kit.run_log(), "run-failed.log"}, std::pair{kit.run_errors(), "run-errors-failed.log"}}) {
        std::error_code ec;
        fs::copy_file(long_path(from), long_path(kit.work / name), fs::copy_options::overwrite_existing, ec);
    }
}

}  // namespace qilin::launcher
