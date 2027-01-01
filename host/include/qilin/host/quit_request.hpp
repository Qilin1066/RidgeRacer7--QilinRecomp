// The system asking the program to end other than at its window's close button: Ctrl+C, Ctrl+Break,
// its console window closed, signing out or shutting down (Windows); SIGINT, SIGTERM or SIGHUP elsewhere,
// where SDL doesn't turn them into its quit event. They ended the process on the spot: a save still
// being written, the settings and the pipeline cache lost with it. Counted here instead, and taken
// by the program's loop as the window's close is.
#pragma once

#include <chrono>

namespace qilin::host {

// From now on they are counted. `window`: there is one, and SDL makes SIGINT and SIGTERM its quit
// event. Not on iPadOS or Android, whose apps are ended another way. A third request, where the
// loop isn't answering, ends the program at once. Also: a pipe nobody reads any more (a terminal's
// `| head`) no longer ends the program (SIGPIPE).
void take_quit_requests(bool window);
// Whether the system has asked since the program began. `soon`: it ends the program itself within
// about five seconds.
bool quit_requested(bool* soon = nullptr);
// As if it had (tests).
void request_quit(bool soon = false);

// Windows: signing out, restarting and shutting down, which the system tells a program that has
// windows by a message to them, and not through its console (SetConsoleCtrlHandler's documentation);
// SDL doesn't take that message. A window that is never shown takes it here, on a thread of its own:
// quit_requested() is then true, and the system is held until quit_done(), at most `limit` (it ends a
// program that hasn't answered after five seconds). A sign-out the player or another program cancels
// changes nothing. Where the window can't be made, a line on stderr says so. Nothing on the other systems.
//
// Once, on any thread, AFTER the program's own window is made: SDL sets the program's DPI awareness as
// its video starts, and Windows doesn't take that once the program has a window.
void watch_session_end(std::chrono::milliseconds limit = std::chrono::milliseconds(4800));
// Once for each time the player went away from a computer that goes on (Windows, from watch_session_end on): it was locked,
// another user's session came in front, or a remote connection to it ended.
bool take_session_left();
// The program is ending and its saves and settings are on the disk: the system is let go, and the window
// and its thread end (waited for, a second at most). Last before the program ends; a program that ends
// without it (std::_Exit, a crash) is fine too.
void quit_done();
// That window (an HWND), or null (tests).
void* session_window();

}  // namespace qilin::host
