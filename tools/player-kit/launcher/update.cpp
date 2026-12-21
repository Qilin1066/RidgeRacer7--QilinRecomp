// The Update button (update.hpp).
#include "update.hpp"

#include <chrono>
#include <mutex>
#include <cmath>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

fs::path with_suffix(fs::path p, std::string_view suffix) {
    p += from_utf8(suffix);
    return p;
}

// Each download has a folder of its own beside the download's folder,
// <top>.qilin-update-<ticks>-<n>. A finished or failed update removes it. One
// left behind (the launcher was closed or killed during a download, or the
// folder couldn't be removed) is removed at the next start (clean_after_update),
// unless it holds a kept-file: then it holds the only copy of what a failed
// undo moved (stuck), or a disk image that may still be mounted (macOS), and
// it stays for the player.
constexpr std::string_view kStagingInfix = ".qilin-update-";
constexpr std::string_view kKeptFile = "KEPT.txt";

bool staging_name(std::string_view name, std::string_view prefix) {
    if (!name.starts_with(prefix)) return false;
    name.remove_prefix(prefix.size());
    if (name.starts_with('-')) name.remove_prefix(1);  // a signed clock count
    const auto separator = name.find('-');
    if (separator == std::string_view::npos) return false;
    const auto decimal = [](std::string_view value) {
        return !value.empty() && value.find_first_not_of("0123456789") == std::string_view::npos;
    };
    return decimal(name.substr(0, separator)) && decimal(name.substr(separator + 1));
}

// Startup cleanup and a new install may coincide within the launcher. Never destroyed: the
// cleanup's detached thread may still be retrying (for up to ten seconds) when the launcher
// closes, and must not lock a mutex or read a set the program's exit has destroyed.
std::mutex& update_files = *new std::mutex;
// This launcher's own downloads in progress, which the cleanup leaves alone.
std::set<fs::path>& active_staging = *new std::set<fs::path>;

#if defined(__APPLE__)
// Whether a staging folder holds a disk image's mount point (unpack's
// mounted-XXXXXX, or an older launcher's "mounted"): the image may still be
// attached there, so the folder isn't removed through it. Unreadable: taken as yes.
bool may_hold_mount(const fs::path& staging) {
    std::error_code ec;
    for (fs::directory_iterator it(long_path(staging), ec), end; !ec && it != end; it.increment(ec))
        if (show(it->path().filename()).starts_with("mounted")) return true;
    return ec && ec != std::errc::no_such_file_or_directory;
}
#endif

std::expected<fs::path, std::string> staging_folder(const Kit& kit) {
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = std::string(kStagingInfix) + std::to_string(now) + "-" + std::to_string(serial.fetch_add(1));
        const auto path = with_suffix(kit.top, name);
        const std::lock_guard lock(update_files);
        std::error_code ec;
        if (fs::create_directory(long_path(path), ec)) {
            active_staging.insert(path);
            return path;
        }
        if (ec && ec != std::errc::file_exists) return std::unexpected(ec.message());
    }
    return std::unexpected("couldn't reserve a download directory");
}

// The end of a download's folder: removed (or, if that fails, left for the
// next start), and no longer this launcher's.
struct StagingRelease {
    const fs::path& path;
    ~StagingRelease() {
        const std::lock_guard lock(update_files);
        active_staging.erase(path);
    }
};

// A download folder that must stay: why, for the player who finds it.
void keep_staging(const fs::path& staging, std::string_view why) {
    (void)write_file(staging / from_utf8(kKeptFile), std::string(why) + "\n");
}

struct ProgressStage {
    std::atomic<bool>& flag;
    explicit ProgressStage(std::atomic<bool>& active) : flag(active) { flag = true; }
    ~ProgressStage() { flag = false; }
};

// Moves `from` to `to`; on a failure, says so. A rename on Windows fails for
// a moment while a virus scanner or the search indexer holds a file in the
// folder just made or unpacked: each is tried again for about two seconds.
std::expected<void, std::string> move(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    for (const int wait_ms : {0, 50, 100, 200, 400, 600, 650}) {
        if (wait_ms) std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        fs::rename(long_path(from), long_path(to), ec);
        if (!ec) return {};
    }
    return std::unexpected(ec.message());
}

// A path that isn't a link (symlink_status, never following one): a download
// whose folders or launcher are links could point the swap anywhere.
bool plain_directory(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(long_path(p), ec).type() == fs::file_type::directory && !ec;
}
bool plain_file(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(long_path(p), ec).type() == fs::file_type::regular && !ec;
}

// What the update says about itself, kept in the data folder: the download,
// and whether its checksum was checked (GitHub publishes one for each asset).
void note_update(const Kit& kit, const Release& release, std::string_view what) {
    (void)write_file(kit.user / "update.log", "version " + to_string(release.version) + "\n" + "download " + release.asset_name + "\n" +
                                                  std::string(what) + "\n");
}


// An asset can have the right GitHub name and still contain a different build.
std::expected<void, std::string> check_download_version(const fs::path& folder, const Release& release) {
    const auto text = read_file(folder / "VERSION", 1024);
    if (!text) return std::unexpected("The download has no readable kit/VERSION: " + text.error() + ".");
    const auto version = parse_version(trim(*text));  // as load_kits reads it (a tab or a space before it too)
    if (!version || *version != release.version)
        return std::unexpected("The download's kit version doesn't match release " + release.tag + ".");
    return {};
}

}  // namespace

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit) {
    if (kit.repo.empty()) return std::unexpected(std::string("This download doesn't say where its updates are published (game.txt has no repo)."));
    if (!github_repo(kit.repo))
        return std::unexpected("This download's game.txt says repo = " + kit.repo + ", which isn't a GitHub repository (owner/name).");
    constexpr size_t page_size = 100;
    // Bounded: an answer that ignores `page` (a proxy, a mirror) would repeat a
    // full page for ever, each a request of the 60 an hour GitHub allows. Ten
    // pages are a thousand releases.
    constexpr size_t max_pages = 10;
    const std::string url = "https://api.github.com/repos/" + kit.repo + "/releases?per_page=" + std::to_string(page_size);
    std::optional<Release> newest;
    for (size_t page = 1;; ++page) {
        if (page > max_pages)
            return std::unexpected("GitHub's list of releases didn't end after " + std::to_string(max_pages * page_size) +
                                   " releases. Try again later.");
        const auto body = fetch_text(url + "&page=" + std::to_string(page),
                                     {"Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28"});
        if (!body) return std::unexpected("Couldn't ask GitHub for updates: " + body.error() + ".");
        size_t release_count = 0;
        auto candidate = newest_release(*body, kit.release_tag_prefix, kit.release_asset_prefix, release_asset_suffix(), &release_count);
        if (!candidate) return std::unexpected("GitHub's list of releases can't be read (" + candidate.error() + ").");
        if (*candidate && (!newest || (*candidate)->version > newest->version)) newest = std::move(**candidate);
        if (release_count < page_size) break;
    }
    UpdateCheck out;
    if (!newest) {
        out.message = "There's no " + kit.download_title + " release for this system on GitHub yet.";
        return out;
    }
    const auto here = parse_version(kit.version);
    if (here && newest->version <= *here) {
        out.message = "This is the newest version (" + to_string(*here) + ").";
        return out;
    }
    out.newer = *newest;
    out.message = "Version " + to_string(newest->version) + " is out" + (here ? " (this is " + to_string(*here) + ")" : "") + ".";
    return out;
}

std::expected<fs::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                    const std::atomic<bool>& cancel) {
    progress.received = 0;
    progress.total = 0;
    progress.verifying = false;
    progress.unpacking = false;
    if (cancel) return std::unexpected("The update was stopped.");
    if (!portable_plain_name(release.asset_name)) return std::unexpected("The release has an invalid download name.");
    if (!(release.asset_size >= 0 && release.asset_size <= 9007199254740991.0) || std::floor(release.asset_size) != release.asset_size)
        return std::unexpected("The release has an invalid download size.");
#if !defined(__APPLE__)
    if (!portable_plain_name(kit.package)) return std::unexpected("This download has an invalid package name.");
#endif
    std::error_code ec;
    if (kit.top.empty() || kit.top.parent_path() == kit.top)
        return std::unexpected(std::string("This download needs its own folder in order to update."));
    const auto reserved = staging_folder(kit);
    if (!reserved) return std::unexpected("Can't make a folder beside this one for the download (" + reserved.error() + ").");
    const auto& staging = *reserved;
    const StagingRelease release_staging{staging};
    const auto give_up = [&](std::string message) {
#if defined(__APPLE__)
        if (may_hold_mount(staging)) {
            keep_staging(staging, "The update's disk image may still be mounted here. Eject it, then remove this folder.");
            return std::unexpected(std::move(message) + " The update files were kept at " + show(staging) +
                                   " because the disk image may still be mounted. The installed app was kept.");
        }
#endif
        std::error_code ignored;
        fs::remove_all(long_path(staging), ignored);
        return std::unexpected(std::move(message) + " Nothing was changed.");
    };
    fs::create_directory(long_path(staging / "unpacked"), ec);
    if (ec) return give_up("Can't prepare the download folder (" + ec.message() + ").");

    // Download.
    progress.total = release.asset_size > 0 ? static_cast<std::uint64_t>(release.asset_size) : 0;
    const fs::path archive = staging / from_utf8(release.asset_name);
    if (const auto got = download(release.asset_url, archive, progress.received, cancel); !got) {
        if (cancel) return give_up("The update was stopped.");
        return give_up("The download failed: " + got.error() + ".");
    }
    if (cancel) return give_up("The update was stopped.");
    const auto stored_size = fs::file_size(long_path(archive), ec);
    if (ec || stored_size == 0) return give_up("The download did not produce a readable, nonempty archive.");
    if (progress.total && stored_size != progress.total) return give_up("The download size differs from the published size.");
    // GitHub's own checksum of the file it was given: a download that differs is refused.
    if (!release.asset_sha256.empty()) {
        const ProgressStage verifying{progress.verifying};
        const auto sum = sha256_file(archive, &cancel);
        if (cancel) return give_up("The update was stopped.");
        if (!sum) return give_up("The download can't be read back (" + sum.error() + ").");
        if (*sum != release.asset_sha256) {
            note_update(kit, release, "sha256 " + *sum + " differs from GitHub's " + release.asset_sha256 + ": refused");
            return give_up("The download doesn't match the checksum GitHub published for it.");
        }
        note_update(kit, release, "sha256 " + *sum + " matches GitHub's");
    } else {
        note_update(kit, release, "GitHub published no checksum for it: not checked");
    }

    // Unpack.
    const ProgressStage unpacking{progress.unpacking};
    if (cancel) return give_up("The update was stopped.");
    const fs::path unpack_log = staging / "unpack.log";
    const auto unpacked = unpack(archive, staging / "unpacked", unpack_log, &cancel);
    if (cancel) return give_up("The update was stopped.");
    if (!unpacked) {
        const std::string detail = tail(unpack_log, 20);
        note_update(kit, release, "Unpacking failed: " + unpacked.error() + "\n" + detail);
        return give_up("Unpacking the download failed (" + unpacked.error() + ").");
    }

    // A move that fails while undoing one leaves a state the player must be
    // told about as it is: the download stays (it holds the only copy of what
    // was moved out of it), and nothing claims "Nothing was changed".
    const auto stuck = [&](std::string message, const std::vector<std::string>& undo_failures) {
        std::string state = std::move(message) + " Undoing it failed too (";
        for (std::size_t i = 0; i < undo_failures.size(); ++i) state += (i ? "; " : "") + undo_failures[i];
        state += "). The download is kept in " + show(staging) + ": put back what is missing beside this folder, or unpack a new download.";
        keep_staging(staging, state);
        return std::unexpected(state);
    };
    const auto undo = [&](std::vector<std::string>& failures, const fs::path& from, const fs::path& to) {
        if (const auto moved = move(from, to); !moved) failures.push_back(show(from.filename()) + " to " + show(to) + ": " + moved.error());
    };

#if defined(__APPLE__)
    // The whole app at once: the one .app the download holds (its name is its
    // title, which a new version may change), beside the one running.
    fs::path app;
    {
        int apps = 0;
        for (fs::directory_iterator it(staging / "unpacked", ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".app") app = it->path(), ++apps;
        if (ec || apps != 1 || !plain_directory(app)) return give_up("The download doesn't hold one app.");
    }
    const fs::path downloaded_kit = app / "Contents" / "Resources" / "kit";
    if (const auto ok = check_download_version(downloaded_kit, release); !ok) return give_up(ok.error());
    const auto about_text = read_file(downloaded_kit / "game.txt", 1 << 20);
    if (!about_text) return give_up("The download's app has no game.txt.");
    const auto about = parse_settings(*about_text);
    const auto value = [&](std::string_view key) {
        const auto it = about.find(key);
        return it == about.end() ? std::string() : it->second;
    };
    if (value("game") != kit.download) return give_up("The download is for another game.");
    const std::string title = value("title");
    if (title.empty() || show(app.filename()) != title + ".app" || !portable_plain_name(title + ".app"))
        return give_up("The download's app has an invalid name.");
    const std::string exe = "Play " + title;
    if (!plain_file(app / "Contents" / "MacOS" / from_utf8(exe))) return give_up("The download's app has no " + exe + ".");
    const fs::path target = kit.top.parent_path() / app.filename();
    const std::lock_guard lock(update_files);
    if (target != kit.top) {
        const auto status = fs::symlink_status(long_path(target), ec);
        if (status.type() != fs::file_type::not_found) {
            if (ec) return give_up("Can't check the new app's name (" + ec.message() + ").");
            if (!fs::is_directory(status) || !fs::equivalent(long_path(target), long_path(kit.top), ec))
                return give_up("The new app's name is already in use (" + show(target.filename()) + ").");
        }
    }
    if (cancel) return give_up("The update was stopped.");
    if (!plain_directory(kit.kit) || !plain_file(kit.launcher))
        return give_up("The current app is incomplete. Its previous version was kept.");
    // Named after the new app, so the new launcher's start-up (clean_after_update) removes it.
    const fs::path old_app = with_suffix(target, ".old");
    fs::remove_all(old_app, ec);
    if (ec) return give_up("An earlier update's " + show(old_app.filename()) + " can't be removed (" + ec.message() + ").");
    if (const auto moved = move(kit.top, old_app); !moved) return give_up("Can't move this app aside (" + moved.error() + ").");
    if (const auto moved = move(app, target); !moved) {
        std::vector<std::string> failures;
        undo(failures, old_app, kit.top);
        if (!failures.empty()) return stuck("Can't move the new app into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new app into place (" + moved.error() + ").");
    }
    fs::remove_all(long_path(staging), ec);
    return target / "Contents" / "MacOS" / from_utf8(exe);  // the old app goes at the next start
#else
    fs::path root = staging / "unpacked" / from_utf8(kit.package);
    if (!plain_directory(root)) return give_up("The download doesn't hold the folder " + kit.package + ".");
    if (!plain_directory(root / "kit")) return give_up("The download has no kit folder.");
    if (const auto ok = check_download_version(root / "kit", release); !ok) return give_up(ok.error());
    const auto about_text = read_file(root / "kit" / "game.txt", 1 << 20);
    if (!about_text) return give_up("The download has no kit/game.txt.");
    const auto about = parse_settings(*about_text);
    const auto value = [&](std::string_view key) {
        const auto it = about.find(key);
        return it == about.end() ? std::string() : it->second;
    };
    if (value("game") != kit.download) return give_up("The download is for another game.");
    const std::string title = value("title");
    const std::string new_name = "Play " + title + std::string(executable_suffix());
    if (title.empty() || !portable_plain_name(new_name)) return give_up("The download has an invalid launcher name.");
    const fs::path new_launcher = root / from_utf8(new_name);
    if (!plain_file(new_launcher)) return give_up("The download has no " + new_name + ".");
    const fs::path target = kit.top / from_utf8(new_name);
    const std::lock_guard lock(update_files);
    const auto status = fs::symlink_status(long_path(target), ec);
    if (status.type() != fs::file_type::not_found) {
        if (ec) return give_up("Can't check the new launcher path (" + ec.message() + ").");
        if (!fs::is_regular_file(status) || !fs::equivalent(long_path(target), long_path(kit.launcher), ec))
            return give_up("The new launcher name is already in use (" + new_name + ").");
    }
    if (cancel) return give_up("The update was stopped.");

    if (!plain_directory(kit.kit) || !plain_file(kit.launcher))
        return give_up("The current installation is incomplete. Its previous version was kept.");

    // Both versions of the kit stay on the same filesystem. Keep the old one
    // in this update's private directory until the launcher swap commits.
    const fs::path kit_old = staging / "previous-kit";
    if (const auto moved = move(kit.kit, kit_old); !moved)
        return give_up("Can't move the kit folder aside (" + moved.error() + "; is a file in it open?).");
    if (const auto moved = move(root / "kit", kit.kit); !moved) {
        std::vector<std::string> failures;
        undo(failures, kit_old, kit.kit);
        if (!failures.empty()) return stuck("Can't move the new kit into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new kit into place (" + moved.error() + ").");
    }
    fs::path launcher_old = with_suffix(kit.launcher, ".old");
    fs::remove(launcher_old, ec);
    if (fs::exists(launcher_old, ec))
        launcher_old = with_suffix(kit.launcher, "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".old");
    // The new kit back into the download, the old one back in place: the second
    // can't run while the first failed (kit/ is still there), so it isn't tried.
    const auto restore_kit = [&](std::vector<std::string>& failures) {
        const std::size_t before = failures.size();
        undo(failures, kit.kit, root / "kit");
        if (failures.size() == before) undo(failures, kit_old, kit.kit);
    };
    if (const auto moved = move(kit.launcher, launcher_old); !moved) {
        std::vector<std::string> failures;
        restore_kit(failures);
        if (!failures.empty()) return stuck("Can't move this launcher aside (" + moved.error() + ").", failures);
        return give_up("Can't move this launcher aside (" + moved.error() + ").");
    }
    if (const auto moved = move(new_launcher, target); !moved) {
        std::vector<std::string> failures;
        undo(failures, launcher_old, kit.launcher);
        restore_kit(failures);
        if (!failures.empty()) return stuck("Can't move the new launcher into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new launcher into place (" + moved.error() + ").");
    }

    // Documentation is optional. Replace the README through a temporary file
    // so an existing hard link keeps its other name and contents.
    const fs::path readme = kit.top / "README.txt";
    const auto readme_status = fs::symlink_status(long_path(readme), ec);
    if (plain_file(root / "README.txt") &&
        (readme_status.type() == fs::file_type::not_found || (!ec && fs::is_regular_file(readme_status)))) {
        if (const auto contents = read_file(root / "README.txt", 2 << 20); contents)
            (void)write_file(readme, *contents);
    }
    if (plain_directory(root / "LICENSES")) {
        const fs::path licences = kit.top / "LICENSES";
        const auto licence_status = fs::symlink_status(long_path(licences), ec);
        const bool had_licences = !ec && fs::is_directory(licence_status);
        const fs::path previous = staging / "previous-licenses";
        if (licence_status.type() == fs::file_type::not_found || (had_licences && move(licences, previous))) {
            const auto moved = move(root / "LICENSES", licences);
            if (!moved && had_licences) {
                if (const auto restored = move(previous, licences); !restored) {
                    note_update(kit, release, "Couldn't restore the licence files (" + restored.error() +
                                             "). They are kept at " + show(previous) + ".");
                    keep_staging(staging, "The previous licence files couldn't be put back: they are in previous-licenses.");
                    return target;
                }
            }
        }
    }
    std::error_code ignore;
    fs::remove_all(long_path(staging), ignore);
    return target;
#endif
}

void clean_after_update(const Kit& kit) {
    std::thread([top = kit.top, live_kit = kit.kit, live_launcher = kit.launcher, log = kit.user / "update-cleanup.log"] {
        std::vector<std::string> failed;  // the last try's: said in update-cleanup.log if they stay
        for (int attempt = 0; attempt < 20; ++attempt) {
            bool left = false;
            failed.clear();
            {
                const std::lock_guard lock(update_files);
                if (!plain_directory(live_kit) || !plain_file(live_launcher)) return;
                std::error_code ec;
                const auto remove_folder = [&](const fs::path& p) {
                    if (!plain_directory(p)) return;
                    std::error_code rm;
                    fs::remove_all(long_path(p), rm);
                    if (rm) {
                        left = true;
                        failed.push_back(show(p) + ": " + rm.message());
                    }
                };
                // What updates by earlier launchers left when they couldn't remove it
                // themselves (the previous kit and licences beside the live ones, their
                // one download folder). This launcher never makes these names.
                remove_folder(top / "kit.old");
                remove_folder(top / "LICENSES.old");
                remove_folder(with_suffix(top, ".qilin-update"));
                // This launcher's download folders left by a launcher that was closed
                // during an update, or that couldn't remove them: not one kept on purpose
                // (kKeptFile), and not one of a download running now.
                if (top.has_parent_path() && top.parent_path() != top) {
                    const std::string prefix = show(top.filename()) + std::string(kStagingInfix);
                    std::vector<fs::path> stale;
                    for (fs::directory_iterator it(long_path(top.parent_path()), ec), end; !ec && it != end; it.increment(ec)) {
                        const fs::path sibling = top.parent_path() / it->path().filename();
                        if (!staging_name(show(sibling.filename()), prefix) || active_staging.contains(sibling)) continue;
                        std::error_code kept_error;
                        if (fs::symlink_status(long_path(sibling / from_utf8(kKeptFile)), kept_error).type() != fs::file_type::not_found ||
                            (kept_error && kept_error != std::errc::no_such_file_or_directory))
                            continue;
#if defined(__APPLE__)
                        if (may_hold_mount(sibling)) continue;
#endif
                        stale.push_back(sibling);
                    }
                    ec.clear();
                    for (const fs::path& p : stale) remove_folder(p);
                }
#if defined(__APPLE__)
                const fs::path previous_app = with_suffix(top, ".old");
                if (fs::exists(long_path(previous_app), ec)) {
                    fs::remove_all(long_path(previous_app), ec);
                    if (ec) {
                        left = true;
                        failed.push_back(show(previous_app) + ": " + ec.message());
                    }
                }
#endif
                for (fs::directory_iterator it(long_path(top), ec), end; !ec && it != end; it.increment(ec)) {
                    const std::string name = show(it->path().filename());
                    // (".qilin-new": an earlier launcher's new launcher, from an update cut short.)
                    if (name.starts_with("Play ") && (name.ends_with(".old") || name.ends_with(".qilin-new")) && plain_file(it->path())) {
                        std::error_code rm;
                        fs::remove(it->path(), rm);
                        if (rm) {
                            left = true;
                            failed.push_back(show(it->path()) + ": " + rm.message());
                        }
                    }
                }
            }
            if (!left) {
                std::error_code rm;
                fs::remove(long_path(log), rm);  // an earlier start's, now done
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the old launcher is still closing
        }
        // Still there after ten seconds (a file in use): tried again next start, and said meanwhile.
        std::string text = "What an earlier update left that the launcher couldn't remove (it tries again at the next start):\n";
        for (const std::string& line : failed) text += line + "\n";
        (void)write_file(log, text);
    }).detach();
}

bool start_detached(const fs::path& exe) {
    Command c;
    c.exe = exe;
#if defined(__APPLE__)
    // The executable is in <app>/Contents/MacOS, under the installed app's name.
    c.cwd = exe.parent_path().parent_path().parent_path();
#else
    c.cwd = exe.parent_path();
#endif
    c.build_tool = false;
    return Process::start(c).has_value();
}

}  // namespace qilin::launcher
