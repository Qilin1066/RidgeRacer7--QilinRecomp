// cellSysutil's save data utility (cellSaveData...): the game's saves, in
// folders on the console's hard disk (`/dev_hdd0/home/<user>/savedata/<name>`,
// here in the port's own hard disk folder: fs.cpp's /dev_hdd0), each with a
// PARAM.SFO describing it, as on a console.
//
// The utility works through two functions of the game's: the first is told
// what is there and answers whether to go on (and, saving, with what
// description); the second is called again and again, each time asking for
// one file to be read or written, until it says it is done. The structures'
// layout is the SDK's, and agrees with the game's own functions: it copies
// or fills the description (1,552 bytes) at offset 64 of what it is told,
// reads the list of files (56 bytes each) whose count and address are at
// 1,628 to 1,636, and asks for a file with its operation at 0, its name at
// 28, its size at 36 and its buffer at 44.
//
// *A "secure" file (type 0), encrypted on a console, is kept plain here:
// this port has no keys and wants none.*
//
// What the game writes and deletes is gathered (save_files.hpp) and reaches
// the disk only once its file function says it is done: the save as it was
// kept first in the save history (save-history/<name>/1 to 5, beside the hard
// disk folder, the newest first), then each file replaced whole, PARAM.SFO
// last. A save the game gives up part way changes nothing.
//
// The list and fixed forms (cellSaveDataListSave/ListLoad, cellSaveDataFixedSave:
// the game's replays, "REPLAY..." folders) first list the saves whose names start
// with the game's prefix and hand the list to a third function of the game's,
// which answers which to show and where the cursor starts (list) or names the
// save itself (fixed). The player then picks from it (save_screens.hpp, the menu's
// drawing); with nobody to ask, the one the cursor starts on is taken (the game's own
// choice: a new save while there is room, else the oldest; the latest to load), as a
// player pressing the button at once would. The layouts are the SDK's, checked
// against the game's functions (USA 01.02: the list function at 00018b7c, the
// fixed one at 00018a6c, the load list's at 00019fdc): the list it is given
// (CellSaveDataListGet: count, count listed, the list, 48 bytes an entry: the
// name, then the list parameter at 32), its answer (CellSaveDataListSet: the
// cursor at 0, the name it is on at 4, the entries to show at 8 and 12, the new
// save at 16, whose name is at 4) and the fixed one's (the name at 0).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "held_save.hpp"
#include "kernel.hpp"
#include "qilin/host/writes_under_way.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"
#include "save_files.hpp"
#include "save_screens.hpp"
#include "sfo.hpp"

namespace rr7 {

std::recursive_timed_mutex& save_commit_lock() {
    static std::recursive_timed_mutex lock;
    return lock;
}

namespace {

using qilin::rt::fatal;
namespace stdfs = std::filesystem;

// The utility's errors (the SDK's CELL_SAVEDATA_ERROR_...: *as recalled, to be confirmed*).
constexpr uint64_t kErrorCallbackResult = 0x8002b401u, kErrorAccess = 0x8002b402u, kErrorParam = 0x8002b404u,
                   kErrorBusy = 0x8002b408u, kErrorNoData = 0x8002b40bu;
constexpr uint32_t kUser = 1;  // the console's user: the first
// What the game is told about a save (CellSaveDataStatGet), and what it asks (CellSaveDataStatSet, CellSaveDataFileGet and Set).
constexpr uint32_t kGetFree = 0, kGetIsNew = 4, kGetDirName = 32, kGetParam = 64, kGetBind = 1616, kGetSizeKb = 1620, kGetSysSizeKb = 1624,
                   kGetFileNum = 1628, kGetFileListNum = 1632, kGetFileList = 1636;
constexpr uint32_t kParamTitle = 0, kParamSubTitle = 128, kParamDetail = 256, kParamAttribute = 1280, kParamParental = 1284, kParamList = 1288;
constexpr uint32_t kFileEntry = 56;
constexpr uint32_t kFileOperation = 0, kFileType = 8, kFileName = 28, kFileOffset = 32, kFileSize = 36, kFileBufferSize = 40, kFileBuffer = 44;
// File types 2 through 5 have fixed names. For types 0 and 1 the game supplies the name.
constexpr std::string_view kContentNames[] = {"ICON0.PNG", "ICON1.PAM", "PIC1.PNG", "SND0.AT3"};
constexpr int32_t kResultNext = 0, kResultLast = 1, kResultLastNoConfirm = 2;
constexpr uint32_t kRecreateYes = 2, kRecreateYesResetOwner = 3;  // (0 and 1, NO and NO_NOBROKEN, save in place)
constexpr uint64_t kReturnCancel = 1;  // CELL_SAVEDATA_RET_CANCEL: the player backed out
// The list (CellSaveDataSetList: sort type, order, name prefix), its entries (CellSaveDataDirList) and the answers.
constexpr uint32_t kListSortType = 0, kListSortOrder = 4, kListPrefix = 8;
constexpr uint32_t kDirEntry = 48, kDirName = 0, kDirListParam = 32;
constexpr uint32_t kListGetNum = 0, kListGetListNum = 4, kListGetList = 8;
constexpr uint32_t kListSetFocus = 0, kListSetFocusName = 4, kListSetShownNum = 8, kListSetShown = 12, kListSetNew = 16, kNewDataName = 4;
constexpr uint32_t kFixedSetName = 0;
// Where the cursor starts (CELL_SAVEDATA_FOCUSPOS_...).
constexpr uint32_t kFocusName = 0, kFocusHead = 1, kFocusTail = 2, kFocusLatest = 3, kFocusOldest = 4, kFocusNew = 5;
// The block the utility's structures are made in, from g_block: the result (32), the status (2048), its answer (32),
// the file's (128, then 64), the list (128) and the list's answer (32).
constexpr uint32_t kBlockResult = 0, kBlockGet = 32, kBlockSet = kBlockGet + 2048, kBlockFileGet = kBlockSet + 32,
                   kBlockFileSet = kBlockFileGet + 128, kBlockListGet = kBlockFileSet + 64, kBlockListSet = kBlockListGet + 128,
                   kBlockSize = kBlockListSet + 32;

// A callback can enter the utility again on the same thread. The acquisition attempt must be safe in that case.
class SaveGate {
public:
    bool try_lock() { return !held_.test_and_set(std::memory_order_acquire); }
    void unlock() { held_.clear(std::memory_order_release); }

private:
    std::atomic_flag held_{};
};
SaveGate g_save_gate;
uint32_t g_block = 0;

// The game's controller configuration as its save last held it (game_controller_config), 0 not known.
std::atomic<int> g_controller_config{0};
// The game's own save (the USA's and Japan's program keep it under Japan's name) and its file whose byte at 0x109 is
// Controller 1's configuration: 1 to 5 for A to E. Read off saves the game made: a new one holds 1 (A); D chosen in its
// options and saved, 4. Another release's save is left alone (not checked).
constexpr std::string_view kGameSave = "BLJS10001GAME", kGameFile = "GAME";
constexpr size_t kControllerConfigAt = 0x109;
constexpr uint64_t kGuestAddressSpace = uint64_t{1} << 32;

bool guest_span(uint32_t address, uint32_t bytes) {
    return address && uint64_t{address} + bytes <= kGuestAddressSpace;
}

// Whether what the game's save holds is nothing the game wrote. A console knows by the hashes it keeps with every save
// (PARAM.PFD, which this port has not) and tells the game that the save is broken; here the game was handed whatever the
// file held. Its own look at a file of the right size is none (00233b40 answers yes to all), and its reading of it
// (00281768) goes by the first byte, 0x77 in every save it writes (00283958): with any other it leaves its new game as it
// is, and saves that over the player's. Zeros, as a power cut leaves a file, and a save still encrypted begin otherwise.
constexpr uint8_t kGameFirst = 0x77;
bool foreign_game_save(const std::string& bytes) { return bytes.empty() || static_cast<uint8_t>(bytes[0]) != kGameFirst; }
// Nothing but zeros, in any save: what a power cut leaves of a file whose bytes hadn't reached the disk. (Another release's own
// save has a name not known here: its zeros were handed to the game as they were. A few bytes of them may be a file's own.)
bool all_zeros(const std::string& bytes) { return bytes.size() >= 64 && bytes.find_first_not_of('\0') == bytes.npos; }

void note_controller_config(int config) {
    if (!config || g_controller_config.exchange(config) == config) return;
    qilin::rt::log("the game's controller configuration (its options) is %c: accelerate with %s, brake with %s", "ABCDE"[config - 1],
                   config <= 2 ? "cross" : config == 3 ? "circle" : "R2", config == 1 ? "square" : config == 2 ? "circle" : config == 3 ? "cross" : "L2");
}

std::string guest_string(uint32_t address, size_t most) {
    if (!address) return {};
    const auto limit = std::min(most, static_cast<size_t>(kGuestAddressSpace - address));
    const char* const p = reinterpret_cast<const char*>(guest_memory() + address);
    const auto length = strnlen(p, limit);
    if (length == limit && limit < most) return {};
    return std::string(p, length);
}
void put_string(uint32_t address, const std::string& text, size_t room) {
    const auto prefix = utf8_prefix(text, room - 1);
    std::memcpy(guest_memory() + address, prefix.data(), prefix.size());
    guest_memory()[address + prefix.size()] = 0;
}

// The game's function: (CellSaveDataCBResult* result, get, set). Returns the result it gives.
int32_t call_game(Cpu& c, uint32_t function, uint32_t result, uint32_t get, uint32_t set) {
    const uint64_t toc = c.r[2], lr = c.lr;
    c.r[3] = result, c.r[4] = get, c.r[5] = set;
    c.r[2] = load32(function + 4);
    c.hooks->call(c, load32(function));
    c.r[2] = toc;
    c.lr = lr;
    return static_cast<int32_t>(load32(result));
}

bool good_name(const std::string& name) {
    return !name.empty() && name.size() < 32 && name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == name.npos;
}
bool good_file_name(const std::string& name) {
    // Metadata is managed by the utility. A trailing dot can also alias an existing filename on the host.
    return !name.empty() && !name.ends_with('.') && name.size() <= 12 && name != "PARAM.SFO" && name != "PARAM.PFD" &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") == name.npos;
}

std::string guest_filename(const stdfs::path& path) {
    const auto basename = path.filename();
    std::string ascii;
    for (auto c : basename.native()) {
        if (static_cast<uint32_t>(c) >= 128) return {};
        ascii += static_cast<char>(c);
    }
    return ascii;
}

uint32_t list_capacity(uint32_t buffer, uint32_t declared_count, uint32_t buffer_size, uint32_t entry_size) {
    if (!buffer) return 0;
    const auto address_space_left = static_cast<uint32_t>(kGuestAddressSpace - buffer);
    return std::min({declared_count, buffer_size / entry_size, address_space_left / entry_size});
}

constexpr uint32_t kMaxSizeKb = std::numeric_limits<int32_t>::max();

constexpr uint32_t clamp_kilobytes(uintmax_t size) {
    return static_cast<uint32_t>(std::min<uintmax_t>(size, kMaxSizeKb));
}

constexpr uint32_t kilobytes(uintmax_t bytes) {
    return clamp_kilobytes(bytes / 1024 + (bytes % 1024 != 0));
}
static_assert(kilobytes(1025) == 2);
static_assert(kilobytes(std::numeric_limits<uintmax_t>::max()) == kMaxSizeKb);

// The hard disk's folder of saves (the console's first user's).
stdfs::path savedata_folder() { return rr7::savedata_folder(game().hdd); }

// The block, cleared, for one call of the utility.
void clear_block() {
    if (!g_block) g_block = allocate(kBlockSize, 16);
    const RendererGuestWrite write(g_block, kBlockSize);
    std::memset(guest_memory() + g_block, 0, kBlockSize);
}

// What is said of saves left out of a list (take_save_note).
std::mutex g_list_note_lock;
std::string g_list_note;

// Whether the folder with the saves can be looked at: not with the drive it is on away (a USB or network drive), where every
// save would seem never to have been made.
bool saves_within_reach() {
    std::error_code error;
    return stdfs::is_directory(game().hdd, error);
}
void say_saves_away() {
    add_player_note("The folder with your saves isn't there just now (" + qilin::shown_path(game().hdd) +
                    "): is its drive connected?\nNo save is made or changed until it is back. Then start the game again.");
}

// Whether a save's file is there and can be read. One another program holds (a virus scanner, a cloud folder) is
// waited for, two seconds at most (held_save.hpp), the core token given up meanwhile; `once`: not waited for.
enum class Readable { missing, yes, no };
Readable readable(const stdfs::path& file, bool once = false) {
    std::error_code error;
    const auto status = stdfs::status(file, error);
    if (status.type() == stdfs::file_type::not_found) return Readable::missing;
    if (error) return Readable::no;
    if (!stdfs::is_regular_file(status)) return Readable::missing;
    const auto open = [&] {
        std::FILE* f = qilin::open_file(file, "rb");
        if (f) std::fclose(f);
        return f != nullptr;
    };
    std::optional<ScopedBlocking> blocking;
    bool held = false;
    const bool opened = once ? open() : qilin::saves::open_waiting(file, false, &held, open, [&] { blocking.emplace(); });
    return opened ? Readable::yes : Readable::no;
}
// PARAM.SFO's bytes read into `sfo`; false if they can't be read at all, with `why` set if they are no PARAM.SFO.
bool read_description(const stdfs::path& file, std::optional<qilin::Sfo>& sfo, std::string& why) {
    const auto bytes = read_whole_file(file);
    if (!bytes) return false;
    auto parsed = qilin::Sfo::parse({reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()});
    if (parsed) sfo = std::move(*parsed);
    else why = parsed.error();
    return true;
}

// A save the list shows: its name, its list parameter and subtitle (from PARAM.SFO), and when it was last written.
struct Listed {
    std::string name, list_param, subtitle;
    stdfs::file_time_type written;
};

// The saves whose names start with one of `prefixes` ('|' between them, as the SDK takes several), sorted as the game
// asks (type 0 by when written, 1 by subtitle; order 0 descending, 1 ascending). A save whose PARAM.SFO is missing
// or can't be read isn't listed (a console shows it as broken; the game can't use it either way). `unread`: those another
// program holds.
std::vector<Listed> list_saves(const std::string& prefixes, uint32_t sort_type, uint32_t sort_order, std::vector<std::string>& unread) {
    std::vector<std::string_view> wanted;
    for (std::string_view rest = prefixes;;) {
        const size_t bar = rest.find('|');
        if (!rest.substr(0, bar).empty()) wanted.push_back(rest.substr(0, bar));
        if (bar == rest.npos) break;
        rest.remove_prefix(bar + 1);
    }
    std::vector<Listed> saves;
    if (!saves_within_reach()) say_saves_away();
    std::error_code error;
    for (stdfs::directory_iterator it(savedata_folder(), error), end; !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        if (!it->is_directory(entry_error)) continue;
        const std::string name = guest_filename(it->path());
        if (!good_name(name)) continue;
        if (!wanted.empty() && std::ranges::none_of(wanted, [&](std::string_view p) { return name.starts_with(p); })) continue;
        const stdfs::path sfo_path = it->path() / "PARAM.SFO";
        const auto written = stdfs::last_write_time(sfo_path, entry_error);
        if (entry_error) continue;
        std::optional<qilin::Sfo> sfo;
        std::string why;
        // (Waited for once: a folder with every save held would keep the game waiting for each in turn.)
        if (readable(sfo_path, !unread.empty()) != Readable::yes || !read_description(sfo_path, sfo, why)) {
            qilin::rt::log("save data %s: not listed: its PARAM.SFO can't be opened (another program may have it open)", name.c_str());
            unread.push_back(name);
            continue;
        }
        if (!sfo) {
            qilin::rt::log("save data %s: not listed: %s", name.c_str(), why.c_str());
            continue;
        }
        saves.push_back({name, sfo->text("SAVEDATA_LIST_PARAM").value_or(""), sfo->text("SUB_TITLE").value_or(""), written});
    }
    if (!unread.empty()) {
        const bool one = unread.size() == 1;
        add_player_note(unread.front() + (one ? " isn't" : " and " + (unread.size() == 2 ? unread[1] : std::to_string(unread.size() - 1) + " more") + " aren't") +
                      " in the list: another program (a virus scanner, a cloud folder or a backup, say) is using " + (one ? "it" : "them") +
                      ".\nNothing is lost. Close that program and open the list again.");
    }
    const bool ascending = sort_order == 1;
    std::ranges::stable_sort(saves, [&](const Listed& a, const Listed& b) {
        if (sort_type == 1 && a.subtitle != b.subtitle) return ascending ? a.subtitle < b.subtitle : a.subtitle > b.subtitle;
        if (a.written != b.written) return ascending ? a.written < b.written : a.written > b.written;
        return a.name < b.name;
    });
    return saves;
}

// The screen for picking a save, between the game's thread, which waits in choose_save, and the window's, which shows it.
struct PickAsked {
    std::mutex lock;
    std::condition_variable answered;
    PickScreen screen;
    bool drawn = false, open = false, have = false;
    std::string save;  // the player's answer: the save picked, or "" to go back
};
PickAsked& pick_asked() {
    static auto& asked = *new PickAsked;  // (never destroyed: the game's thread may wait in it as the program ends)
    return asked;
}
// The save the player picks, "" if none. With nobody to ask, or nothing to choose between, the one at the cursor; but one that would
// be written over is asked about also where it is the only one, and with nobody to ask it is left alone (a menu that is gone).
std::string ask_to_pick(PickScreen screen) {
    PickAsked& asked = pick_asked();
    std::unique_lock hold(asked.lock);
    const bool written_over = screen.saving && !screen.saves[screen.cursor].fresh;
    if (!asked.drawn && written_over && !pick_writes_over_unasked) return {};
    if (!asked.drawn || (screen.saves.size() < 2 && !written_over)) return screen.saves[screen.cursor].name;
    static uint64_t last = 0;
    screen.id = ++last;
    asked.screen = std::move(screen);
    asked.open = true, asked.have = false;
    asked.answered.wait(hold, [&] { return asked.have; });
    asked.open = false;
    return std::exchange(asked.save, {});
}

// The list or fixed forms' first step: the saves listed for the game's function `choose` (its list function, or with
// `fixed` its fixed one), whose answer names the save to load or write. Nothing if there is none to take (c.r[3] then
// holds what the utility returns).
std::optional<std::string> choose_save(Cpu& c, bool saving, bool fixed, uint32_t set_list, uint32_t set_buf, uint32_t choose) {
    const uint32_t result = g_block + kBlockResult, list_get = g_block + kBlockListGet, list_set = g_block + kBlockListSet;
    const std::string prefixes = guest_string(load32(set_list + kListPrefix), 256);
    std::vector<std::string> unread;
    const auto saves = [&] {
        const ScopedBlocking blocking;  // (a description read for every replay: the core's other threads go on meanwhile)
        return list_saves(prefixes, load32(set_list + kListSortType), load32(set_list + kListSortOrder), unread);
    }();
    // The list goes in the game's buffer (CellSaveDataSetBuf: dirListMax at 0, bufSize at 32, buf at 36).
    const uint32_t buffer = load32(set_buf + 36);
    const uint32_t room = list_capacity(buffer, load32(set_buf), load32(set_buf + 32), kDirEntry);
    const uint32_t listed = static_cast<uint32_t>(std::min<size_t>(saves.size(), room));
    {
        const RendererGuestWrite write(buffer, listed * kDirEntry);
        for (uint32_t i = 0; i < listed; ++i) {
            const uint32_t entry = buffer + i * kDirEntry;
            std::memset(guest_memory() + entry, 0, kDirEntry);
            put_string(entry + kDirName, saves[i].name, 32);
            put_string(entry + kDirListParam, saves[i].list_param, 8);
        }
    }
    {
        const RendererGuestWrite write(list_get, kListGetList + 4);
        store32(list_get + kListGetNum, static_cast<uint32_t>(saves.size()));
        store32(list_get + kListGetListNum, listed);
        store32(list_get + kListGetList, listed ? buffer : 0);
    }
    const int32_t answer = call_game(c, choose, result, list_get, list_set);
    qilin::rt::log("save data (%s, %s): %zu saves listed; the game answers %d", prefixes.c_str(), fixed ? "fixed" : saving ? "saving" : "loading",
                   saves.size(), answer);
    if (answer < 0) {
        c.r[3] = kErrorCallbackResult;  // (no data, a full disk...: the game knows why from its own answer)
        return std::nullopt;
    }
    if (answer == kResultLast || answer == kResultLastNoConfirm) {
        c.r[3] = kOk;  // nothing more to do
        return std::nullopt;
    }
    if (answer != kResultNext) {
        c.r[3] = kErrorParam;
        return std::nullopt;
    }
    if (fixed) {
        const std::string name = guest_string(load32(list_set + kFixedSetName), 32);
        if (!good_name(name)) {
            c.r[3] = kErrorParam;
            return std::nullopt;
        }
        return name;
    }
    // The entries the game shows (some or all of those listed), and the new save it offers if any.
    std::vector<const Listed*> shown;
    const uint32_t shown_count = load32(list_set + kListSetShownNum), shown_at = load32(list_set + kListSetShown);
    const uint32_t shown_size = std::min(shown_count, 4096u);
    const uint32_t new_data = load32(list_set + kListSetNew);
    if ((shown_size && !guest_span(shown_at, shown_size * kDirEntry)) ||
        (saving && new_data && !guest_span(new_data, kNewDataName + 4))) {
        c.r[3] = kErrorParam;
        return std::nullopt;
    }
    for (uint32_t i = 0; i < shown_size; ++i) {
        const std::string name = guest_string(shown_at + i * kDirEntry + kDirName, 32);
        const auto it = std::ranges::find(saves, name, &Listed::name);
        if (it != saves.end()) shown.push_back(&*it);
    }
    const std::string new_name = saving && new_data ? guest_string(load32(new_data + kNewDataName), 32) : std::string();
    // (One that is there and was left out of the list as another program holds it: to the game its name is free, and its new save went
    // over a good one unasked. The player has been told.)
    if (!new_name.empty() && (std::ranges::find(unread, new_name) != unread.end() ||
                              (good_name(new_name) && readable(savedata_folder() / new_name / "PARAM.SFO", true) == Readable::no))) {
        qilin::rt::log("save data (%s): the game's new save would be %s, which is there and can't be read: nothing is written", prefixes.c_str(), new_name.c_str());
        qilin::saves::unread_saves().not_written(savedata_folder() / new_name);
        c.r[3] = kErrorAccess;
        return std::nullopt;
    }
    // Where the cursor starts, and what is taken with nobody to ask.
    const uint32_t focus = load32(list_set + kListSetFocus);
    const Listed* pick = nullptr;
    const auto by_time = [](const Listed* a, const Listed* b) { return a->written < b->written; };
    switch (focus) {
    case kFocusName: {
        const std::string name = guest_string(load32(list_set + kListSetFocusName), 32);
        if (const auto it = std::ranges::find(shown, name, &Listed::name); it != shown.end()) pick = *it;
        // (else the new save, or the first: below)
        break;
    }
    case kFocusHead: if (!shown.empty()) pick = shown.front(); break;
    case kFocusTail: if (!shown.empty()) pick = shown.back(); break;
    case kFocusLatest: if (!shown.empty()) pick = *std::ranges::max_element(shown, by_time); break;
    case kFocusOldest: if (!shown.empty()) pick = *std::ranges::min_element(shown, by_time); break;
    case kFocusNew: break;
    default: qilin::rt::log("save data (%s): the cursor starts at %u, which isn't known: on the new save or the first", prefixes.c_str(), focus);
    }
    const bool fresh = good_name(new_name);
    if (!pick && !fresh && !shown.empty()) pick = shown.front();
    if (!pick && !fresh) {
        qilin::rt::log("save data (%s): nothing to %s: as if the player backed out", prefixes.c_str(), saving ? "write over" : "load");
        c.r[3] = kReturnCancel;
        return std::nullopt;
    }
    PickScreen screen;
    screen.saving = saving;
    {
        const ScopedBlocking blocking;  // (each one's description, and then the player's time)
        if (fresh) screen.saves.push_back({new_name, "A new save", true});
        for (const Listed* const save : shown) {
            if (save == pick) screen.cursor = screen.saves.size();
            screen.saves.push_back({save->name, save_words(savedata_folder() / save->name, save->name) + ", saved " + time_words(save->written), false});
        }
        const std::string picked = ask_to_pick(std::move(screen));
        if (!picked.empty()) return picked;
    }
    qilin::rt::log("save data (%s): the player backed out of the list", prefixes.c_str());
    c.r[3] = kReturnCancel;
    return std::nullopt;
}

// Whether an answer of the game's function says the save itself is bad: CELL_SAVEDATA_CBRESULT_ERR_FAILURE (the game's check
// of what it read) and ERR_BROKEN (a file of it missing or of another size); not a full disk, nor no save.
bool broken(int32_t answer) { return answer == -2 || answer == -3; }

// The files of each save folder that couldn't be opened to read, until each has been (under g_save_gate): the folder is
// written again only then. Any other file of it read let the next save go over the one the game never got.
std::map<stdfs::path, std::set<std::string>>& unread_files() {
    static auto& files = *new std::map<stdfs::path, std::set<std::string>>;
    return files;
}
void file_was_read(const stdfs::path& folder, const std::string& file) {
    const auto at = unread_files().find(folder);
    if (at == unread_files().end()) return;
    std::erase_if(at->second, [&](const std::string& other) {
        std::error_code error;
        // (Its description has been read to come this far. One taken away since, by the player, has nothing to keep.)
        return other == file || other == "PARAM.SFO" || stdfs::symlink_status(folder / other, error).type() == stdfs::file_type::not_found;
    });
    if (!at->second.empty()) return;
    unread_files().erase(at);
    qilin::saves::unread_saves().read(folder);
}

// Puts a save's changes on the disk, whole, the save as it was into its history first: false with `why` if it can't be. The
// calling thread holds no core token meanwhile, nor anything of the game's.
bool write_save(const SaveChanges& changes, const stdfs::path& folder, const stdfs::path& history, std::string* why) {
    // (Its folder made anew where the drive's was would hide the save that is on the drive.)
    if (!saves_within_reach()) {
        *why = "the folder with the saves isn't there: is its drive connected?";
        return false;
    }
    std::error_code error;
    stdfs::create_directories(folder, error);
    if (error) {
        *why = "can't create " + qilin::shown_path(folder) + ": " + error.message();
        return false;
    }
    qilin::host::write_posted();  // (a crash on another thread waits for it: settle_writes)
    const qilin::host::WriteRunning running;
    return changes.commit(history, why);
}
stdfs::path history_of(const std::string& name) { return game().hdd.parent_path() / "save-history" / name; }

// The saves the disk didn't take, each the game's last of that name (under save_commit_lock): thrown away, the progress in them was
// gone once the player quit.
std::map<std::string, SaveChanges>& refused_saves() {
    static auto& saves = *new std::map<std::string, SaveChanges>;
    return saves;
}
// Tries each again (`only`: that one); those the disk takes now are said to be written. True if none is left.
bool try_refused_saves(const std::string& only = {}) {
    const std::lock_guard writing(save_commit_lock());
    auto& saves = refused_saves();
    for (auto it = saves.begin(); it != saves.end();) {
        std::string why;
        if ((!only.empty() && it->first != only) || !write_save(it->second, savedata_folder() / it->first, history_of(it->first), &why)) {
            ++it;
            continue;
        }
        qilin::rt::log("save data %s: written now, after the disk had refused it", it->first.c_str());
        add_player_note("The save " + it->first + " that couldn't be written before is written now.");
        it = saves.erase(it);
    }
    return saves.empty();
}
// (save_commit_lock held.)
void keep_refused_save(const std::string& name, SaveChanges changes) {
    refused_saves().insert_or_assign(name, std::move(changes));
    static std::atomic<bool> trying{false};
    if (trying.exchange(true)) return;
    try {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(refused_save_wait_ms.load()));
                const std::lock_guard writing(save_commit_lock());  // (none is added between the look and the end)
                if (!try_refused_saves()) continue;
                trying = false;
                return;
            }
        }).detach();
    } catch (const std::system_error&) {
        trying = false;  // (tried at the next load, and as the program ends)
    }
}

// How a load goes about a save that is damaged: the game's own with copies to follow it (told before the game is given any of it),
// without, or one picked from a list (a replay, say: the player is told which).
enum class Damaged { asks_for_copy, goes_on, is_named };

// One load or save of the save `name` in `folder`, whose status function (`status`) and file function (`file_function`) are
// the game's: `saving` says which. `buffer` is the game's CellSaveDataSetBuf. The utility's lock is held and the block
// cleared but for the list's step. True: a load that failed for the save's own state (a file of it gone, or the game's
// function finding it broken), not for a program holding it or for what the game asked. `damaged`: true also for a
// save holding what the game never writes (foreign_game_save, all_zeros), before the game is given any of it, but for
// goes_on. `assumed`: a save whose description is gone is there all the same, described as the game does. `chosen`: the save is
// one the list gave (a replay): never kept for later, as the one that is there may be another than the game takes it for.
// A save that can't be looked at as the game writes it (its drive away, its description held by another program), one the game has
// read or made before, is asked of the game as a new one, which it gives whole, and kept to be written later (keep_refused_save). It
// was told of an error before its own function ran, and there was nothing to keep.
bool load_or_save_in(Cpu& c, bool saving, const std::string& name, const stdfs::path& folder, uint32_t buffer, uint32_t status, uint32_t file_function,
                     Damaged damaged_save = Damaged::goes_on, bool assumed = false, bool chosen = false) {
    std::error_code error;
    std::optional<ScopedBlocking> looking;  // (the core token given up while the disk is looked at, until the game's function)
    looking.emplace();
    auto& unread = qilin::saves::unread_saves();
    // A save that is there and can't be opened (another program holds it) is never one that isn't: told so, the game
    // made a new one, whose first save went over the player's.
    const auto cannot_read = [&](const std::string& file) {
        qilin::rt::log("save data %s: %s is there but can't be read (another program may have it open): the game is told so, "
                       "and the save isn't written until it has been read", name.c_str(), file.c_str());
        if (saving) unread.not_written(folder);
        else unread.add(folder), unread_files()[folder].insert(file);
        c.r[3] = kErrorAccess;
    };
    bool away = !saves_within_reach();
    bool description_held = false;  // (its description, by another program, waited for already)
    const bool unread_before = unread_files().contains(folder);
    // (One from the list isn't taken: with nothing of the drive's to list, the name may be another replay's there.)
    if (away && saving && !chosen && !unread_before) {
        qilin::rt::log("save data %s: the folder %s isn't there (its drive away?): what the game saves is kept until it is", name.c_str(),
                       qilin::utf8_path(game().hdd).c_str());
    } else if (away) {
        qilin::rt::log("save data %s: the folder %s isn't there (its drive away?): the game is told that the save can't be read", name.c_str(),
                       qilin::utf8_path(game().hdd).c_str());
        if (!saving) unread.add_away(folder), unread_files()[folder].insert("PARAM.SFO");
        say_saves_away();
        c.r[3] = kErrorAccess;
        return false;
    }
    if (!saving) try_refused_saves(name);  // (the game's last save of it, before an older one is read)
    Readable description_there = away ? Readable::missing : readable(folder / "PARAM.SFO");
    if (description_there == Readable::no) {
        if (!saving || unread_before || chosen) return cannot_read("PARAM.SFO"), false;
        qilin::rt::log("save data %s: PARAM.SFO is there but can't be read (another program may have it open): what the game saves is kept until it can", name.c_str());
        description_there = Readable::missing;
        description_held = true;
    }
    if (saving && !away && unread_before && stdfs::symlink_status(folder, error).type() == stdfs::file_type::not_found) {
        // (Its drive was away at the load, and there is no such save on it: a new player's, who else couldn't save until the next start.)
        unread.read(folder), unread_files().erase(folder);
    }
    if (saving && unread.refuses(folder)) {
        qilin::rt::log("save data %s: not written: the game couldn't read it, and hasn't since", name.c_str());
        c.r[3] = kErrorAccess;
        return false;
    }
    bool exists = description_there == Readable::yes;
    std::optional<qilin::Sfo> described;
    if (exists) {
        // A description that isn't one (a broken save) is a save that isn't there: the game makes a new one, and
        // the broken files are kept in the save's history when it does. (It stopped the game.)
        std::string why;
        if (!read_description(folder / "PARAM.SFO", described, why)) {
            if (!saving || chosen) return cannot_read("PARAM.SFO"), false;
            description_held = true;
            exists = false;
        } else if (!described) {
            qilin::rt::log("save data %s: its PARAM.SFO can't be read (%s): the game is told it isn't there", name.c_str(), why.c_str());
            exists = false;
        }
    }
    if (!exists && assumed) {
        exists = true;
        described.emplace();
        described->entries.push_back({"SAVEDATA_LIST_PARAM", false, 0, "SYSTEM"});
        described->entries.push_back({"SUB_TITLE", false, 0, "Play Data"});
        described->entries.push_back({"TITLE", false, 0, "RIDGE RACER 7"});
    }

    const uint32_t result = g_block + kBlockResult, get = g_block + kBlockGet, set = g_block + kBlockSet, file_get = g_block + kBlockFileGet,
                   file_set = g_block + kBlockFileSet;
    {
        const RendererGuestWrite write(result, kBlockListGet - kBlockResult);
        std::memset(guest_memory() + result, 0, kBlockListGet - kBlockResult);
    }

    // What is there: the space free, whether the save is new, its name, its description, its files.
    const stdfs::space_info space = stdfs::space(game().hdd, error);
    const uint32_t free_kb = clamp_kilobytes(room_to_tell_kb(space, error));
    // CellSaveDataSetBuf: fileListMax at 4, bufSize at 32, buf at 36. The list is kept within the buffer the game gave as
    // well as its count (entries past bufSize were written over whatever the game keeps after its buffer).
    const uint32_t list = load32(buffer + 36);
    const uint32_t list_room = list_capacity(list, load32(buffer + 4), load32(buffer + 32), kFileEntry);
    uint32_t files = 0, listed = 0, size_kb = 0, system_kb = 0;
    if (exists) {
        const uintmax_t system_bytes = stdfs::file_size(folder / "PARAM.SFO", error);
        if (!error) system_kb = kilobytes(system_bytes);
        struct SaveFile { std::string name; stdfs::directory_entry entry; };
        std::vector<SaveFile> entries;
        for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            std::error_code entry_error;
            if (!stdfs::is_regular_file(it->symlink_status(entry_error))) continue;
            std::string filename = guest_filename(it->path());
            if (good_file_name(filename)) entries.push_back({std::move(filename), *it});
        }
        std::ranges::sort(entries, {}, &SaveFile::name);
        for (const auto& [filename, dir_entry] : entries) {
            std::error_code entry_error;
            const uintmax_t bytes = dir_entry.file_size(entry_error);
            if (entry_error) continue;
            size_kb = clamp_kilobytes(static_cast<uintmax_t>(size_kb) + kilobytes(bytes));
            ++files;
            if (listed < list_room) {
                const uint32_t entry = list + listed * kFileEntry;
                const auto content = std::ranges::find(kContentNames, std::string_view(filename));
                const uint32_t type = content == std::end(kContentNames) ? 0 : static_cast<uint32_t>(content - std::begin(kContentNames)) + 2;
                const RendererGuestWrite write(entry, kFileEntry);
                std::memset(guest_memory() + entry, 0, kFileEntry);
                store32(entry, type);
                store64(entry + 8, bytes);
                put_string(entry + 40, filename, 13);
                ++listed;
            }
        }
    }
    {
        const RendererGuestWrite write(get, kGetFileList + 4);
        store32(get + kGetFree, free_kb);
        store32(get + kGetIsNew, exists ? 0 : 1);
        std::memcpy(guest_memory() + get + kGetDirName, name.data(), name.size());
        if (described) {
            const uint32_t param = get + kGetParam;
            put_string(param + kParamTitle, described->text("TITLE").value_or(""), 128);
            put_string(param + kParamSubTitle, described->text("SUB_TITLE").value_or(""), 128);
            put_string(param + kParamDetail, described->text("DETAIL").value_or(""), 1024);
            store32(param + kParamAttribute, described->number("ATTRIBUTE").value_or(0));
            store32(param + kParamParental, described->number("PARENTAL_LEVEL").value_or(0));
            put_string(param + kParamList, described->text("SAVEDATA_LIST_PARAM").value_or(""), 8);
        }
        store32(get + kGetBind, 0);
        store32(get + kGetSizeKb, clamp_kilobytes(static_cast<uintmax_t>(size_kb) + system_kb));
        store32(get + kGetSysSizeKb, system_kb);
        store32(get + kGetFileNum, files), store32(get + kGetFileListNum, listed), store32(get + kGetFileList, listed ? list : 0);
    }

    looking.reset();
    const int32_t answer = call_game(c, status, result, get, set);
    qilin::rt::log("save data %s: %s; %s, the game answers %d", name.c_str(), exists ? "there" : "not there", saving ? "saving" : "loading", answer);
    if (answer < 0) {
        c.r[3] = kErrorCallbackResult;  // the game knows why from its own answer
        return !saving && exists && broken(answer);
    }
    if (answer > kResultLastNoConfirm) {
        c.r[3] = kErrorParam;
        return false;
    }
    // The game's "that's all" (OK_LAST): its file function isn't called. Loading, there is nothing to read, there or not (a
    // save not there with this answer stopped the game below); saving, only the description is written.
    const bool last = answer == kResultLast || answer == kResultLastNoConfirm;
    if (!saving && last) {
        c.r[3] = kOk;  // nothing to read
        return false;
    }
    if (!saving && !exists) {
        c.r[3] = kErrorNoData;
        return false;
    }
    const uint32_t description = load32(set);  // CellSaveDataStatSet: setParam at 0, reCreateMode at 4, indicator at 8
    const uint32_t recreate = load32(set + 4);
    if (saving) {
        if ((recreate & 0xffff) > kRecreateYesResetOwner || (!last && !exists && !description) ||
            (description && !guest_span(description, kParamList + 8))) {
            c.r[3] = kErrorParam;
            return false;
        }
    }

    // The files, one call at a time, until the game says it is done.
    SaveChanges changes(folder);
    // reCreateMode YES (and YES_RESET_OWNER): the save is made again, its files gone before the game's file calls
    // write the new ones (refused as a bad parameter before, so a game asking for a fresh save got an error).
    const bool made_again = saving && ((recreate & 0xffff) == kRecreateYes || (recreate & 0xffff) == kRecreateYesResetOwner);
    if (saving && !made_again) {
        // (On top of what the disk refused of it before: the files only that one wrote went, and this one's fitted none that were there.)
        const ScopedBlocking blocking;
        const std::lock_guard writing(save_commit_lock());
        if (const auto before = refused_saves().find(name); before != refused_saves().end()) changes = before->second;
    }
    if (made_again && exists) {
        std::error_code listing;
        for (std::filesystem::directory_iterator it(folder, listing), end; !listing && it != end; it.increment(listing)) {
            std::error_code kind;
            if (!it->is_regular_file(kind) || SaveChanges::temporary(it->path().filename())) continue;
            const std::string file = qilin::utf8_path(it->path().filename());
            if (file != "PARAM.SFO") changes.remove(file);
        }
    }
    bool controller_file_changed = false;
    for (unsigned calls = 0; !last; ++calls) {
        if (calls > 1000) {
            c.r[3] = kErrorCallbackResult;
            return false;
        }
        {
            const RendererGuestWrite write(file_set, 64);
            std::memset(guest_memory() + file_set, 0, 64);
        }
        const int32_t r = call_game(c, file_function, result, file_get, file_set);
        if (r < 0) {
            c.r[3] = kErrorCallbackResult;
            return !saving && broken(r);
        }
        if (r == kResultLast || r == kResultLastNoConfirm) break;
        const uint32_t operation = load32(file_set + kFileOperation), type = load32(file_set + kFileType);
        if (r != kResultNext || operation > 3 || type > 5) {
            c.r[3] = kErrorParam;
            return false;
        }
        const std::string file = type >= 2 && type <= 5 ? std::string(kContentNames[type - 2]) : guest_string(load32(file_set + kFileName), 13);
        const uint32_t offset = load32(file_set + kFileOffset), size = load32(file_set + kFileSize), room = load32(file_set + kFileBufferSize),
                       data = load32(file_set + kFileBuffer);
        const bool invalid_buffer = size > room || (size && !guest_span(data, size));
        if (!good_file_name(file) || (operation != 2 && invalid_buffer)) {
            c.r[3] = kErrorParam;
            return false;
        }
        const bool controller_file = name == kGameSave && file == kGameFile;
        uint32_t done = 0;
        switch (operation) {
        case 0: {  // read
            bool held = false;
            const auto bytes = [&] {
                const ScopedBlocking blocking;
                held = !changes.has(file) && readable(folder / file) == Readable::no;
                return held ? decltype(changes.read(file, offset, size)){} : changes.read(file, offset, size);
            }();
            // (Opened, and still not read: part of it locked, or a cloud folder's file that isn't on this computer just now. It is
            // there, so it is no damaged save, whose copy would take its place.)
            if (held || (!bytes && !changes.has(file) && readable(folder / file, true) != Readable::missing)) return cannot_read(file), false;
            if (!bytes) {
                // A save cut short (its PARAM.SFO there, a file of it not: a copy that stopped part way, a file moved away)
                // is an error the game is given, as a write that fails is: it stopped the game at every start, with no way
                // past it but finding the save folder by hand.
                qilin::rt::log("save data %s: %s isn't there to read: the save is incomplete, and the game is told it can't be read "
                               "(moving %s away lets the game make a new one)", name.c_str(), file.c_str(), qilin::utf8_path(folder).c_str());
                c.r[3] = kErrorAccess;
                return !saving;
            }
            const auto zeros_to_its_end = [&] {  // (the game may ask for a file's head alone, whose own bytes may be zeros)
                if (bytes->empty() || bytes->find_first_not_of('\0') != bytes->npos) return false;
                const ScopedBlocking blocking;
                const auto whole = read_whole_file(folder / file);
                return whole && all_zeros(*whole);
            };
            if (!saving && !offset && !changes.has(file) && (controller_file ? foreign_game_save(*bytes) : zeros_to_its_end())) {
                if (controller_file) qilin::rt::log("save data %s: %s doesn't begin as the game's do: damaged, or still encrypted by the PS3 it was made on", name.c_str(), file.c_str());
                else qilin::rt::log("save data %s: %s is all zeros: damaged (a power cut, say)", name.c_str(), file.c_str());
                if (damaged_save != Damaged::goes_on) {
                    c.r[3] = kErrorAccess;
                    return true;
                }
                {
                    // (Kept apart from the five copies, which the game's next saves push out. Not again if it is the last kept.)
                    const ScopedBlocking blocking;
                    const stdfs::path damaged = game().hdd.parent_path() / "save-history" / name / "damaged";
                    std::string why;
                    if (read_whole_file(damaged / "1" / qilin::native_path(file)) != *bytes && !keep_save_history(folder, damaged, 3, &why))
                        qilin::rt::log("save data %s: it can't be kept in save-history (%s)", name.c_str(), why.c_str());
                }
                add_player_note("The save " + name + " can't be used: it is damaged, or still encrypted by the PS3 it was made on.\nThe game starts anew. The save is kept in the folder save-history.");
            }
            file_was_read(folder, file);
            done = static_cast<uint32_t>(bytes->size());
            if (done) {
                const RendererGuestWrite write(data, done);
                std::memcpy(guest_memory() + data, bytes->data(), done);
            }
            if (controller_file && !controller_file_changed && !offset && done)
                note_controller_config(controller_config_in_save(reinterpret_cast<const uint8_t*>(bytes->data()), done));
            break;
        }
        case 1: case 3: {  // write, emptying the file first (1) or not (3)
            renderer_guest_access(data, size);
            if (!changes.write(file, offset, guest_memory() + data, size, operation == 1)) {
                c.r[3] = kErrorAccess;
                return false;
            }
            done = size;
            controller_file_changed |= controller_file;
            break;
        }
        case 2:  // delete
            changes.remove(file);
            controller_file_changed |= controller_file;
            break;
        }
        {
            const RendererGuestWrite write(file_get, 4);
            store32(file_get, done);  // CellSaveDataFileGet: excSize, what the operation did
        }
        qilin::rt::log("save data %s: %s %s, %u bytes", name.c_str(), operation == 0 ? "read" : operation == 2 ? "deleted" : "wrote", file.c_str(), done);
    }
    // Saving: the description, as the console keeps it beside the files.
    if (saving && description) {
        qilin::Sfo sfo;
        sfo.entries.push_back({"ACCOUNT_ID", false, 0, ""});
        sfo.entries.push_back({"ATTRIBUTE", true, load32(description + kParamAttribute), {}});
        sfo.entries.push_back({"CATEGORY", false, 0, "SD"});
        sfo.entries.push_back({"DETAIL", false, 0, guest_string(description + kParamDetail, 1024)});
        sfo.entries.push_back({"PARAMS", false, 0, ""});
        sfo.entries.push_back({"PARAMS2", false, 0, ""});
        sfo.entries.push_back({"PARENTAL_LEVEL", true, load32(description + kParamParental), {}});
        sfo.entries.push_back({"SAVEDATA_DIRECTORY", false, 0, name});
        sfo.entries.push_back({"SAVEDATA_LIST_PARAM", false, 0, guest_string(description + kParamList, 8)});
        sfo.entries.push_back({"SUB_TITLE", false, 0, guest_string(description + kParamSubTitle, 128)});
        sfo.entries.push_back({"TITLE", false, 0, guest_string(description + kParamTitle, 128)});
        const std::vector<uint8_t> bytes = sfo.bytes();
        if (bytes.empty()) { c.r[3] = kErrorParam; return false; }
        changes.describe(std::string(bytes.begin(), bytes.end()));
        qilin::rt::log("save data %s: described as \"%s\"", name.c_str(), guest_string(description + kParamTitle, 128).c_str());
    }
    // Now to the disk, whole: the save as it was into its history, then the files.
    if (!changes.empty()) {
        const auto from = std::chrono::steady_clock::now();
        std::string why;
        bool written = false;
        {
            // The disk's part (the history's copy, the files, their syncs: 130 ms seen on a hard disk) blocks as a
            // console's save does, so the core token is given up for it, as a file read gives it up: before the
            // lock, so it is taken back after it. Nothing here touches guest memory or calls the game.
            const ScopedBlocking blocking;
            const std::lock_guard writing(save_commit_lock());
            // (Its copy for the history would wait for the same file as long again.)
            if (description_held && readable(folder / "PARAM.SFO", true) == Readable::no) why = "another program is using its PARAM.SFO";
            else written = write_save(changes, folder, history_of(name), &why);
            // (Refused, it is tried again on its own; written, it is newer than one refused before.)
            // (A replay isn't kept: by then another may be in the slot the player chose.)
            if (written) refused_saves().erase(name);
            else if (!chosen) keep_refused_save(name, changes);
        }
        if (!written) {
            qilin::rt::log("save data %s: couldn't be written whole (%s): the game is told so%s", name.c_str(), why.c_str(), chosen ? "" : ", and it is tried again");
            qilin::saves::unread_saves().failed(name, why);
            c.r[3] = kErrorAccess;
            return false;
        }
        if (controller_file_changed) {
            const auto bytes = changes.read(std::string(kGameFile));
            if (bytes) note_controller_config(controller_config_in_save(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()));
        }
        qilin::rt::log("save data %s: written (with its history) in %.1f ms", name.c_str(),
                       std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
    }
    c.r[3] = kOk;
    return false;
}

void load_or_save(Cpu& c, bool saving, const std::string& name, uint32_t buffer, uint32_t status, uint32_t file_function, bool chosen = false) {
    load_or_save_in(c, saving, name, savedata_folder() / name, buffer, status, file_function, Damaged::goes_on, false, chosen);
}

// Whether a save's folder holds files without the description that makes a save of them, or one that can't be made out (a
// copy cut short, a power cut on a disk that lost it): the game would take the save for one that was never made. A
// description another program holds is neither.
bool description_lost(const stdfs::path& folder) {
    std::error_code error;
    if (!stdfs::is_directory(folder, error)) return false;
    const Readable there = readable(folder / "PARAM.SFO");
    if (there == Readable::no) return false;
    if (there == Readable::yes) {
        std::optional<qilin::Sfo> sfo;
        std::string why;
        return read_description(folder / "PARAM.SFO", sfo, why) && !sfo;
    }
    // (Only a file such as the game writes: what the system leaves in a folder, a desktop.ini or a .DS_Store, brought back a save
    // the player had deleted.)
    for (stdfs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code kind;
        if (stdfs::is_regular_file(it->symlink_status(kind)) && good_file_name(guest_filename(it->path()))) return true;
    }
    return false;
}

// Whether every file of a copy can be opened (each waited for, as the save's own are).
bool copy_readable(const stdfs::path& copy) {
    std::error_code error;
    for (stdfs::directory_iterator it(copy, error), end; !error && it != end; it.increment(error))
        if (readable(it->path()) == Readable::no) return false;
    return !error;
}

// What a damaged save of `history` may be followed by: its copies, the newest first, and among them, by when they were made, the
// saves found damaged before. One of those may be another disc's or another version's of the game, good to that one only: played
// again, it finds its own save there, not one older. None of a save the player deleted, nor older than that.
std::vector<stdfs::path> copies_of(const stdfs::path& history) {
    std::vector<stdfs::path> copies;
    const auto there = [](const stdfs::path& copy) {
        std::error_code error;
        return stdfs::is_directory(copy, error);
    };
    for (stdfs::path& copy : waiting_copies(history))
        if (!copy_deleted(copy)) copies.push_back(std::move(copy));
    for (int n = 1; n <= SaveChanges::kHistory; ++n)
        if (stdfs::path copy = history / std::to_string(n); there(copy) && !copy_deleted(copy)) copies.push_back(std::move(copy));
    auto place = copies.begin();
    for (int n = 1; n <= 3; ++n) {
        stdfs::path copy = history / "damaged" / std::to_string(n);
        if (!there(copy) || copy_deleted(copy)) continue;
        const auto made = copy_time(copy);
        while (place != copies.end() && copy_time(*place) >= made) ++place;
        place = copies.insert(place, std::move(copy)) + 1;
    }
    for (const char* const dated : {"day", "week"})  // (older, and rather than none)
        if (stdfs::path copy = history / dated; there(copy) && !copy_deleted(copy)) copies.push_back(std::move(copy));
    return copies;
}

// Whether a save without its description is the game's play data all the same: the one file it writes, beginning as it does.
bool play_data_without_description(const stdfs::path& folder) {
    if (!description_lost(folder)) return false;
    const auto bytes = read_whole_file(folder / kGameFile);
    return bytes && !foreign_game_save(*bytes) && bytes->size() > kControllerConfigAt;
}

// The game's own save, loaded as it starts. One found damaged, by the game itself or for a file of it that is gone, is
// followed by the copies kept of it (save-history, the newest first) until the game takes one, which is then put in the
// save's place, the damaged one kept beside the copies. (The game was only told that its save is broken: it began anew,
// and its first saves pushed the good copies out of the history one after the other.) With no copy it takes, all is as
// if none had been tried: the damaged save is what the game answers last.
void load_with_copies(Cpu& c, const std::string& name, uint32_t buffer, uint32_t status, uint32_t file_function) {
    const stdfs::path folder = savedata_folder() / name, history = game().hdd.parent_path() / "save-history" / name;
    Damaged judge = Damaged::asks_for_copy;
    bool assumed = false;
    const auto load = [&](const stdfs::path& from) {
        clear_block();
        return load_or_save_in(c, false, name, from, buffer, status, file_function, judge, assumed && from == folder);
    };
    std::vector<stdfs::path> copies;
    bool lost = false;
    {
        const ScopedBlocking blocking;
        copies = copies_of(history);
        lost = description_lost(folder);
        // (The play data itself, copied in without the file beside it, say: the game began anew over it, or went on with an older copy.)
        assumed = lost && play_data_without_description(folder);
    }
    if (assumed) {
        qilin::rt::log("save data %s: without a PARAM.SFO that can be read: its GAME is the game's, and is loaded", name.c_str());
        lost = false;
    }
    if (lost && copies.empty()) {
        qilin::rt::log("save data %s: without a PARAM.SFO that can be read: the game begins anew", name.c_str());
        add_player_note("The save " + name + " can't be used: its file PARAM.SFO is missing or damaged.\nThe game starts anew. What is there is kept in the folder save-history once the game saves.");
        lost = false;
    }
    if (copies.empty()) judge = Damaged::goes_on;
    if (!lost && !load(folder)) return;
    for (const stdfs::path& copy : copies) {
        const std::string number = qilin::utf8_path(copy.lexically_relative(history));
        {
            const ScopedBlocking blocking;
            // (One that can't be opened now, or is damaged too, isn't tried: nothing is said of a copy as of the save.)
            if (readable(copy / "PARAM.SFO") != Readable::yes || !copy_readable(copy) || description_lost(copy)) continue;
        }
        qilin::rt::log("save data %s: damaged; the game is given copy %s of it (save-history)", name.c_str(), number.c_str());
        if (load(copy) || c.r[3] != kOk) continue;
        std::string why;
        bool put = false;
        {
            const ScopedBlocking blocking;
            const std::lock_guard writing(save_commit_lock());
            qilin::host::write_posted();
            const qilin::host::WriteRunning running;
            put = replace_damaged_save(folder, copy, history / "damaged", &why);
        }
        qilin::saves::unread_saves().read(copy), unread_files().erase(copy);
        qilin::saves::unread_saves().read(folder), unread_files().erase(folder);
        if (put) qilin::rt::log("save data %s: copy %s is good and takes its place; the damaged one is kept in save-history", name.c_str(), number.c_str());
        else qilin::rt::log("save data %s: copy %s is good and the game goes on with it, but it couldn't be put in the save's place (%s)", name.c_str(), number.c_str(), why.c_str());
        c.r[3] = kOk;
        add_player_note("The save " + name + " was damaged: the game goes on with the copy kept before it.\nThe damaged one is in the folder save-history.");
        return;
    }
    judge = Damaged::goes_on;
    if (!copies.empty()) load(folder);
}

// One automatic load or save: `saving` says which.
// cellSaveDataAutoLoad / cellSaveDataAutoSave(version, const char* folder name, error dialogs, CellSaveDataSetBuf* buffer, status function,
// file function, container)
void auto_load_or_save(Cpu& c, bool saving) {
    const uint32_t name_at = static_cast<uint32_t>(c.r[4]), buffer = static_cast<uint32_t>(c.r[6]), status = static_cast<uint32_t>(c.r[7]),
                   file_function = static_cast<uint32_t>(c.r[8]);
    if (!name_at || !guest_span(buffer, 40) || !guest_span(status, 8) || !guest_span(file_function, 8)) {
        c.r[3] = kErrorParam;
        return;
    }
    const std::string name = guest_string(name_at, 32);
    if (!good_name(name)) {
        c.r[3] = kErrorParam;
        return;
    }
    if (game().hdd.empty()) fatal("the game uses its save (%s), and this run has no hard disk folder", name.c_str());
    const std::unique_lock lock(g_save_gate, std::try_to_lock);
    if (!lock) { c.r[3] = kErrorBusy; return; }
    if (!saving) return load_with_copies(c, name, buffer, status, file_function);
    clear_block();
    load_or_save(c, saving, name, buffer, status, file_function);
}
void cellSaveDataAutoLoad(Cpu& c) { auto_load_or_save(c, false); }
void cellSaveDataAutoSave(Cpu& c) { auto_load_or_save(c, true); }

// The list and fixed forms (the replays): the save chosen from those listed, then loaded or written as an automatic
// one is. cellSaveDataListLoad / ListSave / FixedSave(version, CellSaveDataSetList*, CellSaveDataSetBuf*, list (or fixed)
// function, status function, file function, container)
void chosen_load_or_save(Cpu& c, bool saving, bool fixed) {
    const uint32_t set_list = static_cast<uint32_t>(c.r[4]), buffer = static_cast<uint32_t>(c.r[5]), choose = static_cast<uint32_t>(c.r[6]),
                   status = static_cast<uint32_t>(c.r[7]), file_function = static_cast<uint32_t>(c.r[8]);
    if (!guest_span(set_list, kListPrefix + 4) || !guest_span(buffer, 40) ||
        !guest_span(choose, 8) || !guest_span(status, 8) || !guest_span(file_function, 8)) {
        c.r[3] = kErrorParam;
        return;
    }
    if (game().hdd.empty()) fatal("the game uses its saves, and this run has no hard disk folder");
    const std::unique_lock lock(g_save_gate, std::try_to_lock);
    if (!lock) { c.r[3] = kErrorBusy; return; }
    clear_block();
    const auto name = choose_save(c, saving, fixed, set_list, buffer, choose);
    if (!name) return;
    qilin::rt::log("save data %s: taken from the list", name->c_str());
    const stdfs::path folder = savedata_folder() / *name;
    if (saving || !load_or_save_in(c, false, *name, folder, buffer, status, file_function, Damaged::is_named)) {
        if (saving) load_or_save(c, true, *name, buffer, status, file_function, true);
        return;
    }
    // (The game says no more than that it can't load, and not which. None of its copies is given in its place: each is another
    // replay, which this one was written over.)
    const ScopedBlocking blocking;
    add_player_note(save_words(folder, *name) + " can't be loaded: it is damaged, or a file of it is missing.\nThe other saves in the list aren't touched.");
}
void cellSaveDataListLoad(Cpu& c) { chosen_load_or_save(c, false, false); }
void cellSaveDataListSave(Cpu& c) { chosen_load_or_save(c, true, false); }
void cellSaveDataFixedSave(Cpu& c) { chosen_load_or_save(c, true, true); }

// The saves there are to delete, the newest first: those that can't be read, or aren't whole, too.
std::vector<DeletableSave> deletable_saves() {
    std::vector<std::pair<stdfs::file_time_type, DeletableSave>> found;
    std::error_code error;
    for (stdfs::directory_iterator it(savedata_folder(), error), end; !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        const std::string name = guest_filename(it->path());
        if (!it->is_directory(entry_error) || !good_name(name)) continue;
        const std::string words = readable(it->path() / "PARAM.SFO", true) == Readable::yes ? save_words(it->path(), name) : name;
        const auto written = copy_time(it->path());
        if (written == stdfs::file_time_type::min()) continue;  // (no file in it)
        found.push_back({written, {name, words + ", saved " + time_words(written), name.ends_with("GAME")}});
    }
    std::ranges::stable_sort(found, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second.name < b.second.name; });
    std::vector<DeletableSave> saves;
    for (auto& [time, save] : found) saves.push_back(std::move(save));
    return saves;
}

// The screen for deleting saves, between the game's thread, which waits in cellSaveDataDelete, and the window's, which shows it.
struct DeleteAsked {
    std::mutex lock;
    std::condition_variable answered;
    DeleteScreen screen;
    bool open = false, have = false;
    std::string save;  // the player's answer: the save to delete, or "" to go back
};
DeleteAsked& delete_asked() {
    static auto& asked = *new DeleteAsked;  // (never destroyed: the game's thread may wait in it as the program ends)
    return asked;
}

// cellSaveDataDelete(container): the console's own screen for deleting the game's saves, here the menu's (menu.cpp), shown
// until the player goes back. Whatever became of the saves, the game is told that the player backed out (1), which is how a
// console's screen is left: its Save menu (USA 01.02: 00032e04, 0003e454) goes on for that answer alone. At 0 (deleted) and at
// any error it stays dark and waits for good. The screen has said what was deleted, what couldn't be and that there is nothing.
void cellSaveDataDelete(Cpu& c) {
    if (game().hdd.empty()) fatal("the game deletes its saves, and this run has no hard disk folder");
    const std::unique_lock lock(g_save_gate, std::try_to_lock);
    c.r[3] = kReturnCancel;
    if (!lock) {
        qilin::rt::log("save data: the screen for deleting saves isn't shown: another of the save utility's calls is under way");
        return;
    }
    const ScopedBlocking blocking;  // (the player's time, and the disk's)
    DeleteAsked& asked = delete_asked();
    for (std::string note;;) {
        std::vector<DeletableSave> saves = deletable_saves();
        std::string name;
        {
            std::unique_lock hold(asked.lock);
            static uint64_t last = 0;
            asked.screen = {++last, saves, note};
            asked.open = true, asked.have = false;
            asked.answered.wait(hold, [&] { return asked.have; });
            name = std::exchange(asked.save, {});
            // (Only one that was shown. The screen stays while it is being deleted: closed, it let the game go on and came up again.)
            if (name.empty() || std::ranges::find(saves, name, &DeletableSave::name) == saves.end()) {
                asked.open = false;
                break;
            }
        }
        const stdfs::path folder = savedata_folder() / name;
        std::string why;
        bool gone = false;
        const auto from = std::chrono::steady_clock::now();
        {
            const std::lock_guard writing(save_commit_lock());
            qilin::host::write_posted();
            const qilin::host::WriteRunning running;
            gone = delete_save(savedata_folder(), game().hdd.parent_path() / "save-history", name, &why);
            // (Before the lock is let go: the thread that tries refused saves again waits for it, and made the deleted save anew.)
            if (gone) refused_saves().erase(name);
        }
        if (gone) {
            // (Another save of its name has nothing to do with one that couldn't be read.)
            qilin::saves::unread_saves().read(folder), unread_files().erase(folder);
            qilin::rt::log("save data %s: deleted by the player in %.0f ms; its copy is in save-history", name.c_str(),
                           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
            note = "The save " + name + " was deleted. Save recovery in the settings can bring it back.";
        } else {
            qilin::rt::log("save data %s: the player deletes it, and it can't be (%s)", name.c_str(), why.c_str());
            note = "The save " + name + " couldn't be deleted (" + why + "): it is as it was.";
        }
    }
}

constexpr NativeImport kImports[] = {
    {"cellSysutil", "cellSaveDataAutoLoad", cellSaveDataAutoLoad},
    {"cellSysutil", "cellSaveDataAutoSave", cellSaveDataAutoSave},
    {"cellSysutil", "cellSaveDataListLoad", cellSaveDataListLoad},
    {"cellSysutil", "cellSaveDataListSave", cellSaveDataListSave},
    {"cellSysutil", "cellSaveDataFixedSave", cellSaveDataFixedSave},
    {"cellSysutil", "cellSaveDataDelete", cellSaveDataDelete},
};

}  // namespace

stdfs::path savedata_folder(const stdfs::path& hdd) {
    char user[16];
    std::snprintf(user, sizeof user, "%08u", kUser);
    return hdd / "home" / user / "savedata";
}

bool delete_screen(DeleteScreen& shown) {
    DeleteAsked& asked = delete_asked();
    const std::lock_guard hold(asked.lock);
    if (!asked.open) return false;
    if (shown.id != asked.screen.id) shown = asked.screen;
    return true;
}

void answer_delete_screen(uint64_t id, const std::string& save) {
    DeleteAsked& asked = delete_asked();
    {
        const std::lock_guard hold(asked.lock);
        if (!asked.open || asked.have || asked.screen.id != id) return;
        asked.save = save, asked.have = true;
    }
    asked.answered.notify_all();
}

void pick_screen_drawn(bool can) {
    PickAsked& asked = pick_asked();
    {
        const std::lock_guard hold(asked.lock);
        asked.drawn = can;
        if (can || !asked.open || asked.have) return;
        // (Nothing is written over that the player was asked about and hadn't answered: as if they went back.)
        const PickableSave& at = asked.screen.saves[asked.screen.cursor];
        asked.save = asked.screen.saving && !at.fresh ? std::string() : at.name, asked.have = true;
    }
    asked.answered.notify_all();
}

bool pick_screen(PickScreen& shown) {
    PickAsked& asked = pick_asked();
    const std::lock_guard hold(asked.lock);
    if (!asked.open) return false;
    if (shown.id != asked.screen.id) shown = asked.screen;
    return true;
}

void answer_pick_screen(uint64_t id, const std::string& name) {
    PickAsked& asked = pick_asked();
    {
        const std::lock_guard hold(asked.lock);
        if (!asked.open || asked.have || asked.screen.id != id) return;
        // (Only one that was shown: another name would be written over unseen.)
        if (!name.empty() && std::ranges::find(asked.screen.saves, name, &PickableSave::name) == asked.screen.saves.end()) return;
        asked.save = name, asked.have = true;
    }
    asked.answered.notify_all();
}

bool write_refused_saves() { return try_refused_saves(); }

void add_player_note(const std::string& note) {
    const std::lock_guard lock(g_list_note_lock);
    if (g_list_note == note) return;
    g_list_note += (g_list_note.empty() ? "" : "\n") + note;
}

std::span<const NativeImport> savedata_imports() { return kImports; }

std::string take_save_note() {
    // (Both together: the screen shows one message, and the second at once took the first one's place.)
    std::string note = qilin::saves::unread_saves().take_note();
    const std::lock_guard lock(g_list_note_lock);
    if (!note.empty() && !g_list_note.empty()) note += '\n';
    return note + std::exchange(g_list_note, {});
}

int game_controller_config() { return g_controller_config.load(); }

int controller_config_in_save(const uint8_t* game, size_t size) {
    if (!game || size <= kControllerConfigAt) return 0;
    const uint8_t config = game[kControllerConfigAt];
    return config >= 1 && config <= 5 ? config : 0;
}

}  // namespace rr7
