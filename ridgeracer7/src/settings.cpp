// The settings file and the controller from its bindings (settings.hpp). Runtime code: no std::format.
#include "settings.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

#include "qilin/host/cache_file.hpp"
#include "qilin/host/pad.hpp"
#include "qilin/host/wheel_pedals.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/report.hpp"
#include "touch_places.hpp"

namespace rr7 {
namespace host = qilin::host;

namespace {

constexpr const char* kControlNames[kControlCount] = {
    "cross", "circle", "square", "triangle", "l1", "r1", "l2", "r2", "l3", "r3", "start", "select",
    "up", "down", "left", "right",
    "left_stick_up", "left_stick_down", "left_stick_left", "left_stick_right",
    "right_stick_up", "right_stick_down", "right_stick_left", "right_stick_right"};
constexpr const char* kControlLabels[kControlCount] = {
    "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3 (left stick, pressed)", "R3 (right stick, pressed)",
    "START", "SELECT", "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right"};

// Each button as the console reports it (machine.hpp's PadState): which word, its bit, its place among the pressures (or -1).
struct Ds3Button {
    bool second;
    uint16_t bit;
    int pressure;
};
constexpr Ds3Button kDs3[kButtonCount] = {
    {true, 0x40, 6},  {true, 0x20, 5},  {true, 0x80, 7},  {true, 0x10, 4},   // cross circle square triangle
    {true, 0x04, 8},  {true, 0x08, 9},  {true, 0x01, 10}, {true, 0x02, 11},  // L1 R1 L2 R2
    {false, 0x02, -1}, {false, 0x04, -1}, {false, 0x08, -1}, {false, 0x01, -1},  // L3 R3 start select
    {false, 0x10, 2}, {false, 0x40, 3}, {false, 0x80, 1}, {false, 0x20, 0},  // up down left right
};

struct PadName {
    const char* name;   // in the file
    const char* label;  // in the menu
    uint32_t bit;
};
constexpr PadName kPadNames[] = {
    {"Up", "Pad Up", host::kPadUp},       {"Down", "Pad Down", host::kPadDown},  {"Left", "Pad Left", host::kPadLeft},
    {"Right", "Pad Right", host::kPadRight}, {"A", "Pad A", host::kPadA},           {"B", "Pad B", host::kPadB},
    {"X", "Pad X", host::kPadX},          {"Y", "Pad Y", host::kPadY},           {"Start", "Pad Start", host::kPadStart},
    {"Back", "Pad Back", host::kPadBack}, {"Guide", "Pad Guide", host::kPadGuide},
    {"LB", "Pad LB", host::kPadLB},       {"RB", "Pad RB", host::kPadRB},        {"LT", "Pad LT", host::kPadLT},
    {"RT", "Pad RT", host::kPadRT},       {"L3", "Pad L3", host::kPadL3},        {"R3", "Pad R3", host::kPadR3},
    {"Misc", "Pad Share", host::kPadMisc}, {"P1", "Pad paddle P1", host::kPadP1}, {"P2", "Pad paddle P2", host::kPadP2},
    {"P3", "Pad paddle P3", host::kPadP3}, {"P4", "Pad paddle P4", host::kPadP4}, {"Touchpad", "Pad touchpad", host::kPadTouchpad},
};

// SDL names containing the settings file's list separator or comment marker.
constexpr struct {
    const char* scancode;
    const char* setting;
} kKeyAliases[] = {{",", "comma"}, {"Keypad ,", "keypad comma"}, {"#", "hash"}, {"Keypad #", "keypad hash"}};

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool parse_binding(const std::string& text, Binding& b, std::string& why) {
    const std::string t = trim(text);
    if (lower(t) == "mouse") {
        b = {Binding::kMouse, 0, {}};
        return true;
    }
    const size_t colon = t.find(':');
    if (colon == std::string::npos) {
        why = "'" + t + "' isn't an input: write pad:<button>, key:<key> or mouse";
        return false;
    }
    const std::string kind = lower(trim(t.substr(0, colon))), name = trim(t.substr(colon + 1));
    if (kind == "pad") {
        for (const PadName& p : kPadNames)
            if (lower(name) == lower(p.name)) {
                b = {Binding::kPad, p.bit, {}};
                return true;
            }
        why = "'" + name + "' isn't a pad button (Up Down Left Right A B X Y Start Back Guide LB RB LT RT L3 R3 Misc P1 P2 P3 P4 Touchpad)";
        return false;
    }
    if (kind == "key") {
        if (name.empty()) {
            why = "key: needs a key's name";
            return false;
        }
        if (key_reserved(name)) {
            why = "key:" + name + " is kept for the program (Escape, F1 and Back open the settings menu, F3 the frame times, F9 captures, F11 is full screen)";
            return false;
        }
        const std::string token = lower(name);
        for (const auto& alias : kKeyAliases) {
            if (token == alias.setting) {
                b = {Binding::kKey, 0, alias.scancode};
                return true;
            }
        }
        b = {Binding::kKey, 0, name};
        return true;
    }
    why = "'" + kind + "' isn't a kind of input (pad, key, mouse)";
    return false;
}

Binding pad(uint32_t bit) { return {Binding::kPad, bit, {}}; }
Binding key(const char* name) { return {Binding::kKey, 0, name}; }

const char* scaling_name(host::Scaling s) {
    switch (s) {
        case host::Scaling::integer: return "integer";
        case host::Scaling::stretch: return "stretch";
        case host::Scaling::fit: break;
    }
    return "fit";
}

// A name for the console: printable ASCII, 1 to `most` characters (the system's own limits, less its zero), with no #
// (the file's comments) and no spaces at its ends (trimmed when read), so that it reads back as written.
bool console_name(const std::string& value, size_t most) {
    if (value.empty() || value.size() > most || value.front() == ' ' || value.back() == ' ') return false;
    return std::all_of(value.begin(), value.end(), [](char ch) { return ch >= 0x20 && ch < 0x7f && ch != '#'; });
}

ConsoleSettings g_console;

}  // namespace

bool Binding::operator==(const Binding& other) const {
    if (kind != other.kind) return false;
    if (kind == kPad) return pad == other.pad;
    if (kind == kMouse) return true;
    return std::ranges::equal(key, other.key, [](unsigned char a, unsigned char b) {
        return std::tolower(a) == std::tolower(b);
    });
}

const char* control_name(Control c) { return kControlNames[c]; }
const char* control_label(Control c) { return kControlLabels[c]; }

const char* pad_button_name(uint32_t bit) {
    for (const PadName& p : kPadNames)
        if (p.bit == bit) return p.name;
    return nullptr;
}

bool key_reserved(const std::string& name) {
    const std::string l = lower(trim(name));
    // (F9 too: the menu takes it for a capture first, so a control on it never worked and each press made an archive.
    // And AC Back, Android's Back, which opens the menu as Escape does.)
    return l == "escape" || l == "f1" || l == "f3" || l == "f9" || l == "f11" || l == "ac back";
}

bool key_writable(const std::string& name) {
    return name.find_first_of(",#") == std::string::npos ||
           std::ranges::any_of(kKeyAliases, [&](const auto& alias) { return name == alias.scancode; });
}

std::string binding_text(const Binding& b) {
    switch (b.kind) {
        case Binding::kMouse: return "mouse";
        case Binding::kKey:
            for (const auto& alias : kKeyAliases)
                if (b.key == alias.scancode) return std::string("key:") + alias.setting;
            return "key:" + b.key;
        case Binding::kPad:
            if (const char* n = pad_button_name(b.pad)) return std::string("pad:") + n;
    }
    return "?";
}

std::string binding_label(const Binding& b, const KeyLabel& key_label) {
    switch (b.kind) {
        case Binding::kMouse: return "Mouse";
        case Binding::kKey:
            if (key_label) {
                std::string label = key_label(b.key);
                if (!label.empty()) return label;
            }
            return b.key;
        case Binding::kPad:
            for (const PadName& p : kPadNames)
                if (p.bit == b.pad) return p.label;
    }
    return "?";
}

// The DualShock 3's face buttons where they sit: cross at the bottom, circle on the right, square on the left, triangle at
// the top, which on an Xbox-style pad are A, B, X and Y. The keyboard's layout is a stated choice (the one main.cpp had
// before the settings): arrows the D-pad, Z cross, X circle, A square, S triangle, Q L1, W R1, 1 L2, 2 R2, Return START,
// Backspace SELECT; C and V the sticks pressed, J L I K the left stick, the keypad's 4 6 8 2 the right.
namespace {
// The keyboard's keys bound to a control ("2", "Left or J"), or "no key"; with `pads`, the pad's buttons after them.
std::string inputs_for(const Settings& s, Control c, bool pads, const KeyLabel& key_label) {
    std::string keys, buttons;
    for (const Binding& b : s.controls[c]) {
        std::string& into = b.kind == Binding::kPad ? buttons : keys;
        if (b.kind == Binding::kPad && !pads) continue;
        if (!into.empty()) into += " / ";
        into += binding_label(b, key_label);
    }
    if (keys.empty()) keys = "no key";
    return buttons.empty() ? keys : keys + "; " + buttons;
}
}  // namespace

// The game's own controller configurations (its Options, Controller: A to E), as its screen draws them: which of the
// DualShock 3's buttons accelerates, brakes, shifts and fires the nitrous in each (L2/R2 are the diagram's top row,
// L1/R1 its second). A new save has A: cross accelerates and R2 is a nitrous button (in headless races R2 held all the
// way only revved the engine on the grid, where cross drove the car). D and E put the throttle and brake on R2 and L2.
namespace {
struct GameLayout {
    Control accelerate, brake, upshift, downshift, nitrous1, nitrous2;
};
constexpr GameLayout kGameLayouts[5] = {
    {kCtlCross, kCtlSquare, kCtlR1, kCtlL1, kCtlR2, kCtlL2},      // A
    {kCtlCross, kCtlCircle, kCtlR1, kCtlL1, kCtlR2, kCtlL2},      // B
    {kCtlCircle, kCtlCross, kCtlR1, kCtlL1, kCtlR2, kCtlL2},      // C
    {kCtlR2, kCtlL2, kCtlSquare, kCtlCross, kCtlR1, kCtlL1},      // D
    {kCtlR2, kCtlL2, kCtlR1, kCtlL1, kCtlCircle, kCtlTriangle},  // E
};
const GameLayout& layout_of(int game_config) { return kGameLayouts[game_config >= 1 && game_config <= 5 ? game_config - 1 : 0]; }
char letter_of(int game_config) { return "ABCDE"[game_config >= 1 && game_config <= 5 ? game_config - 1 : 0]; }
// A button as the game's screens name it ("Cross", "R2").
std::string button_name(Control c) {
    std::string label = control_label(c);
    return label.substr(0, label.find(' '));
}
// "Cross (Z; Pad A)": the button, then the keys and pad buttons bound to it now.
std::string button_and_inputs(const Settings& s, Control c, const KeyLabel& key_label) {
    return button_name(c) + " (" + inputs_for(s, c, true, key_label) + ")";
}
}  // namespace

std::string driving_help(const Settings& s, int game_config, const KeyLabel& key_label) {
    const GameLayout& g = layout_of(game_config);
    const bool triggers = g.accelerate == kCtlR2;
    const Control confirm = s.enter_button == "circle" ? kCtlCircle : kCtlCross, back = confirm == kCtlCross ? kCtlCircle : kCtlCross;
    std::string text = std::string("Driving, by the game's own controller configuration ") + letter_of(game_config) +
                       (game_config >= 1 && game_config <= 5 ? " (this save's; the game's Options, Controller chooses A to E)"
                                                             : " (a new save's, until the game has read yours; the game's Options, Controller chooses A to E: "
                                                               "D and E accelerate with R2 and brake with L2)") +
                       ". Accelerate: " + button_and_inputs(s, g.accelerate, key_label) + ". Brake: " + button_and_inputs(s, g.brake, key_label) +
                       (triggers ? " (a controller's triggers part way give part throttle and brake)" : "") + ". Shift up: " +
                       button_and_inputs(s, g.upshift, key_label) + ", down: " + button_and_inputs(s, g.downshift, key_label) + ". Nitrous: " +
                       button_and_inputs(s, g.nitrous1, key_label) + ", two at once: " + button_and_inputs(s, g.nitrous2, key_label) +
                       ". Steer: the left stick (keys " + inputs_for(s, kCtlLeftLeft, false, key_label) + " and " + inputs_for(s, kCtlLeftRight, false, key_label) +
                       "). Menus: " + button_name(confirm) + " (" + inputs_for(s, confirm, false, key_label) + ") to confirm, " + button_name(back) + " (" +
                       inputs_for(s, back, false, key_label) + ") to go back.";
    return text;
}

std::string start_hint(const Settings& s, int game_config, const KeyLabel& key_label) {
#if defined(QILIN_IOS) || defined(__ANDROID__)
    (void)s, (void)game_config, (void)key_label;  // (what is pressed there is drawn on the screen)
    return "Touch the screen for the controls; the cog at the top opens the settings (controller: Back + Start)";
#else
    const GameLayout& g = layout_of(game_config);
    const auto key = [&](Control c) {
        const std::string keys = inputs_for(s, c, false, key_label);
        return button_name(c) + " (" + (keys == "no key" ? keys : "key " + keys) + ")";
    };
    constexpr const char* kMenu = "F1 or Esc (controller: Back + Start)";
    return std::string(kMenu) + ": settings.\nAccelerate: " + key(g.accelerate) + ", brake: " + key(g.brake) +
           (game_config >= 1 && game_config <= 5 ? std::string(" (the game's controller configuration ") + letter_of(game_config) + ")"
                                                 : std::string(" (a new save's configuration A; the game's Options, Controller changes it)"));
#endif
}

Settings default_settings() {
    Settings s;
    s.controls[kCtlCross] = {pad(host::kPadA), key("Z")};
    s.controls[kCtlCircle] = {pad(host::kPadB), key("X")};
    s.controls[kCtlSquare] = {pad(host::kPadX), key("A")};
    s.controls[kCtlTriangle] = {pad(host::kPadY), key("S")};
    s.controls[kCtlL1] = {pad(host::kPadLB), key("Q")};
    s.controls[kCtlR1] = {pad(host::kPadRB), key("W")};
    s.controls[kCtlL2] = {pad(host::kPadLT), key("1")};
    s.controls[kCtlR2] = {pad(host::kPadRT), key("2")};
    s.controls[kCtlL3] = {pad(host::kPadL3), key("C")};
    s.controls[kCtlR3] = {pad(host::kPadR3), key("V")};
    s.controls[kCtlStart] = {pad(host::kPadStart), key("Return")};
    s.controls[kCtlSelect] = {pad(host::kPadBack), key("Backspace")};
    s.controls[kCtlUp] = {pad(host::kPadUp), key("Up")};
    s.controls[kCtlDown] = {pad(host::kPadDown), key("Down")};
    s.controls[kCtlLeft] = {pad(host::kPadLeft), key("Left")};
    s.controls[kCtlRight] = {pad(host::kPadRight), key("Right")};
    s.controls[kCtlLeftUp] = {key("I")};
    s.controls[kCtlLeftDown] = {key("K")};
    s.controls[kCtlLeftLeft] = {key("J")};
    s.controls[kCtlLeftRight] = {key("L")};
    s.controls[kCtlRightUp] = {key("Keypad 8")};
    s.controls[kCtlRightDown] = {key("Keypad 2")};
    s.controls[kCtlRightLeft] = {key("Keypad 4")};
    s.controls[kCtlRightRight] = {key("Keypad 6")};
    return s;
}

void default_picture(Settings& s) {
    const Settings d = default_settings();
    s.scaling = d.scaling, s.smooth = d.smooth, s.draw_distance = d.draw_distance, s.anisotropy = d.anisotropy;
    s.render_resolution = d.render_resolution, s.aspect_ratio = d.aspect_ratio;
    s.hud = d.hud, s.hud_placement = d.hud_placement, s.hud_inset_x = d.hud_inset_x, s.hud_inset_y = d.hud_inset_y;
    s.texture_packs = d.texture_packs, s.dump_textures = d.dump_textures, s.interpolate = d.interpolate;
    s.motion_blur = d.motion_blur;
    s.smaa = d.smaa, s.fsr = d.fsr, s.sharpness = d.sharpness, s.fsr3 = d.fsr3;
    s.look = d.look, s.scanlines = d.scanlines, s.mask = d.mask;
    s.brightness = d.brightness, s.contrast = d.contrast, s.gamma = d.gamma, s.saturation = d.saturation, s.colour_aid = d.colour_aid;
    s.vsync = d.vsync, s.low_latency = d.low_latency, s.match_refresh = d.match_refresh, s.variable_refresh = d.variable_refresh;
    s.performance_overlay = d.performance_overlay;
}

void picture_level(Settings& s, Level level) {
    const bool best = level == Level::best, light = level == Level::light;
    s.render_resolution = best ? 2 : 1;
    s.anisotropy = best ? 16 : light ? 1 : 8;
    s.smaa = !light;
    s.fsr = !light;
    s.fsr3 = "off", s.interpolate = false;
}

void least_delay(Settings& s) {
    // (A picture between each two holds the game's own back half a frame.)
    s.interpolate = false;
    s.vsync = false, s.low_latency = true;
    s.sound_extra_ms = 0;
}

bool is_picture_level(const Settings& s, Level level) {
    Settings as = s;
    picture_level(as, level);
    return as.render_resolution == s.render_resolution && as.anisotropy == s.anisotropy && as.smaa == s.smaa && as.fsr == s.fsr &&
           as.fsr3 == s.fsr3 && as.interpolate == s.interpolate;
}
bool is_least_delay(const Settings& s) { return !s.interpolate && !s.vsync && s.low_latency && s.sound_extra_ms == 0; }

void set_original_display(Settings& s, bool original) {
    if (original == bool(s.enhanced_display)) return;
    if (original) {
        s.enhanced_display = std::make_shared<Settings>(s);
        s.anisotropy = 1;
        s.motion_blur = true;
        s.smaa = false;
        s.fsr = false;  // (smooth stays: 1080 lines on 1440 without it are some once and some twice, which no television showed)
        s.look = qilin::host::Look::plain;
        s.render_resolution = 1;
        s.fsr3 = "off";
        s.interpolate = false;
        s.texture_packs = false;
        s.aspect_ratio = "16:9";
        s.hud = Settings{}.hud;
        s.hud_placement = "original";
        s.brightness = s.contrast = s.gamma = s.saturation = 100;  // (the aid for weak colours stays: it is for the player's eyes)
        s.draw_distance = 1;  // (the game's own scenery: a comparison with 16x scenery wasn't one)
        return;
    }
    const auto enhanced = std::move(s.enhanced_display);
    s.anisotropy = enhanced->anisotropy;
    s.motion_blur = enhanced->motion_blur;
    s.smaa = enhanced->smaa;
    s.fsr = enhanced->fsr;
    s.smooth = enhanced->smooth;
    s.look = enhanced->look;
    s.render_resolution = enhanced->render_resolution;
    s.fsr3 = enhanced->fsr3;
    s.interpolate = enhanced->interpolate;
    s.texture_packs = enhanced->texture_packs;
    s.aspect_ratio = enhanced->aspect_ratio;
    s.hud = enhanced->hud;
    s.hud_placement = enhanced->hud_placement;
    s.draw_distance = enhanced->draw_distance;
    s.brightness = enhanced->brightness, s.contrast = enhanced->contrast, s.gamma = enhanced->gamma, s.saturation = enhanced->saturation;
}

// Expand preset keys from older settings files.
static bool read_legacy_preset(Settings& s, const std::string& name) {
    if (name == "original" || name == "low-end") {
        s.render_resolution = 1, s.anisotropy = 1, s.smaa = false, s.fsr = false, s.fsr3 = "off";
    } else if (name == "desktop") {
        s.render_resolution = 2, s.anisotropy = 16, s.smaa = false, s.fsr = false, s.fsr3 = "off";
    } else {
        return false;
    }
    return true;
}

host::Picture picture_of(const Settings& s, bool fsr3_resting) {
    host::Picture p;
    p.scaling = s.scaling;
    p.smooth = s.smooth;
    p.smaa = fsr3_ratio(s) == 0.0f ? s.smaa : fsr3_resting, p.fsr = s.fsr, p.sharpness = float(s.sharpness) / 100.0f;
    p.look = s.look;
    p.scanlines = float(s.scanlines) / 100.0f;
    p.mask = float(s.mask) / 100.0f;
    p.brightness = (float(s.brightness) - 100.0f) / 100.0f, p.contrast = float(s.contrast) / 100.0f;
    p.gamma = float(s.gamma) / 100.0f, p.saturation = float(s.saturation) / 100.0f;
    p.colour_aid = s.colour_aid;
    p.vsync = s.vsync;
    p.low_latency = s.low_latency;
    p.match_refresh = s.match_refresh;
    p.variable_refresh = s.variable_refresh;
    return p;
}

const Language* language_named(std::string_view name) {
    for (const Language& l : kLanguages)
        if (name == l.name) return &l;
    return nullptr;
}

ConsoleSettings console_of(const Settings& s) {
    ConsoleSettings c;
    const Language* language = language_named(s.language);
    c.language = language ? language->code : 1;
    c.enter_button = s.enter_button == "circle" ? 0 : 1;
    c.time_zone = s.time_zone;
    c.nickname = s.nickname;
    c.user_name = s.user_name;
    return c;
}

void set_console_settings(const ConsoleSettings& c) { g_console = c; }
const ConsoleSettings& console_settings() { return g_console; }

namespace {

// Every line; a bad one stops it, or with keep_going is said and skipped (the rest still read).
bool parse_lines(const std::string& text, Settings& out, std::vector<std::string>& errors, bool keep_going) {
    Settings s = default_settings();
    std::istringstream in(text);
    std::string line, section;
    bool seen[kControlCount + 1] = {};  // (the last: mute_sound)
    std::set<std::string> scalar_seen;
    // The settings under a section that isn't one, added to its error when it ends: "1 line didn't read" was said of a
    // misspelt [dispaly], and every display setting under it went back to its default.
    size_t bad_section = SIZE_MAX;
    unsigned under_bad_section = 0;
    const auto end_bad_section = [&] {
        if (bad_section < errors.size() && under_bad_section)
            errors[bad_section] += " (so the " + std::to_string(under_bad_section) + (under_bad_section == 1 ? " setting" : " settings") +
                                   " under it went back to the default)";
        bad_section = SIZE_MAX, under_bad_section = 0;
    };
    for (int n = 1; std::getline(in, line); ++n) {
      // The setting a line sets, marked as set only once its value reads: a value that doesn't read, then the line put
      // right below it, was "set twice", and the setting stayed at its default.
      std::string setting;
      int control = -1;
      const auto one = [&]() -> bool {
        const auto fail = [&](const std::string& why) {
            errors.push_back("line " + std::to_string(n) + ": " + why);
            return false;
        };
        if (n == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);  // (a byte-order mark, as some editors save)
        line = trim(line);
        if (line.find('\0') != std::string::npos) return fail("a setting contains a NUL character");
        // A # starts a comment, except inside a value written in double quotes (a display or a
        // sound device can be called "Speakers #2"); there, "" is a quote.
        std::string value;
        if (const size_t hash = line.find('#'), eq = line.find('='); eq != std::string::npos && (hash == std::string::npos || eq < hash)) {
            const std::string rest = trim(line.substr(eq + 1));
            if (!rest.empty() && rest.front() == '"') {
                size_t at = 1;
                for (;; ++at) {
                    if (at >= rest.size()) return fail("a value that opens with a quote needs its closing quote");
                    if (rest[at] != '"') value += rest[at];
                    else if (at + 1 < rest.size() && rest[at + 1] == '"') value += '"', ++at;
                    else break;
                }
                const std::string after = trim(rest.substr(at + 1));
                if (!after.empty() && after.front() != '#') return fail("unexpected text after the closing quote");
            } else {
                value = trim(rest.substr(0, rest.find('#')));
            }
            line.erase(eq + 1);
        } else if (hash != std::string::npos) {
            line.erase(hash);
        }
        line = trim(line);
        if (line.empty()) return true;
        if (line.front() == '[') {
            end_bad_section();
            if (line.back() != ']') return fail("a section is written [name]");
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (section != "display" && section != "sound" && section != "controls" && section != "console")
                return fail("there's no section [" + section + "] (display, sound, controls, console)");
            return true;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return fail("expected name = value");
        const std::string name = lower(trim(line.substr(0, eq)));
        // (stick_deadzone, second_player and pause_on_disconnect too, the settings of [controls] that aren't controls: set twice, the last one was taken unsaid.)
        if (!section.empty() && section != "?" && (section != "controls" || name == "stick_deadzone" || name == "second_player" || name == "pause_on_disconnect" || name.starts_with("touch_") || name.starts_with("wheel_"))) {
            setting = section + "." + name;
            if (scalar_seen.contains(setting)) return fail("'" + name + "' is set twice");
        }
        if (section.empty()) return fail("'" + name + "' comes before any [section]");
        if (section == "?") return ++under_bad_section, true;  // under a section that isn't one (said once, at its line)
        const std::string v = lower(value);
        const auto boolean = [&](bool& to) {
            // (on, yes and 1 too, as other programs' files have them: written by hand, they put the setting back to its default.)
            if (v == "true" || v == "on" || v == "yes" || v == "1") to = true;
            else if (v == "false" || v == "off" || v == "no" || v == "0") to = false;
            else return fail(name + " is true or false");
            return true;
        };
        const auto number = [&](unsigned& to, unsigned lo, unsigned hi) {
            unsigned x = 0;
            const auto end = v.data() + v.size();
            const auto parsed = std::from_chars(v.data(), end, x);
            if (v.size() > 4 || parsed.ec != std::errc{} || parsed.ptr != end || x < lo || x > hi)
                return fail(name + " is a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
            to = x;
            return true;
        };
        if (section == "display") {
            if (name == "preset") {
                if (!read_legacy_preset(s, v)) return fail("the presets are original, low-end and desktop");
            } else if (name == "fullscreen") {
                if (!boolean(s.fullscreen)) return false;
            } else if (name == "monitor") {
                s.monitor = value;
            } else if (name == "window_width") {
                if (!number(s.window_width, 0, 8192)) return false;
            } else if (name == "window_height") {
                if (!number(s.window_height, 0, 8192)) return false;
            } else if (name == "window_x" || name == "window_y") {
                int& to = name == "window_x" ? s.window_x : s.window_y;
                if (v == "center") {
                    to = kWindowCentered;
                } else {
                    // A whole number, maybe negative (a display left of or above the main one).
                    const bool negative = !v.empty() && v.front() == '-';
                    const std::string digits = negative ? v.substr(1) : v;
                    bool good = !digits.empty() && digits.size() <= 5;
                    int x = 0;
                    for (char ch : digits) good = good && std::isdigit(static_cast<unsigned char>(ch)), x = x * 10 + (ch - '0');
                    if (!good || x > 32767) return fail(name + " is center or a whole number from -32767 to 32767");
                    to = negative ? -x : x;
                }
            } else if (name == "window_maximized") {
                if (!boolean(s.window_maximized)) return false;
            } else if (name == "pause_unfocused") {
                if (!boolean(s.pause_unfocused)) return false;
            } else if (name == "pause_asleep") {
                if (!boolean(s.pause_asleep)) return false;
            } else if (name == "scaling") {
                if (v == "integer") s.scaling = host::Scaling::integer;
                else if (v == "fit") s.scaling = host::Scaling::fit;
                else if (v == "stretch") s.scaling = host::Scaling::stretch;
                else return fail("scaling is integer, fit or stretch");
            } else if (name == "smooth") {
                if (!boolean(s.smooth)) return false;
            } else if (name == "aspect_ratio") {
                if (v != "auto" && v != "16:9" && v != "21:9" && v != "64:27" && v != "32:9")
                    return fail("aspect_ratio is auto, 16:9, 21:9 (64:27) or 32:9");
                s.aspect_ratio = v == "64:27" ? "21:9" : v;
            } else if (name == "wide_offered") {
                if (!boolean(s.wide_offered)) return false;
            } else if (name == "hud") {
                if (v != "edges" && v != "middle" && v != "stretched") return fail("hud is edges, middle or stretched");
                s.hud = v;
            } else if (name == "hud_placement") {
                if (v != "original" && v != "custom") return fail("hud_placement is original or custom");
                s.hud_placement = v;
            } else if (name == "hud_inset_x") {
                if (!number(s.hud_inset_x, 0, 25)) return false;
            } else if (name == "hud_inset_y") {
                if (!number(s.hud_inset_y, 0, 25)) return false;
            } else if (name == "render_resolution") {
                if (!number(s.render_resolution, 1, 4)) return false;
            } else if (name == "draw_distance") {
                unsigned multiplier = 1;
                if (!number(multiplier, 1, 16)) return false;
                if (multiplier & (multiplier - 1)) return fail("draw_distance is 1, 2, 4, 8 or 16");
                s.draw_distance = multiplier;
            } else if (name == "anisotropy") {
                unsigned a = 0;  // (not stored until it is known good: a refused 3 mustn't stay)
                if (!number(a, 1, 16)) return false;
                if (a & (a - 1)) return fail("anisotropy is 1, 2, 4, 8 or 16");
                s.anisotropy = a;
            } else if (name == "texture_packs") {
                if (!boolean(s.texture_packs)) return false;
            } else if (name == "dump_textures") {
                if (!boolean(s.dump_textures)) return false;
            } else if (name == "interpolate") {
                if (!boolean(s.interpolate)) return false;
            } else if (name == "interpolate_saving") {
                if (!boolean(s.interpolate_saving)) return false;
            } else if (name == "motion_blur") {
                if (!boolean(s.motion_blur)) return false;
            } else if (name == "smaa") {
                if (!boolean(s.smaa)) return false;
            } else if (name == "fsr") {
                if (!boolean(s.fsr)) return false;
            } else if (name == "fsr3") {
                if (v != "off" && v != "native" && v != "quality" && v != "balanced" && v != "performance")
                    return fail("fsr3 is off, native, quality, balanced or performance");
                s.fsr3 = v;
            } else if (name == "fsr3_frame_generation") {
                // (To 0.19.2: FSR 3's own frame between each two. It showed the car's bumper twice at speed, so whoever had it
                // gets the frames drawn between the game's. A settings file has `interpolate` and `fsr3` before it.)
                bool generated = false;
                if (!boolean(generated)) return false;
                if (generated && s.fsr3 != "off") s.interpolate = true;
            } else if (name == "sharpness") {
                if (!number(s.sharpness, 0, 100)) return false;
            } else if (name == "look") {
                if (v == "plain") s.look = host::Look::plain;
                else if (v == "crt") s.look = host::Look::crt;
                else return fail("look is plain or crt");
            } else if (name == "scanlines") {
                if (!number(s.scanlines, 0, 100)) return false;
            } else if (name == "mask") {
                if (!number(s.mask, 0, 100)) return false;
            } else if (name == "brightness") {
                if (!number(s.brightness, Settings::kBrightnessLeast, Settings::kBrightnessMost)) return false;
            } else if (name == "contrast") {
                if (!number(s.contrast, Settings::kBrightnessLeast, Settings::kBrightnessMost)) return false;
            } else if (name == "gamma") {
                if (!number(s.gamma, Settings::kGammaLeast, Settings::kGammaMost)) return false;
            } else if (name == "saturation") {
                if (!number(s.saturation, 0, Settings::kSaturationMost)) return false;
            } else if (name == "colour_aid") {
                if (v == "off") s.colour_aid = host::ColourAid::off;
                else if (v == "red") s.colour_aid = host::ColourAid::red;
                else if (v == "green") s.colour_aid = host::ColourAid::green;
                else if (v == "blue") s.colour_aid = host::ColourAid::blue;
                else return fail("colour_aid is off, red, green or blue");
            } else if (name == "vsync") {
                if (!boolean(s.vsync)) return false;
            } else if (name == "low_latency") {
                if (!boolean(s.low_latency)) return false;
            } else if (name == "match_refresh") {
                if (!boolean(s.match_refresh)) return false;
            } else if (name == "variable_refresh") {
                if (!boolean(s.variable_refresh)) return false;
            } else if (name == "gpu") {
                s.gpu = value;
            } else if (name == "menu_language") {
                bool known = v == "system";
                if (known) s.menu_language = 0;
                for (unsigned i = 0; i < std::size(kMenuLanguages); ++i)
                    if (v == kMenuLanguages[i]) s.menu_language = i + 1, known = true;
                if (!known) return fail("menu_language is system, english, german, french, spanish or italian");
            } else if (name == "menu_scale") {
                if (!number(s.menu_scale, kMenuScaleMin, kMenuScaleMax)) return false;
            } else if (name == "performance_overlay") {
                if (!boolean(s.performance_overlay)) return false;
            } else {
                return fail("[display] has no '" + name +
                            "' (fullscreen monitor window_width window_height window_x window_y window_maximized pause_unfocused pause_asleep scaling smooth render_resolution aspect_ratio wide_offered hud hud_placement hud_inset_x hud_inset_y draw_distance anisotropy texture_packs dump_textures interpolate interpolate_saving motion_blur smaa fsr fsr3 sharpness look scanlines mask vsync low_latency match_refresh "
                            "variable_refresh gpu menu_scale menu_language "
                            "performance_overlay)");
            }
            return true;
        }
        if (section == "sound") {
            if (name == "volume") {
                if (!number(s.volume, 0, 100)) return false;
            } else if (name == "mute_unfocused") {
                if (!boolean(s.mute_unfocused)) return false;
            } else if (name == "muted") {
                if (!boolean(s.muted)) return false;
            } else if (name == "mono") {
                if (!boolean(s.mono)) return false;
            } else if (name == "night_mode") {
                if (!boolean(s.night_mode)) return false;
            } else if (name == "balance") {
                const bool left = !v.empty() && v.front() == '-';
                const std::string_view digits = std::string_view(v).substr(left ? 1 : 0);
                unsigned x = 0;
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, x);
                if (digits.size() > 3 || parsed.ec != std::errc{} || parsed.ptr != end || x > 100)
                    return fail("balance is a whole number from -100 (left) to 100 (right)");
                s.balance = left ? -static_cast<int>(x) : static_cast<int>(x);
            } else if (name == "device") {
                s.sound_device = value;
            } else if (name == "extra_latency") {
                if (!number(s.sound_extra_ms, 0, kSoundExtraMost)) return false;
            } else {
                return fail("[sound] has no '" + name + "' (volume muted mute_unfocused mono night_mode balance device extra_latency)");
            }
            return true;
        }
        if (section == "console") {
            if (name == "language") {
                if (!language_named(v)) return fail("language is english, japanese, french, spanish, german or italian");
                s.language = v;
            } else if (name == "enter_button") {
                if (v != "cross" && v != "circle") return fail("enter_button is cross or circle");
                s.enter_button = v;
            } else if (name == "nickname") {
                if (!console_name(value, 127)) return fail("nickname is 1 to 127 printable ASCII characters, no #");
                s.nickname = value;
            } else if (name == "user_name") {
                if (!console_name(value, 63)) return fail("user_name is 1 to 63 printable ASCII characters, no #");
                s.user_name = value;
            } else if (name == "time_zone") {
                if (v == "computer") return s.time_zone = kComputerTimeZone, true;
                const bool minus = !v.empty() && v.front() == '-';
                unsigned x = 0;
                const auto digits = std::string_view(v).substr(!v.empty() && (minus || v.front() == '+') ? 1 : 0);
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, x);
                if (digits.size() > 3 || parsed.ec != std::errc{} || parsed.ptr != end || x > (minus ? 720u : 840u))
                    return fail("time_zone is computer, or minutes from UTC, -720 to 840 (-300: New York)");
                s.time_zone = minus ? -static_cast<int>(x) : static_cast<int>(x);
            } else {
                return fail("[console] has no '" + name + "' (language enter_button nickname user_name time_zone)");
            }
            return true;
        }
        // [controls]
        if (name == "stick_deadzone") {
            if (!number(s.stick_deadzone, 0, 50)) return false;
            return true;
        }
        if (name == "second_player") {
            using qilin::host::SecondPlayer;
            if (v == "off") s.second_player = SecondPlayer::none;
            else if (v == "second controller") s.second_player = SecondPlayer::second_controller;
            else if (v == "first controller") s.second_player = SecondPlayer::first_controller;
            else return fail("second_player is off, second controller or first controller");
            return true;
        }
        if (name == "pause_on_disconnect") return boolean(s.pause_on_disconnect);
        if (name == "wheel_force") return boolean(s.wheel_force);
        if (name == "wheel_force_strength") {
            if (!number(s.wheel_force_strength, 0, 100)) return false;
            return true;
        }
        if (name == "wheel_force_reverse") return boolean(s.wheel_force_reverse);
        if (name == "wheel_turn") return number(s.wheel_turn, 10, 100);
        if (name == "wheel_pedals") {
            qilin::host::PedalPlaces places;
            if (!qilin::host::read_pedals(value, places)) return fail("wheel_pedals is what the settings menu writes as the pedals are set there; nothing for pedals found by themselves");
            s.wheel_pedals = qilin::host::pedals_text(places);
            return true;
        }
        if (name == "touch_controls") {
            if (v == "auto") s.touch = TouchMode::automatic;
            else if (v == "always") s.touch = TouchMode::always;
            else if (v == "off") s.touch = TouchMode::off;
            else return fail("touch_controls is auto, always or off");
            return true;
        }
        if (name == "touch_size") return number(s.touch_size, Settings::kTouchSizeLeast, Settings::kTouchSizeMost);
        if (name == "touch_opacity") return number(s.touch_opacity, Settings::kTouchOpacityLeast, 100);
        if (name == "touch_left_handed") return boolean(s.touch_left_handed);
        if (name == "touch_feel") return boolean(s.touch_feel);
        if (name == "touch_places") {
            if (!good_touch_places(value)) return fail("touch_places is Name=across,down; for each control moved, from 0 to 1");
            s.touch_places = value;
            return true;
        }
        unsigned c = 0;
        while (c < kControlCount && name != kControlNames[c]) ++c;
        if (c == kControlCount && name != "mute_sound")
            return fail("'" + name + "' isn't one of the DualShock 3's controls (cross circle square triangle l1 r1 l2 r2 l3 r3 "
                        "start select up down left right, left_stick_up/down/left/right, right_stick_up/down/left/right)");
        if (seen[c]) return fail("'" + name + "' is set twice");
        control = static_cast<int>(c);
        std::vector<Binding> bindings;  // (the control's own are kept if the line doesn't read)
        std::istringstream items(value);
        for (std::string item; std::getline(items, item, ',');) {
            if (trim(item).empty()) continue;
            Binding b;
            std::string why;
            if (!parse_binding(item, b, why)) return fail(why);
            if (const auto existing = std::find(bindings.begin(), bindings.end(), b); existing != bindings.end()) {
                if (existing->key == b.key) return fail(binding_text(b) + " is given to '" + name + "' twice");
                continue;  // older settings could list the same scancode with different capitalization
            }
            bindings.push_back(b);
        }
        s.inputs(c) = std::move(bindings);
        return true;
      };
        if (one()) {
            if (!setting.empty()) scalar_seen.insert(setting);
            if (control >= 0) seen[control] = true;
        } else {
            if (!keep_going) return false;
            // (A section that isn't one: what follows it belongs to none, until the next.)
            if (!line.empty() && line.front() == '[') {
                end_bad_section();
                section = "?";
                bad_section = errors.size() - 1;
            }
        }
    }
    end_bad_section();
#if defined(__ANDROID__)
    // Until 0.19.1 every file written here said "false", which nobody had chosen (the menu had no such setting): the phone's
    // bars stayed over the game after that update too. A file with the settings that came later is taken at its word.
    if (!scalar_seen.contains("display.colour_aid")) s.fullscreen = true;
#endif
    out = std::move(s);
    return errors.empty();
}

}  // namespace

bool parse_settings(const std::string& text, Settings& out, std::string& error) {
    std::vector<std::string> errors;
    Settings s;
    if (!parse_lines(text, s, errors, false)) {
        error = errors.empty() ? std::string("unreadable") : errors.front();
        return false;
    }
    error.clear();
    out = std::move(s);
    return true;
}

Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors) {
    errors.clear();
    Settings s;
    parse_lines(text, s, errors, true);
    return s;
}

std::string settings_text(const Settings& s) {
    if (s.enhanced_display) {
        Settings saved = s;
        set_original_display(saved, false);
        return settings_text(saved);
    }
    const auto b = [](bool v) { return v ? "true" : "false"; };
    // A value as the file holds it: in quotes where it has a # (else a comment), opens with a
    // quote, or begins or ends with white space (a tab too), which reading would trim. A line
    // break can't be kept in a line: a name with one (from a driver) is written with spaces.
    const auto q = [](std::string v) {
        std::replace_if(v.begin(), v.end(), [](char ch) { return ch == '\n' || ch == '\r'; }, ' ');
        const auto space = [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; };
        if (v.find('#') == std::string::npos && (v.empty() || (v.front() != '"' && !space(v.front()) && !space(v.back())))) return v;
        std::string out = "\"";
        for (char ch : v) out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        return out + "\"";
    };
    std::string t =
        "# The Ridge Racer 7 QilinRecomp settings. The settings menu (F1 or Esc in the game) changes these and\n"
        "# saves them here; any text editor works too. Delete the file to get the defaults back.\n"
        "# Each line is name = value; # starts a comment. A value with a # in it is written in double\n"
        "# quotes (device = \"Speakers #2\"), and a quote inside those twice.\n"
        "\n"
        "[display]\n"
        "# Full screen (F11 or Alt+Enter switch it): borderless at the desktop's mode, or, with match_refresh on a\n"
        "# display whose refresh isn't a multiple of 60 Hz, a real full-screen mode switch to one that is; and on which\n"
        "# display (its name; empty: the main one).\n"
        "fullscreen = " + std::string(b(s.fullscreen)) + "\n"
        "monitor = " + q(s.monitor) + "\n"
        "# The window's size as last left, in the desktop's units (0: 1280 by 720; fitted to the display).\n"
        "window_width = " + std::to_string(s.window_width) + "\n"
        "window_height = " + std::to_string(s.window_height) + "\n"
        "# Its place on the desktop (center, or the top left corner's), and whether it was maximized.\n"
        "window_x = " + (s.window_x == kWindowCentered ? std::string("center") : std::to_string(s.window_x)) + "\n"
        "window_y = " + (s.window_y == kWindowCentered ? std::string("center") : std::to_string(s.window_y)) + "\n"
        "window_maximized = " + b(s.window_maximized) + "\n"
        "# pause_unfocused: pause the game while another window has the focus (it goes on when this one has it again).\n"
        "# pause_asleep: after the computer slept (on Windows also after it was locked), the settings menu is open and the game waits.\n"
        "pause_unfocused = " + b(s.pause_unfocused) + "\n"
        "pause_asleep = " + b(s.pause_asleep) + "\n"
        "# The picture's size: integer (whole multiples of the game's, the sharpest), fit (the largest that\n"
        "# keeps its shape) or stretch (the whole window). smooth: filtered; false: nearest pixel.\n"
        "scaling = " + scaling_name(s.scaling) + "\n"
        "smooth = " + b(s.smooth) + "\n"
        "# render_resolution: the game drawn 1 to 4 times its own resolution each way (2: 3840 by 2160).\n"
        "# anisotropy: texture filtering at least 1 (the game's own), 2, 4, 8 or 16: sharper ground and walls at a slant.\n"
        "render_resolution = " + std::to_string(s.render_resolution) + "\n"
        "anisotropy = " + std::to_string(s.anisotropy) + "\n"  // (under its comment: it was four settings and two comments on)
        "# draw_distance: 1 (original), 2, 4, 8 or 16. The camera updates on resume and scene depth when a race loads.\n"
        "draw_distance = " + std::to_string(s.draw_distance) + "\n"
        "# aspect_ratio: 16:9 (the game's), 21:9 (ultrawide, 64:27) or 32:9 (super ultrawide) for a wider monitor, or\n"
        "# auto (the screen's own shape, at least 16:9): the race seen wider, not stretched.\n"
        "aspect_ratio = " + s.aspect_ratio + "\n"
        "# wide_offered: on an ultrawide screen the game has asked whether to use all of it; false: it asks once more.\n"
        "wide_offered = " + b(s.wide_offered) + "\n"
        "# hud: on a picture wider than 16:9, where the 2D goes: edges (each part of the race's HUD at the nearer\n"
        "# side; the menus stay in the middle), middle (all of it in the middle 16:9) or stretched (the whole width,\n"
        "# as the game draws it). hud_placement custom moves the race's HUD in from the screen's edges by\n"
        "# hud_inset_x percent of the picture's width, and the parts at the top or bottom by hud_inset_y percent of\n"
        "# its height (0 to 25 each); original leaves it where it goes.\n"
        "hud = " + s.hud + "\n"
        "hud_placement = " + s.hud_placement + "\n"
        "hud_inset_x = " + std::to_string(s.hud_inset_x) + "\n"
        "hud_inset_y = " + std::to_string(s.hud_inset_y) + "\n"
        "# texture_packs: PNG files named <width>x<height>_<hash>.png in textures/load in the data folder (or in folders in\n"
        "# it) are drawn in their textures' place, at any size. dump_textures: every texture drawn is saved there, so named,\n"
        "# to textures/dump, once.\n"
        "texture_packs = " + b(s.texture_packs) + "\n"
        "dump_textures = " + b(s.dump_textures) + "\n"
        "# interpolate: draw the game's geometry at intermediate phases for high-refresh displays (up to 240 frames a\n"
        "# second). Higher refresh rates replay more geometry and add GPU work.\n"
        "interpolate = " + b(s.interpolate) + "\n"
        "# interpolate_saving: those also while the battery saver is on; false leaves them out until it is off.\n"
        "interpolate_saving = " + b(s.interpolate_saving) + "\n"
        "# motion_blur: the game's own, which draws the cars' lights as trails at night; false leaves it out.\n"
        "motion_blur = " + b(s.motion_blur) + "\n"
        "# smaa: SMAA anti-aliasing (smooths jagged edges). fsr: AMD FSR 1 upscaling where the picture is shown\n"
        "# larger than it's drawn (not at whole multiples), sharpened by sharpness (0 to 100, below fsr3).\n"
        "smaa = " + b(s.smaa) + "\n"
        "fsr = " + b(s.fsr) + "\n"
        "# fsr3: AMD FSR 3 on the race's 3D scene, before its HUD (it rests, and SMAA does its work, while interpolate\n"
        "# draws frames between the game's): off, native (anti-aliasing at the render resolution),\n"
        "# quality, balanced or performance (the scene drawn 1.5, 1.7 or 2 times smaller and upscaled), with the sharpness\n"
        "# below; in place of smaa.\n"
        "fsr3 = " + s.fsr3 + "\n"
        "sharpness = " + std::to_string(s.sharpness) + "\n"
        "# Its look: plain, or crt (a CRT television: raster lines and phosphor stripes). For crt, how dark the\n"
        "# gaps between lines are and how strong the stripes, 0 to 100.\n"
        "look = " + (s.look == host::Look::crt ? "crt" : "plain") + "\n"
        "scanlines = " + std::to_string(s.scanlines) + "\n"
        "mask = " + std::to_string(s.mask) + "\n"
        "# The picture's colours, percent: brightness and contrast 50 to 150, gamma 50 to 200, saturation 0 to 200;\n"
        "# 100 each leaves them as the game draws them. colour_aid: off, or for eyes that see red, green or blue weakly.\n"
        "brightness = " + std::to_string(s.brightness) + "\n"
        "contrast = " + std::to_string(s.contrast) + "\n"
        "gamma = " + std::to_string(s.gamma) + "\n"
        "saturation = " + std::to_string(s.saturation) + "\n"
        "colour_aid = " + std::string(s.colour_aid == host::ColourAid::red ? "red" : s.colour_aid == host::ColourAid::green ? "green" : s.colour_aid == host::ColourAid::blue ? "blue" : "off") + "\n"
        "# vsync: true, no tearing; false, the lowest latency. low_latency: with vsync, at most one frame\n"
        "# waiting for the display.\n"
        "vsync = " + b(s.vsync) + "\n"
        "low_latency = " + b(s.low_latency) + "\n"
        "# Fullscreen on a display whose refresh isn't a multiple of 60 Hz (75, 144, 165 Hz): switch to the\n"
        "# highest refresh at the same resolution that is (120 Hz on a 144 Hz monitor), so frames are even.\n"
        "# Only with vsync = true and variable_refresh = false.\n"
        "match_refresh = " + b(s.match_refresh) + "\n"
        "# A G-Sync, FreeSync or VRR display with it on in its driver: no switch and no locking to the refresh.\n"
        "variable_refresh = " + b(s.variable_refresh) + "\n"
        "# The graphics device, by name (empty: the best one). From the next start.\n"
        "gpu = " + q(s.gpu) + "\n"
        "# The settings menu's size, percent of its usual, 75 to 200.\n"
        "menu_scale = " + std::to_string(s.menu_scale) + "\n"
        "# The menu's own language: system, english, german, french, spanish or italian.\n"
        "menu_language = " + std::string(s.menu_language >= 1 && s.menu_language <= std::size(kMenuLanguages) ? kMenuLanguages[s.menu_language - 1] : "system") + "\n"
        "# Frame rate, 1% and 0.1% lows and recent frame times in a corner (F3 switches it).\n"
        "performance_overlay = " + b(s.performance_overlay) + "\n"
        "# (MSAA is still to come.)\n"
        "\n"
        "[controls]\n"
        "# The sticks' dead zone: this much of their travel from the centre, 0 to 50, reads as the centre.\n"
        "stick_deadzone = " + std::to_string(s.stick_deadzone) + "\n"
        "# The second player, in Multi Battle and Pair Time Attack: the second controller to have a button pressed\n"
        "# (second controller: player one has the first one, the keyboard, the mouse and the touch controls), the first\n"
        "# one (first controller: player one has only the others), or nobody (off: every controller is player one's). A\n"
        "# steering wheel is always player one's. Everywhere else in the game every controller is player one's.\n"
        "second_player = " + (s.second_player == qilin::host::SecondPlayer::none ? "off" : s.second_player == qilin::host::SecondPlayer::first_controller ? "first controller" : "second controller") + "\n"
        "# pause_on_disconnect: the settings menu opens, pausing the game, when a controller is unplugged or its battery ends.\n"
        "pause_on_disconnect = " + b(s.pause_on_disconnect) + "\n"
        "# wheel_force: a steering wheel is given the game's own forces, wheel_force_strength percent (0 to 100) of its\n"
        "# most. wheel_force_reverse: they turn it the wrong way (its driver has left and right the other way round).\n"
        "wheel_force = " + b(s.wheel_force) + "\n"
        "wheel_force_strength = " + std::to_string(s.wheel_force_strength) + "\n"
        "wheel_force_reverse = " + b(s.wheel_force_reverse) + "\n"
        "# wheel_turn: how much of the wheel's turn is full lock, 10 to 100 percent. wheel_pedals: which pedal is which, as\n"
        "# the settings menu writes it when they are set there; nothing: as found by themselves.\n"
        "wheel_turn = " + std::to_string(s.wheel_turn) + "\n"
        "wheel_pedals = " + s.wheel_pedals + "\n"
        "# The controls drawn on the screen for fingers: auto (on a phone or tablet, once it is touched with no\n"
        "# controller connected), always, or off. Their size, 50 to 150 percent, how solid they are, 10 to 100\n"
        "# percent, and whether the car is steered on the right.\n"
        "touch_controls = " + (s.touch == TouchMode::always ? "always" : s.touch == TouchMode::off ? "off" : "auto") + "\n"
        "touch_size = " + std::to_string(s.touch_size) + "\n"
        "touch_opacity = " + std::to_string(s.touch_opacity) + "\n"
        "touch_left_handed = " + b(s.touch_left_handed) + "\n"
        "# The ones moved to another place (the menu's Arrange), across and down the screen from 0 to 1; and whether a\n"
        "# phone's motor answers each press.\n"
        "touch_places = " + s.touch_places + "\n"
        "touch_feel = " + b(s.touch_feel) + "\n"
        "# The DualShock 3. Each of its controls takes a list of inputs, separated by commas; an empty list\n"
        "# leaves it unused. The settings menu's Controls page sets them by pressing them.\n"
        "#   pad:<button>  a controller's button by an Xbox pad's names: Up Down Left Right A B X Y Start Back\n"
        "#                 Guide LB RB LT RT L3 R3 Misc (Share) P1 P2 P3 P4 (paddles) Touchpad (LT and RT give L2 and R2 their pressure: the brake and throttle in the game's controller configurations D and E)\n"
        "#   key:<name>    a key, as SDL names it: A-Z, 0-9, Up, Down, Left, Right, Space, Return, Backspace,\n"
        "#                 Tab, Left Shift, Keypad 8 ... (not Escape, F1, F3, F9 or F11: they're the program's)\n"
        "#                 Use comma, keypad comma, hash or keypad hash for the corresponding punctuation keys.\n"
        "#   mouse         the mouse's left button\n"
        "# A steering wheel's pedals need no line here: they accelerate and brake in every configuration of the game's.\n"
        "# The face buttons are where they sit on the DualShock: cross at the bottom (an Xbox pad's A), circle on\n"
        "# the right (B). A controller's sticks are the DualShock's sticks; the left_stick_ and right_stick_ lines\n"
        "# are keys for them, each pushing its stick all the way.\n";
    for (unsigned c = 0; c <= Settings::kMuteRow; ++c) {
        if (c == Settings::kMuteRow) t += "# mute_sound: not the game's: it turns the sound off and on again.\n";
        t += c < kControlCount ? kControlNames[c] : "mute_sound";
        t += " =";
        const std::vector<Binding>& list = s.inputs(c);
        for (size_t i = 0; i < list.size(); ++i) t += (i ? ", " : " ") + binding_text(list[i]);
        t += "\n";
    }
    t += "\n"
         "[sound]\n"
        "# How loud, 0 to 100; silent while another window has the keyboard (mute_unfocused); and the playback\n"
        "# device, by name (empty: the system's default).\n"
        "volume = " + std::to_string(s.volume) + "\n"
        "mute_unfocused = " + b(s.mute_unfocused) + "\n"
        "# muted: no sound at all, the volume kept. mono: both ears hear both sides. night_mode: loud moments quieter and\n"
        "# quiet ones louder. balance: -100 (the left side only) to 100 (the right only).\n"
        "muted = " + b(s.muted) + "\n"
        "mono = " + b(s.mono) + "\n"
        "night_mode = " + b(s.night_mode) + "\n"
        "balance = " + std::to_string(s.balance) + "\n"
        "device = " + q(s.sound_device) + "\n"
        "# extra_latency: sound kept ready for the device beyond the usual, 0 to 100 milliseconds, against crackling on a slow\n"
        "# or busy computer; the sound comes that much later.\n"
        "extra_latency = " + std::to_string(s.sound_extra_ms) + "\n"
        "\n"
        "[console]\n"
         "# What the game reads as the console's own settings, from the next start.\n"
         "# language: english or japanese (every disc has both); french, spanish, german or italian (the European\n"
         "# disc's too: another disc shows its English).\n"
         "language = " + s.language + "\n"
         "# enter_button: which button confirms, cross (as on American and European consoles) or circle\n"
         "# (as on Japanese ones); the other goes back.\n"
         "enter_button = " + s.enter_button + "\n"
         "# The console's nickname and the user's name, as the system gives them to the game.\n"
         "nickname = " + q(s.nickname) + "\n"
         "user_name = " + q(s.user_name) + "\n"
         "# The time zone: computer (as this computer's, with its summer time), or minutes from UTC (-300: New York,\n"
         "# 0: London, 540: Tokyo).\n"
         "time_zone = " + (s.time_zone == kComputerTimeZone ? std::string("computer") : std::to_string(s.time_zone)) + "\n";
    return t;
}

std::filesystem::path settings_file(const std::filesystem::path& folder) { return folder / "ridgeracer7.ini"; }

// Each settings file's bytes as this program last read or wrote them, to tell another program's change.
// (Neither is ever destroyed: the file worker's thread can be saving as the program's statics are let go of.)
static std::mutex& g_seen_mutex = *new std::mutex;
static std::map<std::filesystem::path, std::string>& g_seen = *new std::map<std::filesystem::path, std::string>;

// The file open to read. One that another program holds just now (a sync client, a backup, a virus scanner) is waited
// for up to half a second on Windows, the one system where that stops an open: a start then ended with "cannot read".
static std::ifstream open_waiting(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
#if defined(_WIN32)
    for (int tries = 0; !in && errno == EACCES && tries < 50; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        in.open(file, std::ios::binary);
    }
#endif
    return in;
}

static bool file_bytes(const std::filesystem::path& file, std::string& bytes) {
    std::ifstream in = open_waiting(file);
    if (!in) return false;
    bytes.clear();
    char block[4096];
    while (in.read(block, sizeof block)) bytes.append(block, sizeof block);
    bytes.append(block, static_cast<size_t>(in.gcount()));
    return in.eof() && !in.bad();
}

bool save_settings(const std::filesystem::path& folder, const Settings& s) {
    if (!s.save_allowed) return false;
    const std::filesystem::path file = settings_file(folder);
    const std::string text = settings_text(s);
    const std::lock_guard lock(g_seen_mutex);
    std::string there;
    if (file_bytes(file, there)) {
        if (there == text) {  // (nothing to write: no sync of the disk for a menu opened and closed)
            g_seen[file] = text;
            return true;
        }
        // Edited by hand while the game ran: the menu's save wrote over the player's changes with nothing said.
        if (const auto at = g_seen.find(file); at != g_seen.end() && at->second != there) {
            std::filesystem::path aside = file;
            aside += ".edited";
            const bool kept = host::cache_file::write(aside, there);
            qilin::rt::log("settings: %s was changed by another program while the game ran: %s", qilin::utf8_path(file).c_str(),
                           kept ? "that version is kept as ridgeracer7.ini.edited" : "that version couldn't be kept (a full disk?)");
        }
    }
    if (!host::cache_file::write(file, text)) return false;
    g_seen[file] = text;
    return true;
}

std::vector<std::string> settings_changed(const Settings& s) {
    // (Not the names of the player's own things: a display's, a sound device's, theirs; nor the window's place.)
    static const std::set<std::string> kPrivate = {"monitor", "device", "nickname", "user_name", "window_x", "window_y"};
    const auto lines = [](const Settings& of) {
        std::vector<std::pair<std::string, std::string>> out;
        std::istringstream in(settings_text(of));
        std::string section;
        for (std::string line; std::getline(in, line);) {
            if (line.empty() || line.front() == '#') continue;
            if (line.front() == '[') { section = line; continue; }
            if (const size_t eq = line.find(" ="); eq != std::string::npos)
                out.emplace_back(line.substr(0, eq), trim(line.substr(eq + 2)));
        }
        return out;
    };
    std::vector<std::string> out;
    const auto now = lines(s), usual = lines(default_settings());  // (the same names in the same order)
    for (size_t i = 0; i < now.size() && i < usual.size(); ++i)
        if (now[i].second != usual[i].second && !kPrivate.contains(now[i].first)) out.push_back(now[i].first + " = " + now[i].second);
    return out;
}

std::string lower_render_resolution(const std::filesystem::path& folder) {
    std::string bytes;
    if (!file_bytes(settings_file(folder), bytes)) return {};
    std::vector<std::string> errors;
    Settings s = parse_settings_keeping_going(settings_text_from_file(bytes), errors);
    if (!errors.empty() || s.render_resolution <= 1) return {};
    --s.render_resolution;
    if (!save_settings(folder, s)) return {};
    return "The next start draws at " + std::to_string(s.render_resolution) + "x the game's resolution, which needs less.";
}

float fsr3_ratio(const Settings& s) {
    // (AMD's ratios for its quality modes.)
    return s.fsr3 == "native" ? 1.0f : s.fsr3 == "quality" ? 1.5f : s.fsr3 == "balanced" ? 1.7f : s.fsr3 == "performance" ? 2.0f : 0.0f;
}

float widescreen_factor(const Settings& s, float screen_aspect) {
    if (s.aspect_ratio == "21:9") return (64.0f / 27.0f) / (16.0f / 9.0f);  // 2560 by 1080: 4/3 of 16:9
    if (s.aspect_ratio == "32:9") return 2.0f;
    if (s.aspect_ratio == "auto" && screen_aspect > 0.0f) return std::clamp(screen_aspect / (16.0f / 9.0f), 1.0f, 4.0f);
    return 1.0f;
}

void hud_insets(const Settings& s, float& across, float& down) {
    const bool custom = s.hud_placement == "custom";
    across = custom ? static_cast<float>(std::min(s.hud_inset_x, 25u)) / 100.0f : 0.0f;
    down = custom ? static_cast<float>(std::min(s.hud_inset_y, 25u)) / 100.0f : 0.0f;
}

std::string settings_text_from_file(const std::string& bytes) {
    std::string text;
    const bool le = bytes.starts_with("\xFF\xFE"), be = bytes.starts_with("\xFE\xFF");
    if (le || be) {
        // (Every line of such a file held NUL bytes: each was refused, and the file rewritten with the defaults.)
        const auto unit = [&](size_t at) -> uint32_t {
            const auto lo = static_cast<unsigned char>(bytes[at + (be ? 1 : 0)]), hi = static_cast<unsigned char>(bytes[at + (be ? 0 : 1)]);
            return uint32_t{lo} | uint32_t{hi} << 8;
        };
        for (size_t at = 2; at + 1 < bytes.size(); at += 2) {
            uint32_t c = unit(at);
            if (c >= 0xD800 && c < 0xDC00 && at + 3 < bytes.size() && unit(at + 2) >= 0xDC00 && unit(at + 2) < 0xE000)
                c = 0x10000 + ((c - 0xD800) << 10) + (unit(at + 2) - 0xDC00), at += 2;
            else if (c >= 0xD800 && c < 0xE000)
                c = 0xFFFD;  // (half a pair)
            if (c < 0x80) text += static_cast<char>(c);
            else if (c < 0x800) text += static_cast<char>(0xC0 | c >> 6), text += static_cast<char>(0x80 | (c & 0x3F));
            else if (c < 0x10000)
                text += static_cast<char>(0xE0 | c >> 12), text += static_cast<char>(0x80 | ((c >> 6) & 0x3F)), text += static_cast<char>(0x80 | (c & 0x3F));
            else
                text += static_cast<char>(0xF0 | c >> 18), text += static_cast<char>(0x80 | ((c >> 12) & 0x3F)),
                    text += static_cast<char>(0x80 | ((c >> 6) & 0x3F)), text += static_cast<char>(0x80 | (c & 0x3F));
        }
    } else {
        text = bytes;
    }
    // (A file of CR alone was one line: its first section and nothing else read.)
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 >= text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

namespace {
// The file's bytes in a file of its own beside it, <name>.bad, .bad.1 and on: none that is there is written over (a second
// damaged file took the first one's place, with the player's bindings in it). Its name, or empty where it can't be kept.
std::string keep_aside(const std::filesystem::path& file, const std::string& bytes) {
    for (unsigned n = 0; n < 1000; ++n) {
        std::filesystem::path aside = file;
        aside += n ? ".bad." + std::to_string(n) : std::string(".bad");
        errno = 0;
        std::FILE* f = qilin::open_file(aside, "wbx");
        if (!f) {
            if (errno == EEXIST) continue;
            std::error_code ec;
            if (std::filesystem::exists(aside, ec)) continue;
            return {};
        }
        const bool written = (bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size()) && qilin::rt::sync_file(f);
        if ((std::fclose(f) == 0) && written) return qilin::utf8_path(aside.filename());
        std::error_code ec;
        std::filesystem::remove(aside, ec);
        return {};
    }
    return {};
}
// Nothing in it, or zeros: what a power cut leaves of a file being written, not what an edit does.
bool cut_off(const std::string& text) { return text.find('\0') != std::string::npos || trim(text).empty(); }
// Its beginning is this program's and its end is missing: the same power cut, or a copy that stopped half-way. It read as a
// file with the rest at its defaults, and took the place of the last good one.
bool cut_short(const std::string& text, const std::string& last) {
    const std::string whole = settings_text({});
    const std::string_view opening = std::string_view(whole).substr(0, whole.find('\n') + 1), ending = "\ntime_zone =";
    return text.starts_with(opening) && !text.contains(ending) && last.contains(ending);
}
}  // namespace

Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems) {
    const std::filesystem::path file = settings_file(folder);
    const std::string name = qilin::shown_path(file);
    std::string raw, text;  // (the file's bytes, and as text)
    bool read = false;
    {
        std::ifstream in = open_waiting(file);
        if (in) {
            char block[4096];
            while (in.read(block, sizeof block)) raw.append(block, sizeof block);
            raw.append(block, static_cast<size_t>(in.gcount()));
            read = in.eof() && !in.bad();
            if (read) text = settings_text_from_file(raw);
        }
    }
    if (read) {
        const std::lock_guard lock(g_seen_mutex);
        g_seen[file] = raw;
    }
    std::filesystem::path good = file;
    good += ".last";  // (the file as it was at the last start that read it whole)
    if (read) {
        Settings s;
        std::string error, last;
        const bool have_last = file_bytes(good, last) && !cut_off(settings_text_from_file(last));
        if (have_last && (cut_off(text) || cut_short(text, settings_text_from_file(last))) && parse_settings(settings_text_from_file(last), s, error)) {
            const std::string aside = keep_aside(file, raw);
            s.save_allowed = !aside.empty();
            const bool kept = save_settings(folder, s);
            qilin::rt::log("settings: %s was empty or damaged%s%s: the last start's settings are used", name.c_str(), aside.empty() ? "" : ", kept as ", aside.c_str());
            if (problems) {
                problems->push_back("ridgeracer7.ini was damaged (the computer went off as it was written?): the last start's settings are used.");
                if (!kept) problems->push_back("  Settings changes won't be saved this run.");
            }
            return s;
        }
        if (parse_settings(text, s, error)) {
            qilin::rt::log("settings: read %s", name.c_str());
            if (!cut_off(text) && (!file_bytes(good, last) || last != raw)) (void)host::cache_file::write(good, raw);
            return s;
        }
        // A mistake in the file (an edit, a setting from another version) needn't stop the game: the
        // lines that read are kept, the others go back to their defaults, and the file as it was is
        // kept beside it as ridgeracer7.ini.bad (or .bad.1 and on). Where it can't be, this run writes no settings.
        std::vector<std::string> errors;
        s = parse_settings_keeping_going(text, errors);
        const std::string bad = keep_aside(file, raw);  // (as it was, in its own encoding)
        const bool backed_up = !bad.empty();
        s.save_allowed = backed_up;
        for (const std::string& e : errors) qilin::rt::log("settings: %s, %s: left at its default", name.c_str(), e.c_str());
        const bool kept = backed_up && save_settings(folder, s);
        if (!kept) qilin::rt::log("settings: could not repair %s on disk", name.c_str());
        qilin::rt::log("settings: %zu line%s of %s didn't read%s", errors.size(), errors.size() == 1 ? "" : "s", name.c_str(),
                       kept ? (" (the file as it was is " + bad + "; the rest is kept)").c_str() : "");
        if (problems) {
            problems->push_back("ridgeracer7.ini: " + std::to_string(errors.size()) + (errors.size() == 1 ? " line" : " lines") +
                                " didn't read and went back to the default" + (backed_up ? " (the old file is " + bad + ")" : "") + ":");
            if (!backed_up) problems->push_back("  No copy of the file could be kept, so it is left as it is. Settings changes won't be saved this run.");
            else if (!kept) problems->push_back("  The settings file could not be repaired on disk.");
            for (size_t i = 0; i < errors.size() && i < 3; ++i) problems->push_back("  " + errors[i]);
            if (errors.size() > 3) problems->push_back("  ... (the log has the rest)");
        }
        return s;
    }
    // There, but it can't be read (another program has it, or the disk failed): stopping keeps it,
    // where going on would write the defaults over it.
    std::error_code read_ec;
    if (std::filesystem::exists(file, read_ec) || read_ec) {
        // (The system's reason, from opening it once more, so the message says what to do about it.)
        std::string reason = read_ec ? read_ec.message() : "a read error part way through";
        if (!read_ec) {
            if (std::FILE* f = qilin::open_file(file, "rb")) std::fclose(f);
            else reason = std::strerror(errno);
        }
        qilin::rt::fatal("cannot read %s (%s). The existing settings have been kept: close any program that has the file open, "
                         "check that your user may read it, or move it away to start again with the defaults",
                         name.c_str(), reason.c_str());
    }
    Settings s = default_settings();
    s.first_start = true;
    // A folder that can't be written (read-only, full) needn't stop the game: the defaults, said so.
    if (!save_settings(folder, s))
        qilin::rt::log("settings: %s can't be written (a read-only or full folder?): playing with the defaults, and changes "
                       "made in the menu won't be kept", name.c_str());
    else
        qilin::rt::log("settings: wrote the defaults to %s", name.c_str());
    return s;
}

ControlTable control_table(const Settings& s, const std::function<int(const std::string&)>& key_code, std::vector<std::string>& unknown) {
    ControlTable t;
    for (unsigned c = 0; c < kControlCount; ++c)
        for (const Binding& b : s.controls[c]) {
            ControlTable::Entry& e = t.entries[c];
            switch (b.kind) {
                case Binding::kPad: e.pad |= b.pad; break;
                case Binding::kMouse: e.mouse = true; break;
                case Binding::kKey:
                    if (const int code = key_code(b.key); code >= 0) e.keys.push_back(code);
                    else unknown.push_back(b.key);
                    break;
            }
        }
    return t;
}

PadState compose(const ControlTable& t, const HostInput& in) {
    constexpr uint32_t kTriggers = host::kPadLT | host::kPadRT;
    constexpr float kHeld = 1.0f / 16;
    const auto trigger = [](float value) { return std::isfinite(value) && value > kHeld ? std::min(value, 1.0f) : 0.0f; };
    const float left_pull = trigger(in.left_trigger), right_pull = trigger(in.right_trigger);
    const uint32_t pressed_triggers = (left_pull > 0 ? host::kPadLT : 0u) | (right_pull > 0 ? host::kPadRT : 0u);
    // Of the keys for two opposite directions, the one pressed first gives way (bit c: Control c's keys count for nothing).
    uint32_t gives_way = 0;
    const auto last_key = [&](Control c) {
        uint32_t last = 0;
        for (const int code : t.entries[static_cast<unsigned>(c)].keys) last = std::max(last, in.key_down(code));
        return last;
    };
    if (in.key_down)
        for (const auto& [one, other] : {std::pair{kCtlLeft, kCtlRight}, std::pair{kCtlUp, kCtlDown}, std::pair{kCtlLeftLeft, kCtlLeftRight},
                                         std::pair{kCtlLeftUp, kCtlLeftDown}, std::pair{kCtlRightLeft, kCtlRightRight}, std::pair{kCtlRightUp, kCtlRightDown}})
            if (const uint32_t a = last_key(one), b = last_key(other); a && b && a != b) gives_way |= 1u << static_cast<unsigned>(a < b ? one : other);
    // How far its bound inputs press each control, 0 to 1.
    const auto bound = [&](unsigned c) {
        const ControlTable::Entry& e = t.entries[c];
        if (e.pad & in.buttons & ~kTriggers) return 1.0f;
        if (e.mouse && (in.buttons & host::kPadClick)) return 1.0f;
        if (in.key_down && !((gives_way >> c) & 1u))
            for (const int code : e.keys)
                if (in.key_down(code)) return 1.0f;
        if (!(e.pad & pressed_triggers)) return 0.0f;
        return std::max((e.pad & host::kPadLT) ? left_pull : 0.0f, (e.pad & host::kPadRT) ? right_pull : 0.0f);
    };
    // A wheel's pedals: the game reads no pedal, so they press whichever buttons its configuration has for them.
    const GameLayout& layout = layout_of(in.game_config);
    const float gas = trigger(in.gas), brake = trigger(in.brake);
    // How far each control is pressed, 0 to 1.
    const auto amount = [&](unsigned c) {
        const auto is = [&](Control k) { return c == static_cast<unsigned>(k); };
        if (((in.controls >> c) & 1u) || (in.nitrous && is(layout.nitrous1)) || (in.nitrous2 && is(layout.nitrous2)) ||
            (in.gear_up && is(layout.upshift)) || (in.gear_down && is(layout.downshift))) return 1.0f;
        const float pedal = c == static_cast<unsigned>(layout.accelerate) ? gas : c == static_cast<unsigned>(layout.brake) ? brake : 0.0f;
        return std::max(pedal, bound(c));
    };
    PadState pad;
    for (unsigned c = 0; c < kButtonCount; ++c) {
        const float a = amount(c);
        if (a <= 0) continue;
        const Ds3Button& d = kDs3[c];
        (d.second ? pad.digital2 : pad.digital1) |= d.bit;
        if (d.pressure >= 0) pad.pressure[d.pressure] = a == 1.0f ? uint16_t{255} : static_cast<uint16_t>(std::lround(a * 255.0f));
    }
    float lx = in.left_x, ly = in.left_y, rx = in.right_x, ry = in.right_y;
    if (amount(kCtlLeftUp) > 0) ly = 1;
    if (amount(kCtlLeftDown) > 0) ly = -1;
    if (amount(kCtlLeftLeft) > 0) lx = -1;
    if (amount(kCtlLeftRight) > 0) lx = 1;
    if (amount(kCtlRightUp) > 0) ry = 1;
    if (amount(kCtlRightDown) > 0) ry = -1;
    if (amount(kCtlRightLeft) > 0) rx = -1;
    if (amount(kCtlRightRight) > 0) rx = 1;
    // 0 to 255, 128 the middle, y down.
    const auto axis = [](float v) -> uint16_t {
        if (!std::isfinite(v)) return 128;
        return static_cast<uint16_t>(std::clamp(128.0f + v * 127.5f, 0.0f, 255.0f));
    };
    pad.left_x = axis(lx), pad.left_y = axis(-ly);
    pad.right_x = axis(rx), pad.right_y = axis(-ry);
    return pad;
}

WheelState compose_wheel(const PadState& pad, const HostInput& in) {
    WheelState w;
    w.digital1 = pad.digital1, w.digital2 = pad.digital2;
    // (The stick in full, where the pad has 256 steps of it; a key or the screen pushes it all the way in the pad only.)
    const float steer = std::isfinite(in.left_x) ? std::clamp(in.left_x, -1.0f, 1.0f) : 0.0f;
    const float pads = std::clamp((static_cast<float>(pad.left_x) - 128.0f) / 127.0f, -1.0f, 1.0f);
    w.steer = std::fabs(steer - pads) > 0.05f ? pads : steer;
    const GameLayout& layout = layout_of(in.game_config);
    const auto pedal = [&](float own, Control by) {
        const Ds3Button& d = kDs3[static_cast<unsigned>(by)];
        const float pressed = d.pressure >= 0 ? static_cast<float>(pad.pressure[d.pressure]) / 255.0f : 0.0f;
        return std::clamp(std::isfinite(own) ? std::max(own, pressed) : pressed, 0.0f, 1.0f);
    };
    w.gas = pedal(in.gas, layout.accelerate), w.brake = pedal(in.brake, layout.brake);
    return w;
}

}  // namespace rr7
