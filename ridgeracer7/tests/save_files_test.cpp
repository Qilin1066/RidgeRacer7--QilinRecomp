// A save's files changed whole (save_files.hpp): writes at offsets read back as a seek and a write leave a file, nothing
// reaches the disk before the commit, the commit keeps the save as it was in its history (five copies, the newest first)
// and leaves no temporaries, and a temporary a crash left is not taken for one of the save's files. No game.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <random>
#include <string>

#include "save_files.hpp"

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

    // A first save: nothing on the disk until the commit, and then no history (there was no save).
    {
        SaveChanges changes(folder);
        check(changes.empty(), "a new set of changes is empty");
        check(changes.write("DATA", 0, u8("hello"), 5, true), "a write to a new file");
        check(changes.write("DATA", 8, u8("!"), 1, false), "a write past its end");
        check(text(changes.read("DATA")) == std::string("hello\0\0\0!", 9), "the gap past the end reads as zeros");
        check(changes.write("DATA", 1, u8("E"), 1, false), "a write inside it");
        check(text(changes.read("DATA")) == std::string("hEllo\0\0\0!", 9), "a write inside it reads back");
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
        changes.remove("OTHER");
        check(!changes.read("OTHER"), "a deleted file reads as not there");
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

    // A temporary a crash left (cache_file's name) is not one of the save's files, and isn't kept.
    {
        std::FILE* f = std::fopen((folder / "DATA.tmp.123.0").string().c_str(), "wb");
        check(f != nullptr, "a stale temporary made");
        if (f) std::fclose(f);
        check(SaveChanges::temporary("DATA.tmp.123.0") && !SaveChanges::temporary("DATA"), "a temporary told by its name");
        SaveChanges changes(folder);
        check(changes.write("DATA", 0, u8("z"), 1, true), "a save beside a temporary");
        check(changes.commit(history), "a commit beside a temporary");
        check(!stdfs::exists(history / "1" / "DATA.tmp.123.0"), "the temporary isn't kept in the history");
    }
    // A commit leaves no temporaries of its own.
    for (const auto& e : stdfs::directory_iterator(folder))
        if (e.path().filename() != "DATA.tmp.123.0") check(!SaveChanges::temporary(e.path().filename()), "no temporary left by a commit");

    std::error_code ignored;
    stdfs::remove_all(root, ignored);
    if (failures) return 1;
    std::puts("save_files_test: ok");
    return 0;
}
