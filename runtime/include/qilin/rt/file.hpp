// A complete write flushed to the disk before the file takes another's place (Mario Kart Double Dash's rt/file.hpp;
// the file is opened with qilin::open_file, path.hpp).
#pragma once
#include <cstdio>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace qilin::rt {
// What the program wrote, then what the system still holds of it: false if either can't be written out.
inline bool sync_file(std::FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}
}  // namespace qilin::rt
