// The files of a capture for a bug report (F9 in the game): pictures as PNG
// and everything gathered into one tar archive, with nothing but the standard
// library, so a capture can't fail for want of one.
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace qilin::host {

// An RGBA8 picture as a PNG (8-bit RGB; the alpha is dropped). Stored, not
// compressed: a capture is a few frames, and the archive is what gets sent.
// Returns an empty result if the input is invalid or memory for the PNG is unavailable.
std::vector<uint8_t> png_rgb(std::span<const uint8_t> rgba, uint32_t width, uint32_t height);

// A unique basename for a capture, including a human-readable local timestamp.
std::string capture_archive_name();

// A tar archive (ustar), written file by file. Only close() publishes a completed
// archive, and it refuses to overwrite an existing archive. Closing ends all
// additions and preserves the result for any subsequent calls to close().
// Write and close a sibling temporary before publishing a new file. Never replace an existing entry.
bool write_new_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);

// Write and close a sibling temporary before replacing the destination file.
bool replace_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit);

class TarWriter {
public:
    explicit TarWriter(const std::filesystem::path& file);
    ~TarWriter();
    TarWriter(const TarWriter&) = delete;
    TarWriter& operator=(const TarWriter&) = delete;

    // Paths use / and must fit ustar's 100-byte name and optional 155-byte prefix.
    void add(const std::string& name, const void* data, size_t size);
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
    std::FILE* out_ = nullptr;
    bool ok_ = false;
};

}  // namespace qilin::host
