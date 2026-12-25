// The Update button's whole swap (update.hpp's install_update) on made-up downloads: done, failed
// at each move that can be made to fail, and stopped. The archive is copied where the launcher would
// download it; everything after that is the launcher's own. Each update has a time limit: in
// launchers 40 to 42 the new version was put in place and install_update then never came back.
// Part of qilin_launcher_cleanup_test (`cleanup<name> --update`).
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "kit.hpp"
#include "platform.hpp"
#include "update.hpp"

using namespace qilin::launcher;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, std::string_view message, std::source_location at = std::source_location::current()) {
    if (ok) return;
    ++failures;
    std::cerr << at.file_name() << ':' << at.line() << ": CHECK failed: " << message << '\n';
}

void put(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

std::string play(std::string_view title) { return "Play " + std::string(title) + std::string(executable_suffix()); }

// The files of a download in `top`, all of one version.
Kit make_version(const fs::path& top, const std::string& version, const std::string& title) {
    Kit kit;
    kit.top = top;
#if defined(__APPLE__)
    kit.kit = top / "Contents" / "Resources" / "kit";
    kit.launcher = top / "Contents" / "MacOS" / play(title);
#else
    kit.kit = top / "kit";
    kit.launcher = top / play(title);
    for (const char* name : {"README.txt", "recomplauncher.json", "LICENSES/one.txt"}) put(top / name, version + " " + name);
#endif
    kit.work = top / "work";
    kit.game = kit.download = "testgame";
    kit.title = kit.download_title = title;
    kit.package = "TestGame--QilinRecomp";
    kit.version = version;
    kit.input_noun = "disc";
    kit.exe = "TestGame.exe";
    put(kit.launcher, version + " launcher");
    put(kit.kit / "game.txt", "game = testgame\ntitle = " + title + "\n");
    put(kit.kit / "VERSION", version + "\n");
    put(kit.kit / "files.txt", "kit/game.txt\nkit/files.txt\n");
    put(kit.kit / "lib" / "runtime.a", version + " runtime");
    return kit;
}

// Every file under `folder`, with what it holds.
std::map<std::string, std::string> contents(const fs::path& folder) {
    std::map<std::string, std::string> out;
    for (const auto& entry : fs::recursive_directory_iterator(folder)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream in(entry.path(), std::ios::binary);
        out[show(entry.path().lexically_relative(folder))] = std::string(std::istreambuf_iterator<char>(in), {});
    }
    return out;
}

struct Outcome {
    std::expected<fs::path, std::string> result;
    bool stopped = false;
    std::string why() const { return result ? "it was updated" : result.error(); }
};

class Swap {
public:
    explicit Swap(fs::path root) : root_(std::move(root)) {}

    // A folder of version 1.0.0 as the player has it, the only thing in the folder it is in.
    Kit installed(const std::string& title = "Test") {
        fs::remove_all(place());
        fs::remove_all(root_ / "data");
#if defined(__APPLE__)
        const fs::path top = place() / (title + ".app");
#else
        const fs::path top = place() / "TestGame";
#endif
        Kit kit = make_version(top, "1.0.0", title);
        kit.user = root_ / "data";
        fs::create_directories(kit.user);
        return kit;
    }
    fs::path place() const { return root_ / "place"; }

    // The files of version 2.0.0, for the archive and to compare with.
    fs::path next(const std::string& title) {
        const fs::path packed = root_ / "next";
        fs::remove_all(packed);
#if defined(__APPLE__)
        const fs::path top = packed / (title + ".app");
#else
        const fs::path top = packed / "TestGame--QilinRecomp";
#endif
        (void)make_version(top, "2.0.0", title);
        return top;
    }

    // `during`: called when the download is there, with the update's own folder.
    Outcome update(const Kit& kit, const std::string& title, const std::function<void(const fs::path&)>& during = {},
                   std::atomic<bool>* stop = nullptr, bool stop_while_unpacking = false) {
        (void)next(title);
        const fs::path archive = root_ / "next.tar";
        std::error_code ec;
        fs::remove(archive, ec);
        const auto packed = pack_staged(archive, root_ / "next");
        check(packed.has_value(), "the test's archive can't be packed");
        Release release;
        release.version = {2, 0, 0};
        release.tag = "v2.0.0";
        release.asset_name = "TestGame--QilinRecomp-2.0.0-test.tar";
        release.asset_size = static_cast<double>(fs::file_size(archive));
        UpdateProgress progress;
        std::atomic<bool> own_stop{false};
        const std::atomic<bool>& cancel = stop ? *stop : own_stop;
        const Downloader fetch = [&](const std::string&, const fs::path& to, std::atomic<std::uint64_t>& received, const std::atomic<bool>& stopping,
                                     std::atomic<bool>*) -> std::expected<void, std::string> {
            fs::copy_file(archive, to);
            received = fs::file_size(to);
            if (during) during(to.parent_path());
            if (stopping) return std::unexpected("stopped");
            return {};
        };
        auto running = std::async(std::launch::async, [&] { return install_update(kit, release, progress, cancel, fetch); });
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (running.wait_for(std::chrono::milliseconds(2)) != std::future_status::ready) {
            if (stop_while_unpacking && stop && progress.unpacking) *stop = true;
            if (std::chrono::steady_clock::now() < limit) continue;
            std::cerr << "CHECK failed: an update never ended (the swap " << (progress.committing ? "had begun" : "hadn't begun") << ")\n";
            std::_Exit(1);  // (its thread can't be waited for)
        }
        return {running.get(), progress.stopped};
    }

    // Nothing of the update is left beside the player's folder.
    void check_tidy(std::source_location at = std::source_location::current()) const {
        for (const auto& entry : fs::directory_iterator(place()))
            check(show(entry.path().filename()).find(".qilin-update-") == std::string::npos, "the update's own folder stayed", at);
    }

private:
    fs::path root_;
};

}  // namespace

int update_swap_test(const fs::path& root) {
    Swap swap(root);

    // Done: every file is the new version's, the old launcher is aside, and the next start takes it away.
    for (const std::string title : {"Test", "Test Two"}) {  // (the second: a new version with another title)
        const Kit kit = swap.installed();
        const Outcome done = swap.update(kit, title);
        check(done.result.has_value(), "an update failed: " + done.why());
        if (!done.result) continue;
#if defined(__APPLE__)
        Kit updated = kit;
        updated.top = swap.place() / (title + ".app");
        updated.kit = updated.top / "Contents" / "Resources" / "kit";
        updated.launcher = updated.top / "Contents" / "MacOS" / play(title);
        const fs::path old = swap.place() / (title + ".app.old");
#else
        Kit updated = kit;
        updated.launcher = kit.top / play(title);
        const fs::path old = kit.top / (play("Test") + ".old");
#endif
        check(*done.result == updated.launcher, "the new launcher's path is another");
        check(fs::exists(old), "the old launcher isn't aside");
        swap.check_tidy();
        clean_after_update(updated);
        for (int i = 0; i < 150 && fs::exists(old); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(!fs::exists(old), "the next start left the old launcher");
        check(contents(updated.top) == contents(swap.next(title)), "an updated folder isn't the new version, whole");
    }

    // Every way it can fail or be stopped leaves the old version whole, and says why.
    const auto unchanged = [&](const Kit& kit, const std::map<std::string, std::string>& before, const Outcome& outcome, std::string_view why,
                               std::source_location at = std::source_location::current()) {
        check(!outcome.result && outcome.why().find(why) != std::string::npos, "not refused as it should be: " + outcome.why(), at);
        check(contents(kit.top) == before, "a failed update changed the folder", at);
    };
    {
        const Kit kit = swap.installed();
        const auto before = contents(kit.top);
        std::atomic<bool> stop{false};
        const Outcome outcome = swap.update(kit, "Test", [&](const fs::path&) { stop = true; }, &stop);
        unchanged(kit, before, outcome, "The update was stopped.");
        check(outcome.stopped, "a stopped update counts as a failed one");
        swap.check_tidy();
    }
    {
        // Stopped later: before the swap nothing is changed, after it all is.
        const Kit kit = swap.installed();
        const auto before = contents(kit.top);
        std::atomic<bool> stop{false};
        const Outcome outcome = swap.update(kit, "Test", {}, &stop, true);
        if (!outcome.result) {
            unchanged(kit, before, outcome, "The update was stopped.");
            check(outcome.stopped, "a stopped update counts as a failed one");
        }
        // (Its folder may go a moment later, when the drive has taken the last file.)
    }
    {
        // The new launcher's name is taken by something of the player's: found with the swap's lock held.
        const Kit kit = swap.installed();
#if defined(__APPLE__)
        put(swap.place() / "Test Two.app" / "mine.txt", "the player's");
#else
        put(kit.top / play("Test Two"), "the player's");
#endif
        const auto before = contents(kit.top);
        unchanged(kit, before, swap.update(kit, "Test Two"), "name is already in use");
        swap.check_tidy();
    }
#if defined(__APPLE__)
    if (::geteuid() != 0) {  // (root may write anywhere)
        const Kit kit = swap.installed();
        const auto before = contents(kit.top);
        const Outcome outcome = swap.update(kit, "Test", [&](const fs::path&) {
            fs::permissions(swap.place(), fs::perms::owner_read | fs::perms::owner_exec);
        });
        fs::permissions(swap.place(), fs::perms::owner_all);
        unchanged(kit, before, outcome, "Can't move this app aside");
    }
#else
    {
        // The kit can't be moved: where it would go is taken.
        const Kit kit = swap.installed();
        const auto before = contents(kit.top);
        const Outcome outcome = swap.update(kit, "Test", [](const fs::path& staging) { put(staging / "previous-kit" / "taken.txt", ""); });
        unchanged(kit, before, outcome, "Can't move the kit folder aside");
        swap.check_tidy();
    }
    {
        // The launcher can't be moved, the new kit in place already: the old kit comes back.
        // (One the player renamed goes into the update's folder.)
        Kit kit = swap.installed();
        fs::rename(kit.launcher, kit.top / "Start");
        kit.launcher = kit.top / "Start";
        const auto before = contents(kit.top);
        const Outcome outcome = swap.update(kit, "Test", [](const fs::path& staging) { put(staging / "previous-launcher" / "taken.txt", ""); });
        unchanged(kit, before, outcome, "Can't move this launcher aside");
        swap.check_tidy();
    }
#endif
#if defined(_WIN32)
    // The same two with a file held open, as a virus scanner or another program does.
    for (const bool launcher : {false, true}) {
        const Kit kit = swap.installed();
        const auto before = contents(kit.top);
        const fs::path held = launcher ? kit.launcher : kit.kit / "lib" / "runtime.a";
        const HANDLE file = CreateFileW(held.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(file != INVALID_HANDLE_VALUE, "the test can't hold a file open");
        const Outcome outcome = swap.update(kit, "Test");
        CloseHandle(file);
        unchanged(kit, before, outcome, launcher ? "Can't move this launcher aside" : "Can't move the kit folder aside");
        swap.check_tidy();
    }
#endif
    // And after all of those, in the same launcher, an update still works.
    {
        const Kit kit = swap.installed();
        const Outcome done = swap.update(kit, "Test");
        check(done.result.has_value(), "an update after failed ones failed: " + done.why());
        swap.check_tidy();
    }
    std::cerr << (failures ? std::to_string(failures) + " check(s) failed\n" : std::string("all update tests passed\n"));
    return failures ? 1 : 0;
}
