// sceNp: PlayStation Network, as it is on a console that is not signed
// in. The game's servers closed long ago, and this runtime has no network
// (net.cpp): the library starts, as it does on any console, and everything
// that would need the network is to answer as a console answers offline.
//
// Its DRM part answers for downloadable content (title.hpp, fs.cpp): the
// copy RPCS3 decrypted is the licence.
//
#include <cstring>
#include <mutex>
#include <string>

#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// The library's errors (the SDK's SCE_NP_ERROR_...).
constexpr uint64_t kNotInitialised = 0x8002aa01u, kAlreadyInitialised = 0x8002aa02u,
                   kInvalidArgument = 0x8002aa03u, kOffline = 0x8002aa0cu,
                   kInsufficientBuffer = 0x8002aa0fu;
constexpr uint32_t kMinimumPool = 128 * 1024;

std::mutex g_mutex;
bool g_initialised = false;

std::string guest_string(uint32_t address, size_t most) {
    const char* const p = reinterpret_cast<const char*>(guest_memory() + address);
    return std::string(p, strnlen(p, most));
}

// sceNpInit(the size of a pool of memory for the library, the pool)
void sceNpInit(Cpu& c) {
    const uint32_t size = static_cast<uint32_t>(c.r[3]), pool = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (g_initialised) {
        c.r[3] = kAlreadyInitialised;
        return;
    }
    if (pool == 0 || size == 0 || uint64_t{pool} + size > (uint64_t{1} << 32)) {
        c.r[3] = kInvalidArgument;
        return;
    }
    if (size < kMinimumPool) {
        c.r[3] = kInsufficientBuffer;
        return;
    }
    g_initialised = true;
    c.r[3] = kOk;
}

// sceNpTerm()
void sceNpTerm(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    g_initialised = false;
    c.r[3] = kOk;
}

// sceNpManagerGetStatus(int* status): where signing in has got to. Here always -1: offline.
void sceNpManagerGetStatus(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    if (!out || out > UINT32_MAX - 3) {
        c.r[3] = kInvalidArgument;
        return;
    }
    store32(out, static_cast<uint32_t>(-1));
    c.r[3] = kOk;
}

void offline_account_query(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInitialised;
        return;
    }
    c.r[3] = static_cast<uint32_t>(c.r[3]) == 0 ? kInvalidArgument : kOffline;
}

// sceNpDrmIsAvailable(const SceNpDrmKey* the content's key, const char* path): whether the EDAT file at `path` can be
// read, which on a console means its licence is there and the key opens it. Here: whether its decrypted copy is there
// (the key is RPCS3's business: the game gives none for its free content). The game reads only 0 or not 0 (its three
// callers, 0x1b030, 0x1b254 and 0xfc93c's and 0x385504's wrappers, go on only on 0); for a missing file this answers
// the file system's error, a stated choice, not the library's own code, which isn't known here.
void sceNpDrmIsAvailable(Cpu& c) {
    const uint32_t path_at = static_cast<uint32_t>(c.r[4]);
    if (!path_at) qilin::rt::fatal("sceNpDrmIsAvailable: no path (the library's answer isn't known here)");
    const std::string path = guest_string(path_at, 1056);
    const ContentFile content = find_content(path);
    qilin::rt::log("downloadable content %s: %s", path.c_str(), content.error ? "not there" : qilin::utf8_path(content.plain).c_str());
    c.r[3] = content.error;
}

constexpr NativeImport kImports[] = {
    {"sceNp", "sceNpDrmIsAvailable", sceNpDrmIsAvailable},
    {"sceNp", "sceNpManagerGetStatus", sceNpManagerGetStatus},
    {"sceNp", "sceNpManagerGetNetworkTime", offline_account_query},
    {"sceNp", "sceNpManagerGetOnlineId", offline_account_query},
    {"sceNp", "sceNpManagerGetNpId", offline_account_query},
    {"sceNp", "sceNpManagerGetPsHandle", offline_account_query},
    {"sceNp", "sceNpInit", sceNpInit},
    {"sceNp", "sceNpTerm", sceNpTerm},
};

}  // namespace

std::span<const NativeImport> np_imports() { return kImports; }

}  // namespace rr7
