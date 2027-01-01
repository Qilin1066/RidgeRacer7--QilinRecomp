// PNG and tar, the little of each a capture needs (capture.hpp).
#include "qilin/host/capture.hpp"
#include "png_write.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <initializer_list>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

#include "../../tools/player-kit/launcher/profile_redaction.hpp"

namespace qilin::host {

namespace {

constexpr uint64_t kMaxTarMemberSize = (uint64_t{1} << 33) - 1;  // eleven octal digits

bool capture_destination_vacant(const std::filesystem::path& path) {
    std::error_code ec;
    // A dangling symlink still occupies the destination.
    return std::filesystem::symlink_status(path, ec).type() == std::filesystem::file_type::not_found;
}

bool valid_path(const std::filesystem::path& path) {
    return !path.empty() && path.native().find(std::filesystem::path::value_type{}) == std::filesystem::path::string_type::npos;
}
// What a run that ended while it wrote a capture left in its folder (hundreds of megabytes, hidden on most systems): gone
// once it is an hour old, so that no other running game's is touched.
void remove_old_stages(const std::filesystem::path& folder) {
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().native();
        const std::filesystem::path start(".qilin-capture-"), last(".part");
        if (!name.starts_with(start.native()) || !name.ends_with(last.native())) continue;
        std::error_code of_file;
        if (!std::filesystem::is_regular_file(it->symlink_status(of_file)) || of_file) continue;
        const auto written = std::filesystem::last_write_time(it->path(), of_file);
        if (!of_file && now - written > std::chrono::hours(1)) std::filesystem::remove(it->path(), of_file);
    }
}
std::FILE* open_staged_tar(const std::filesystem::path& file, std::filesystem::path& stage) {
    static std::atomic<uint64_t> next{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        stage = file.parent_path() /
                (".qilin-capture-" + std::to_string(tick) + "-" + std::to_string(next.fetch_add(1, std::memory_order_relaxed)) + ".part");
#if defined(_WIN32)
        auto* out = _wfopen(stage.c_str(), L"wbx");
#else
        auto* out = std::fopen(stage.c_str(), "wbx");
#endif
        if (out || errno != EEXIST) return out;
    }
    return nullptr;
}

#if defined(_WIN32)
bool publish_capture_windows(const std::filesystem::path& stage, const std::filesystem::path& destination, bool replace) {
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(stage.c_str(), destination.c_str(), flags)) return true;
        const DWORD error = GetLastError();
        if (attempt == 50 ||
            (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION))
            return false;
        const DWORD attributes = GetFileAttributesW(destination.c_str());
        const bool can_retry = attributes == INVALID_FILE_ATTRIBUTES
            ? GetLastError() == ERROR_FILE_NOT_FOUND
            : replace && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY));
        if (!can_retry) return false;
        Sleep(10);
    }
}
#endif

#if !defined(_WIN32)
bool sync_descriptor(int fd) {
    int result;
    do {
        result = fsync(fd);
    } while (result == -1 && errno == EINTR);
    return result == 0;
}
#endif

void remove_staging_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    for (int attempt = 0;; ++attempt) {
        if (DeleteFileW(path.c_str())) return;
        const DWORD error = GetLastError();
        if (attempt == 50 || (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION))
            return;
        Sleep(10);
    }
#else
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
#endif
}

bool publish_tar(const std::filesystem::path& stage, const std::filesystem::path& destination) {
#if defined(_WIN32)
    return publish_capture_windows(stage, destination, false);
#else
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned dont_replace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, destination.c_str(), dont_replace) == 0)
        return true;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return false;
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(stage.c_str(), destination.c_str(), RENAME_EXCL) == 0) return true;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) return false;
#endif
    // Older systems can publish a new name with a hard link. The caller
    // removes the staging name after publication.
    if (link(stage.c_str(), destination.c_str()) == 0) return true;
    // A file system with no hard links (exFAT, FAT: a data folder on a memory card or a USB drive) failed every
    // capture: a plain rename when the name is free (checked first; a capture's name is new each time).
    if (errno != EPERM && errno != ENOTSUP && errno != EOPNOTSUPP && errno != EXDEV) return false;
    struct stat there{};
    if (lstat(destination.c_str(), &there) == 0 || errno != ENOENT) return false;
    return rename(stage.c_str(), destination.c_str()) == 0;
#endif
}
#if !defined(_WIN32)
void sync_capture_parent(const std::filesystem::path& published) {
    // Persist the directory entry after handing off the staged file.
    // Some filesystems cannot sync directories. Publication still succeeded.
    const int dir = open(published.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        (void)sync_descriptor(dir);
        ::close(dir);
    }
}
#endif

bool sync_capture(std::FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    const int fd = fileno(file);
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    int result;
    do {
        result = fcntl(fd, F_FULLFSYNC);
    } while (result == -1 && errno == EINTR);
    if (result == 0) return true;
#endif
    return sync_descriptor(fd);
#endif
}
}  // namespace

std::vector<uint8_t> png_rgb(std::span<const uint8_t> rgba, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || size_t{width} * height * 4 != rgba.size()) return {};
    try {
        return png_file(rgba.data(), width, height, false, true);  // (the colours are sRGB's, the swapchain's: said)
    } catch (const std::bad_alloc&) {
        return {};  // (the screenshot's job ended there without a word: now the caller says that it couldn't be written)
    }
}

static bool write_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit, bool replace) {
    if (!valid_path(file) || !emit) return false;
    std::error_code ec;
    auto destination = std::filesystem::absolute(file, ec);
    if (ec) return false;
    if (replace) {
        auto status = std::filesystem::symlink_status(destination, ec);
        if (std::filesystem::is_symlink(status)) {
            destination = std::filesystem::canonical(destination, ec);
            if (ec) return false;
            status = std::filesystem::status(destination, ec);
        }
        if (!std::filesystem::is_regular_file(status) && status.type() != std::filesystem::file_type::not_found) return false;
    } else if (!capture_destination_vacant(destination)) {
        return false;
    }
    std::filesystem::path stage;
    std::FILE* out = open_staged_tar(destination, stage);
    if (!out) return false;
    bool ok;
    try {
        ok = emit(out) && !std::ferror(out) && sync_capture(out);
    } catch (...) {
        std::fclose(out);
        remove_staging_file(stage);
        throw;
    }
    ok = std::fclose(out) == 0 && ok;
    if (ok && replace) {
#if defined(_WIN32)
        ok = publish_capture_windows(stage, destination, true);
#else
        std::filesystem::rename(stage, destination, ec);
        ok = !ec;
#endif
    } else if (ok) {
        ok = publish_tar(stage, destination);
    }
    remove_staging_file(stage);
#if !defined(_WIN32)
    if (ok) sync_capture_parent(destination);
#endif
    return ok;
}

bool write_new_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit) {
    return write_capture(file, emit, false);
}

bool replace_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit) {
    return write_capture(file, emit, true);
}

TarWriter::TarWriter(const std::filesystem::path& file) {
    if (!valid_path(file)) return;
    std::error_code ec;
    file_ = std::filesystem::absolute(file, ec);
    if (ec || !capture_destination_vacant(file_)) return;
    remove_old_stages(file_.parent_path());
    out_ = open_staged_tar(file_, temporary_);
    ok_ = out_ != nullptr;
}

TarWriter::~TarWriter() {
    if (!out_) return;
    std::fclose(out_);
    remove_staging_file(temporary_);
}

bool TarWriter::header(const std::string& name, uint64_t size) {
    constexpr std::size_t name_bytes = 100, prefix_bytes = 155;
    if (name.empty() || name.size() > prefix_bytes + 1 + name_bytes || size > kMaxTarMemberSize) return false;
    for (const unsigned char c : name)
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return false;
    std::string_view components(name);
    for (;;) {
        const auto slash = components.find('/');
        const auto component = components.substr(0, slash);
        if (component.empty() || component == "." || component == "..") return false;
        if (slash == components.npos) break;
        components.remove_prefix(slash + 1);
    }
    char h[512] = {};
    std::string_view member(name);
    if (member.size() > name_bytes) {
        const auto split = member.rfind('/', prefix_bytes);
        if (split == member.npos || member.size() - split - 1 > name_bytes) return false;
        std::memcpy(h + 345, member.data(), split);
        member.remove_prefix(split + 1);
    }
    std::memcpy(h, member.data(), member.size());
    std::snprintf(h + 100, 8, "%07o", 0644u);
    std::snprintf(h + 108, 8, "%07o", 0u);
    std::snprintf(h + 116, 8, "%07o", 0u);
    std::snprintf(h + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    const auto utc = std::time(nullptr);
    const auto stamp = utc > 0 ? std::min(static_cast<uint64_t>(utc), kMaxTarMemberSize) : 0;
    std::snprintf(h + 136, 12, "%011llo", static_cast<unsigned long long>(stamp));
    std::memset(h + 148, 0x20, 8);  // the checksum's own field counts as spaces
    h[156] = 0x30;                  // "0": a file
    std::memcpy(h + 257, "ustar", 6);
    h[263] = h[264] = 0x30;
    unsigned sum = 0;
    for (const char c : h) sum += static_cast<unsigned char>(c);
    std::snprintf(h + 148, 7, "%06o", sum);
    h[155] = 0x20;
    return std::fwrite(h, 1, sizeof h, out_) == sizeof h;
}

bool TarWriter::pad(uint64_t size) {
    static const char zeros[512] = {};
    const size_t bytes = static_cast<size_t>((512 - size % 512) % 512);
    return bytes == 0 || std::fwrite(zeros, 1, bytes, out_) == bytes;
}

void TarWriter::add(const std::string& name, const void* data, size_t size) {
    if (!out_) return;
    ok_ = ok_ && (!size || data) && header(name, size) && (!size || std::fwrite(data, 1, size, out_) == size) && pad(size);
}

namespace {
std::mutex g_hidden_mutex;
std::vector<std::pair<std::filesystem::path, std::string>> g_hidden;  // (hide_from_reports)

qilin::ProfileRedaction report_privacy(const std::filesystem::path& data_folder) {
    qilin::ProfileRedaction privacy;
    privacy.also(data_folder, "<data folder>");
    const std::lock_guard hold(g_hidden_mutex);
    for (const auto& [folder, marker] : g_hidden) privacy.also(folder, marker);
    return privacy;
}
}  // namespace

void hide_from_reports(const std::filesystem::path& folder, const std::string& marker) {
    std::error_code error;
    std::filesystem::path whole = folder.empty() ? folder : std::filesystem::absolute(folder, error);
    if (error || whole.empty()) return;
    const std::lock_guard hold(g_hidden_mutex);
    g_hidden.emplace_back(std::move(whole), marker);
}

std::string without_folders(std::string text, const std::filesystem::path& data_folder) {
    report_privacy(data_folder).redact(text);
    return text;
}

void TarWriter::add_text(const std::string& name, std::string text) {
    text = without_folders(std::move(text), hidden_);
    add(name, text.data(), text.size());
}

bool TarWriter::add_text_file(const std::string& name, const std::filesystem::path& file) {
    const qilin::ProfileRedaction privacy = report_privacy(hidden_);
    if (!privacy.active()) return add_file(name, file);
    if (!out_ || !ok_ || !valid_path(file)) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(in.tellg());
    if (size < 0) return false;
    constexpr std::streamoff limit = 16 << 20;
    const auto count = std::min(size, limit + static_cast<std::streamoff>(privacy.lookbehind()));
    std::string tail(static_cast<std::size_t>(count), '\0');
    if (!in.seekg(size - count) || !in.read(tail.data(), count)) return false;
    privacy.redact(tail);
    if (tail.size() > static_cast<std::size_t>(limit)) tail.erase(0, tail.size() - static_cast<std::size_t>(limit));
    add(name, tail.data(), tail.size());
    return ok_;
}

bool TarWriter::add_file(const std::string& name, const std::filesystem::path& file) {
    if (!valid_path(file)) return false;
    if (!out_ || !ok_) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    if (length < 0) return false;
    const auto size = static_cast<uint64_t>(length);
    // An optional log that cannot fit in ustar must not invalidate the capture.
    if (size > kMaxTarMemberSize || !in.seekg(0)) return false;
#if defined(_WIN32)
    const auto member_start = _ftelli64(out_);
#else
    const auto member_start = ftello(out_);
#endif
    if (member_start < 0 || !header(name, size)) return ok_ = false;
    char block[65536];
    for (uint64_t remaining = size; remaining;) {
        const size_t bytes = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof block));
        if (!in.read(block, static_cast<std::streamsize>(bytes))) {
            // The optional source changed or became unreadable after its
            // header was written. Discard the whole member, including any
            // blocks already copied. An output error still fails the archive.
            ok_ = std::fflush(out_) == 0;
#if defined(_WIN32)
            ok_ = ok_ && _chsize_s(_fileno(out_), member_start) == 0 &&
                  _fseeki64(out_, member_start, SEEK_SET) == 0;
#else
            ok_ = ok_ && ftruncate(fileno(out_), member_start) == 0 &&
                  fseeko(out_, member_start, SEEK_SET) == 0;
#endif
            return false;
        }
        if (std::fwrite(block, 1, bytes, out_) != bytes) return ok_ = false;
        remaining -= bytes;
    }
    return ok_ = pad(size);
}

bool TarWriter::close() {
    if (!out_) return ok_;
    static const char zeros[1024] = {};
    ok_ = ok_ && std::fwrite(zeros, 1, sizeof zeros, out_) == sizeof zeros;
    ok_ = ok_ && sync_capture(out_);
    ok_ = std::fclose(out_) == 0 && ok_;
    out_ = nullptr;
    ok_ = ok_ && publish_tar(temporary_, file_);
    remove_staging_file(temporary_);
#if !defined(_WIN32)
    if (ok_) sync_capture_parent(file_);
#endif
    return ok_;
}

namespace {
// Each pixel the mean of `by` x `by`; the edges that don't fill one left out.
std::vector<uint8_t> shrunk_by(std::span<const uint8_t> rgba, uint32_t width, uint32_t height, uint32_t by) {
    const uint32_t w = width / by, h = height / by, parts = by * by;
    std::vector<uint8_t> out(size_t{w} * h * 4);
    std::vector<uint32_t> sums(size_t{w} * 4);
    for (uint32_t y = 0; y < h; ++y) {
        std::fill(sums.begin(), sums.end(), parts / 2);
        for (uint32_t k = 0; k < by; ++k) {
            const uint8_t* from = rgba.data() + (size_t{y} * by + k) * width * 4;
            for (size_t x = 0; x < w; ++x)
                for (uint32_t i = 0; i < by; ++i, from += 4)
                    for (size_t c = 0; c < 4; ++c) sums[4 * x + c] += from[c];
        }
        uint8_t* const to = out.data() + size_t{y} * w * 4;
        for (size_t i = 0; i < sums.size(); ++i) to[i] = static_cast<uint8_t>(sums[i] / parts);
    }
    return out;
}
}  // namespace

CaptureFrames::Kept CaptureFrames::add(std::vector<uint8_t>&& rgba, uint32_t width, uint32_t height) {
    // (What png_rgb refuses is refused here, so a picture kept raw is never one left out later.)
    if (width == 0 || height == 0 || width > 16384 || height > 16384 || size_t{width} * height * 4 != rgba.size()) return Kept::none;
    try {
        Frame frame;
        frame.width = width, frame.height = height;
        Kept kept = Kept::raw;
        // (The first is kept whole, however large.)
        if (const uint32_t by = frames_.empty() || raw_bytes_ + rgba.size() <= raw_limit_ ? 1 : std::max({2u, (width + 1919) / 1920, (height + 1079) / 1080});
            by > 1 && width >= by && height >= by) {
            frame.rgba = shrunk_by(rgba, width, height, by);
            frame.width = width / by, frame.height = height / by;
            kept = over_limit_ ? Kept::shrunk : Kept::first_shrunk;
            over_limit_ = true;
        } else {
            frame.rgba = std::move(rgba);
        }
        const size_t raw = frame.rgba.size();
        frames_.push_back(std::move(frame));
        raw_bytes_ += raw;
        return kept;
    } catch (const std::bad_alloc&) {
        return Kept::none;
    }
}

std::vector<std::vector<uint8_t>> CaptureFrames::take_pngs() {
    std::vector<std::vector<uint8_t>> pngs;
    for (Frame& frame : frames_) {
        std::vector<uint8_t> png = png_rgb(frame.rgba, frame.width, frame.height);
        std::vector<uint8_t>().swap(frame.rgba);
        if (png.empty()) continue;
        try {
            pngs.push_back(std::move(png));
        } catch (const std::bad_alloc&) {
        }
    }
    clear();
    return pngs;
}

void CaptureFrames::clear() {
    frames_.clear();
    raw_bytes_ = 0;
    over_limit_ = false;
}

}  // namespace qilin::host
