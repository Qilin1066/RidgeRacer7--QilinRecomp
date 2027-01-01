#pragma once
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string_view>

namespace qilin::host::cache_file {
// Unique temporary, checked write/flush/sync/close, then atomic replacement.
bool write(const std::filesystem::path& path, std::string_view bytes);
// Whether a file's sync failed with `error` (errno's) only because its file system has none (some network and FUSE mounts): what was
// written is as safe there as it gets, and no reason to call it unwritten.
bool has_no_sync(int error);
// What was written to an open file, on the disk itself: 0, or errno's number. (The stream's own buffer isn't its matter.)
int sync_file(std::FILE* file);
// The sync itself, 0 or errno's number: another in its place for the tests (nullptr: the system's).
void set_sync(int (*sync)(std::FILE*));
// Stream large reports without staging another copy in memory.
bool write_stream(const std::filesystem::path& path, const std::function<bool(std::FILE*)>& emit);
// Replace a whole journal plus the new batch; caller serializes updates.
bool append(const std::filesystem::path& path, std::string_view bytes);
}
