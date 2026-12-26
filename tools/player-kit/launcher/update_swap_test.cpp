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
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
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
#include "process.hpp"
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

// What the test is at, for one that ends in an exception.
std::string at_step = "the start";

// (Windows answers "access denied" for a file on its way out, which exists() without an error code throws.)
bool there(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(p, ec).type() != fs::file_type::not_found;
}

// Removes the test's own folder, also while something of it is on its way out or a virus scanner reads it.
void clear(const fs::path& p) {
    std::error_code ec;
    for (int i = 0; i < 100; ++i) {
        ec.clear();
        fs::remove_all(p, ec);
        if (!ec && !there(p)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    throw fs::filesystem_error("the test's folder can't be removed", p, ec ? ec : std::make_error_code(std::errc::device_or_resource_busy));
}

// The next start's clean-up, waited for: it takes its log of an earlier start away, or writes it anew, as the last thing it does.
void clean_up(const Kit& kit) {
    const fs::path log = kit.user / "update-cleanup.log";
    constexpr std::string_view before = "before the clean-up";
    fs::create_directories(kit.user);
    std::ofstream(log, std::ios::binary) << before;
    clean_after_update(kit);
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::error_code ec;
    while (there(log) && fs::file_size(log, ec) == before.size()) {  // (not opened: that would hold it)
        if (std::chrono::steady_clock::now() > limit) return check(false, "the clean-up never ended: " + at_step);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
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
    put(kit.kit / "lib" / "middle.a", version + std::string(9000 - version.size(), 'm'));
    put(kit.kit / "lib" / "large.a", version + std::string(std::size_t{1} << 20, 'x'));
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

// The launcher's end in the middle of a swap: nothing after it is done.
struct Ended {};

class Swap {
public:
    explicit Swap(fs::path root) : root_(std::move(root)) {}

    // A folder of version 1.0.0 as the player has it, the only thing in the folder it is in.
    Kit installed(const std::string& title = "Test", std::source_location at = std::source_location::current()) {
        at_step = "the case at line " + std::to_string(at.line());
        clear(place());
        clear(root_ / "data");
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

    // The files of version 2.0.0, for the archive and to compare with. (Made once for each title, as is the
    // archive: nothing changes them.)
    fs::path next(const std::string& title) {
        const fs::path packed = root_ / ("next " + title);
#if defined(__APPLE__)
        const fs::path top = packed / (title + ".app");
#else
        const fs::path top = packed / "TestGame--QilinRecomp";
#endif
        if (!there(packed)) (void)make_version(top, "2.0.0", title);
        return top;
    }

    // `during`: called when the download is there, with the update's own folder.
    Outcome update(const Kit& kit, const std::string& title, const std::function<void(const fs::path&)>& during = {},
                   std::atomic<bool>* stop = nullptr, bool stop_while_unpacking = false, int end_after = 0, bool hard_links = true) {
        (void)next(title);
        const fs::path archive = root_ / ("next " + title + ".tar");
        if (!there(archive)) check(pack_staged(archive, root_ / ("next " + title)).has_value(), "the test's archive can't be packed");
        Release release;
        release.version = {2, 0, 0};
        release.tag = "v2.0.0";
        release.asset_name = "TestGame--QilinRecomp-2.0.0-test.tar";
        release.asset_size = static_cast<double>(fs::file_size(archive));
        UpdateProgress progress;
        progress.no_hard_links = !hard_links;
        progress.after_step = [&, steps = 0]() mutable {
            if (++steps == end_after) throw Ended{};
        };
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

    // The update's own folder, of one that was ended.
    fs::path left_behind() const {
        for (const auto& entry : fs::directory_iterator(place()))
            if (show(entry.path().filename()).find(".qilin-update-") != std::string::npos) return entry.path();
        return {};
    }

private:
    fs::path root_;
};

int run(const fs::path& root) {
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
        clean_up(updated);
        check(!there(old), "the next start left the old launcher");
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
#if !defined(__APPLE__)
    // The launcher is ended after each step of the swap in turn (power lost, Task Manager), with the
    // same title, with another, and on a drive without hard links. Whatever the player then finds to
    // start starts, and leaves one launcher and one whole kit.
    struct Way {
        std::string title;
        bool hard_links;
    };
    for (const Way& way : {Way{"Test", true}, Way{"Test", false}, Way{"Test Two", true}}) {
        const std::string which = way.title + (way.hard_links ? "" : ", no hard links");
        int steps = 0;
        // (Up to the launcher's own steps all three are alike.)
        for (int end_after = way.title == "Test" && way.hard_links ? 1 : 4;; ++end_after) {
            const Kit kit = swap.installed();
            const auto before = contents(kit.top);
            bool ended = false;
            try {
                (void)swap.update(kit, way.title, {}, nullptr, false, end_after, way.hard_links);
            } catch (const Ended&) {
                ended = true;
            }
            if (!ended) break;
            steps = end_after;
            const std::string at = which + ", ended after step " + std::to_string(end_after) + ": ";
            // Every program there that starts, each tried on a copy of the folder's state as it is now.
            const auto startable = [&] {
                std::vector<fs::path> out;
                for (const auto& entry : fs::directory_iterator(kit.top)) {
                    const std::string name = show(entry.path().filename());
                    if (entry.is_regular_file() && name.starts_with("Play ") && name.ends_with(executable_suffix()) && !name.ends_with(".old"))
                        out.push_back(entry.path());
                }
                return out;
            };
            const auto found = startable();
            check(!found.empty(), at + "there is no \"Play ...\" to start");
            const fs::path state = swap.place().parent_path() / "state";
            clear(state);
            fs::copy(swap.place(), state, fs::copy_options::recursive);
            for (const fs::path& launcher : found) {
                at_step = at + show(launcher.filename()) + " started";
                clear(swap.place());
                fs::copy(state, swap.place(), fs::copy_options::recursive);
                const std::string started = at + show(launcher.filename()) + " started: ";
                if (!fs::exists(kit.kit)) check(restore_cut_off_update(launcher), started + "the kit isn't put back");
                Kit now = kit;
                now.launcher = launcher;
                clean_up(now);
                // The old version whole, or the new one whole: kit, launcher and documents. (A stand-in stays while it runs.)
                const bool stand_in = show(launcher.filename()).find(".qilin-next") != std::string::npos;
                const auto in_top = [](const std::string& name) { return show(fs::path("TestGame") / from_utf8(name)); };
                const auto is = [&](const std::map<std::string, std::string>& wanted) {
                    auto found_now = contents(swap.place());
                    std::map<std::string, std::string> all;
                    for (const auto& [name, text] : wanted) all[in_top(name)] = text;
                    if (stand_in) found_now.erase(in_top(show(launcher.filename())));
                    return found_now == all;
                };
                const auto next_version = contents(swap.next(way.title));
                const auto in_order = [&] { return is(before) || is(next_version); };
                if (!in_order()) {
                    std::string names;
                    for (const auto& [name, text] : contents(swap.place())) names += "\n    " + name + ": " + text.substr(0, 24);
                    check(false, started + "neither version whole, and nothing else:" + names);
                }
            }
            clear(state);
        }
        check(steps >= 5, which + ": only " + std::to_string(steps) + " steps");
    }
    // An update's folder that holds something the player may need stays.
    for (const std::string_view way : {"a file of the kit is missing", "kept for another reason", "in use",
                                       "a file is empty", "a file is all zeros", "a file ends in zeros", "a large file is short", "no note of the new version"}) {
        const Kit kit = swap.installed();
        try {
            (void)swap.update(kit, "Test", {}, nullptr, false, 3);
        } catch (const Ended&) {
        }
        const fs::path staging = swap.left_behind();
        check(fs::exists(staging / "previous-kit" / "game.txt") && fs::exists(staging / "KEPT.txt"), "the test's cut-off update left no folder");
        std::optional<FileLock> held;
        if (way == "a file of the kit is missing") put(kit.kit / "files.txt", "kit/game.txt\nkit/files.txt\nkit/lib/gone.a\n");
        else if (way == "in use") held = FileLock::try_hold(staging / "in-use.lock");
        else if (way == "a file is empty") put(kit.kit / "lib" / "runtime.a", "");
        else if (way == "a file is all zeros") put(kit.kit / "lib" / "runtime.a", std::string(fs::file_size(kit.kit / "lib" / "runtime.a"), '\0'));
        else if (way == "a file ends in zeros") put(kit.kit / "lib" / "middle.a", std::string(5000, 'm') + std::string(4000, '\0'));
        else if (way == "a large file is short") fs::resize_file(kit.kit / "lib" / "large.a", 1 << 20);
        else if (way == "no note of the new version") fs::remove(staging / "new-version.txt");
        else put(staging / "KEPT.txt", "The previous licence files couldn't be put back: they are in previous-licenses.\n");
        const fs::path last = kit.top / (play("Test") + ".old");
        put(last, "old");
        clean_up(kit);
        check(!there(last) && fs::exists(staging / "previous-kit" / "game.txt"), "the previous kit was removed: " + std::string(way));
        // The disk's page names it, and removes it when the player says so: not one in use, nor while a file is missing here.
        // (Nor while a power cut's damage is in a file here: the version before may be the only whole one.)
        const bool missing = way == "a file of the kit is missing" || way == "a file is empty" || way == "a file is all zeros" || way == "a file ends in zeros";
        const bool in_use = way == "in use";
        check(update_leftovers(kit).size() == (in_use ? 0u : 1u), "what an update left isn't found: " + std::string(way));
        const std::string problem = remove_update_leftovers(kit);
        check(problem.empty() == !missing && there(staging) == (missing || in_use), "what an update left: " + std::string(way) + ": " + problem);
        check(fs::exists(kit.kit / "game.txt") && fs::exists(kit.launcher), "a file of the download went with what an update left");
    }
#if defined(_WIN32)
    {
        // Two of them, and a file in the first that another program holds: it stays and is said; the second goes whole.
        const Kit kit = swap.installed();
        const fs::path first = swap.place() / (show(kit.top.filename()) + ".qilin-update-1-0"), second = swap.place() / (show(kit.top.filename()) + ".qilin-update-2-0");
        for (const fs::path& folder : {first, second}) {
            put(folder / "KEPT.txt", "The previous licence files couldn't be put back: they are in previous-licenses.\n");
            put(folder / "previous-kit" / "game.txt", "old");
        }
        const HANDLE held = CreateFileW((first / "previous-kit" / "game.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        check(held != INVALID_HANDLE_VALUE && update_leftovers(kit).size() == 2, "the test's two folders aren't found");
        const std::string problem = remove_update_leftovers(kit);
        CloseHandle(held);
        check(problem.find(".qilin-update-1-0") != std::string::npos && fs::exists(first / "KEPT.txt"), "a folder that couldn't go isn't said, or lost its mark: " + problem);
        check(!there(second), "one folder that couldn't go kept the next one's mark behind");
        check(remove_update_leftovers(kit).empty() && !there(first), "what an update left can't be removed at the second try");
    }
#endif
    {
        // Another launcher is between the two moves of its update: its folder is left alone, and the kit it
        // puts there is waited for.
        const Kit kit = swap.installed();
        try {
            (void)swap.update(kit, "Test", {}, nullptr, false, 2);
        } catch (const Ended&) {
        }
        const fs::path staging = swap.left_behind();
        auto held = FileLock::try_hold(staging / "in-use.lock");
        check(held.has_value() && !fs::exists(kit.kit), "the test's update isn't between its two moves");
        auto restored = std::async(std::launch::async, [&] { return restore_cut_off_update(kit.launcher); });
        std::this_thread::sleep_for(std::chrono::milliseconds(4500));
        check(!fs::exists(kit.kit) && fs::exists(staging / "previous-kit" / "game.txt"), "the old kit was put back under an update that goes on");
        std::error_code ec;
        fs::rename(staging / "unpacked" / "TestGame--QilinRecomp" / "kit", kit.kit, ec);
        check(!ec, "the update that goes on can't put its kit in place");
        check(restored.get(), "a kit that is there again isn't read");
        held.reset();
        check(contents(kit.kit) == contents(swap.next("Test") / "kit"), "the kit isn't the one the update put there");
    }
    {
        // A folder of the player's own, only named like an update's.
        const Kit kit = swap.installed();
        const fs::path own = swap.place() / "TestGame.qilin-update-copy" / "previous-kit";
        fs::create_directories(own.parent_path());
        fs::rename(kit.kit, own);
        check(!restore_cut_off_update(kit.launcher) && fs::exists(own / "game.txt"), "a folder that isn't an update's was taken for one");
    }
    // Started again and again by the name an update cut short gave it, with its own there beside it.
    for (const Way& way : {Way{"Test", true}, Way{"Test", false}, Way{"Test Two", true}}) {
        const std::string which = "started as .qilin-next, to " + way.title + (way.hard_links ? ": " : ", no hard links: ");
        Kit kit = swap.installed();
        const fs::path own = kit.launcher;
        kit.launcher = kit.top / ("Play Test.qilin-next" + std::string(executable_suffix()));
        fs::copy_file(own, kit.launcher);
        const Outcome done = swap.update(kit, way.title, {}, nullptr, false, 0, way.hard_links);
        check(done.result.has_value(), which + "an update failed: " + done.why());
        if (!done.result) continue;
        Kit updated = kit;
        updated.launcher = *done.result;
        clean_up(updated);
        const auto wanted = contents(swap.next(way.title));
        check(contents(kit.top) == wanted, which + "the folder isn't the new version, whole");
        swap.check_tidy();
        // And one that fails leaves both names as they were.
        kit = swap.installed();
        kit.launcher = kit.top / ("Play Test.qilin-next" + std::string(executable_suffix()));
        fs::copy_file(own, kit.launcher);
        const auto before = contents(kit.top);
        unchanged(kit, before, swap.update(kit, way.title, [](const fs::path& staging) { put(staging / "previous-kit" / "taken.txt", ""); }, nullptr, false, 0,
                                           way.hard_links), "Can't move the kit folder aside");
    }
    {
        // A launcher that runs is replaced in one step, and its other name goes once it has ended.
        const Kit kit = swap.installed();
        std::error_code ec;
        fs::copy_file(own_path(), kit.launcher, fs::copy_options::overwrite_existing, ec);
        Command c;
        c.exe = kit.launcher;
        c.args = {"--wait"};
        c.cwd = kit.top;
        c.build_tool = false;
        auto running = Process::start(c);
        check(running.has_value(), "the test's launcher doesn't start");
        if (running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            check(running->running(), "the test's launcher ended by itself");
            const Outcome done = swap.update(kit, "Test");
            check(done.result.has_value(), "a running launcher can't be updated: " + done.why());
            check(running->running(), "the update ended the running launcher");
            check(contents(kit.top)[play("Test")] == "2.0.0 launcher", "the running launcher wasn't replaced");
            running->terminate();
            running->wait();
            clean_up(kit);
            const fs::path old = kit.top / (play("Test") + ".old");
            check(!there(old), "the old launcher stayed after it had ended");
        }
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

}  // namespace

int update_swap_test(const fs::path& root) {
    try {
        return run(root);
    } catch (const std::exception& e) {
        std::cerr << "the test can't go on (" << at_step << "): " << e.what() << '\n';
    } catch (const Ended&) {
        std::cerr << "the test can't go on (" << at_step << "): an update was ended where none should be\n";
    }
    return 1;
}
