// The menu's own language, by the system or as chosen: menu_language in the settings file, and the
// list on the Game page. The same file in each of the Wii games' projects.
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>

#include <SDL3/SDL.h>
#include <imgui.h>

#include "menu_text.hpp"
#include "menu_widgets.hpp"

namespace qilin::text {

// `setting`: 0 the system's language (English where the menu hasn't it), else 1 + its place in kLanguages.
// Asked again when the system's changes (SDL_EVENT_LOCALE_CHANGED).
inline void choose_language(unsigned setting) {
    std::optional<Language> language;
    if (setting >= 1 && setting <= kLanguages.size()) language = static_cast<Language>(setting - 1);
    int count = 0;
    SDL_Locale** wanted = language ? nullptr : SDL_GetPreferredLocales(&count);
    for (int i = 0; wanted && !language && i < count; ++i)
        if (wanted[i]->language) language = language_of(wanted[i]->language);
    SDL_free(wanted);
    g_language.store(language.value_or(Language::English), std::memory_order_relaxed);
}

// The list, its choice shown at once. Each language by its own name: who can't read the menu finds theirs.
inline void language_list(unsigned& setting) {
    const unsigned now = setting <= kLanguages.size() ? setting : 0;
    const std::string shown = now ? std::string(kLanguages[now - 1].name) : say("As the system");
    constexpr const char* kLabel = "The menu's language";
    if (!::ImGui::BeginCombo(widgets::named(kLabel, widgets::give_way(kLabel)).c_str(), shown.c_str())) return;
    if (widgets::Selectable("As the system", now == 0)) setting = 0;
    for (std::size_t i = 0; i < kLanguages.size(); ++i)
        if (::ImGui::Selectable(kLanguages[i].name, now == i + 1)) setting = static_cast<unsigned>(i) + 1;
    ::ImGui::EndCombo();
    if (setting != now) choose_language(setting);
}

}  // namespace qilin::text
