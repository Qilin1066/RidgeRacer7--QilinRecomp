// A save's files changed whole (save_files.hpp): writes at offsets read back as a seek and a write leave a file, nothing
// reaches the disk before the commit, the commit keeps the save as it was in its history (five copies, the newest first)
// and leaves no temporaries, and a temporary a crash left is not taken for one of the save's files. No game.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <string_view>
#include <vector>
#include <optional>
#include <random>
#include <string>
#include <thread>

#include "save_files.hpp"
#include "save_zip.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using rr7::SaveChanges;
namespace stdfs = std::filesystem;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "save_files_test: %s\n", what);
    ++failures;
}
std::string text(const std::optional<std::string>& bytes) { return bytes ? *bytes : std::string("(none)"); }
const uint8_t* u8(const char* s) { return reinterpret_cast<const uint8_t*>(s); }

// A zip as the phone's "Back up saves" writes one (packed, each file's sizes after it): savedata/BLJS10001GAME/ with GAME,
// ICON0.PNG and PARAM.SFO.
constexpr std::string_view kPhoneZip =
    "504b030414000800080083909e5d0000000000000000000000001b00000073617665646174612f424c4a53313030303147414d452f47414d452b6728"
    "c8c8cf4b55c8492c18d41800504b0708e95ccab10f000000a8000000504b030414000800080083909e5d000000000000000000000000200000007361"
    "7665646174612f424c4a53313030303147414d452f49434f4e302e504e472bc84c2e292d4a0500504b0708894fdb160900000007000000504b030414"
    "000800080083909e5d0000000000000000000000002000000073617665646174612f424c4a53313030303147414d452f504152414d2e53464f630808"
    "762bc8c8cf4b0500504b0708f39d7efa0b00000009000000504b0102140014000800080083909e5de95ccab10f000000a80000001b00000000000000"
    "0000000080010000000073617665646174612f424c4a53313030303147414d452f47414d45504b0102140014000800080083909e5d894fdb16090000"
    "000700000020000000000000000000000080015800000073617665646174612f424c4a53313030303147414d452f49434f4e302e504e47504b010214"
    "0014000800080083909e5df39d7efa0b000000090000002000000000000000000000008001af00000073617665646174612f424c4a53313030303147"
    "414d452f504152414d2e53464f504b05060000000003000300e5000000080100000000";
std::string from_hex(std::string_view hex) {
    const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::string bytes;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) bytes += static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1]));
    return bytes;
}
// `zip` with a name in it (in its list too) written over by another as long.
std::string renamed(std::string zip, std::string_view from, std::string_view to) {
    for (size_t at = zip.find(from); at != zip.npos; at = zip.find(from, at + to.size())) zip.replace(at, from.size(), to);
    return zip;
}

// A save brought in a zip (save_zip.hpp): damaged anywhere it is refused, and wherever the program ends on the way the save
// here is the old one or the new one, whole, with the old one kept.
void test_zip(const stdfs::path& data) {
    const stdfs::path saves = data / "dev_hdd0" / "home" / "00000001" / "savedata", save = saves / "BLJS10001GAME", histories = data / "save-history",
                      its = histories / "BLJS10001GAME";
    using Files = std::map<std::string, std::string>;
    const std::string zip = from_hex(kPhoneZip);
    std::string why;
    const auto read = rr7::read_save_zip(zip, &why);
    check(read && read->size() == 1 && read->front().name == "BLJS10001GAME" && read->front().dated == "2026-12-30 18:04:06" && read->front().files.size() == 3, "the phone's zip is read");
    if (!read || read->empty()) {
        std::fprintf(stderr, "save_files_test: %s\n", why.c_str());
        return;
    }
    const Files phone = read->front().files;
    check(phone.at("GAME").starts_with(std::string_view("w\0phone lap lap ", 16)) && phone.at("GAME").size() == 168, "and unpacked");
    bool refused = true, same = true;
    for (size_t n = 0; n < zip.size(); ++n) refused = refused && !rr7::read_save_zip(zip.substr(0, n));
    for (size_t n = 0; n < zip.size(); ++n)
        for (const int bit : {0, 3, 7}) {
            std::string other = zip;
            other[n] = static_cast<char>(other[n] ^ 1 << bit);
            // (Either refused, or a byte nothing goes by, such as a date's: the same files then.)
            if (const auto got = rr7::read_save_zip(other)) same = same && got->size() == 1 && got->front().files == phone;
        }
    check(refused, "cut short anywhere, it is refused");
    check(same, "with a byte wrong anywhere, no other file comes out of it");
    const auto refuses = [&](std::string_view from, std::string_view to, const char* what) {
        why.clear();
        return !rr7::read_save_zip(renamed(zip, from, to), &why) && why.find(what) != std::string::npos;
    };
    check(refuses("savedata/BLJS10001GAME/GAME", "savedata/../BLJS10001GAME/G", "outside"), "a path that leaves the folder");
    check(refuses("savedata/BLJS10001", "savedata/BLUS99999", "no save of this game"), "another game's save");
    check(refuses("savedata/", "somedata/", "no save of this game"), "no savedata folder");
    check(refuses("GAME/GAME", "GAME/GAMX", "incomplete"), "a save without its game file");
    check(refuses("PARAM.SFO", "PARAM.SFX", "incomplete"), "a save without its description");
    check(refuses("ICON0.PNG", "ICON0:PNG", "no save of this game has"), "a name that is none of a save's");

    // (This one has a file the phone's hasn't.)
    const Files old{{"GAME", std::string("w\0computer", 10)}, {"OLDER", "older"}, {"PARAM.SFO", std::string("\0PSFcomputer", 12)}};
    const auto write = [](const stdfs::path& folder, const Files& files) {
        stdfs::create_directories(folder);
        for (const auto& [name, bytes] : files) std::ofstream(folder / name, std::ios::binary) << bytes;
    };
    const auto holds = [](const stdfs::path& folder) {
        Files files;
        std::error_code error;
        for (const auto& each : stdfs::directory_iterator(folder, error)) files[each.path().filename().string()] = rr7::read_whole_file(each.path()).value_or("?");
        return files;
    };
    const auto kept = [&](const Files& files) {
        return holds(its / "1") == files || holds(its / "2") == files;
    };
    const auto anew = [&] {
        stdfs::remove_all(data);
        write(save, old);
        std::ofstream(data / "phone.zip", std::ios::binary) << zip;
    };
    // None here yet.
    anew();
    stdfs::remove_all(save);
    auto found = rr7::save_zips(data);
    check(found.saves.size() == 1 && found.saves[0].now.empty() && found.refused.empty(), "listed, with nothing to replace");
    check(!found.saves.empty() && rr7::ask_zip_save(histories, found.saves[0], &why) && !stdfs::exists(save), "asked: nothing is written before the next start");
    check(rr7::apply_save_restores(saves, histories).size() == 1 && holds(save) == phone, "and put in place at it");
    // One here: asked, then put in place, the old one kept; and the damaged ones beside it touch nothing.
    anew();
    std::ofstream(data / "cut.ZIP", std::ios::binary) << zip.substr(0, zip.size() / 2);
    found = rr7::save_zips(data);
    check(found.saves.size() == 1 && found.saves[0].label == "BLJS10001GAME, in phone.zip, dated 2026-12-30 18:04:06" && found.saves[0].now.starts_with("20"), "both ages are told");
    check(found.refused.size() == 1 && found.refused[0] == "cut.ZIP can't be used: it is damaged, or wasn't copied whole.", "and why one can't be used");
    rr7::ZipSave cut = found.saves.empty() ? rr7::ZipSave{} : found.saves[0];
    cut.zip = data / "cut.ZIP";
    check(!rr7::ask_zip_save(histories, cut, &why) && rr7::save_restores_asked(histories).empty() && holds(save) == old, "a zip damaged since it was listed asks nothing");
    check(!found.saves.empty() && rr7::ask_zip_save(histories, found.saves[0], &why) && holds(save) == old, "asked: the save stays until the next start");
    check(rr7::apply_save_restores(saves, histories).size() == 1 && holds(save) == phone && holds(its / "1") == old, "the zip's save is in place, the old one the newest copy");
    check(rr7::apply_save_restores(saves, histories).empty() && holds(save) == phone, "once");
    // The program ended as the files were set out, after each of them: the next start leaves the save as it is.
    for (size_t n = 0; n <= phone.size(); ++n) {
        anew();
        write(its / ".restore-new", Files(phone.begin(), std::next(phone.begin(), static_cast<std::ptrdiff_t>(n))));
        check(rr7::apply_save_restores(saves, histories).empty() && holds(save) == old, "ended as it was asked: the old save");
        found = rr7::save_zips(data);
        check(!found.saves.empty() && rr7::ask_zip_save(histories, found.saves[0]) && rr7::apply_save_restores(saves, histories).size() == 1 && holds(save) == phone, "and it can be asked again");
    }
    // The program ended as it was put in place, after each step: the old save kept, each file written or removed, PARAM.SFO last.
    const std::vector<std::string> steps{"GAME", "ICON0.PNG", "OLDER", "PARAM.SFO"};
    for (size_t n = 0; n <= steps.size() + 1; ++n) {
        anew();
        write(its / ".restoring", phone);
        if (n) write(its / "1", old);
        for (size_t i = 0; i + 1 < n; ++i) {
            stdfs::remove(save / steps[i]);
            if (phone.contains(steps[i])) write(save, {{steps[i], phone.at(steps[i])}});
        }
        (void)rr7::apply_save_restores(saves, histories);
        const Files now = holds(save);
        check(now == (n < 2 ? old : phone), "ended on the way: the old save or the new one, whole");
        check(n == 0 || kept(old), "and the old one is kept");
        check(rr7::apply_save_restores(saves, histories).empty() && holds(save) == now, "and nothing is left to do");
    }
}

}  // namespace

int main() {
    const stdfs::path root = stdfs::temp_directory_path() / ("rr7_save_files_test_" + std::to_string(std::random_device{}()));
    const stdfs::path folder = root / "savedata" / "SAVE", history = root / "save-history" / "SAVE";
    stdfs::create_directories(folder);

    // A save deleted: gone as one, its copy the newest, and only the player brings it back.
    {
        const stdfs::path saves = root / "deleting", kept = root / "deleted-history", save = saves / "RACE", its = kept / "RACE";
        const auto put = [&](const char* what) {
            stdfs::create_directories(save);
            SaveChanges changes(save);
            changes.write("DATA", 0, u8(what), std::strlen(what), true);
            changes.describe("sfo");
            check(changes.commit(its), "a save to delete");
        };
        put("one"), put("two");
        std::string why;
        check(!rr7::delete_save(saves, kept, "NONE", &why) && !why.empty(), "a save that isn't there can't be deleted");
        // (One asked back before the deletion would return at the next start.)
        check(rr7::ask_save_restore(kept, rr7::save_copies(kept).front()), "a copy asked back");
        check(rr7::delete_save(saves, kept, "RACE", &why) && stdfs::is_empty(saves), "deleted, with nothing left of it");
        check(rr7::save_restores_asked(kept).empty() && rr7::apply_save_restores(saves, kept).empty() && !stdfs::exists(save), "it isn't back at the next start");
        check(text(rr7::read_whole_file(its / "1" / "DATA")) == "two" && text(rr7::read_whole_file(its / "2" / "DATA")) == "one", "its copies are kept, the deleted one the newest");
        check(rr7::copy_deleted(its / "1") && rr7::copy_deleted(its / "2"), "and known for a deleted save's");
        auto copies = rr7::save_copies(kept);
        check(copies.size() == 2 && copies[0].label.starts_with("RACE, deleted ") && copies[1].label.starts_with("RACE, replaced "), "the list says which was deleted");
        put("new"), put("newer");
        check(!rr7::copy_deleted(its / "1") && rr7::copy_deleted(its / "2"), "a save made since has copies of its own");
        check(rr7::delete_save(saves, kept, "RACE", &why), "deleted again");
        copies = rr7::save_copies(kept);
        check(copies.size() == 4 && text(rr7::read_whole_file(copies[0].folder / "DATA")) == "newer", "each deletion keeps what it deleted");
        check(rr7::ask_save_restore(kept, copies[0], &why), "the player asks it back");
        const auto said = rr7::apply_save_restores(saves, kept);
        check(said.size() == 1 && said[0] == "The older copy of the save RACE was put back." && text(rr7::read_whole_file(save / "DATA")) == "newer" &&
                  text(rr7::read_whole_file(save / "PARAM.SFO")) == "sfo" && std::distance(stdfs::directory_iterator(save), {}) == 2,
              "and has it, whole, without the mark");
        check(!rr7::copy_deleted(its / "1"), "its copies are a save's again");
        // (The program ended after the mark, before the save was gone.)
        check(rr7::keep_save_history(save, its, 5), "a copy of it");
        std::ofstream(its / "1" / ".deleted") << "x";
        check(rr7::apply_save_restores(saves, kept).empty() && !rr7::copy_deleted(its / "1") && stdfs::exists(save), "a deletion cut short is none");
#if defined(_WIN32)
        {
            const HANDLE held = CreateFileW((save / "DATA").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            check(rr7::ask_save_restore(kept, rr7::save_copies(kept).back()), "another copy asked back");
            const auto oldest = text(rr7::read_whole_file(its / "4" / "DATA"));
            for (int k = 0; k < 3; ++k) check(!rr7::delete_save(saves, kept, "RACE", &why), "a save another program holds isn't deleted");
            check(text(rr7::read_whole_file(save / "DATA")) == "newer" && stdfs::exists(save / "PARAM.SFO") && !rr7::copy_deleted(its / "1") &&
                      rr7::save_restores_asked(kept).size() == 1 && text(rr7::read_whole_file(its / "4" / "DATA")) == oldest,
                  "and is as it was, with its copies and what was asked back");
            CloseHandle(held);
            check(rr7::copy_deleted(its / "5") || rr7::copy_deleted(its / "4"), "nor does it bring back a save deleted before");
        }
#endif
        // A save kept elsewhere, its folder here a link: what is there stays. And one a file of which is a link has no whole copy.
        {
            const stdfs::path elsewhere = root / "elsewhere";
            stdfs::create_directories(elsewhere);
            std::ofstream(elsewhere / "DATA") << "mine";
            const auto link = [](const stdfs::path& to, const stdfs::path& at) {
                std::error_code error;
                stdfs::create_directory_symlink(to, at, error);
#if defined(_WIN32)
                if (error) return std::system(("mklink /J \"" + at.string() + "\" \"" + to.string() + "\" > nul").c_str()) == 0;
#endif
                return !error;
            };
            if (link(elsewhere, saves / "LINK")) {
                check(rr7::delete_save(saves, kept, "LINK", &why) && !stdfs::exists(stdfs::symlink_status(saves / "LINK")) && text(rr7::read_whole_file(elsewhere / "DATA")) == "mine",
                      "a linked save: the link goes, nothing outside");
                check(text(rr7::read_whole_file(kept / "LINK" / "1" / "DATA")) == "mine", "its copy is kept");
                stdfs::create_directories(saves / "PART");
                std::ofstream(saves / "PART" / "DATA") << "here";
                check(link(elsewhere, saves / "PART" / "MORE") && !rr7::delete_save(saves, kept, "PART", &why) && stdfs::exists(saves / "PART" / "DATA"), "one that isn't whole in its copy isn't deleted");
            }
        }
        stdfs::remove_all(saves), stdfs::remove_all(kept);
    }

    // A first save: nothing on the disk until the commit, and then no history (there was no save).
    {
        SaveChanges changes(folder);
        check(changes.empty(), "a new set of changes is empty");
        check(changes.write("DATA", 0, u8("hello"), 5, true), "a write to a new file");
        check(changes.write("DATA", 8, u8("!"), 1, false), "a write past its end");
        check(text(changes.read("DATA")) == std::string("hello\0\0\0!", 9), "the gap past the end reads as zeros");
        check(changes.write("DATA", 1, u8("E"), 1, false), "a write inside it");
        check(text(changes.read("DATA")) == std::string("hEllo\0\0\0!", 9), "a write inside it reads back");
        check(text(changes.read("DATA", 1, 2)) == "El" && text(changes.read("DATA", 30, 1)).empty(),
              "reads use the requested range of the staged data");
        check(!changes.write("DATA", std::numeric_limits<uint64_t>::max(), u8("x"), 1, false),
              "an overflowing range is rejected");
        check(!changes.write("DATA", 0, nullptr, 1, false), "nonempty writes require a buffer");
        check(changes.write("DATA", 100, nullptr, 0, false) &&
              text(changes.read("DATA")) == std::string("hEllo\0\0\0!", 9), "an empty write does not extend the file");
        changes.describe("sfo 1");
        check(!stdfs::exists(folder / "DATA") && !stdfs::exists(folder / "PARAM.SFO"), "nothing written before the commit");
        check(changes.commit(history), "the first commit");
        check(text(rr7::read_whole_file(folder / "DATA")) == std::string("hEllo\0\0\0!", 9), "the first commit's file");
        check(text(rr7::read_whole_file(folder / "PARAM.SFO")) == "sfo 1", "the first commit's description");
        check(!stdfs::exists(history / "1"), "no history for a save that wasn't there");
    }
    // Emptied first, written again, a file deleted: the save as it was is history 1.
    {
        SaveChanges changes(folder);
        check(changes.write("OTHER", 0, u8("x"), 1, true), "a second file");
        check(changes.write("DATA", 0, u8("ab"), 2, true), "a file emptied first");
        check(text(changes.read("DATA")) == "ab", "emptied first: only the new bytes");
        changes.describe("sfo 2");
        check(changes.commit(history), "the second commit");
        check(text(rr7::read_whole_file(folder / "DATA")) == "ab", "the second commit's file");
        check(text(rr7::read_whole_file(history / "1" / "DATA")) == std::string("hEllo\0\0\0!", 9), "history 1 holds the first save");
        check(text(rr7::read_whole_file(history / "1" / "PARAM.SFO")) == "sfo 1", "history 1 holds the first description");
    }
    {
        SaveChanges changes(folder);
        check(text(changes.read("DATA", 1, 10)) == "b" && text(changes.read("DATA", 10, 1)).empty() &&
                  text(changes.read("DATA", 0, 0)).empty() && !changes.read("MISSING", 0, 0),
              "on-disk ranged reads stop at EOF and distinguish missing files from empty reads");
        changes.remove("OTHER");
        check(!changes.read("OTHER") && !changes.read("OTHER", 0, 1), "a deleted file reads as not there");
        check(changes.commit(history), "a commit that deletes");
        check(!stdfs::exists(folder / "OTHER"), "the deleted file is gone");
        check(stdfs::exists(history / "1" / "OTHER") && stdfs::exists(history / "2" / "DATA"), "the history moved down one");
    }
    // Five copies at most, the newest first.
    for (int n = 0; n < 6; ++n) {
        SaveChanges changes(folder);
        const std::string mark = "save " + std::to_string(n);
        check(changes.write("DATA", 0, u8(mark.c_str()), mark.size(), true), "a later save");
        check(changes.commit(history), "a later commit");
    }
    check(text(rr7::read_whole_file(folder / "DATA")) == "save 5", "the save is the last written");
    check(text(rr7::read_whole_file(history / "1" / "DATA")) == "save 4", "history 1 is the one before");
    check(text(rr7::read_whole_file(history / "5" / "DATA")) == "save 0", "history 5 is the oldest kept");
    check(!stdfs::exists(history / "6") && !stdfs::exists(history / "new"), "no sixth copy and nothing half made");

    {
        const auto blocked = root / "blocked-description", blocked_history = root / "blocked-history";
        stdfs::create_directories(blocked / "PARAM.SFO");
        { std::ofstream data(blocked / "DATA"); data << "old"; }
        SaveChanges changes(blocked);
        check(changes.write("DATA", 0, u8("new"), 3, true), "queue a write beside the blocked description");
        changes.describe("new description");
        std::string why;
        check(!changes.commit(blocked_history, &why) && why.find("PARAM.SFO") != std::string::npos, "an invalid description destination stops the save");
        check(!stdfs::exists(blocked_history) && text(rr7::read_whole_file(blocked / "DATA")) == "old" && stdfs::is_directory(blocked / "PARAM.SFO"),
              "a blocked description leaves the previous save and its history intact");
    }

    // A temporary a crash left (cache_file's name) is not one of the save's files, and isn't kept.
    {
        std::FILE* f = std::fopen((folder / "DATA.tmp.123.0").string().c_str(), "wb");
        check(f != nullptr, "a stale temporary made");
        if (f) std::fclose(f);
        { std::ofstream genuine(folder / "DATA.tmp.notes"); genuine << "notes"; }
        check(SaveChanges::temporary("DATA.tmp.123.0") && !SaveChanges::temporary("DATA.tmp.notes"),
              "only the temporary writer's exact suffix is reserved");
        check(SaveChanges::temporary(".qilin.tmp.cache.123.0") && !SaveChanges::temporary(".qilin.tmp.cache.notes"),
              "cache_file's own staging name is a temporary too");
        SaveChanges changes(folder);
        check(changes.write("DATA", 0, u8("z"), 1, true), "a save beside a temporary");
        check(changes.commit(history), "a commit beside a temporary");
        check(!stdfs::exists(history / "1" / "DATA.tmp.123.0"), "the temporary isn't kept in the history");
        check(text(rr7::read_whole_file(history / "1" / "DATA.tmp.notes")) == "notes",
              "a genuine save name that contains .tmp. stays in history");
    }
    {
        // A history slot that isn't a folder stops the save, saying which (every host).
        const stdfs::path other = root / "save-history" / "OTHER";
        stdfs::create_directories(other);
        { std::ofstream slot(other / "2"); slot << "not a folder"; }
        std::string why;
        check(!rr7::keep_save_history(folder, other, 5, &why) && why.find("is not a folder") != std::string::npos &&
                  why.find("OTHER") != std::string::npos, "a history slot that is a file is named as the reason");
        check(!rr7::keep_save_history(folder, other, 0, &why) && !why.empty(), "no copies to keep is a reason too");
    }
#ifdef _WIN32
    {
        const auto native_file = std::wstring(1, static_cast<wchar_t>(0xd800)) + L".BIN";
        { std::ofstream extra(folder / native_file, std::ios::binary); extra << "archive this by its native filename"; }
        const auto native_history = root / "native-history";
        check(rr7::keep_save_history(folder, native_history, 1) &&
                  text(rr7::read_whole_file(native_history / "1" / native_file)) == "archive this by its native filename",
              "a history copy preserves files whose native names cannot be encoded as UTF-8");
        const HANDLE held = CreateFileW((folder / native_file).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold the native file open without sharing");
        if (held != INVALID_HANDLE_VALUE) {
            std::string why;
            bool refused = false;
            try { refused = !rr7::keep_save_history(folder, native_history, 1, &why); }
            catch (const std::system_error&) {}
            CloseHandle(held);
            check(refused && why.find("can't read") != std::string::npos &&
                      text(rr7::read_whole_file(native_history / "1" / native_file)) == "archive this by its native filename",
                  "a failed read of a native filename preserves the previous history and reports an error");
        }
        stdfs::remove(folder / native_file);
    }
    {
        std::vector<std::optional<std::string>> prior;
        for (int i = 1; i <= 5; ++i) prior.push_back(rr7::read_whole_file(history / std::to_string(i) / "DATA"));
        const HANDLE held = CreateFileW((history / "3").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(held != INVALID_HANDLE_VALUE, "lock one middle history directory");
        if (held != INVALID_HANDLE_VALUE) {
            std::string why;
            check(!rr7::keep_save_history(folder, history, 5, &why), "a locked history slot stops rotation");
            check(why.find("save-history") != std::string::npos, "a stopped rotation says which history it was");
            CloseHandle(held);
            for (int i = 1; i <= 5; ++i)
                check(rr7::read_whole_file(history / std::to_string(i) / "DATA") == prior[static_cast<size_t>(i - 1)],
                      "rollback restores each of the five original history slots");
        }

        {
            // Held for a moment only, as a virus scanner looks at the copy just made: the save is made after it.
            const HANDLE moment = CreateFileW((history / "3").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            check(moment != INVALID_HANDLE_VALUE, "hold a middle history directory");
            std::thread scanner([&] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); CloseHandle(moment); });
            check(rr7::keep_save_history(folder, history, 5), "a history slot held for a moment is waited for");
            scanner.join();
        }

        { std::ofstream initial(folder / "Z_LOCK"); initial << "old locked"; }
        SaveChanges changes(folder);
        check(changes.write("DATA", 0, u8("new first"), 9, true) &&
              changes.write("Z_LOCK", 0, u8("new second"), 10, true), "queue two files for one save");
        const HANDLE locked_file = CreateFileW((folder / "Z_LOCK").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                              OPEN_EXISTING, 0, nullptr);
        check(locked_file != INVALID_HANDLE_VALUE, "lock the second destination");
        if (locked_file != INVALID_HANDLE_VALUE) {
            std::string why;
            check(!changes.commit(history, &why), "a failed later file makes the save fail");
            check(why.find("Z_LOCK") != std::string::npos, "a failed save names the file that refused");
            CloseHandle(locked_file);
            check(text(rr7::read_whole_file(folder / "DATA")) == "z" &&
                  text(rr7::read_whole_file(folder / "Z_LOCK")) == "old locked", "commit failure restores already published files");
        }
    }
#endif
    // A commit leaves no temporaries of its own.
    for (const auto& e : stdfs::directory_iterator(folder))
        if (e.path().filename() != "DATA.tmp.123.0") check(!SaveChanges::temporary(e.path().filename()), "no temporary left by a commit");

    // An older copy put back at the next start: the one asked for, whatever is saved until then, the save it replaces kept.
    {
        const stdfs::path saves = root / "restore" / "savedata", histories = root / "restore" / "save-history";
        const stdfs::path save = saves / "RACE";
        stdfs::create_directories(save);
        const auto put = [&](const char* data, bool extra) {
            SaveChanges changes(save);
            check(changes.write("DATA", 0, u8(data), std::strlen(data), true), "a save's file");
            if (extra) check(changes.write("EXTRA", 0, u8("x"), 1, true), "another");
            changes.describe(std::string("sfo ") + data);
            check(changes.commit(histories / "RACE"), "a save");
        };
        check(rr7::save_copies(histories).empty() && rr7::apply_save_restores(saves, histories).empty(), "no copies, nothing asked");
        put("one", false), put("two", true), put("three", true);
        auto copies = rr7::save_copies(histories);
        check(copies.size() == 2 && copies[0].number == 1 && copies[0].save == "RACE" && copies[0].label.starts_with("RACE, replaced 20"),
              "two older copies, the newest first");
        // A copy's time is the same at every look, for a file of any fraction of a second.
        bool steady = true;
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1100); std::chrono::steady_clock::now() < until;) {
            const auto again = rr7::save_copies(histories);
            steady = steady && again.size() == copies.size() && !again.empty() && again[0].label == copies[0].label && again.back().label == copies.back().label;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(steady, "the copies' times don't change from one look to the next");
        std::string why;
        check(copies.size() == 2 && rr7::ask_save_restore(histories, copies[1], &why) && rr7::save_restores_asked(histories).size() == 1, "asked");
        put("four", true);  // (the game goes on and saves: the copies move down)
        const auto said = rr7::apply_save_restores(saves, histories);
        check(said.size() == 1 && said[0].find("was put back") != std::string::npos, "said");
        check(text(rr7::read_whole_file(save / "DATA")) == "one" && text(rr7::read_whole_file(save / "PARAM.SFO")) == "sfo one" &&
                  !stdfs::exists(save / "EXTRA"),
              "the save is the copy asked for, and nothing else");
        check(text(rr7::read_whole_file(histories / "RACE" / "1" / "DATA")) == "four", "the save it replaced is the newest copy");
        check(rr7::save_restores_asked(histories).empty() && rr7::apply_save_restores(saves, histories).empty(), "done once");
        copies = rr7::save_copies(histories);
        check(!copies.empty() && rr7::ask_save_restore(histories, copies[0]) && rr7::cancel_save_restore(histories, "RACE") &&
                  rr7::apply_save_restores(saves, histories).empty() && text(rr7::read_whole_file(save / "DATA")) == "one",
              "a restore cancelled isn't made");
        // The program ended in the middle of one, at each step: half made, it is made whole at the next start; before that or
        // after it, the save stays as it is, with what was played since.
        const auto write = [&](const stdfs::path& file, const char* data) {
            stdfs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << data;
        };
        const auto left = [&](const char* data, const char* extra, const char* last) {  // (as the end left it)
            stdfs::remove_all(save), stdfs::remove_all(histories / "RACE");
            write(histories / "RACE" / ".restoring" / "DATA", "old"), write(histories / "RACE" / ".restoring" / "LAST", "old last");
            write(histories / "RACE" / "1" / "DATA", "new"), write(histories / "RACE" / "1" / "EXTRA", "new extra"), write(histories / "RACE" / "1" / "LAST", "new last");
            write(save / "DATA", data), write(save / "LAST", last);
            if (extra) write(save / "EXTRA", extra);
            const auto made = rr7::apply_save_restores(saves, histories).size();
            check(!stdfs::exists(histories / "RACE" / ".restoring") && rr7::apply_save_restores(saves, histories).empty(), "nothing is left to do after it");
            return made;
        };
        const auto is = [&](const char* data, const char* last, bool extra) {
            return text(rr7::read_whole_file(save / "DATA")) == data && text(rr7::read_whole_file(save / "LAST")) == last && stdfs::exists(save / "EXTRA") == extra;
        };
        check(left("new", "new extra", "new last") == 0 && is("new", "new last", true), "ended before the first file: the save as it was");
        check(left("old", "new extra", "new last") == 1 && is("old", "old last", false), "ended after the first: made whole");
        check(left("old", "new extra", "old last") == 1 && is("old", "old last", false), "ended before a file it hadn't was removed: made whole");
        check(left("old", nullptr, "old last") == 0 && is("old", "old last", false), "ended once all was made");
        check(left("played", nullptr, "old last") == 0 && is("played", "old last", false), "and played since: not made again");
        stdfs::remove_all(save), stdfs::remove_all(histories / "RACE");
        stdfs::create_directories(save);
        put("two", false), put("one", false), put("four", false), put("one", false);
#if defined(_WIN32)
        // The request's folder held by another program: nothing is put back while the request can't be taken away, or it would
        // be put back again at every start, over what was played since.
        copies = rr7::save_copies(histories);
        check(!copies.empty() && rr7::ask_save_restore(histories, copies[0]), "asked once more");
        {
            const std::ifstream held(histories / "RACE" / "restore" / "DATA", std::ios::binary);
            const auto refused = rr7::apply_save_restores(saves, histories);
            check(held.is_open() && refused.size() == 1 && refused[0].find("the save is as it was") != std::string::npos &&
                      text(rr7::read_whole_file(save / "DATA")) == "one" && rr7::save_restores_asked(histories).size() == 1,
                  "a request that can't be taken away leaves the save as it is");
        }
        check(rr7::apply_save_restores(saves, histories).size() == 1 && text(rr7::read_whole_file(save / "DATA")) == "four" &&
                  rr7::save_restores_asked(histories).empty(),
              "and is done once it can be");
#endif
    }

    // A damaged save whose copy can't be put in its place, start after start: it is kept once, and what was kept before stays.
    {
        const stdfs::path save = root / "again" / "SAVE", copy = root / "again" / "copy", damaged = root / "again" / "damaged";
        stdfs::create_directories(save / "SECOND"), stdfs::create_directories(copy), stdfs::create_directories(damaged / "1");
        std::ofstream(damaged / "1" / "DATA") << "an earlier one";
        std::ofstream(save / "DATA") << "broken";
        std::ofstream(copy / "DATA") << "broken", std::ofstream(copy / "SECOND") << "good";  // (a folder is in its way)
        std::string why;
        for (int start = 0; start < 4; ++start) check(!rr7::replace_damaged_save(save, copy, damaged, &why), "a copy that can't be written");
        check(text(rr7::read_whole_file(damaged / "1" / "DATA")) == "broken" && text(rr7::read_whole_file(damaged / "2" / "DATA")) == "an earlier one" &&
                  !stdfs::exists(damaged / "3"),
              "the damaged save is kept once");
    }

    test_zip(root / "zipped");

    std::error_code ignored;
    stdfs::remove_all(root, ignored);
    if (failures) return 1;
    std::puts("save_files_test: ok");
    return 0;
}
