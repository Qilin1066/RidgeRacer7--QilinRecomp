// Where the runtime's messages go, and how it stops.
//
// Everything goes to stderr and, once a log file is set, to it too: on
// Windows the game's console closes with it, so the file is what is left to
// read. The file comes first, and a stderr nobody reads (a console in which
// text is selected, a full pipe) holds nothing up: it gets its lines when it is
// read again, past 65,536 of them with a word on how many were left out.
// `fatal` is how the runtime fails loudly: one message saying what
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

// Mirror the messages to `file` (open for writing; nullptr: stderr only). The build's line is its first. `name`: the
// file's path in UTF-8, for show_stop to say where to look.
void set_log_file(std::FILE* file, const char* name = nullptr);

// One line (the newline is added). Handed to the log's own thread, which writes it (a write to a busy disk can take
// seconds, and the caller may be the RSX's or the sound's thread): in order, and always before fatal's and crash_line's.
void log(const char* format, ...) QILIN_PRINTF(1, 2);

// Waits (up to 10 s, and for a stderr nobody reads one) until every line logged so far is written: before an exit that runs no atexit handler (_Exit).
void flush_log();

// One line saying what the log's writes cost: the slowest, and how many took over 100 ms (a timed run's report).
void log_write_report();

// One line of a report with which the process ends. The log file is the reporting thread's from the first one on, until that end:
// waited for up to 5 s in all (a slow disk's write), then the line goes to standard error alone until it can be had. A standard
// error nobody reads holds the whole report up for 3 s at most.
void crash_line(const char* format, ...) QILIN_PRINTF(1, 2);

// One stop at a time. The first thread to call it returns and has the rest to itself: its report, then the end. Another
// thread waits for that end (some seconds, or as long as show_stop's box is up) and then ends the process itself: a
// second thread that crashed meanwhile mixed its lines into the first's report, or ended the process half way through
// it. True if this thread had already begun one (it went wrong inside its own report).
bool begin_stop();

// Windows: a box with `why`, the build and the log's place, where nobody can read stderr (the game started by a double
// click, its console closing with it): it vanished with nothing said. Returns once the box is closed; at once elsewhere,
// or when stderr is a file, a pipe or a console that stays.
void show_stop(const char* why);
bool stderr_seen();

// From now on memory the system refuses is asked for again for up to two seconds before `new` throws (a loaded PC often
// has some again within a moment: Windows refuses while it makes its page file larger). Once that has been in vain, the
// next ten seconds don't wait. describe_memory: what a report of a bad_alloc adds, how much the system has left.
void ask_again_for_memory();
void describe_memory(char* text, unsigned room);

// The build's line and one line, then exit code 70: to the log file first, waited for as crash_line does.
[[noreturn]] void fatal(const char* format, ...) QILIN_PRINTF(1, 2);
// Called once, first, by fatal (before it takes the log): the host waits there for the files it was asked to write
// (the settings, an F9 capture), which ended half written or not at all when fatal came while they were queued.
void set_before_fatal(void (*wait)());
// Called once by fatal, after its line is written: what the program knows of itself for a report (crash_line's lines). The
// log is fatal's meanwhile, and stays so.
void set_after_fatal(void (*tell)());

#if defined(QILIN_IOS)
// iPadOS and iOS: nobody sees an app's stderr, so `show` is given fatal's message before the process ends (a message box).
void set_fatal_hook(void (*show)(const char* message));
#endif

}  // namespace qilin::rt
