// cellSysutil's game data utility (cellGameData...): a folder of the
// game's own on the console's hard disk, where a game installs what it wants
// to load faster than from the disc.
//
// The hard disk here is a folder of the port's own (`dev_hdd0` in its data
// folder, laid out as a console's, so `/dev_hdd0/game/<name>` is
// `dev_hdd0/game/<name>` there). The folder's description is a PARAM.SFO,
// as on a console.
//
// The utility works through a function of the game's: it tells the game
// what is there (CellGameDataStatGet), and the game answers whether to go
// on and with what description (CellGameDataStatSet). The structures'
// layout is the SDK's, and agrees with the game's own use of them: it
// copies 5,192 bytes of the first, and reads and writes the description at
// byte 2,144 (title), 2,272 (twenty titles by language), 4,832 (title id),
// 4,844 (version), 4,852 (parental level) and 4,856 (attribute), and the
// system's own size at 5,120.
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "bytes.hpp"
#include "kernel.hpp"
#include "renderer.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "sfo.hpp"
#include "title.hpp"

namespace rr7 {

namespace {

// The utility's results and errors (the SDK's CELL_GAMEDATA_...).
constexpr uint64_t kRetOk = 0;
constexpr uint64_t kErrorCallback = 0x8002b601u, kErrorAccess = 0x8002b602u, kErrorParam = 0x8002b604u,
                   kErrorBroken = 0x8002b606u, kErrorFailure = 0x8002b607u;
constexpr int32_t kCallbackOkCancel = 1, kCallbackOk = 0;

constexpr uint32_t kGetSize = 5192, kPath = 1055;
constexpr uint32_t kGetIsNew = 4, kGetContentPath = 8, kGetDataPath = kGetContentPath + kPath, kGetTimes = kGetDataPath + kPath + 2, kGetParam = kGetTimes + 24;
constexpr uint32_t kParamTitle = 0, kParamTitleLang = 128, kParamTitleId = 2688, kParamVersion = 2700, kParamParental = 2708, kParamAttribute = 2712, kParamSize = 2972;
constexpr uint32_t kGetSizeKb = kGetParam + kParamSize, kGetSystemSizeKb = kGetSizeKb + 4;
static_assert(kGetParam == 2144 && kGetSystemSizeKb == 5120 && kGetSystemSizeKb + 4 + 68 == kGetSize);

std::mutex g_mutex;  // one at a time, as the utility is
thread_local bool g_in_utility = false;
uint32_t g_block = 0;  // the three structures, in guest memory

std::string guest_string(uint32_t address, size_t most) {
    const char* const p = reinterpret_cast<const char*>(guest_memory() + address);
    return std::string(p, strnlen(p, most));
}
void put_string(uint32_t address, const std::string& text, size_t room) {
    const auto prefix = utf8_prefix(text, room - 1);
    std::memcpy(guest_memory() + address, prefix.data(), prefix.size());
    guest_memory()[address + prefix.size()] = 0;
}

// Kilobytes of the files under a folder, each rounded up.
uint32_t folder_kb(const std::filesystem::path& folder) {
    uint64_t kb = 0;
    std::error_code error;
    // (A file that can't be looked at, one a sync client holds, is left out of the count: it ended the count, and the game
    // was told -1 kilobytes.)
    for (std::filesystem::recursive_directory_iterator it(folder, std::filesystem::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        if (!std::filesystem::is_regular_file(it->symlink_status(entry_error))) continue;
        const auto bytes = it->file_size(entry_error);
        if (!entry_error) kb = std::min<uint64_t>(0x7fffffffu, kb + bytes / 1024 + (bytes % 1024 != 0));
    }
    return static_cast<uint32_t>(kb);
}

bool publish_game_data(const std::filesystem::path& stage, const std::filesystem::path& target) {
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned no_replace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, target.c_str(), no_replace) == 0) return true;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return false;
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(stage.c_str(), target.c_str(), RENAME_EXCL) == 0) return true;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) return false;
#endif
    // Some filesystems lack exclusive rename. Leave an existing directory or link in place.
    std::error_code error;
    if (std::filesystem::symlink_status(target, error).type() != std::filesystem::file_type::not_found) return false;
    std::filesystem::rename(stage, target, error);
    return !error;
}

// Whether the folder's USRDIR holds downloadable content (title.hpp: EDAT files, or RPCS3's decrypted copies of them).
bool holds_content(const std::filesystem::path& folder) {
    std::error_code error;
    for (std::filesystem::directory_iterator it(folder / "USRDIR", error), end; !error && it != end; it.increment(error)) {
        const auto name8 = it->path().filename().u8string();
        const std::string name(name8.begin(), name8.end());
        const std::string_view stem = name.size() > qilin::kDecryptedSuffix.size() && name.ends_with(qilin::kDecryptedSuffix)
                                          ? std::string_view(name).substr(0, name.size() - qilin::kDecryptedSuffix.size())
                                          : std::string_view(name);
        if (qilin::is_edat_name(stem)) return true;
    }
    return false;
}

// A folder the utility reports as broken, which holds no downloadable content. The game goes on without it.
void report_broken(const std::filesystem::path& folder, const std::string& why) {
    qilin::rt::log("the game's folder %s %s: reported as broken", qilin::utf8_path(folder).c_str(), why.c_str());
}

// The description, from the game's structure to a PARAM.SFO and back.
void update_sfo(qilin::Sfo& sfo, uint32_t param) {
    const auto update = [&](qilin::SfoEntry value) {
        const auto previous = std::ranges::find(sfo.entries, value.key, &qilin::SfoEntry::key);
        if (previous == sfo.entries.end()) sfo.entries.push_back(std::move(value));
        else *previous = std::move(value);
    };
    const auto text = [&](std::string key, uint32_t at, size_t room) {
        const std::string value = guest_string(param + at, room);
        if (!value.empty() || key == "TITLE") update({std::move(key), false, 0, value});
    };
    update({"ATTRIBUTE", true, load32(param + kParamAttribute), {}});
    if (!sfo.text("CATEGORY")) update({"CATEGORY", false, 0, "GD"});
    update({"PARENTAL_LEVEL", true, load32(param + kParamParental), {}});
    text("TITLE", kParamTitle, 128);
    for (uint32_t i = 0; i < 20; ++i) {
        char key[16];
        std::snprintf(key, sizeof key, "TITLE_%02u", i);
        text(key, kParamTitleLang + 128 * i, 128);
    }
    text("TITLE_ID", kParamTitleId, 10);
    text("VERSION", kParamVersion, 6);
}
void sfo_to(uint32_t param, const qilin::Sfo& sfo) {
    put_string(param + kParamTitle, sfo.text("TITLE").value_or(""), 128);
    for (uint32_t i = 0; i < 20; ++i) {
        char key[16];
        std::snprintf(key, sizeof key, "TITLE_%02u", i);
        put_string(param + kParamTitleLang + 128 * i, sfo.text(key).value_or(""), 128);
    }
    put_string(param + kParamTitleId, sfo.text("TITLE_ID").value_or(""), 10);
    put_string(param + kParamVersion, sfo.text("VERSION").value_or(sfo.text("APP_VER").value_or("")), 6);
    store32(param + kParamParental, sfo.number("PARENTAL_LEVEL").value_or(0));
    store32(param + kParamAttribute, sfo.number("ATTRIBUTE").value_or(0));
}

// cellGameDataCheckCreate2(version, const char* folder name, error dialogs, the game's function, memory container)
void cellGameDataCheckCreate2(Cpu& c) {
    const uint32_t version = static_cast<uint32_t>(c.r[3]), name_at = static_cast<uint32_t>(c.r[4]), dialogs = static_cast<uint32_t>(c.r[5]),
                   function = static_cast<uint32_t>(c.r[6]);
    if (version || dialogs > 1 || !name_at || name_at > UINT32_MAX - 31 || !function ||
        function > UINT32_MAX - 7 || !c.hooks || !c.hooks->call) {
        c.r[3] = kErrorParam;
        return;
    }
    const std::string name = guest_string(name_at, 32);
    // A folder's name is capitals, digits, '_' and '-' on a console; anything else here would also be a path of the host's.
    if (name.empty() || name.size() >= 32 || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != name.npos) {
        c.r[3] = kErrorParam;
        return;
    }
    if (game().hdd.empty()) { c.r[3] = kErrorAccess; return; }
    if (g_in_utility) { c.r[3] = kErrorFailure; return; }
    const std::unique_lock lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) { c.r[3] = kErrorFailure; return; }
    struct CallScope {
        CallScope() { g_in_utility = true; }
        ~CallScope() { g_in_utility = false; }
    } scope;
    const std::filesystem::path folder = game().hdd / "game" / name, description = folder / "PARAM.SFO";
    qilin::Sfo metadata;
    bool made_up = false;  // (its description made here, below)
    if (name != qilin::kContentFolder && holds_content(game().hdd / "game" / std::string(qilin::kContentFolder)) && !holds_content(folder))
        qilin::rt::log("this release of the game looks for downloadable content in %s, and it is in %s: move its USRDIR there",
                       qilin::utf8_path(folder).c_str(), std::string(qilin::kContentFolder).c_str());
    std::error_code error;
    bool exists = std::filesystem::is_regular_file(description, error);
    if (error && error != std::errc::no_such_file_or_directory) { c.r[3] = kErrorAccess; return; }
    const bool folder_exists = !exists && std::filesystem::exists(folder, error);
    if (error) { c.r[3] = kErrorAccess; return; }
    // Downloadable content put here by hand comes without its package's PARAM.SFO, or with another's: a console calls that
    // broken data, and the game then never lists the content (DISC 2: Net DISC stays greyed out; GitHub issue 9). The game's
    // own start-up check reads nothing of the description, so such a folder is taken, with a description made for it. *A
    // choice of this runtime's, only for a folder that holds content.*
    const auto stand_in = [&](const std::string& why) {
        if (!holds_content(folder)) return false;
        qilin::rt::log("the game's folder %s %s: it holds downloadable content, so it is taken as game data all the same", qilin::utf8_path(folder).c_str(),
                       why.c_str());
        metadata = {};
        metadata.entries.push_back({"CATEGORY", false, 0, "GD"});
        metadata.entries.push_back({"TITLE_ID", false, 0, name});
        return true;
    };
    if (folder_exists && stand_in("is there without its PARAM.SFO")) {
        exists = true;
        made_up = true;
    } else if (folder_exists) {
        // A folder with no description: broken data, on a console. The game's function isn't called.
        report_broken(folder, "is there without its PARAM.SFO");
        c.r[3] = kErrorBroken;
        return;
    }
    const std::filesystem::space_info space = std::filesystem::space(game().hdd, error);
    const uint64_t free_kb = error || space.available == std::uintmax_t(-1) ? 0 : space.available / 1024;
    uint64_t system_kb = 1;
    uint32_t size_kb = 0;
    if (made_up) {
        size_kb = folder_kb(folder);
    } else if (exists) {
        auto sfo = qilin::Sfo::load(description);
        if (sfo) {
            metadata = std::move(*sfo);
        } else if (const std::string why = "has a PARAM.SFO that can't be read (" + sfo.error() + ")"; !stand_in(why)) {
            report_broken(folder, why);
            c.r[3] = kErrorBroken;
            return;
        }
        const auto category = metadata.text("CATEGORY");
        if (!category || (*category != "GD" && *category != "DG")) {
            // (Silent before: a description of another kind, such as a save's, is no game data.)
            const std::string why = category ? "has a PARAM.SFO of category " + *category + ", not game data (GD)" : std::string("has a PARAM.SFO with no CATEGORY");
            if (!stand_in(why)) {
                report_broken(folder, why);
                c.r[3] = kErrorBroken;
                return;
            }
        }
        const auto bytes = std::filesystem::file_size(description, error);
        system_kb = error ? 0 : std::min<uint64_t>(0x7fffffffu, bytes / 1024 + (bytes % 1024 != 0));
        size_kb = folder_kb(folder);
    }

    const std::string content_path = "/dev_hdd0/game/" + name;
    const std::string data_path = content_path + "/USRDIR";
    constexpr uint32_t block_size = 16 + kGetSize + 8;
    if (!g_block) g_block = allocate(block_size, 16);
    const uint32_t result = g_block, get = g_block + 16, set = get + kGetSize;
    {
        const RendererGuestWrite write(g_block, block_size);
        std::memset(guest_memory() + g_block, 0, block_size);
        store32(get, static_cast<uint32_t>(std::min<uint64_t>(free_kb, 0x7fffffffu)));
        store32(get + kGetIsNew, exists ? 0 : 1);
        put_string(get + kGetContentPath, content_path, kPath);
        put_string(get + kGetDataPath, data_path, kPath);
        if (exists) sfo_to(get + kGetParam, metadata);
        store32(get + kGetSizeKb, size_kb);
        // The description is the only system file, and costs one kilobyte when it is yet to be written.
        store32(get + kGetSystemSizeKb, static_cast<uint32_t>(system_kb));
    }

    // The game's function: (CellGameDataCBResult* result, CellGameDataStatGet* get, CellGameDataStatSet* set).
    {
        const uint64_t toc = c.r[2], lr = c.lr;
        c.r[3] = result;
        c.r[4] = get;
        c.r[5] = set;
        c.r[2] = load32(function + 4);
        c.hooks->call(c, load32(function));
        c.r[2] = toc;
        c.lr = lr;
    }
    const int32_t answer = static_cast<int32_t>(load32(result));
    qilin::rt::log("game data %s (version %u, dialogs %u): %s; the game answers %d", name.c_str(), version, dialogs, exists ? "there" : "not there", answer);
    if (answer == kCallbackOkCancel) {
        // OK_CANCEL cancels the update, not the check. The game uses this
        // result to inspect data at startup without installing anything.
        c.r[3] = kRetOk;
        return;
    }
    if (answer != kCallbackOk) {
        // (With dialogs on, a console tells the player why first: there is no such dialog here yet, and the log says it.)
        qilin::rt::log("the game refuses its game data: result %d, %d KiB more needed", answer, static_cast<int32_t>(load32(result + 4)));
        c.r[3] = kErrorCallback;
        return;
    }
    const uint32_t param = load32(set);
    if (!param) {
        if (!exists) {
            c.r[3] = kErrorParam;  // nothing to describe new data with
            return;
        }
        c.r[3] = kRetOk;
        return;
    }
    if (param > UINT32_MAX - (kParamSize - 1)) { c.r[3] = kErrorParam; return; }
    update_sfo(metadata, param);
    const auto bytes = metadata.bytes();
    if (bytes.empty()) { c.r[3] = kErrorAccess; return; }
    const auto path = exists ? folder : folder.parent_path() / (".install-" + std::to_string(std::random_device{}()));
    if (!exists) {
        std::filesystem::create_directories(folder.parent_path(), error);
        if (error || !std::filesystem::create_directory(path, error)) { c.r[3] = kErrorAccess; return; }
    }
    std::filesystem::create_directories(path / "USRDIR", error);
    bool installed = !error && qilin::host::cache_file::write(path / "PARAM.SFO",
        {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    if (!exists && installed) installed = publish_game_data(path, folder);
    if (!installed) {
        if (!exists) {
            std::filesystem::remove(path / "PARAM.SFO", error);
            std::filesystem::remove(path / "USRDIR", error);
            std::filesystem::remove(path, error);
        }
        qilin::rt::log("can't write %s", qilin::utf8_path(description).c_str());
        c.r[3] = kErrorAccess;
        return;
    }
    c.r[3] = kRetOk;
}

constexpr NativeImport kImports[] = {
    {"cellSysutil", "cellGameDataCheckCreate2", cellGameDataCheckCreate2},
};

}  // namespace

std::span<const NativeImport> gamedata_imports() { return kImports; }

}  // namespace rr7
