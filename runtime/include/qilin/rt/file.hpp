// A complete write flushed to the disk before the file takes another's place (Mario Kart Double Dash's rt/file.hpp;
// the file is opened with qilin::open_file, path.hpp).
#pragma once
#include <cstdio>
#if defined(_WIN32)
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace qilin::rt {
// What the program wrote, then what the system still holds of it: false if either can't be written out.
inline bool sync_file(std::FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    const int fd = fileno(file);
    // macOS and iOS: their fsync only hands the data to the drive, whose own cache a power cut still empties; F_FULLFSYNC has
    // the drive write it out. A file system that doesn't take it (some network and FAT ones) gets the fsync.
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    int full;
    do full = fcntl(fd, F_FULLFSYNC);
    while (full == -1 && errno == EINTR);
    if (full == 0) return true;
#endif
    int result;
    do result = fsync(fd);
    while (result == -1 && errno == EINTR);  // (a signal meanwhile isn't a failed write)
    return result == 0;
#endif
}
}  // namespace qilin::rt
