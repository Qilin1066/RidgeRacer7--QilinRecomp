// A save brought from another computer or a phone in a zip: one made with the Android app's "Back up saves"
// (SaveBackup.java), or any that holds a savedata folder. The player puts it in the data folder, and Save recovery lists
// what it holds. One chosen is asked for the next start the way an older copy is (save_files.hpp: ask_save_files), so no
// save is written while the game runs, the save it replaces is kept as the newest copy first, and a start cut short at any
// step leaves the one or the other whole.
#pragma once
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rr7 {

struct ZippedSave {
    std::string name;   // the save's folder's name
    std::string dated;  // its newest file's time as the zip has it: "2026-12-30 18:04:06"
    std::map<std::string, std::string> files;
};
// This game's saves in a zip's bytes. Everything in the zip is unpacked and checked against its checksum first: nothing, with
// `why`, if the zip is cut short or damaged anywhere, if it names a path outside its folder, or if it holds no save of this game.
std::optional<std::vector<ZippedSave>> read_save_zip(std::string bytes, std::string* why = nullptr);

struct ZipSave {
    std::string save;   // the save's folder's name
    std::string label;  // "BLJS10001GAME, in saves.zip, dated 2026-12-30 18:04:06"
    std::string now;    // when the save it would replace was written, or nothing if there is none
    std::filesystem::path zip;
};
struct SaveZips {
    std::vector<ZipSave> saves;
    std::vector<std::string> refused;  // the zips that can't be used, and why
};
SaveZips save_zips(const std::filesystem::path& data_folder);
// Reads and checks the zip again, then asks for its save at the next start. False with `why` if it can't be.
bool ask_zip_save(const std::filesystem::path& histories, const ZipSave& save, std::string* why = nullptr);

}  // namespace rr7
