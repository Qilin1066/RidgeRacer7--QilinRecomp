#pragma once

#include "qilin/host/settings_storage.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#if defined(_WIN32)
#include <process.h>
#endif

namespace qilin::settings_io {

// A sibling temporary opened exclusively keeps simultaneous saves separate.
template <class Rename>
bool write_settings(const std::filesystem::path& path, std::string_view bytes, Rename rename) {
    namespace fs = std::filesystem;
    if (path.empty() || path.native().find(fs::path::value_type{}) != fs::path::string_type::npos) return false;
    std::error_code ec;
    const auto file = fs::absolute(path, ec);
    if (ec) return false;
#if defined(_WIN32)
    const auto process = _getpid();
#else
    const auto process = getpid();
#endif
    static std::atomic<uint64_t> sequence{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    std::FILE* out = nullptr;
    fs::path temporary;
    for (unsigned i = 0; i < 32 && !out; ++i) {
        temporary = file.parent_path() / (".qilin-settings-" + std::to_string(process) + "-" +
                    std::to_string(tick) + "-" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
        out = open_new_file(temporary);
        if (!out && errno != EEXIST) return false;
    }
    if (!out) return false;
    if (write_synced(out, bytes)) {
        rename(temporary, file, ec);
        if (!ec) return true;
    }
    fs::remove(temporary, ec);
    return false;
}

}  // namespace qilin::settings_io
