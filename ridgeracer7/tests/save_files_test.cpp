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
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "qilin/path.hpp"
#include "save_files.hpp"
#include "sfo.hpp"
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

    const auto put_file = [](const stdfs::path& file, const std::string& bytes) {
        stdfs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << bytes;
    };
    const auto save_as = [](const stdfs::path& save, const stdfs::path& kept, const std::string& data, std::string* why = nullptr) {
        stdfs::create_directories(save);
        SaveChanges changes(save);
        changes.write("DATA", 0, u8(data.c_str()), data.size(), true);
        return changes.commit(kept, why);
    };
    const auto copies_hold = [](const stdfs::path& kept, int copies) {
        std::vector<std::string> held;
        for (int n = 1; n <= copies; ++n) held.push_back(text(rr7::read_whole_file(kept / std::to_string(n) / "DATA")));
        while (!held.empty() && held.back() == "(none)") held.pop_back();
        return held;
    };
    const auto leftovers = [](const stdfs::path& kept) {
        size_t count = 0;
        for (const auto& e : stdfs::directory_iterator(kept)) count += e.path().filename().native().front() == '.';
        return count;
    };
    using Held = std::vector<std::string>;

    // A save cut off while its copies moved, at each step, and what Android's restore leaves: every copy has its place again at the next
    // start, in the order they were made, and nothing is left over.
    {
        const stdfs::path base = root / "cut", kept = base / "save-history" / "RACE", stage = kept / ".history-1-0";
        const auto now = stdfs::file_time_type::clock::now();
        const auto copy = [&](const stdfs::path& made, const std::string& bytes, int hours) {
            put_file(made / "DATA", bytes);
            stdfs::last_write_time(made / "DATA", now - std::chrono::hours(hours));
        };
        const auto starts = [&](std::initializer_list<const char*> slots) {  // (as they stood before the save: one is the newest)
            stdfs::remove_all(base);
            int n = 0;
            for (const char* const data : slots)
                if (++n; *data) copy(kept / std::to_string(n), data, n);
        };
        const auto start = [&] { return rr7::apply_save_restores(base / "savedata", base / "save-history").empty() && leftovers(kept) == 0; };
        starts({"one", "two", "three", "four", "five"}), copy(stage / "making", "half", 0);
        check(start() && copies_hold(kept, 9) == Held{"one", "two", "three", "four", "five"}, "cut as the copy was made: the copies as they were");
        starts({"one", "two", "three", "four", "five"}), copy(stage / "whole", "new", 0);
        check(start() && copies_hold(kept, 9) == Held{"new", "one", "two", "three", "four"}, "cut once it was whole: it is the newest");
        starts({"one", "two", "three", "", "four"}), copy(stage / "whole", "new", 0), copy(stage / "oldest", "five", 6);
        check(start() && copies_hold(kept, 9) == Held{"new", "one", "two", "three", "four"}, "cut as they moved: none but the oldest goes");
        starts({"", "one", "two", "", "three"}), copy(stage / "oldest", "four", 7);
        check(start() && copies_hold(kept, 9) == Held{"one", "two", "three", "four"}, "gaps are filled and the one pushed out is back");
        starts({"one", "two", "", "", "three"});
        check(start() && copies_hold(kept, 9) == Held{"one", "two", "three"}, "gaps alone too");
        starts({"one", "", "three"}), copy(kept / ".history-2-0" / "whole", "two", 2);
        check(start() && copies_hold(kept, 9) == Held{"two", "one", "three"}, "one that waited is newer than the others, whatever its time");
        // The clock put back, and a full history: the newest was taken for the oldest, and dropped.
        starts({"one", "two", "three", "four", "five"}), copy(kept / ".history-1-0" / "whole", "new", 99), copy(kept / ".history-2-0" / "whole", "newer", 98);
        check(rr7::save_copies(base / "save-history").size() == 7 && rr7::save_copies(base / "save-history")[0].folder.parent_path().filename() == ".history-2-0", "those that wait are listed, the newest first");
        check(start() && copies_hold(kept, 9) == Held{"newer", "new", "one", "two", "three"}, "two that waited, by a clock put back");
        // One of those that waited in its place already, the other not: (cut, or held, in the middle of that).
        starts({"", "new", "one", "two", "three"}), copy(kept / ".history-2-0" / "whole", "newer", 98), copy(kept / ".dropped-1-0", "four", 9);
        check(start() && copies_hold(kept, 9) == Held{"newer", "new", "one", "two", "three"}, "and cut in the middle of that");
        starts({"one"}), copy(kept / ".dropped-1-0", "old", 9);
        check(start() && copies_hold(kept, 9) == Held{"one"}, "a copy dropped and not yet gone goes");
        starts({"", "one"}), copy(stage / "incoming", "new", 0);
        check(start() && copies_hold(kept, 9) == Held{"new", "one"}, "an earlier version's, cut as the copies moved");
        // What version 0.19 left, two months ago: by its time, and not for the newest.
        starts({"one", "two", "three", "four", "five"}), copy(stage / "incoming", "old", 1500), copy(stage / "oldest", "older", 1501);
        check(start() && copies_hold(kept, 9) == Held{"one", "two", "three", "four", "five"}, "an earlier version's left long ago pushes none out");
        for (const char* const name : {"incoming", "earlier"}) {
            starts({"one", "two"}), copy(stage / name, "old", 1500), copy(stage / "oldest", "older", 1501);
            check(start() && copies_hold(kept, 9) == Held{"one", "two", "old", "older"}, "and comes after the newer ones");
        }
        starts({"one", "two"}), copy(stage / "earlier", "old", 1500), copy(kept / ".history-1-0" / "whole", "new", 1600);
        check(start() && copies_hold(kept, 9) == Held{"new", "one", "two", "old"}, "this version's own before them, whatever its time");
        starts({"one"}), copy(stage / "incoming", "half", 0);
        check(start() && copies_hold(kept, 9) == Held{"one"}, "and cut before that");
        // The copies of an earlier day: the one made whole takes the place of the one set aside, or that one is back.
        starts({"one"}), copy(kept / ".day-old", "old", 40), copy(kept / ".day-new", "new day", 20), copy(kept / "week", "week", 200), copy(kept / ".week-new", "half", 30);
        check(start() && text(rr7::read_whole_file(kept / "day" / "DATA")) == "new day" && text(rr7::read_whole_file(kept / "week" / "DATA")) == "week", "the day's and the week's, cut short");
        starts({"one"}), copy(kept / ".day-old", "old", 40);
        check(start() && text(rr7::read_whole_file(kept / "day" / "DATA")) == "old", "the day before's is back");
    }

    // The last save of an earlier day and of an earlier week are kept beside the five.
    {
        const stdfs::path save = root / "days" / "savedata" / "RACE", kept = root / "days" / "save-history" / "RACE";
        const auto saved = [&](const std::string& data, int days_ago) {
            check(save_as(save, kept, data), "a save on a day");
            stdfs::last_write_time(save / "DATA", stdfs::file_time_type::clock::now() - std::chrono::hours(24 * days_ago));
        };
        saved("two weeks ago", 15), saved("the day before yesterday", 2);
        check(text(rr7::read_whole_file(kept / "day" / "DATA")) == "two weeks ago" && text(rr7::read_whole_file(kept / "week" / "DATA")) == "two weeks ago", "an earlier week's");
        for (int n = 0; n < 7; ++n) saved("today " + std::to_string(n), 0);
        check(copies_hold(kept, 9) == Held{"today 5", "today 4", "today 3", "today 2", "today 1"}, "today's push each other out");
        check(text(rr7::read_whole_file(kept / "day" / "DATA")) == "the day before yesterday", "and not the last of an earlier day");
        const auto copies = rr7::save_copies(root / "days" / "save-history");
        check(copies.size() == 7 && copies[5].label.find("RACE, the last of an earlier day, saved ") == 0 && copies[6].label.find("earlier week") != std::string::npos, "both are listed");
        check(leftovers(kept) == 0, "nothing left over of them");
    }

    // An older copy put back: the save it replaces is kept as its day's and week's too, and a list on the screen while the copies move
    // still asks for the copy it shows.
    {
        const stdfs::path base = root / "moved", save = base / "savedata" / "RACE", kept = base / "save-history" / "RACE";
        for (const char* const data : {"one", "two", "three"}) check(save_as(save, kept, data), "a save"), std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto list = rr7::save_copies(base / "save-history");
        check(list.size() == 2 && save_as(save, kept, "four"), "listed, and then the game saves");
        check(list.size() == 2 && rr7::ask_save_restore(base / "save-history", list[1]) && text(rr7::read_whole_file(kept / "restore" / "DATA")) == "one", "the copy that was listed, not the one in its place now");
        for (const char* const data : {"5", "6", "7", "8", "9"}) check(save_as(save, kept, data), "a save");
        std::string why;
        check(list.size() == 2 && !rr7::ask_save_restore(base / "save-history", list[1], &why) && why.find("look at the list again") != std::string::npos, "one pushed out since isn't another");
        check(text(rr7::read_whole_file(kept / "restore" / "DATA")) == "one", "what was asked before stays");
        stdfs::last_write_time(save / "DATA", stdfs::file_time_type::clock::now() - std::chrono::hours(24 * 15));
        check(rr7::apply_save_restores(base / "savedata", base / "save-history").size() == 1 && text(rr7::read_whole_file(save / "DATA")) == "one", "put back");
        check(text(rr7::read_whole_file(kept / "day" / "DATA")) == "9" && text(rr7::read_whole_file(kept / "week" / "DATA")) == "9", "the one it replaced is its day's and its week's last");
    }

    // What the list says of a copy: the save's own words, and the damaged ones, called so.
    {
        const stdfs::path histories = root / "words", kept = histories / "RACE";
        qilin::Sfo sfo;
        sfo.entries.push_back({"DETAIL", false, 0, "User\n120.5km/74.9mi"});
        sfo.entries.push_back({"SUB_TITLE", false, 0, "Play Data"});
        const auto bytes = sfo.bytes();
        const std::string described(bytes.begin(), bytes.end());
        put_file(kept / "1" / "PARAM.SFO", described), put_file(kept / "damaged" / "1" / "PARAM.SFO", described), put_file(kept / "damaged" / "1" / "DATA", "x");
        const auto copies = rr7::save_copies(histories);
        check(copies.size() == 2 && copies[0].label.starts_with("Play Data, User, 120.5km/74.9mi (RACE), replaced 2") && !copies[0].damaged, "what the save says of itself");
        check(copies.size() == 2 && copies[1].damaged && copies[1].label.find("damaged") != std::string::npos && rr7::ask_save_restore(histories, copies[1]) &&
                  rr7::apply_save_restores(root / "words-saves", histories).size() == 1 && text(rr7::read_whole_file(root / "words-saves" / "RACE" / "DATA")) == "x",
              "a damaged one can be had back");
    }

    // A save of RPCS3's, offered where there is none here, its folder only read.
    {
        const stdfs::path base = root / "found", home = base / "theirs" / "home", saves = base / "savedata", kept = base / "save-history";
        const auto bytes = [] {
            qilin::Sfo sfo;
            sfo.entries.push_back({"SUB_TITLE", false, 0, "Play Data"});
            return sfo.bytes();
        }();
        const std::string described(bytes.begin(), bytes.end());
        const auto offer = [&] { return rr7::offer_found_save(saves, kept, home, "RACE", "GAME", 0x77); };
        check(!offer(), "no RPCS3");
        put_file(home / "00000001" / "savedata" / "RACE" / "GAME", "encrypted"), put_file(home / "00000001" / "savedata" / "RACE" / "PARAM.SFO", described);
        check(!offer() && !stdfs::exists(kept / "RACE"), "one still encrypted isn't touched");
        put_file(home / "00000002" / "savedata" / "RACE" / "GAME", "w theirs"), put_file(home / "00000002" / "savedata" / "RACE" / "PARAM.SFO", described);
        put_file(kept / ".found-RACE" / "found" / "GAME", "w half");  // (the program ended in the middle of copying one)
        check(rr7::save_copies(kept).empty() && offer() && !offer(), "copied once");
        const auto copies = rr7::save_copies(kept);
        check(copies.size() == 1 && copies[0].label.find("found in RPCS3") != std::string::npos && !stdfs::exists(saves / "RACE"), "offered, not put in place");
        check(text(rr7::read_whole_file(home / "00000002" / "savedata" / "RACE" / "GAME")) == "w theirs" &&
                  std::distance(stdfs::directory_iterator(home / "00000002" / "savedata" / "RACE"), {}) == 2, "theirs is as it was");
        check(copies.size() == 1 && rr7::ask_save_restore(kept, copies[0]) && rr7::apply_save_restores(saves, kept).size() == 1 &&
                  text(rr7::read_whole_file(saves / "RACE" / "GAME")) == "w theirs", "chosen, it is the save");
        stdfs::remove_all(kept);
        check(!offer(), "nothing is offered over a save that is there");
    }

    // A data folder deep in others: the names a save is written under are longer than any the folder has.
    {
        stdfs::path deep = root / "deep";
        while (deep.native().size() < 225) deep /= "a folder in a folder";
        deep = qilin::deep_folder(deep);
        const stdfs::path save = deep / "savedata" / "BLJS10001GAME", kept = deep / "save-history" / "BLJS10001GAME";
        std::error_code error;
        stdfs::create_directories(save, error);
        check(!error && save_as(save, kept, "one") && save_as(save, kept, "two") && text(rr7::read_whole_file(save / "DATA")) == "two" &&
                  copies_hold(kept, 5) == Held{"one"}, "a save and its copy in a folder of 230 characters");
        check(qilin::deep_folder("short") == "short", "a short one is as it was");
        check(qilin::shown_path(deep).find('?') == std::string::npos && qilin::shown_path("short") == "short", "shown without what only the system takes");
#if defined(_WIN32)
        check(qilin::shown_path(L"\\\\?\\UNC\\server\\share\\x") == "\\\\server\\share\\x", "a share's too");
#endif
        stdfs::remove_all(qilin::deep_folder(root / "deep" / std::string(120, 'x')).parent_path(), error);
    }

#if defined(_WIN32)
    // An older copy held by another program for longer than it is waited for: the save is written all the same, no copy is lost, and
    // they are in order once it is let go.
    {
        const stdfs::path save = root / "held" / "savedata" / "RACE", kept = root / "held" / "save-history" / "RACE";
        for (const char* const data : {"one", "two", "three", "four", "five", "six"}) check(save_as(save, kept, data), "a save");
        const HANDLE held = CreateFileW((kept / "3").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold a copy");
        check(save_as(save, kept, "seven") && save_as(save, kept, "eight") && text(rr7::read_whole_file(save / "DATA")) == "eight", "the saves are written");
        SaveChanges back(save);
        back.write("DATA", 0, u8("older"), 5, true);
        std::string why;
        check(!back.commit(kept, &why, true) && text(rr7::read_whole_file(save / "DATA")) == "eight", "but not one that must find its copy the newest");
        CloseHandle(held);
        check(rr7::settle_save_history(kept, 5) && copies_hold(kept, 9) == Held{"seven", "six", "five", "four", "three"} && leftovers(kept) == 0, "let go, the copies are in order, none lost");
        // A save that can't be written, tried again and again: it pushes no copy out.
        const HANDLE locked = CreateFileW((save / "DATA").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        for (int n = 0; n < 2; ++n) check(!save_as(save, kept, "nine", &why), "a save held by another program");
        CloseHandle(locked);
        check(copies_hold(kept, 9) == Held{"eight", "seven", "six", "five", "four"}, "it is kept once, however often it is tried");
    }
#endif

    std::error_code ignored;
    stdfs::remove_all(root, ignored);
    if (failures) return 1;
    std::puts("save_files_test: ok");
    return 0;
}
