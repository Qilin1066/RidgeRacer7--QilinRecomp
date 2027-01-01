// "Save crash report" (crash_report.hpp).
#include "crash_report.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <compare>
#include <cstdint>
#include <optional>
#include <vector>
#include <ctime>
#include <fstream>

#include "kit_text.hpp"
#include "own_crash.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "profile_redaction.hpp"

#ifndef QILIN_LAUNCHER_VERSION
#define QILIN_LAUNCHER_VERSION "unknown"
#endif

namespace qilin::launcher {
namespace fs = std::filesystem;

namespace {

// A log's start names the system, the graphics card, its driver and the settings: after a long session
// only the end was kept, which has none of them.
constexpr std::streamoff kLogHead = 128 << 10;

// Keep the last MiB of each launcher log (its first `head` bytes beside, less of the end). Captures allow longer excerpts.
std::expected<void, std::string> stage_log(const fs::path& source, const fs::path& stage,
                                           const ProfileRedaction& privacy, std::streamoff limit = 1 << 20, std::streamoff head = 0) {
    std::error_code ec;
    const auto status = fs::symlink_status(long_path(source), ec);
    if (ec == std::errc::no_such_file_or_directory) return {};
    if (ec) return std::unexpected("Can't check " + show(source.filename()) + ": " + ec.message());
    if (!fs::is_regular_file(status)) return {};
    const auto text = log_excerpt(source, privacy, limit, head);
    if (!text) return std::unexpected(text.error());
    return write_file(long_path(stage / source.filename()), *text);
}

bool capture_timestamp(std::string_view stem) {
    if (stem.size() != 15 || stem[8] != '-') return false;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        if (i != 8 && (stem[i] < '0' || stem[i] > '9')) return false;
    }
    const auto number = [&](std::size_t offset, std::size_t count) {
        int value = 0;
        while (count-- > 0) value = value * 10 + (stem[offset++] - '0');
        return value;
    };
    const auto year = std::chrono::year(number(0, 4));
    const auto month = std::chrono::month(static_cast<unsigned>(number(4, 2)));
    const auto day = std::chrono::day(static_cast<unsigned>(number(6, 2)));
    return (year / month / day).ok() && year != std::chrono::year(0) &&
           number(9, 2) < 24 && number(11, 2) < 60 && number(13, 2) < 60;
}

// A capture's place in time: its second, then the host's tick and serial after it
// (capture-<date>-<time>-<process>-<tick>-<serial>), as numbers: as text, a tick of
// "999" came after one of "1000" in the same second. The process doesn't order them.
struct CaptureOrder {
    std::string second;
    std::uint64_t tick = 0, serial = 0;
    auto operator<=>(const CaptureOrder&) const = default;
};

CaptureOrder capture_order(std::string_view stamp) {
    CaptureOrder order{std::string(stamp.substr(0, 15))};
    std::vector<std::uint64_t> fields;
    for (std::string_view rest = stamp.size() > 16 ? stamp.substr(16) : std::string_view(); !rest.empty();) {
        const std::size_t dash = std::min(rest.find('-'), rest.size());
        std::uint64_t value = 0;
        for (const char c : rest.substr(0, dash)) value = c >= '0' && c <= '9' && value < UINT64_MAX / 10 ? value * 10 + std::uint64_t(c - '0') : value;
        fields.push_back(value);
        rest.remove_prefix(std::min(dash + 1, rest.size()));
    }
    if (fields.size() == 3) {
        order.tick = fields[1];
        order.serial = fields[2];
    }
    return order;
}

bool capture_piece(const fs::path& name) {
    return name == "trace.txt" || name.extension() == ".png" || name.extension() == ".pam";
}

// Captures made by older runners can contain unredacted copies of the run logs.
std::expected<void, std::string> stage_capture_archive(const fs::path& archive, const fs::path& target,
                                                       const ProfileRedaction& privacy) {
    const fs::path scratch = target.parent_path().parent_path();
    const fs::path source = scratch / "original.tar";
    const fs::path unpacked = scratch / "capture-original";
    const fs::path redacted = scratch / "capture-redacted";
    const fs::path packed = scratch / "capture.tar";
    std::error_code ec;
    fs::copy_file(archive, long_path(source), ec);
    if (!ec) fs::create_directory(long_path(unpacked), ec);
    if (!ec) fs::create_directory(long_path(redacted), ec);
    if (ec) return std::unexpected(ec.message());
    if (const auto result = unpack(source, unpacked, scratch / "capture-unpack.log"); !result) return result;
    const fs::path root = long_path(unpacked);
    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator it(root, ec); !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) break;
        if (!fs::is_regular_file(status)) continue;
        const fs::path relative = it->path().lexically_relative(root);
        const auto extension = relative.extension();
        const bool text = extension == ".txt" || extension == ".log" || extension == ".ini";
        if (!text && !capture_piece(relative.filename())) continue;
        const fs::path destination = redacted / relative;
        fs::create_directories(long_path(destination.parent_path()), ec);
        if (ec) break;
        if (text) {
            if (const auto result = stage_log(it->path(), destination.parent_path(), privacy, 16 << 20); !result)
                return std::unexpected(result.error());
        } else {
            fs::copy_file(it->path(), long_path(destination), ec);
        }
        if (ec) break;
    }
    if (ec) return std::unexpected(ec.message());
    if (const auto result = pack_staged(packed, redacted); !result) return result;
    fs::rename(long_path(packed), long_path(target), ec);
    if (ec) return std::unexpected(ec.message());
    return {};
}

std::expected<void, std::string> stage_capture(const fs::path& captures, const fs::path& stage,
                                               const ProfileRedaction& privacy) {
    fs::path latest;
    std::optional<CaptureOrder> latest_time;
    std::error_code ec;
    const auto root = fs::symlink_status(long_path(captures), ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::is_directory(root))) return {};
    if (ec) return std::unexpected("Can't check F9 captures: " + ec.message());
    const fs::directory_iterator end;
    for (fs::directory_iterator it(long_path(captures), ec); !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        const auto status = entry.symlink_status(ec);
        if (ec) break;
        const bool archive = fs::is_regular_file(status) && entry.path().extension() == ".tar";
        if (!archive && !fs::is_directory(status)) continue;
        std::string stamp = show(archive ? entry.path().stem() : entry.path().filename());
        if (stamp.starts_with("capture-")) stamp.erase(0, 8);
        // A directory beside a TAR means the runtime did not finish packing it.
        // The host's names go on after the time (capture-<date>-<time>-<process>-<tick>-<serial>,
        // host/src/capture.cpp): only the time is checked, so those count too (none did).
        const bool timed = capture_timestamp(std::string_view(stamp).substr(0, 15)) && (stamp.size() == 15 || stamp[15] == '-');
        if (!timed) continue;
        const CaptureOrder order = capture_order(stamp);
        if (latest_time && (order < *latest_time || (order == *latest_time && archive))) continue;
        std::error_code item_error;
        if (archive) {
            const auto size = entry.file_size(item_error);
            if (item_error || size == 0) continue;
        } else {
            bool has_capture = false;
            for (auto part = fs::directory_iterator(entry.path(), item_error); !item_error && part != end; part.increment(item_error)) {
                if (capture_piece(part->path().filename()) && fs::is_regular_file(part->symlink_status(item_error))) {
                    has_capture = true;
                    break;
                }
            }
            if (!has_capture) continue;
        }
        latest = entry.path();
        latest_time = order;
    }
    if (ec) return std::unexpected("Can't read F9 captures: " + ec.message());
    if (latest.empty()) return {};
    if (latest.extension() == ".tar") {
        if (privacy.active()) return stage_capture_archive(latest, stage / latest.filename(), privacy);
        fs::copy_file(latest, long_path(stage / latest.filename()), ec);
    } else {
        // A crash can stop F9 before the renderer packs its trace and frames.
        const fs::path target = long_path(stage / latest.filename());
        fs::create_directory(target, ec);
        if (ec) return std::unexpected("Can't stage the F9 capture: " + ec.message());
        for (fs::directory_iterator it(latest, ec); !ec && it != end; it.increment(ec)) {
            const fs::path name = it->path().filename();
            const auto status = it->symlink_status(ec);
            if (ec) break;
            if (fs::is_regular_file(status) && capture_piece(name)) {
                if (privacy.active() && name == "trace.txt") {
                    if (const auto result = stage_log(it->path(), target, privacy, 16 << 20); !result) return result;
                } else {
                    fs::copy_file(it->path(), target / name, ec);
                }
                if (ec) break;
            }
        }
    }
    if (ec) return std::unexpected("Can't stage the F9 capture: " + ec.message());
    return {};
}

// The folders a log names a PS3's dev_hdd0 or dev_flash in: the player's RPCS3, wherever it is.
void add_console_folders(const fs::path& log, std::vector<std::pair<fs::path, std::string>>& folders) {
    std::ifstream in(long_path(log), std::ios::binary | std::ios::ate);
    const std::streamoff size = in ? std::streamoff(in.tellg()) : 0;
    // (What a report keeps of it: its start and its end.)
    constexpr std::streamoff kPart = 2 << 20;
    for (std::streamoff from = 0;; from = std::max(kPart, size - kPart)) {
        std::string text(static_cast<std::size_t>(std::clamp<std::streamoff>(size - from, 0, kPart)), '\0');
        if (!in || text.empty() || !in.seekg(from) || !in.read(text.data(), std::streamoff(text.size()))) return;
        for (const std::string_view name : {std::string_view("dev_hdd0"), std::string_view("dev_flash")}) {
            for (std::size_t at = text.find(name); at != std::string::npos && folders.size() < 64; at = text.find(name, at + name.size())) {
                if (at < 2 || (text[at - 1] != '/' && text[at - 1] != '\\') || text[at - 2] == ' ') continue;
                const std::size_t line = text.rfind('\n', at) + 1;
                const std::string_view before = std::string_view(text).substr(line, at - 1 - line);
                std::size_t start = std::string_view::npos;
#if defined(_WIN32)
                for (std::size_t i = 0; i + 2 < before.size(); ++i)
                    if ((before[i + 1] == ':' && (before[i + 2] == '/' || before[i + 2] == '\\')) || (before.substr(i, 2) == "\\\\" && (i == 0 || before[i - 1] == ' '))) start = i;
#else
                for (std::size_t i = 0; i < before.size() && start == std::string_view::npos; ++i)
                    if (before[i] == '/' && (i == 0 || std::string_view(" \t\"'(=").contains(before[i - 1]))) start = i;
#endif
                if (start == std::string_view::npos) continue;
                const std::pair<fs::path, std::string> found{from_utf8(before.substr(start)), "<RPCS3 folder>"};
                if (std::ranges::find(folders, found) == folders.end()) folders.push_back(found);
            }
        }
        if (from || std::streamoff(text.size()) >= size) return;
    }
}

// A report goes to others: besides the home folder, the folders whose place is the player's own affair, as F9's captures have them
// (host/src/capture.cpp, report_privacy): the data folder, the game's, the one for big files, the download's, and the RPCS3 one.
ProfileRedaction report_privacy(const Kit& kit, const std::vector<fs::path>& logs) {
    std::vector<std::pair<fs::path, std::string>> folders{{kit.user, "<data folder>"}};
    std::error_code ec;
    if (const auto disc = read_remembered_disc(kit)) folders.emplace_back(fs::is_directory(long_path(*disc), ec) || !disc->has_extension() ? *disc : disc->parent_path(), "<game folder>");
    if (!kit.files.empty()) folders.emplace_back(kit.files, "<files folder>");
    folders.emplace_back(kit.top, "<download folder>");
    for (const fs::path& log : logs) add_console_folders(log, folders);
    // (One in another by its own name: the longer ones first.)
    std::ranges::stable_sort(folders, std::ranges::greater(), [](const auto& each) { return each.first.native().size(); });
    ProfileRedaction privacy;
    for (const auto& [folder, marker] : folders) privacy.also(folder, marker);
    return privacy;
}

struct ReportStage {
    fs::path directory;
    ~ReportStage() {
        std::error_code ec;
        remove_tree(directory, ec);
    }
};

}  // namespace

fs::path crash_captures_folder(const Kit& kit) {
    if (kit.crash_captures.empty()) return {};
    return kit.user / from_utf8(kit.crash_captures);
}

std::expected<std::string, std::string> log_excerpt(const fs::path& source, const ProfileRedaction& privacy, std::streamoff limit, std::streamoff head) {
    std::ifstream in(long_path(source), std::ios::binary | std::ios::ate);
    if (!in) return std::unexpected("Can't read " + show(source.filename()));
    const std::streamoff size = in.tellg();
    if (size < 0) return std::unexpected("Can't read " + show(source.filename()));
    const auto behind = static_cast<std::streamoff>(privacy.lookbehind());
    std::string start_of_log;
    if (head > 0 && size > limit && size >= head + behind) {
        start_of_log.resize(static_cast<std::size_t>(head + behind));
        if (!in.seekg(0) || !in.read(start_of_log.data(), head + behind)) return std::unexpected("Can't read " + show(source.filename()));
        privacy.redact(start_of_log);
        // (Without its last bytes, where a name may have been cut in two; then to the end of a line.)
        start_of_log.resize(std::min(start_of_log.size() - std::min(start_of_log.size(), static_cast<std::size_t>(behind)), static_cast<std::size_t>(head)));
        if (const auto line = start_of_log.rfind('\n'); line != std::string::npos) start_of_log.resize(line + 1);
        else start_of_log += '\n';
        limit -= head;
        start_of_log += "[... about " + std::to_string((size - limit - static_cast<std::streamoff>(start_of_log.size())) >> 10) + " KB left out here ...]\n";
    }
    const std::streamoff count = std::min(size, limit + behind);
    std::string tail(static_cast<std::size_t>(count), '\0');
    if (!in.seekg(size - count) || !in.read(tail.data(), count)) return std::unexpected("Can't read " + show(source.filename()));
    privacy.redact(tail);
    if (count < size) {
        // The first bytes may be the end of a name cut in two, which isn't recognised. They always go, however much
        // shorter the names taken out after them made the text; then to the start of a line.
        std::size_t start = std::min(tail.size(), static_cast<std::size_t>(behind));
        // (Only a line that ends soon, and isn't most of what is left: a progress line drawn over and over, with \r, is one of
        // a megabyte, though a few KB once the names in it are a "~".)
        if (const auto line = tail.find('\n', start); line != std::string::npos && line - start <= std::min<std::size_t>(4096, tail.size() / 4) && line + 1 < tail.size()) start = line + 1;
        // (One line without an end: not from the middle of a character, as some readers then take the whole file for another encoding.)
        else
            for (int more = 0; more < 3 && start < tail.size() && (static_cast<unsigned char>(tail[start]) & 0xC0) == 0x80; ++more) ++start;
        tail.erase(0, start);
    }
    return start_of_log + tail;
}

std::expected<fs::path, std::string> save_crash_report(const Kit& kit, std::optional<unsigned long> exit_code, std::string_view about,
                                                       const fs::path& updates) {
    const fs::path captures = crash_captures_folder(kit);
    std::error_code ec;
    const fs::path reports = fs::absolute(kit.work / "crash-reports", ec);
    if (ec) return std::unexpected("Can't find the report folder: " + ec.message());
    fs::create_directories(long_path(reports), ec);
    if (ec) return std::unexpected("Can't create the report folder: " + ec.message());
    // crash-<YYYYMMDD-HHMMSS> (report-... where the game hasn't just stopped) in local time, as the game names its captures (a
    // name the player can read and sort), and -2, -3... for another in the same second.
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    const bool have_time = localtime_s(&local, &now) == 0;
#else
    const bool have_time = localtime_r(&now, &local) != nullptr;
#endif
    char when[32] = "unknown-time";
    if (have_time) std::strftime(when, sizeof when, "%Y%m%d-%H%M%S", &local);
    // Private staging is independent of the final name. A reporter can
    // finish packing while another one publishes and removes its staging.
    static std::atomic<unsigned> serial{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path stage;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto candidate = reports / (".qilin-report-" + std::to_string(tick) + "-" +
                                          std::to_string(serial.fetch_add(1, std::memory_order_relaxed)) + ".tmp");
        if (fs::create_directory(long_path(candidate), ec)) {
            stage = candidate;
            break;
        }
        if (ec && ec != std::errc::file_exists) return std::unexpected("Can't create a staging folder: " + ec.message());
    }
    if (stage.empty()) return std::unexpected("Can't reserve a staging folder for the report.");
    const ReportStage cleanup{stage};
    const fs::path contents = stage / "contents";
    fs::create_directory(long_path(contents), ec);
    if (ec) return std::unexpected("Can't create a staging folder: " + ec.message());

    const auto fingerprint = sha256_file(long_path(kit.game_exe()));
    std::string metadata = "Game: " + kit.title + "\nBuild: " + kit.wanted() + "\nKit version: " + kit.version +
                                 "\nLauncher: " QILIN_LAUNCHER_VERSION "\nHost: " + release_asset_suffix() +
                                 // The system's own version: a crash that only one Windows build or
                                 // one distribution's drivers show is found by it.
                                 "\nSystem: " + system_description() + "\nArchitecture: " + host_architecture() +
                                 "\nRunner SHA-256: " + (fingerprint ? *fingerprint : "unavailable") +
                                 "\nExit: " + (exit_code ? describe_exit(*exit_code) : std::string("none: saved without the game having just stopped")) + "\n";
    metadata += about;
    std::vector<fs::path> logs{kit.run_log(), kit.run_errors(), kit.build_log()};
    // The logs kept of the last run and the last build that failed: a start since then has written over the others.
    for (const auto& [name, newest] : {std::pair{"run-failed.log", kit.run_log()}, std::pair{"run-errors-failed.log", kit.run_errors()},
                                       std::pair{"build-failed.log", kit.build_log()}}) {
        const fs::path kept = kit.work / name;
        const auto digest = sha256_file(kept);
        if (digest && digest == sha256_file(newest)) continue;  // (the same one)
        logs.push_back(kept);
    }
    // And the launcher's own: its updates, what it couldn't tidy, its crash.
    const fs::path& updated = updates.empty() ? kit.user : updates;
    for (const fs::path& own : {updated / "update.log", updated / "update-cleanup.log", kit.shared_user() / "tidy.log", kit.shared_user() / kOwnCrashReport})
        logs.push_back(own);
    const ProfileRedaction privacy = report_privacy(kit, logs);
    for (const auto& log : logs) {
        if (const auto copied = stage_log(log, contents, privacy, 1 << 20, kLogHead); !copied)
            metadata += "Log unavailable: " + copied.error() + "\n";
    }
    if (!captures.empty()) {
        if (const auto copied = stage_capture(captures, contents, privacy); !copied)
            metadata += "Capture incomplete: " + copied.error() + "\n";
    }
    privacy.redact(metadata);
    if (const auto saved = write_file(long_path(contents / "report.txt"), metadata); !saved) return std::unexpected(saved.error());

    const fs::path temporary = stage / "report.tar.gz";
    if (const auto packed = pack_staged(temporary, contents); !packed) return std::unexpected("Can't pack the report: " + packed.error());
    for (int n = 1; n <= 100; ++n) {
        const auto name = (exit_code ? "crash-" : "report-") + std::string(when) + (n > 1 ? "-" + std::to_string(n) : std::string());
        const fs::path archive = reports / (name + ".tar.gz");
        const auto published = publish_new_file(long_path(temporary), long_path(archive));
        if (!published) return std::unexpected("Can't save the report: " + published.error());
        if (*published) return archive;
    }
    return std::unexpected("Can't reserve a name for another report from this second.");
}

}  // namespace qilin::launcher
