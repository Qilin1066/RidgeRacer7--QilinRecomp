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
#include "left_out.hpp"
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
    if (!path_at) {  // (the library's own code isn't known here; the game reads only 0 or not 0)
        c.r[3] = kEinval;
        return;
    }
    const std::string path = guest_string(path_at, 1056);
    const ContentFile content = find_content(path);
    qilin::rt::log("downloadable content %s: %s", path.c_str(), content.error ? "not there" : qilin::utf8_path(content.plain).c_str());
    c.r[3] = content.error;
}

// Everything that needs to be signed in: rooms, rankings, messages, friends, connections to other players. The game asks only
// once sceNpManagerGetStatus says it is signed in, which it never is here, so none is expected; each ended the game by name.
void offline_service(Cpu& c) {
    note_left_out("a part of PlayStation Network the game asked for (to %08x): it is told there is no connection", static_cast<uint32_t>(c.lr));
    c.r[3] = kOffline;
}

// sceNpUtilCmpNpId(id, another): whether two players are one. An SceNpId begins with the online id: 16 characters and an end.
void sceNpUtilCmpNpId(Cpu& c) {
    const uint32_t one = static_cast<uint32_t>(c.r[3]), other = static_cast<uint32_t>(c.r[4]);
    constexpr uint32_t kHandle = 17;
    if (!one || !other || one > UINT32_MAX - kHandle || other > UINT32_MAX - kHandle) {
        c.r[3] = kInvalidArgument;
        return;
    }
    c.r[3] = std::memcmp(guest_memory() + one, guest_memory() + other, kHandle) == 0 ? 0 : 1;  // (the game reads only 0 or not 0)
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
    {"sceNp", "sceNpBasicAddFriend", offline_service},
    {"sceNp", "sceNpBasicAddPlayersHistory", offline_service},
    {"sceNp", "sceNpBasicGetEvent", offline_service},
    {"sceNp", "sceNpBasicRecvMessageAttachment", offline_service},
    {"sceNp", "sceNpBasicRecvMessageAttachmentLoad", offline_service},
    {"sceNp", "sceNpBasicRegisterHandler", offline_service},
    {"sceNp", "sceNpBasicSendMessageAttachment", offline_service},
    {"sceNp", "sceNpBasicSetPresence", offline_service},
    {"sceNp", "sceNpBasicUnregisterHandler", offline_service},
    {"sceNp", "sceNpManagerGetOnlineName", offline_account_query},
    {"sceNp", "sceNpMatchingAcceptInvitationGUI", offline_service},
    {"sceNp", "sceNpMatchingCreateCtx", offline_service},
    {"sceNp", "sceNpMatchingCreateRoomGUI", offline_service},
    {"sceNp", "sceNpMatchingDestroyCtx", offline_service},
    {"sceNp", "sceNpMatchingGetResult", offline_service},
    {"sceNp", "sceNpMatchingGetResultGUI", offline_service},
    {"sceNp", "sceNpMatchingKickRoomMemberWithOpt", offline_service},
    {"sceNp", "sceNpMatchingLeaveRoom", offline_service},
    {"sceNp", "sceNpMatchingSearchJoinRoomGUI", offline_service},
    {"sceNp", "sceNpMatchingSendInvitationGUI", offline_service},
    {"sceNp", "sceNpMatchingSetRoomSearchFlag", offline_service},
    {"sceNp", "sceNpScoreAbortTransaction", offline_service},
    {"sceNp", "sceNpScoreCreateTitleCtx", offline_service},
    {"sceNp", "sceNpScoreCreateTransactionCtx", offline_service},
    {"sceNp", "sceNpScoreDestroyTitleCtx", offline_service},
    {"sceNp", "sceNpScoreDestroyTransactionCtx", offline_service},
    {"sceNp", "sceNpScoreGetGameData", offline_service},
    {"sceNp", "sceNpScoreGetRankingByNpId", offline_service},
    {"sceNp", "sceNpScoreGetRankingByRange", offline_service},
    {"sceNp", "sceNpScoreInit", offline_service},
    {"sceNp", "sceNpScoreRecordGameData", offline_service},
    {"sceNp", "sceNpScoreRecordScore", offline_service},
    {"sceNp", "sceNpScoreTerm", offline_service},
    {"sceNp", "sceNpSignalingActivateConnection", offline_service},
    {"sceNp", "sceNpSignalingCreateCtx", offline_service},
    {"sceNp", "sceNpSignalingDeactivateConnection", offline_service},
    {"sceNp", "sceNpSignalingDestroyCtx", offline_service},
    {"sceNp", "sceNpSignalingGetConnectionInfo", offline_service},
    {"sceNp", "sceNpSignalingGetConnectionStatus", offline_service},
    {"sceNp", "sceNpUtilCmpNpId", sceNpUtilCmpNpId},
    {"sceNpMatchingInt", "sceNpMatchingGetRoomInfoNoLimit", offline_service},
    {"sceNpMatchingInt", "sceNpMatchingGetRoomListGUI", offline_service},
    {"sceNpMatchingInt", "sceNpMatchingGetRoomListWithoutGUI", offline_service},
    {"sceNpMatchingInt", "sceNpMatchingJoinRoomGUI", offline_service},
    {"sceNpMatchingInt", "sceNpMatchingSetRoomInfoNoLimit", offline_service},
};

}  // namespace

std::span<const NativeImport> np_imports() { return kImports; }

}  // namespace rr7
