// The Update button (update.hpp).
#include "update.hpp"

#include <chrono>
#include <mutex>
#include <cmath>
#include <system_error>
#include <thread>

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

// Keep each download separate; an earlier failed rollback may need its stage.
std::expected<fs::path, std::string> staging_folder(const Kit& kit) {
    static std::atomic<unsigned> serial{0};
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = ".qilin-update-" + std::to_string(now) + "-" + std::to_string(serial.fetch_add(1));
        const auto path = with_suffix(kit.top, name);
        std::error_code ec;
        if (fs::create_directory(long_path(path), ec)) return path;
        if (ec && ec != std::errc::file_exists) return std::unexpected(ec.message());
    }
    return std::unexpected("couldn't reserve a download directory");
}

// Startup cleanup and a new install may coincide within the launcher.
std::mutex update_files;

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

struct ProgressStage {
    std::atomic<bool>& flag;
    explicit ProgressStage(std::atomic<bool>& active) : flag(active) { flag = true; }
    ~ProgressStage() { flag = false; }
};

void note_update(const Kit& kit, const Release& release, std::string_view what) {
    (void)write_file(kit.user / "update.log", "version " + to_string(release.version) + "\n" + "download " + release.asset_name + "\n" +
                                              std::string(what) + "\n");
}

}  // namespace

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit) {
    if (kit.repo.empty()) return std::unexpected(std::string("This download doesn't say where its updates are published (game.txt has no repo)."));
    const auto body = fetch_text("https://api.github.com/repos/" + kit.repo + "/releases?per_page=100",
                                 {"Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28"});
    if (!body) return std::unexpected("Couldn't ask GitHub for updates: " + body.error() + ".");
    const auto newest = newest_release(*body, kit.release_tag_prefix, kit.release_asset_prefix, release_asset_suffix());
    if (!newest) return std::unexpected("GitHub's list of releases can't be read (" + newest.error() + ").");
    UpdateCheck out;
    if (!*newest) {
        out.message = "There's no " + kit.download_title + " release for this system on GitHub yet.";
        return out;
    }
    const auto here = parse_version(kit.version);
    if (here && (*newest)->version <= *here) {
        out.message = "This is the newest version (" + to_string(*here) + ").";
        return out;
    }
    out.newer = **newest;
    out.message = "Version " + to_string((*newest)->version) + " is out" + (here ? " (this is " + to_string(*here) + ")" : "") + ".";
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
    const auto give_up = [&](std::string message) {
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

    // Check GitHub's published bytes before asking the archive tool to open them.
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
    const auto unpacked = unpack(archive, staging / "unpacked", unpack_log);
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
        return std::unexpected(state + "). The download is kept in " + show(staging) +
                               ": put back what is missing beside this folder, or unpack a new download.");
    };
    const auto undo = [&](std::vector<std::string>& failures, const fs::path& from, const fs::path& to) {
        if (const auto moved = move(from, to); !moved) failures.push_back(show(from.filename()) + " to " + show(to) + ": " + moved.error());
    };

#if defined(__APPLE__)
    // The whole app at once: <Title>.app, beside the one running.
    const fs::path app = staging / "unpacked" / from_utf8(kit.download_title + ".app");
    const auto about_text = read_file(app / "Contents" / "Resources" / "kit" / "game.txt");
    if (!about_text) return give_up("The download has no " + kit.download_title + ".app.");
    const auto about = parse_settings(*about_text);
    if (const auto it = about.find("game"); it == about.end() || it->second != kit.download) return give_up("The download is for another game.");
    const std::lock_guard lock(update_files);
    if (cancel) return give_up("The update was stopped.");
    const fs::path old_app = with_suffix(kit.top, ".old");
    fs::remove_all(long_path(old_app), ec);
    if (ec) return give_up("An earlier update's " + show(old_app.filename()) + " can't be removed (" + ec.message() + ").");
    if (const auto moved = move(kit.top, old_app); !moved) return give_up("Can't move this app aside (" + moved.error() + ").");
    if (const auto moved = move(app, kit.top); !moved) {
        std::vector<std::string> failures;
        undo(failures, old_app, kit.top);
        if (!failures.empty()) return stuck("Can't move the new app into place (" + moved.error() + ").", failures);
        return give_up("Can't move the new app into place (" + moved.error() + ").");
    }
    fs::remove_all(staging, ec);
    return kit.top / "Contents" / "MacOS" / kit.launcher.filename();  // the old app goes at the next start
#else
    fs::path root = staging / "unpacked" / from_utf8(kit.package);
    if (!fs::is_directory(root, ec)) return give_up("The download doesn't hold the folder " + kit.package + ".");
    const auto about_text = read_file(root / "kit" / "game.txt");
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
    if (!fs::is_regular_file(new_launcher, ec)) return give_up("The download has no " + new_name + ".");
    const fs::path target = kit.top / from_utf8(new_name);
    const std::lock_guard lock(update_files);
    if (fs::exists(long_path(target), ec) && !fs::equivalent(target, kit.launcher, ec))
        return give_up("The new launcher name is already in use (" + new_name + ").");
    if (ec) return give_up("Can't check the new launcher path (" + ec.message() + ").");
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
        const auto status = fs::symlink_status(long_path(licences), ec);
        const bool had_licences = !ec && fs::is_directory(status);
        const fs::path previous = staging / "previous-licenses";
        if (status.type() == fs::file_type::not_found || (had_licences && move(licences, previous))) {
            const auto moved = move(root / "LICENSES", licences);
            if (!moved && had_licences) {
                if (const auto restored = move(previous, licences); !restored) {
                    note_update(kit, release, "Couldn't restore the licence files (" + restored.error() +
                                             "). They are kept at " + show(previous) + ".");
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
    std::thread([top = kit.top, live_kit = kit.kit, live_launcher = kit.launcher] {
        for (int attempt = 0; attempt < 20; ++attempt) {
            bool left = false;
            {
                const std::lock_guard lock(update_files);
                if (!plain_directory(live_kit) || !plain_file(live_launcher)) return;
                std::error_code ec;
#if defined(__APPLE__)
                const fs::path previous_app = with_suffix(top, ".old");
                if (fs::exists(long_path(previous_app), ec)) {
                    fs::remove_all(long_path(previous_app), ec);
                    if (ec) left = true;
                }
#endif
                for (fs::directory_iterator it(top, ec), end; !ec && it != end; it.increment(ec)) {
                    const std::string name = show(it->path().filename());
                    if (name.starts_with("Play ") && name.ends_with(".old")) {
                        std::error_code rm;
                        fs::remove(it->path(), rm);
                        if (rm) left = true;
                    }
                }
            }
            if (!left) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the old launcher is still closing
        }
    }).detach();
}

bool start_detached(const fs::path& exe, const fs::path& cwd) {
    Command c;
    c.exe = exe;
    c.cwd = cwd;
    c.build_tool = false;
    return Process::start(c).has_value();
}

}  // namespace qilin::launcher
