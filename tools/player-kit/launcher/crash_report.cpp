// "Save crash report" (crash_report.hpp).
#include "crash_report.hpp"

#include <chrono>
#include <fstream>

#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {
namespace fs = std::filesystem;

namespace {

// An unbounded game log can fill the disk. Keep the last MiB of each log.
std::expected<void, std::string> stage_log(const fs::path& source, const fs::path& stage) {
    std::error_code ec;
    const auto status = fs::symlink_status(long_path(source), ec);
    if (ec == std::errc::no_such_file_or_directory) return {};
    if (ec) return std::unexpected("Can't check " + show(source.filename()) + ": " + ec.message());
    if (!fs::is_regular_file(status)) return {};
    std::ifstream in(long_path(source), std::ios::binary | std::ios::ate);
    if (!in) return std::unexpected("Can't read " + show(source.filename()));
    constexpr std::streamoff limit = 1 << 20;
    const std::streamoff size = in.tellg();
    if (size < 0) return std::unexpected("Can't read " + show(source.filename()));
    const std::streamoff count = size > limit ? limit : size;
    std::string tail(static_cast<std::size_t>(count), '\0');
    if (!in.seekg(size - count) || !in.read(tail.data(), count)) return std::unexpected("Can't read " + show(source.filename()));
    return write_file(long_path(stage / source.filename()), tail);
}

bool capture_timestamp(std::string_view stem) {
    if (stem.size() != 15 || stem[8] != '-') return false;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        if (i != 8 && (stem[i] < '0' || stem[i] > '9')) return false;
    }
    return true;
}

std::expected<void, std::string> stage_capture(const fs::path& captures, const fs::path& stage) {
    fs::path latest;
    std::string latest_time;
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
        const std::string stamp = show(archive ? entry.path().stem() : entry.path().filename());
        // A directory beside a TAR means the runtime did not finish packing it.
        if (!capture_timestamp(stamp) || stamp < latest_time || (stamp == latest_time && archive)) continue;
        latest = entry.path();
        latest_time = stamp;
    }
    if (ec) return std::unexpected("Can't read F9 captures: " + ec.message());
    if (latest.empty()) return {};
    if (latest.extension() == ".tar") {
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
            if (fs::is_regular_file(status) && (name == "trace.txt" || name.extension() == ".png" || name.extension() == ".pam")) {
                fs::copy_file(it->path(), target / name, ec);
                if (ec) break;
            }
        }
    }
    if (ec) return std::unexpected("Can't stage the F9 capture: " + ec.message());
    return {};
}

struct ReportStage {
    fs::path directory;
    ~ReportStage() {
        std::error_code ec;
        fs::remove_all(long_path(directory), ec);
    }
};

}  // namespace

fs::path crash_captures_folder(const Kit& kit) {
    if (kit.crash_captures.empty()) return {};
    return kit.user / from_utf8(kit.crash_captures);
}

std::expected<fs::path, std::string> save_crash_report(const Kit& kit, unsigned long exit_code) {
    const fs::path captures = crash_captures_folder(kit);
    std::error_code ec;
    const fs::path reports = fs::absolute(kit.work / "crash-reports", ec);
    if (ec) return std::unexpected("Can't find the report folder: " + ec.message());
    fs::create_directories(long_path(reports), ec);
    if (ec) return std::unexpected("Can't create the report folder: " + ec.message());
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    const std::string name = "crash-" + std::to_string(stamp);
    const fs::path stage = reports / (name + ".tmp");
    if (!fs::create_directory(long_path(stage), ec)) {
        return std::unexpected("Can't create a staging folder: " + (ec ? ec.message() : std::string("already exists")));
    }
    const ReportStage cleanup{stage};
    const fs::path contents = stage / "contents";
    fs::create_directory(long_path(contents), ec);
    if (ec) return std::unexpected("Can't create a staging folder: " + ec.message());

    const auto fingerprint = sha256_file(long_path(kit.game_exe()));
    const std::string metadata = "Game: " + kit.title + "\nBuild: " + kit.wanted() + "\nKit version: " + kit.version +
                                 "\nHost: " + release_asset_suffix() + "\nArchitecture: " + host_architecture() +
                                 "\nRunner SHA-256: " + (fingerprint ? *fingerprint : "unavailable") +
                                 "\nExit: " + describe_exit(exit_code) + "\n";
    if (const auto saved = write_file(long_path(contents / "report.txt"), metadata); !saved) return std::unexpected(saved.error());
    for (const auto& log : {kit.run_log(), kit.run_errors(), kit.build_log()}) {
        if (const auto copied = stage_log(log, contents); !copied) return std::unexpected(copied.error());
    }
    if (!captures.empty())
        if (const auto copied = stage_capture(captures, contents); !copied) return std::unexpected(copied.error());

    const fs::path temporary = stage / "report.tar.gz";
    if (const auto packed = pack_staged(temporary, contents); !packed) return std::unexpected("Can't pack the report: " + packed.error());
    const fs::path archive = reports / (name + ".tar.gz");
    fs::rename(long_path(temporary), long_path(archive), ec);
    if (ec) return std::unexpected("Can't save the report: " + ec.message());
    return archive;
}

}  // namespace qilin::launcher
