// A file chooser of the launcher's own, for where the system has none to
// open: Steam's game mode, a small desktop without a portal or zenity. Worked
// with a controller as well as with a mouse or the keyboard (typing a path
// needs one, and a Steam Deck has none). One page of the window, for main.cpp.
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "desktop_text.hpp"
#include "folder_list.hpp"
#include "imgui.h"
#include "kit.hpp"
#include "launcher_text.hpp"
#include "launcher_widgets.hpp"
#include "platform.hpp"

namespace qilin::launcher {

class FileBrowser {
public:
    using Chosen = std::function<void(const std::filesystem::path&)>;

    bool is_open() const { return open_; }

    // `title` in English; `extensions` (lower case, without the dot) are the files shown, all without any.
    // `folder`: a folder is wanted, and no file. `start`: where to begin (else where the last one was found, else `home`).
    void open(std::string title, std::filesystem::path start, std::filesystem::path home, std::vector<std::string> extensions, bool folder,
              Chosen chosen) {
        title_ = std::move(title);
        home_ = std::move(home);
        extensions_ = std::move(extensions);
        folder_ = folder;
        chosen_ = std::move(chosen);
        every_file_ = false;
        open_ = true;
        drives_.clear();
#if defined(__linux__)
        if (const auto mounts = read_file("/proc/self/mounts", 1 << 20)) drives_ = mounted_drives(*mounts);
#endif
        std::error_code ec;
        for (const auto& at : {start, at_, home_, std::filesystem::path("/")})
            if (!at.empty() && std::filesystem::is_directory(long_path(at), ec)) {
                go(at);
                break;
            }
    }

    void draw() {
        namespace ui = widgets;
        const ImGuiStyle& style = ::ImGui::GetStyle();
        ui::SeparatorText(title_.c_str());
        // What was pressed is done once everything is drawn: the list must not change under its own loop.
        std::filesystem::path next, picked;
        bool close = ui::Button("Back") || ::ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ::ImGui::SameLine();
        if (ui::Button("Home folder")) next = home_;
        for (std::size_t i = 0; i < drives_.size(); ++i) {
            const std::filesystem::path drive = from_utf8(drives_[i]);
            const std::string name = show(drive.filename());
            if (::ImGui::GetItemRectMax().x + style.ItemSpacing.x + style.FramePadding.x * 2 + ::ImGui::CalcTextSize(name.c_str()).x <
                ::ImGui::GetCursorScreenPos().x + ::ImGui::GetContentRegionAvail().x)
                ::ImGui::SameLine();
            ::ImGui::PushID(static_cast<int>(i));
            if (ui::NameButton(name)) next = drive;
            ::ImGui::PopID();
        }
        ::ImGui::PushTextWrapPos(0.0f);
        ::ImGui::TextUnformatted(show(at_).c_str());
        g_reading.line(show(at_));
        ::ImGui::PopTextWrapPos();
        if (folder_) {
            if (ui::Button("Use this folder")) picked = at_;
        } else if (!extensions_.empty() && ui::Checkbox("Show every file", &every_file_)) {
            next = at_;
        }
        if (!problem_.empty()) ui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "%s", ("This folder can't be opened: " + problem_ + ".").c_str());
        // (Flattened: the arrow keys and a controller's D-pad go from the buttons into the list and back.)
        ::ImGui::BeginChild("files", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
        const bool top = !at_.has_relative_path();
        if (std::exchange(focus_, false)) {
            ::ImGui::SetScrollY(0);
            ::ImGui::SetKeyboardFocusHere();
        }
        if (!top) {
            if (ui::Selectable((tr("..  (the folder above)") + "###above").c_str())) next = at_.parent_path();
        }
        // A controller's B, as "back" in every list of files: the folder above, and from the topmost out of here.
        if (::ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            if (top) close = true;
            else next = at_.parent_path();
        }
        // (Only the rows in view are drawn: a folder can hold tens of thousands.)
        ImGuiListClipper rows;
        rows.Begin(static_cast<int>(entries_.size()));
        while (rows.Step())
            for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i) {
                const FolderEntry& entry = entries_[static_cast<std::size_t>(i)];
                ::ImGui::PushID(i);
                if (ui::NameRow(entry.name + (entry.folder ? "/" : ""))) (entry.folder ? next : picked) = at_ / from_utf8(entry.name);
                ::ImGui::PopID();
            }
        if (entries_.empty() && problem_.empty()) ui::Text(folder_ ? "No folders in here." : "Nothing to choose in here.");
        ::ImGui::EndChild();

        if (close || !picked.empty()) {
            open_ = false;
            if (!picked.empty() && chosen_) chosen_(picked);
            chosen_ = nullptr;
        } else if (!next.empty()) {
            go(next);
        }
    }

private:
    void go(const std::filesystem::path& to) {
        at_ = to.has_filename() || !to.has_relative_path() ? to : to.parent_path();
        focus_ = true;
        entries_ = list_folder(at_, every_file_ ? std::vector<std::string>() : extensions_, !folder_, problem_);
    }

    std::string title_, problem_;
    std::filesystem::path at_, home_;
    std::vector<std::string> extensions_, drives_;
    std::vector<FolderEntry> entries_;
    Chosen chosen_;
    bool folder_ = false, every_file_ = false, open_ = false, focus_ = false;
};

}  // namespace qilin::launcher
