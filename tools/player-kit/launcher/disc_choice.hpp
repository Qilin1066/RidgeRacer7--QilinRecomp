// Which buttons choose the player's disc, what each opens, and the one that was refused. Plain
// functions, used by main.cpp and by launcher_test.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "kit.hpp"

namespace qilin::launcher {

struct DiscButton {
    std::string label;
    bool folder = false;  // it opens a folder chooser (main.cpp's choose_disc), not a file's
};

// Whether the kit calls what it reads a folder ("game folder") and takes a file too (a disc image): a file chooser can't
// choose the folder its first button names.
inline bool folder_first(const Kit& kit) { return kit.input == InputKind::Either && kit.input_noun.ends_with("folder"); }

// The buttons, the big one first. `another`: "Choose another ...", once there is one.
inline std::vector<DiscButton> disc_buttons(const Kit& kit, bool another = false) {
    std::vector<DiscButton> out{{(another ? "Choose another " : "Choose your ") + kit.input_noun, folder_first(kit)}};
    if (folder_first(kit)) out.push_back({kit.extract_disc_images ? "Choose your disc image" : "Choose a file", false});
    else if (another) return out;
    else if (!kit.disc_images.empty() || kit.extract_disc_images) out.push_back({"Choose an extracted disc's folder", true});
    else if (kit.input == InputKind::Either) out.push_back({"Choose a folder", true});
    return out;
}

// The disc refused last, for as long as the window is open: looked at again with one click once the player has added what
// it lacked, and where the chooser opens.
class RefusedDisc {
public:
    // `chosen` was looked at. (Stopped by the player: no answer, and what was refused before stays.)
    void answered(const std::filesystem::path& chosen, bool taken, bool stopped = false) {
        if (taken) path_.reset();
        else if (!stopped) path_ = chosen;
    }
    // What "Check again" looks at. Not the disc that is gone with its drive: "Look again" is for that.
    std::optional<std::filesystem::path> again(const std::optional<std::filesystem::path>& lost) const { return path_ == lost ? std::nullopt : path_; }
    // The folder a chooser opens in: beside the one refused, else beside the one in use; "" for the system's own choice.
    std::filesystem::path start(const Kit& kit, const std::optional<std::filesystem::path>& disc) const {
        if (path_) return path_->parent_path();
        // Not the data folder's unpacked discs: the player never chose that.
        return disc && disc->parent_path() != kit.discs() ? disc->parent_path() : std::filesystem::path();
    }

private:
    std::optional<std::filesystem::path> path_;
};

}  // namespace qilin::launcher
