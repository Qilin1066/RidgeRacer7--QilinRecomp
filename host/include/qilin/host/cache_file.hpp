#pragma once
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string_view>

namespace qilin::host::cache_file {
// Unique temporary, checked write/flush/sync/close, then atomic replacement.
bool write(const std::filesystem::path& path, std::string_view bytes);
// Stream large reports without staging another copy in memory.
bool write_stream(const std::filesystem::path& path, const std::function<bool(std::FILE*)>& emit);
// Replace a whole journal plus the new batch; caller serializes updates.
bool append(const std::filesystem::path& path, std::string_view bytes);
}
