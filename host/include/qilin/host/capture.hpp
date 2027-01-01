// The files of a capture for a bug report (F9 in the game): pictures as PNG
// and everything gathered into one tar archive, with nothing but the standard
// library, so a capture can't fail for want of one.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

// An RGBA8 picture as a PNG (8-bit RGB; the alpha is dropped). Each row
// filtered and the whole compressed (png_write.cpp's writer: with deflate's fixed codes a race's picture hardly shrank).
// Returns an empty result if the dimensions or source buffer are invalid, or without memory for it.
std::vector<uint8_t> png_rgb(std::span<const uint8_t> rgba, uint32_t width, uint32_t height);

// The pictures of an F9 capture as they were read back, made into PNGs by whoever writes the archive (the
// file thread) rather than by the thread that presents, where each one held the next frame up. The raw
// RGBA kept is bounded: the first picture is kept whole, and one that would take it past `raw_limit` bytes at no more than
// 1920x1080 or so (it was made into its PNG there and then: seconds at a high render resolution, the window standing still,
// and a report of hundreds of megabytes). The PNGs come in the order the pictures were added.
class CaptureFrames {
public:
    static constexpr size_t kRawLimit = size_t{96} << 20;  // four 2560x1440 pictures
    // none: not kept (not a picture png_rgb takes, or no memory); raw: kept as it is; shrunk: kept smaller, past the
    // limit; first_shrunk: the same, the first time in this capture. (The other two are the names menu.cpp has for them.)
    enum class Kept { none, raw, shrunk, first_shrunk, encoded = shrunk, first_encoded = first_shrunk };
    CaptureFrames() = default;
    explicit CaptureFrames(size_t raw_limit) : raw_limit_(raw_limit) {}
    Kept add(std::vector<uint8_t>&& rgba, uint32_t width, uint32_t height);
    size_t size() const { return frames_.size(); }
    bool empty() const { return frames_.empty(); }
    size_t raw_bytes() const { return raw_bytes_; }
    // The PNGs, made on the calling thread (each picture's memory let go as it is
    // done); a picture that runs out of memory is left out, as it was. Empties this.
    std::vector<std::vector<uint8_t>> take_pngs();
    void clear();

private:
    struct Frame {
        std::vector<uint8_t> rgba;
        uint32_t width = 0, height = 0;
    };
    std::vector<Frame> frames_;
    size_t raw_limit_ = kRawLimit, raw_bytes_ = 0;
    bool over_limit_ = false;
};

// Write and close a sibling temporary before publishing a new file. Never replace an existing entry.
bool write_new_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);

// Write and close a sibling temporary before replacing the destination file.
bool replace_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);

// Another folder that no text for others is to name, for the rest of the run: shown as `marker` ("<game folder>"). From any thread.
void hide_from_reports(const std::filesystem::path& folder, const std::string& marker);

// A text for others to read, without the names of the player's folder, of the game's data folder and of those of
// hide_from_reports (ProfileRedaction).
std::string without_folders(std::string text, const std::filesystem::path& data_folder);

// Publish the archive on successful close without replacing an existing file.
class TarWriter {
public:
    explicit TarWriter(const std::filesystem::path& file);
    ~TarWriter();
    TarWriter(const TarWriter&) = delete;
    TarWriter& operator=(const TarWriter&) = delete;

    // Paths use / and must fit ustar's 100-byte name and optional 155-byte prefix.
    void add(const std::string& name, const void* data, size_t size);
    // From now on a text's "<data folder>" is this one.
    void hide(const std::filesystem::path& data_folder) { hidden_ = data_folder; }
    // Redact profile paths before writing diagnostic text.
    void add_text(const std::string& name, std::string text);
    bool add_text_file(const std::string& name, const std::filesystem::path& file);
    // An unavailable or interrupted source is skipped when possible.
    // A failed archive write or rollback stops publication.
    bool add_file(const std::string& name, const std::filesystem::path& file);
    bool close();  // the end marker; true if everything was written
    bool ok() const { return ok_; }

private:
    bool header(const std::string& name, uint64_t size);
    bool pad(uint64_t size);
    std::filesystem::path file_;
    std::filesystem::path temporary_;
    std::filesystem::path hidden_;
    std::FILE* out_ = nullptr;
    bool ok_ = false;
};

}  // namespace qilin::host
