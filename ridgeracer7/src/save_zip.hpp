// A save brought from another computer or a phone in a zip: one made with the Android app's "Back up saves"
// (SaveBackup.java), or any that holds a savedata folder or a save's own folder. The player puts it in the data folder, and
// Save recovery lists what it holds. One chosen is asked for the next start the way an older copy is (save_files.hpp:
// ask_save_files), so no save is written while the game runs, the save it replaces is kept as the newest copy first, and a
// start cut short at any step leaves the one or the other whole.
#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace rr7 {

struct ZippedSave {
    std::string name;  // the save's folder's name
    std::string why;   // it can't be used, and why; else empty
    int64_t time = 0;  // its newest file's time as the zip has it, in seconds since 1970
    // That is when the zip was made, and the save is older: earlier versions of the Android app gave its files no time of their own.
    bool packed = false;
    std::map<std::string, std::string> files;
};
// This game's saves in a zip's bytes, each judged by itself. Everything in the zip is unpacked and checked against its checksum
// first: nothing, with `why`, if the zip is cut short or damaged anywhere, if it names a path outside its folder, or if it holds no
// save of this game. Which folders are this game's saves is SaveBackup.java's rule.
std::optional<std::vector<ZippedSave>> read_save_zip(std::string bytes, std::string* why = nullptr);

struct ZipSave {
    std::string save;   // the save's folder's name
    std::string label;  // "Play Data, User, 120.5km/74.9mi (BLJS10001GAME), in saves.zip, saved 2026-12-30 18:04:06" (or "packed")
    std::string now;    // the save it would replace: "Play Data, ... (BLJS10001GAME), saved 2026-12-24 20:01:10", or nothing if there is none
    bool older = false;   // the zip's is surely the older of the two
    bool packed = false;  // (as in ZippedSave)
    std::filesystem::path zip;
    std::string marks;  // what it was as it was listed: its time, and each file's size and checksum
};
struct SaveZips {
    std::vector<ZipSave> saves;
    std::vector<std::string> refused;  // what can't be used, and why
};
// Reads each zip in the data folder (up to 64 MB each): for a thread of its own. Zips it hasn't got to within `most` are refused.
SaveZips save_zips(const std::filesystem::path& data_folder, std::chrono::milliseconds most = std::chrono::seconds(2));
// Reads and checks the zip again, then asks for its save at the next start. False with `why` if it can't be, or isn't the one that
// was listed.
bool ask_zip_save(const std::filesystem::path& histories, const ZipSave& save, std::string* why = nullptr);

}  // namespace rr7
