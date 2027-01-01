// The Update button: GitHub's releases list (nothing about the player sent
// but a generic program name), the newest release of this game for this
// system, its download unpacked beside this folder (platform.hpp), and kit/
// and the launcher swapped for the new ones (macOS: the whole app). Any
// failure leaves the old version as it was and says what happened.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit.hpp"
#include "platform.hpp"
#include "version.hpp"

namespace qilin::launcher {

struct UpdateCheck {
    std::optional<Release> newer;  // a newer release than this download, if any
    std::string message;           // what to tell the player
};

// `cancel`: as fetch_text's (platform.hpp).
std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit, const std::atomic<bool>* cancel = nullptr);

// A release to put in this one's place without a newer one: the one before it
// (a new version that doesn't work here), or this same one again (files gone
// or damaged). Installed like an update; the error says there is none.
enum class OtherRelease { Previous, Same };
std::expected<Release, std::string> find_release(const Kit& kit, OtherRelease which, const std::atomic<bool>* cancel = nullptr);

struct UpdateProgress {
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> total{0};  // 0 while unknown
    std::atomic<bool> waiting{false};     // the connection broke: tried again
    std::atomic<bool> verifying{false};
    std::atomic<bool> unpacking{false};
    std::atomic<bool> stopped{false};  // the update ended because it was asked to stop (not a failure)
    std::atomic<bool> committing{false};  // past the last point it can be stopped
    // Called after each step of the swap. For the tests: one that throws leaves the disk as a
    // launcher ended there would (power lost, Task Manager).
    std::function<void()> after_step;
    bool no_hard_links = false;  // the tests: as on a drive that has none (exFAT)
};

// How the release's file is fetched: platform.hpp's download, and in the tests a copy of a file
// they made (update_swap_test.cpp).
using Downloader = std::function<std::expected<void, std::string>(const std::string& url, const std::filesystem::path& to,
                                                                  std::atomic<std::uint64_t>& received, const std::atomic<bool>& cancel,
                                                                  std::atomic<bool>* waiting)>;

// Downloads, unpacks and installs `release`: the new launcher's path (start
// it, then quit). The error is a plain message.
std::expected<std::filesystem::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                const std::atomic<bool>& cancel, const Downloader& fetch = download);

// Removes what updates left behind: retired launchers, earlier launchers'
// kit.old, LICENSES.old and staged launchers, and download folders of this
// download that no update is using and that hold no KEPT.txt (update.cpp).
// One of an update cut short with the new kit in place: finishes that update
// first, and leaves the folder if the kit isn't whole.
// Called at start-up, once the folder is claimed; retries while the old
// launcher is still closing.
void clean_after_update(const Kit& kit);
// The computer went off while an update was swapping the kit: the folder has
// no kit/, and the one it had is in the update's folder beside it. Puts it
// back, or waits while another launcher is doing its update. True: there is a
// kit/ again.
bool restore_cut_off_update(const std::filesystem::path& launcher);

// The folders of earlier updates beside this download that clean_after_update leaves (KEPT.txt),
// but for one in use, over a gigabyte each; and all of them removed, when the player says so: "", or
// what is in the way. Refused while a file of the download here is missing or was cut by a power cut,
// which they may hold the only copy of; licences that never came back from one are put back first.
std::vector<std::filesystem::path> update_leftovers(const Kit& kit);
std::string remove_update_leftovers(const Kit& kit);

// Starts the installed launcher from its new installation folder with `args` (restart_arguments:
// what this one was started with); or why it couldn't.
std::expected<void, std::string> start_detached(const std::filesystem::path& exe, std::vector<std::string> args = {});

}  // namespace qilin::launcher
