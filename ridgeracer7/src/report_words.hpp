// What a report says of the game and the computer, in English whatever the menu's language: the settings' "Copy details" and
// F9's info.txt say the same. Nothing of the player's: what may hold a folder's name goes through ProfileRedaction after.
#pragma once

#include <cstdio>
#include <string>
#include <vector>

namespace rr7 {

struct ReportFacts {
    std::string version, disc, system, processor, graphics, driver, aspect_set;
    unsigned memory_mib = 0, scale = 1, scale_set = 1;
    double aspect = 0, hertz = 0;
    int window_w = 0, window_h = 0;
    bool full_screen = false, two_play = false, wheel = false;
    std::vector<std::string> controllers, settings, notices;
    std::string frame_times;
};

inline std::string report_text(const ReportFacts& f) {
    const auto figures = [](const char* format, auto... values) {
        char line[192];
        std::snprintf(line, sizeof line, format, values...);
        return std::string(line);
    };
    std::string text = "Ridge Racer 7 QilinRecomp " + f.version + "\nDisc: " + (f.disc.empty() ? "unknown" : f.disc) + "\nSystem: " + f.system +
                       "\nProcessor: " + f.processor + "\nMemory: " + figures("%.1f GB", f.memory_mib / 1024.0) + "\nGraphics: " + f.graphics + " (" + f.driver +
                       ")\nWindow: " + std::to_string(f.window_w) + "x" + std::to_string(f.window_h) + (f.full_screen ? ", full screen, " : ", ") +
                       figures("%.0f Hz", f.hertz) + "\nRender resolution: " + std::to_string(f.scale) + "x active, " + std::to_string(f.scale_set) +
                       "x configured\nAspect ratio: " + figures("%.3f:1 active, ", f.aspect) + f.aspect_set + " configured\nFrame times: " + f.frame_times +
                       "\nTwo play: " + (f.two_play ? "yes" : "no") + "\nControllers:";
    if (f.controllers.empty() && !f.wheel) text += " none";
    for (size_t i = 0; i < f.controllers.size(); ++i) text += (i ? ", " : " ") + f.controllers[i];
    if (f.wheel) text += f.controllers.empty() ? " a wheel" : ", a wheel";
    const auto list = [&](const char* head, const std::vector<std::string>& lines) {
        text += std::string("\n") + head + (lines.empty() ? " none" : "");
        for (const std::string& line : lines) text += "\n  " + line;
    };
    list("Settings not at their defaults:", f.settings);
    list("Notices since the start:", f.notices);
    return text + "\n";
}

}  // namespace rr7
