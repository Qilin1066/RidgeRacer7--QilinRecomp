#include "qilin/rt/thread_name.hpp"

#include <cstddef>
#include <cstdio>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace qilin::rt {

namespace {
thread_local char t_name[48] = "";
}

void name_this_thread(const char* name) {
    std::snprintf(t_name, sizeof t_name, "%s", name);
#if defined(_WIN32)
    wchar_t wide[sizeof t_name];
    size_t n = 0;
    for (; t_name[n]; ++n) wide[n] = static_cast<unsigned char>(t_name[n]) < 0x80 ? static_cast<wchar_t>(t_name[n]) : L'?';
    wide[n] = L'\0';
    (void)SetThreadDescription(GetCurrentThread(), wide);
#elif defined(__APPLE__)
    (void)pthread_setname_np(t_name);
#else
    char cut[16];
    std::snprintf(cut, sizeof cut, "%.15s", t_name);
    (void)pthread_setname_np(pthread_self(), cut);
#endif
}

const char* this_thread_name() { return t_name; }

}  // namespace qilin::rt
