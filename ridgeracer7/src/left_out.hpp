// What the game asks for and the runtime can't do, left out: said in the log, and the game goes on. (Most of it ended the
// game, for one picture's part. A console's own chips skip what they can't make out, or do something nobody relies on.)
//
// `format` is taken as the kind of thing left out: each kind is said a few times at most, with what it was given, so that a
// draw left out sixty times a second for an hour is a few lines. Any thread.
//
// Runtime code: no std::format.
#pragma once

#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>

#include "qilin/rt/report.hpp"

// Never part of what calls it: the draws' own code stays small (the bench's race took 2% longer with it in between).
#ifdef _MSC_VER
#define RR7_APART __declspec(noinline)
#else
#define RR7_APART __attribute__((noinline))
#endif

namespace rr7 {

struct LeftOut {};  // thrown by leave_out, to whoever does the whole (a draw, a clear)

inline constexpr size_t kSaidOfAKind = 8;

// Whether it was said (not said again: a line said before, or one of a kind said often enough).
RR7_APART inline bool say_left_out(const char* format, std::va_list arguments) {
    static std::mutex mutex;
    static std::map<std::string, std::set<std::string>> said;
    char text[1024];
    std::vsnprintf(text, sizeof text, format, arguments);
    {
        const std::lock_guard lock(mutex);
        std::set<std::string>& kind = said[format];
        if (kind.size() >= kSaidOfAKind || !kind.insert(text).second) return false;
    }
    qilin::rt::log("left out: %s", text);
    return true;
}

// Left out by itself: the caller goes on without it.
QILIN_PRINTF(1, 2) RR7_APART inline bool note_left_out(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    const bool said = say_left_out(format, arguments);
    va_end(arguments);
    return said;
}

// Left out with all it is part of.
[[noreturn]] QILIN_PRINTF(1, 2) RR7_APART inline void leave_out(const char* format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    say_left_out(format, arguments);
    va_end(arguments);
    throw LeftOut{};
}

}  // namespace rr7
