// The names of the program's own threads: in a report of a stop, which called each of them "thread 00000000", and for the
// system, whose debuggers and crash files (Android's tombstones, the Mac's reports) list them by it.
#pragma once

namespace qilin::rt {

// The calling thread is named `name` from now on (kept: a copy), for reports and for the system (which may cut it: Linux and
// Android keep fifteen characters).
void name_this_thread(const char* name);
// Its name, or "" where it has none.
const char* this_thread_name();

}  // namespace qilin::rt
