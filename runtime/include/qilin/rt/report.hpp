// Where the runtime's messages go, and how it stops.
//
// Everything goes to stderr and, once a log file is set, to it too: on
// Windows the game's console closes with it, so the file is what is left to
// read. `fatal` is how the runtime fails loudly: one message saying what
// was asked of it that it can't do, and the process ends with exit code 70.
//
// Runtime code: no std::format here (printf-style, checked by the compiler
// where it can).
#pragma once

#include <cstdio>

#if defined(__GNUC__) || defined(__clang__)
#define QILIN_PRINTF(format_index, first_argument) __attribute__((format(printf, format_index, first_argument)))
#else
#define QILIN_PRINTF(format_index, first_argument)
#endif

namespace qilin::rt {

// Which build this is: "<title> QilinRecomp <version> (<system> <processor>)", e.g. "Ridge Racer 7 QilinRecomp 0.16.4
// (Windows x86-64)", the system and processor those this file was compiled for. Said at once (the first line, before
// anything else is logged), again at the top of a log file set after it, and before every report of a stop (fatal's, and
// the fault reporter's through build_line), so that a log or a report pasted on its own says what produced it.
void set_build(const char* title, const char* version);

// That line ("" until set_build).
const char* build_line();

// Mirror the messages to `file` (open for writing; nullptr: stderr only). The build's line is its first.
void set_log_file(std::FILE* file);

// One line (the newline is added). Handed to the log's own thread, which writes it (a write to a busy disk can take
// seconds, and the caller may be the RSX's or the sound's thread): in order, and always before fatal's and crash_line's.
void log(const char* format, ...) QILIN_PRINTF(1, 2);

// Waits (up to 10 s) until every line logged so far is written: before an exit that runs no atexit handler (_Exit).
void flush_log();

// One line saying what the log's writes cost: the slowest, and how many took over 100 ms (a timed run's report).
void log_write_report();

// One line from a terminal crash handler. Give a busy log one short wait per thread and fall back to standard error.
void crash_line(const char* format, ...) QILIN_PRINTF(1, 2);

// The build's line and one line, then exit code 70. A busy log falls back to standard error.
[[noreturn]] void fatal(const char* format, ...) QILIN_PRINTF(1, 2);
// Called once, first, by fatal (before it takes the log): the host waits there for the files it was asked to write
// (the settings, an F9 capture), which ended half written or not at all when fatal came while they were queued.
void set_before_fatal(void (*wait)());

#if defined(QILIN_IOS)
// iPadOS and iOS: nobody sees an app's stderr, so `show` is given fatal's message before the process ends (a message box).
void set_fatal_hook(void (*show)(const char* message));
#endif

}  // namespace qilin::rt
