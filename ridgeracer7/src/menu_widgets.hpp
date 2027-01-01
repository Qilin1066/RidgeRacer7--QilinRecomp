// Dear ImGui's functions that show words, for menu.cpp: the words translated (menu_text.hpp), and a
// label too long for its place broken in lines, or begun on the next line when it follows another
// widget. A widget keeps its English label as its ImGui name, so a change of language leaves an open
// list open. The same file in each of the Wii games' projects.
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "menu_text.hpp"

namespace qilin::widgets {

using namespace ::ImGui;

// `words` in lines no wider than `room` (0: as they are).
inline std::string broken(std::string words, float room) {
    std::size_t line = 0;
    for (std::size_t at = words.find(' '); room > 0.0f && at != std::string::npos; at = words.find(' ', at + 1)) {
        const std::size_t next = words.find(' ', at + 1), end = next == std::string::npos ? words.size() : next;
        // (Each space the text up to the next one doesn't fit after becomes a line's end.)
        if (at > line && ::ImGui::CalcTextSize(words.c_str() + line, words.c_str() + end).x > room) words[at] = '\n', line = at + 1;
    }
    return words;
}
// `label`'s words translated, in lines no wider than `room` (0: as they are), and its English for its name.
inline std::string named(const char* label, float room = 0.0f) {
    const std::string_view all(label);
    const std::string_view shown = all.substr(0, all.find("##"));
    if (shown.empty()) return std::string(all);
    std::string words = broken(text::say(shown), room);
    if (words.ends_with('#')) words += ' ';  // (a key called #: ImGui would take its # for the first of the ### and show nothing)
    return words + "###" + label;
}
inline float room_for_label(float before) { return ::ImGui::GetContentRegionAvail().x - before; }
inline float tick_room() { return room_for_label(::ImGui::GetFrameHeight() + ::ImGui::GetStyle().ItemInnerSpacing.x); }
inline float button_room() { return room_for_label(2 * ::ImGui::GetStyle().FramePadding.x); }
// (A list's, a slider's or a field's label, to its right.)
inline float beside_room() { return room_for_label(::ImGui::CalcItemWidth() + ::ImGui::GetStyle().ItemInnerSpacing.x); }

// (A window as wide as its words has no edge to keep them in: its caller sets one, with PushTextWrapPos.)
inline bool has_edge() { return (::ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_AlwaysAutoResize) == 0; }
// After SameLine: what is `width` wide goes to the next line where this one has no room for it.
inline void place(float width) {
    const ImGuiWindowTempData& now = ::ImGui::GetCurrentWindow()->DC;
    if (!now.IsSameLine) return;
    const float room = has_edge() ? ::ImGui::GetContentRegionAvail().x : now.TextWrapPos > 0.0f ? now.TextWrapPos - ::ImGui::GetCursorPosX() : width;
    if (width <= room) return;
    // (SameLine's step past the last widget isn't a widget: the row before is no wider for it.)
    const float widest = now.CursorMaxPos.x;
    ::ImGui::NewLine();
    ::ImGui::GetCurrentWindow()->DC.CursorMaxPos.x = widest;
}
inline float width_of(const char* label) { return ::ImGui::CalcTextSize(named(label).c_str(), nullptr, true).x; }
inline void place_button(const char* label) { place(width_of(label) + 2 * ::ImGui::GetStyle().FramePadding.x); }
inline void place_tick(const char* label) { place(width_of(label) + ::ImGui::GetFrameHeight() + ::ImGui::GetStyle().ItemInnerSpacing.x); }
inline void lines(const std::string& words) {
    // (With most of the line left, as after a bullet, its lines begin where it does.)
    if (::ImGui::GetContentRegionAvail().x < 0.6f * ::ImGui::GetWindowWidth()) place(::ImGui::CalcTextSize(words.c_str()).x);
    const bool wrap = has_edge() && ::ImGui::GetCurrentWindow()->DC.TextWrapPos < 0.0f;
    if (wrap) ::ImGui::PushTextWrapPos(0.0f);
    ::ImGui::TextUnformatted(words.c_str());
    if (wrap) ::ImGui::PopTextWrapPos();
}

// How wide the longest word of `label` is.
inline float longest_word(const char* label) {
    const std::string words = text::say(std::string_view(label).substr(0, std::string_view(label).find("##")));
    float longest = 0.0f;
    for (std::size_t at = 0; at < words.size();) {
        const std::size_t end = words.find(' ', at) == std::string::npos ? words.size() : words.find(' ', at);
        const float width = ::ImGui::CalcTextSize(words.c_str() + at, words.c_str() + end).x;
        longest = width > longest ? width : longest, at = end + 1;
    }
    return longest;
}
// A slider, list or field gives up some of its width to a label whose longest word its place can't hold.
inline float give_way(const char* label) {
    const float longest = longest_word(label);
    if (longest > beside_room()) {
        const float least = 6 * ::ImGui::GetFontSize(), left = room_for_label(longest + ::ImGui::GetStyle().ItemInnerSpacing.x);
        ::ImGui::SetNextItemWidth(left > least ? left : least);
    }
    return beside_room();
}

// The same for a list that shows `shown`: as wide as that needs, as far as the label leaves it room (it was cut at the
// box's edge, with a large menu or on a phone).
inline float give_way(const char* label, const std::string& shown) {
    (void)give_way(label);
    const ImGuiStyle& style = ::ImGui::GetStyle();
    const float need = ::ImGui::CalcTextSize(shown.c_str()).x + 2 * style.FramePadding.x + ::ImGui::GetFrameHeight() + 1;
    if (const float now = ::ImGui::CalcItemWidth(); need > now) {
        const float most = room_for_label(longest_word(label) + style.ItemInnerSpacing.x), width = need < most ? need : most;
        ::ImGui::SetNextItemWidth(width > now ? width : now);
    }
    return beside_room();
}

inline ImVec2 CalcTextSize(const char* words) { return ::ImGui::CalcTextSize(text::say(words).c_str()); }

inline std::string formatted(const char* format, va_list args) {
    va_list again;
    va_copy(again, args);
    const int size = std::vsnprintf(nullptr, 0, format, again);
    va_end(again);
    if (size <= 0) return {};
    std::string out(static_cast<std::size_t>(size) + 1, '\0');
    std::vsnprintf(out.data(), out.size(), format, args);
    out.resize(static_cast<std::size_t>(size));
    return text::say(out);
}
inline void TextUnformatted(const char* words) { lines(text::say(words)); }
inline void Text(const char* format, ...) IM_FMTARGS(1);
inline void Text(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    lines(words);
}
inline void TextDisabled(const char* format, ...) IM_FMTARGS(1);
inline void TextDisabled(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    ::ImGui::PushStyleColor(ImGuiCol_Text, ::ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    lines(words);
    ::ImGui::PopStyleColor();
}
inline void TextWrapped(const char* format, ...) IM_FMTARGS(1);
inline void TextWrapped(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    ::ImGui::TextWrapped("%s", words.c_str());
}
inline void TextColored(const ImVec4& colour, const char* format, ...) IM_FMTARGS(2);
inline void TextColored(const ImVec4& colour, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    ::ImGui::PushStyleColor(ImGuiCol_Text, colour);
    lines(words);
    ::ImGui::PopStyleColor();
}
inline void BulletText(const char* format, ...) IM_FMTARGS(1);
inline void BulletText(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    ::ImGui::Bullet();
    lines(words);
}
// A tooltip in lines of a readable length, and no wider than a small screen.
inline void SetTooltip(const char* format, ...) IM_FMTARGS(1);
inline void SetTooltip(const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    const float screen = ::ImGui::GetMainViewport()->WorkSize.x * 0.8f, readable = 40 * ::ImGui::GetFontSize();
    ::ImGui::SetTooltip("%s", broken(words, screen < readable ? screen : readable).c_str());
}
inline void SeparatorText(const char* words) { ::ImGui::SeparatorText(broken(text::say(words), ::ImGui::GetContentRegionAvail().x - 2 * ::ImGui::GetStyle().SeparatorTextPadding.x).c_str()); }

inline bool Button(const char* label) {
    place_button(label);
    return ::ImGui::Button(named(label, button_room()).c_str());
}
// (Dear ImGui cuts a small button's words at the button's foot, and with them the tails of g, j and p:
// here they are drawn over it whole, a little higher.)
inline bool SmallButton(const char* label) {
    place_button(label);
    const std::string name = named(label);
    ::ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 0));
    const bool pressed = ::ImGui::SmallButton(name.c_str());
    ::ImGui::PopStyleColor();
    const ImVec2 at = ::ImGui::GetItemRectMin();
    ::ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + ::ImGui::GetStyle().FramePadding.x, at.y - static_cast<float>(static_cast<int>(::ImGui::GetFontSize() / 8))),
                                          ::ImGui::GetColorU32(ImGuiCol_Text), name.c_str(), name.c_str() + name.find("##"));
    return pressed;
}
inline bool Checkbox(const char* label, bool* on) {
    place_tick(label);
    return ::ImGui::Checkbox(named(label, tick_room()).c_str(), on);
}
inline bool RadioButton(const char* label, bool on) {
    place_tick(label);
    return ::ImGui::RadioButton(named(label, tick_room()).c_str(), on);
}
inline bool RadioButton(const char* label, int* value, int mine) {
    place_tick(label);
    return ::ImGui::RadioButton(named(label, tick_room()).c_str(), value, mine);
}
inline bool Selectable(const char* label, bool selected = false, ImGuiSelectableFlags flags = 0) { return ::ImGui::Selectable(named(label).c_str(), selected, flags); }
inline bool SliderInt(const char* label, int* value, int least, int most, const char* format = "%d", ImGuiSliderFlags flags = 0) {
    return ::ImGui::SliderInt(named(label, give_way(label)).c_str(), value, least, most, text::say(format).c_str(), flags);
}
inline bool SliderFloat(const char* label, float* value, float least, float most, const char* format = "%.3f", ImGuiSliderFlags flags = 0) {
    return ::ImGui::SliderFloat(named(label, give_way(label)).c_str(), value, least, most, text::say(format).c_str(), flags);
}
inline bool InputText(const char* label, char* typed, std::size_t size, ImGuiInputTextFlags flags = 0, ImGuiInputTextCallback callback = nullptr, void* data = nullptr) {
    return ::ImGui::InputText(named(label, give_way(label)).c_str(), typed, size, flags, callback, data);
}
inline bool BeginCombo(const char* label, const char* shown) {
    const std::string words = text::say(shown);
    return ::ImGui::BeginCombo(named(label, give_way(label, words)).c_str(), words.c_str());
}
inline bool Combo(const char* label, int* value, const char* const* items, int count) {
    std::vector<std::string> words;
    std::vector<const char*> list;
    for (int i = 0; i < count; ++i) words.push_back(text::say(items[i]));
    for (const std::string& each : words) list.push_back(each.c_str());
    const std::string shown = *value >= 0 && *value < count ? words[static_cast<std::size_t>(*value)] : std::string();
    return ::ImGui::Combo(named(label, give_way(label, shown)).c_str(), value, list.data(), count);
}
inline bool BeginTabItem(const char* label, bool* open = nullptr, ImGuiTabItemFlags flags = 0) { return ::ImGui::BeginTabItem(named(label).c_str(), open, flags); }
inline bool CollapsingHeader(const char* label, ImGuiTreeNodeFlags flags = 0) { return ::ImGui::CollapsingHeader(named(label).c_str(), flags); }
inline bool TreeNode(const char* label) { return ::ImGui::TreeNode(named(label).c_str()); }
inline bool TreeNode(const char* name, const char* format, ...) IM_FMTARGS(2);
inline bool TreeNode(const char* name, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string words = formatted(format, args);
    va_end(args);
    return ::ImGui::TreeNode(name, "%s", words.c_str());
}
// A question over the menu: in the middle of what the system leaves free (`at`, `size`), its words no
// wider than that. After it, end_question. Its first answer, the one that loses nothing, is highlighted
// whatever opened it and wherever a click fell: while ImGui's highlight is hidden, as after a mouse or a
// touch, no key and no controller button presses anything.
inline bool begin_question(const char* name, ImVec2 at, ImVec2 size, ImGuiWindowFlags flags = 0) {
    ::ImGui::SetNextWindowPos(ImVec2(at.x + size.x / 2, at.y + size.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ::ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), size);
    if (!::ImGui::BeginPopupModal(named(name).c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | flags)) return false;
    ::ImGui::SetNavCursorVisible(true);
    const float edge = size.x - 2 * ::ImGui::GetStyle().WindowPadding.x;
    ::ImGui::PushTextWrapPos(edge > 1.0f ? edge : 1.0f);
    return true;
}
inline void end_question() {
    ::ImGui::PopTextWrapPos();
    ::ImGui::EndPopup();
}
inline void OpenPopup(const char* name) { ::ImGui::OpenPopup(named(name).c_str()); }
inline bool BeginPopup(const char* name, ImGuiWindowFlags flags = 0) { return ::ImGui::BeginPopup(named(name).c_str(), flags); }
inline void TableSetupColumn(const char* label, ImGuiTableColumnFlags flags = 0, float width = 0.0f) {
    ::ImGui::TableSetupColumn(text::say(label).c_str(), flags, width);
}

}  // namespace qilin::widgets
