// The settings file: ridgeracer7.ini in the game's data folder
// (host/paths.hpp), as the other Qilin recomps keep theirs: [display],
// [controls] and [console] sections, written with every key and its comments
// the first time the game runs. The settings menu (F1 or Esc in the game,
// menu.hpp) changes them and saves them back; the file can be edited by hand
// too. A line that can't be read stops the program, naming the line, rather
// than being ignored.
//
// Also here: the controller the game is given, built from the bindings
// (compose), and the console's own settings the game reads (sysutil.cpp).
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <array>
#include <climits>
#include <cstdint>
#include <memory>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "computer_time_zone.hpp"
#include "machine.hpp"
#include "qilin/host/picture.hpp"
#include "qilin/host/player_places.hpp"
#include "usb_wheel.hpp"

namespace rr7 {

// The DualShock 3's buttons, and its sticks' four directions as keys can
// press them (a controller's own sticks move the DualShock's sticks as they are).
enum Control : unsigned {
    kCtlCross, kCtlCircle, kCtlSquare, kCtlTriangle, kCtlL1, kCtlR1, kCtlL2, kCtlR2, kCtlL3, kCtlR3, kCtlStart, kCtlSelect,
    kCtlUp, kCtlDown, kCtlLeft, kCtlRight,
    kCtlLeftUp, kCtlLeftDown, kCtlLeftLeft, kCtlLeftRight,
    kCtlRightUp, kCtlRightDown, kCtlRightLeft, kCtlRightRight,
    kControlCount
};
inline constexpr unsigned kButtonCount = kCtlLeftUp;  // the controls before the stick directions
const char* control_name(Control c);   // as the file names it: "l2"
const char* control_label(Control c);  // as the menu shows it: "L2"

// One input that presses a control.
struct Binding {
    enum Kind { kPad, kKey, kMouse } kind = kPad;
    uint32_t pad = 0;  // kPad: a qilin::host::PadButton bit
    std::string key;   // kKey: the key's name, as SDL names keys ("X", "Space", "Left")
    bool operator==(const Binding&) const;
};
// A key as the player's keyboard layout names it, from the name the file keeps (SDL's scancode name, the US
// layout's: "Z" is the key at that place, which is "W" on an AZERTY keyboard and "Y" on a QWERTZ one). The menu
// passes one that asks SDL; empty: the file's name as it is (this file doesn't use SDL).
using KeyLabel = std::function<std::string(const std::string&)>;
// As the file writes it ("pad:A", "key:Space", "mouse"), and as the menu
// shows it ("Pad A", "Space", "Mouse"; a key by `key_label`).
std::string binding_text(const Binding& b);
std::string binding_label(const Binding& b, const KeyLabel& key_label = {});
// The pad buttons that can be bound, by the file's names (null if it isn't one).
const char* pad_button_name(uint32_t bit);
// Keys kept for the program: Escape, F1 and AC Back (Android's Back: the menu), F3 (frame times), F9 (capture), F11
// (full screen).
bool key_reserved(const std::string& name);
// Whether a key's name can be kept in the settings file, including aliases for SDL's punctuation keys.
bool key_writable(const std::string& name);

// The console languages the game's releases have between them, by the settings file's names, with the SDK's numbers
// (CELL_SYSUTIL_LANG_). Every disc has English and Japanese; the European one (BCES00009) French, Spanish, German and
// Italian too. A disc without the language chosen shows its English, as on a console.
struct Language {
    const char* name;   // in the settings file
    const char* label;  // in the menu
    int32_t code;
};
inline constexpr Language kLanguages[] = {
    {"english", "English", 1}, {"japanese", "Japanese", 0}, {"french", "French (the European disc)", 2},
    {"spanish", "Spanish (the European disc)", 3}, {"german", "German (the European disc)", 4}, {"italian", "Italian (the European disc)", 5},
};
// The language by its name in the settings file; null if it isn't one.
const Language* language_named(std::string_view name);

// The console's own settings, as the game reads them (cellSysutilGetSystemParamInt and
// ...String, sysutil.cpp), in the SDK's numbers.
struct ConsoleSettings {
    int32_t language = 1;      // CELL_SYSUTIL_LANG_ (kLanguages): 1 English (US), 0 Japanese, 2 French, ...
    int32_t enter_button = 1;  // which button confirms: 1 cross, 0 circle (a Japanese console's)
    int32_t time_zone = 0;     // minutes from UTC, or kComputerTimeZone
    std::string nickname = "PS3";
    std::string user_name = "User";
};
// Given to the system before the game starts (sysutil.cpp: it reads them at its start).
void set_console_settings(const ConsoleSettings& c);
const ConsoleSettings& console_settings();

// Settings::window_x and window_y for a window centred on its display.
inline constexpr int kWindowCentered = INT_MIN;
inline constexpr unsigned kMenuScaleMin = 75, kMenuScaleMax = 200;
inline constexpr unsigned kSoundExtraMost = 100;

// [display] menu_language's names (menu_text.hpp's languages).
inline constexpr const char* kMenuLanguages[] = {"english", "german", "french", "spanish", "italian"};

// The controls drawn on the screen for fingers: by themselves on a phone or tablet once it is touched with no controller
// connected, always, or not at all.
enum class TouchMode : uint8_t { automatic, always, off };

struct Settings {
    // The settings file wasn't there: a first start (the menu's hint is shown on one). Not kept in the file.
    bool first_start = false;
    // False where the settings file didn't read and a copy of it couldn't be kept: this run doesn't write over it. Not kept
    // in the file.
    bool save_allowed = true;
    // [display]
    std::shared_ptr<const Settings> enhanced_display;  // set only during Original comparison
    // Full screen (F11 or Alt+Enter switch it): borderless at the desktop's mode, or with match_refresh, where the
    // desktop's refresh isn't a multiple of 60 Hz, a mode switch to one that is.
#if defined(__ANDROID__)
    bool fullscreen = true;
#else
    bool fullscreen = false;
#endif
    std::string monitor;              // the display's name (empty: the main one)
    unsigned window_width = 0, window_height = 0;  // the window's size as last left (0: 1280 by 720)
    int window_x = kWindowCentered, window_y = kWindowCentered;  // and its place on the desktop
    bool window_maximized = false;
#if defined(__ANDROID__)
    bool pause_unfocused = true;      // the game paused while another app has the focus (split screen, the notifications, a call's screen)
#else
    bool pause_unfocused = false;     // the game paused while another window has the focus
#endif
    bool pause_asleep = true;         // the menu opens (pausing) after the computer slept
    qilin::host::Scaling scaling = qilin::host::Scaling::fit;
    bool smooth = true;               // bilinear; off: nearest pixel
    unsigned draw_distance = 1;       // game camera and scene depth limit, from the next start
    unsigned anisotropy = 1;          // texture filtering at least: 1 (the game's own), 2, 4, 8 or 16
    unsigned render_resolution = 1;   // the surfaces drawn 1-4 times the game's size each way (at once)
    // The picture's shape (at once): auto (the screen's, at least 16:9), 16:9 (the game's), 21:9
    // (ultrawide, 64:27) or 32:9 (super ultrawide). Narrower screens show the game's 16:9 letterboxed.
    std::string aspect_ratio = "16:9";
    bool wide_offered = false;        // the menu has asked, once, whether the race is to be as wide as an ultrawide screen
    // Where the 2D (the HUD, the menus) goes on a picture wider than 16:9: edges (each part of the race's HUD at
    // the nearer side, as on a wide screen), middle (all of it in the middle 16:9) or stretched (as the game
    // draws it, the whole width).
    std::string hud = "edges";
    // custom: the race's HUD moved in from the screen's edges by hud_inset_x percent of the picture's width, and
    // the parts at the top or bottom by hud_inset_y percent of its height (0-25 each); original: where it goes.
    std::string hud_placement = "original";
    unsigned hud_inset_x = 0, hud_inset_y = 0;
    bool texture_packs = true;        // replacements from textures/load in the data folder (texture_packs.hpp)
    bool dump_textures = false;       // every texture drawn saved to textures/dump, once
    bool interpolate = false;         // a frame drawn between each two of the game's: twice its frame rate, on a fast display
                                      // (the menu's Frame rate: 60, the original, or 120)
    bool interpolate_saving = false;  // those pictures also while the battery saver is on
    bool motion_blur = true;          // the game's own: the streaks while the nitrous burns, the trails of the cars' lights at night (false: left out)
    bool smaa = false;                // SMAA 1x anti-aliasing
    bool fsr = false;                 // AMD FSR 1 where the picture is shown larger than it's drawn
    unsigned sharpness = 80;          // FSR's sharpening, 0-100
    // AMD FSR 3 on the race's 3D scene, before its 2D: off, native (anti-aliasing at the render resolution), quality,
    // balanced or performance (the scene drawn 1.5, 1.7 or 2 times smaller each way and upscaled), sharpened by
    // `sharpness`; not with smaa.
    std::string fsr3 = "off";
    qilin::host::Look look = qilin::host::Look::plain;
    unsigned scanlines = 60;          // CRT: the gaps between raster lines, 0-100 (percent dark)
    unsigned mask = 30;               // CRT: the phosphor stripes, 0-100
    // The picture's colours, percent (100: as the game draws them), and an aid for eyes that see red, green or blue weakly.
    static constexpr unsigned kBrightnessLeast = 50, kBrightnessMost = 150, kGammaLeast = 50, kGammaMost = 200, kSaturationMost = 200;
    unsigned brightness = 100, contrast = 100, gamma = 100, saturation = 100;
    qilin::host::ColourAid colour_aid = qilin::host::ColourAid::off;
    bool vsync = true;                // at the display's refresh (no tearing); off: the lowest latency
    bool low_latency = true;          // with vsync: at most one frame waiting for the display
    bool match_refresh = true;        // fullscreen: a refresh that's a multiple of 60 Hz when the desktop's isn't
    bool variable_refresh = false;    // a G-Sync/FreeSync/VRR display: no mode switch, no locking to the refresh
    std::string gpu;                  // the graphics device's name (empty: the best one); from the next start
    unsigned menu_scale = 100;        // the menu's (and the overlays') size, percent of its usual
    unsigned menu_language = 0;       // the settings menu's own words: 0 the system's language, else 1 + its place in kMenuLanguages
    bool performance_overlay = false; // frame rate, lows and frame times in a corner (F3 switches it)
    // [sound]
    unsigned volume = 100;            // 0-100
    bool muted = false;               // no sound at all, the volume kept as it is
    bool mono = false;                // both ears hear both sides
    bool night_mode = false;          // loud moments quieter, quiet ones louder
    int balance = 0;                  // -100 (left only) to 100 (right only)
    bool mute_unfocused = false;      // silent while another window has the keyboard
    std::string sound_device;         // the playback device by its name; empty: the system's default
    unsigned sound_extra_ms = 0;      // sound kept queued for the device beyond the usual, 0 to kSoundExtraMost
    // [controls]
    bool pause_on_disconnect = false; // the menu opens (pausing) when a controller is unplugged
    qilin::host::SecondPlayer second_player = qilin::host::SecondPlayer::second_controller;  // who plays the split screen's other half
    unsigned stick_deadzone = 25;     // both sticks: this much of their travel from the centre reads as the centre, 0-50
    bool wheel_force = true;          // a steering wheel is given the game's forces
    unsigned wheel_force_strength = 30;  // of the wheel's own most, 0-100
    bool wheel_force_reverse = false; // its driver has left and right the other way round
    std::string wheel_pedals;         // its pedals as the player set them (wheel_pedals.hpp's text); empty: found by themselves
    unsigned wheel_turn = 100;        // this much of its turn is full lock, 10-100
    std::array<std::vector<Binding>, kControlCount> controls;
    std::vector<Binding> mute;        // the inputs that turn the sound off and on; none unless the player gives it some
    // The inputs of one row of the menu's table: a control, or (kMuteRow) the mute.
    static constexpr unsigned kMuteRow = kControlCount;
    std::vector<Binding>& inputs(unsigned row) { return row < kControlCount ? controls[row] : mute; }
    const std::vector<Binding>& inputs(unsigned row) const { return row < kControlCount ? controls[row] : mute; }
    // The controls drawn on the screen for fingers (touch_controls.hpp).
    static constexpr unsigned kTouchSizeLeast = 50, kTouchSizeMost = 150, kTouchOpacityLeast = 10;
    TouchMode touch = TouchMode::automatic;
    unsigned touch_size = 100, touch_opacity = 60;  // percent: its size, and how solid it is
    bool touch_left_handed = false;                 // steered on the right
    std::string touch_places;                       // the ones the player moved (touch_controls.hpp's places)
    bool touch_feel = false;                        // Android: the phone's motor answers each press
    // [console]: what the game reads as the console's own settings (from the next start)
    std::string language = "english";  // one of kLanguages' names
    std::string enter_button = "cross";  // cross or circle
    std::string nickname = "PS3";
    std::string user_name = "User";
    int time_zone = kComputerTimeZone;  // minutes from UTC, -720 to 840, or as the computer's
};

Settings default_settings();
// The Display page's picture settings back at their defaults; the window's place, full screen, the display, the graphics
// device, the menu's size and the pauses stay as they are.
void default_picture(Settings& s);
// The picture's three levels, for the menu's buttons: what costs the graphics card most, together. least_delay: what keeps the
// picture close behind the controller.
enum class Level : uint8_t { light, balanced, best };
void picture_level(Settings& s, Level level);
void least_delay(Settings& s);
// Whether the settings are that now.
bool is_picture_level(const Settings& s, Level level);
bool is_least_delay(const Settings& s);
// How to drive, for the menu's Controls page: nothing in the game or the port said which key accelerates (a player's
// report). Which buttons drive is the game's own choice, its Options, Controller (configurations A to E):
// `game_config` is that one, 1 to 5 (game_controller_config: the save's), or 0 when it isn't known, which is taken as a
// new save's A (cross accelerates, square brakes; D and E put them on R2 and L2) and says the game's options change
// it. The keys and pad buttons named are the ones `s` binds to those buttons now (keys by `key_label`). The start
// hint's short form too.
std::string driving_help(const Settings& s, int game_config, const KeyLabel& key_label = {});
std::string start_hint(const Settings& s, int game_config, const KeyLabel& key_label = {});
// The picture as the display takes it. `fsr3_resting`: FSR 3 is chosen and rests (fsr3_rests), and SMAA smooths every picture.
qilin::host::Picture picture_of(const Settings& s, bool fsr3_resting = false);
// Whether FSR 3 rests: while `between_hz` pictures a second are shown in all, those between the game's drawn again by the
// renderer. They don't go through FSR 3, and smooth and raw ones took turns. `generates`: FSR 3's own are shown instead.
constexpr bool fsr3_rests(double between_hz, bool generates) { return between_hz > 60.5 && !generates; }
// The console's settings in the SDK's numbers.
ConsoleSettings console_of(const Settings& s);

// Read settings from text. On a problem: false, with `error` saying what
// and where ("line 12: ...").
bool parse_settings(const std::string& text, Settings& out, std::string& error);
// The same, reading on past problems: each bad line said in `errors` and left
// out (its setting stays the default), every good one kept.
Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors);
void set_original_display(Settings& s, bool original);
// The file's text for the given settings, with comments explaining each part.
std::string settings_text(const Settings& s);

// How many times wider than the game's 16:9 the aspect_ratio setting makes the picture (1 for 16:9; auto: the
// screen's shape, `screen_aspect` its width over its height, never narrower than 16:9, at most 4).
float widescreen_factor(const Settings& s, float screen_aspect);
// How much wider than 16:9 the picture could be on an ultrawide screen that the window fills (its width over its height, and
// the window's), for the menu's question; 1: no such screen, or a window of another shape on it.
constexpr float width_to_offer(float screen_aspect, float window_aspect) {
    const float wide = (screen_aspect < window_aspect ? screen_aspect : window_aspect) / (16.0f / 9.0f);
    return wide >= 1.25f ? wide < 4.0f ? wide : 4.0f : 1.0f;
}
// How many times smaller FSR 3 draws the scene each way (1: native); 0 when it is off.
float fsr3_ratio(const Settings& s);
// The HUD's insets the settings ask for, as fractions of the picture (0-0.25 each; 0, 0 when original).
void hud_insets(const Settings& s, float& across, float& down);
// ridgeracer7.ini in `folder`: read it, or write the defaults there if it's
// missing (a folder that can't be written: the defaults, said in the log).
// Lines that don't read are left at their defaults: the file as it was is
// copied to ridgeracer7.ini.bad (.bad.1, .bad.2 ... where one is there: no copy
// is written over), the rest written back, and what was wrong added to
// `problems` (for the screen) and the log; where no copy can be kept, the file
// is left as it is and the run saves no settings. A file that is empty or holds
// zeros (a power cut as it was written) is taken from ridgeracer7.ini.last, the
// file as it was at the last good start. A file that is there but can't be read
// at all stops the program, so that it isn't overwritten.
Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems = nullptr);
// The file's bytes as the text parse_settings reads: UTF-16 (with its byte-order mark, either order, as Notepad's
// "Unicode" saves it) made UTF-8, and line ends of CR alone (an old Mac editor's) or CR LF made LF. Others as they are.
std::string settings_text_from_file(const std::string& bytes);
// Write it back (through a temporary file, flushed to the disk before it
// takes the old one's place, so a failure leaves the old one); false if it
// can't be written.
// Nothing is written when the file already says so; one changed by another program since it was last read or written
// here is kept beside it first, as ridgeracer7.ini.edited.
bool save_settings(const std::filesystem::path& folder, const Settings& s);
// The settings that aren't at their defaults, one "name = value" each, with no names of the player's devices or their own:
// for the log and a report.
std::vector<std::string> settings_changed(const Settings& s);
// What to do when the graphics card's memory was not enough: the render resolution one step down in the settings file,
// for the next start. What was done, in a sentence; empty if it is at 1x already or the file can't be written.
std::string lower_render_resolution(const std::filesystem::path& folder);
std::filesystem::path settings_file(const std::filesystem::path& folder);

// ---- The controller, from the bindings ----

// The bindings made ready for each poll: pad buttons as one mask a control,
// keys as the window's codes. `key_code` gives a key's code by its name, or
// -1 for a name the window system doesn't know: those are listed in `unknown`.
struct ControlTable {
    struct Entry {
        uint32_t pad = 0;        // host::PadButton bits
        bool mouse = false;      // the mouse's left button
        std::vector<int> keys;   // key codes
    };
    std::array<Entry, kControlCount> entries;
};
ControlTable control_table(const Settings& s, const std::function<int(const std::string&)>& key_code,
                           std::vector<std::string>& unknown);

// What the host has, as of one poll.
struct HostInput {
    uint32_t buttons = 0;                  // host::PadButton bits (and kPadClick)
    // By code, 0: not held; held, higher the later it was pressed, where that is known. May be empty (no keyboard).
    std::function<uint32_t(int)> key_down;
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;  // -1 to 1, y up
    float left_trigger = 0, right_trigger = 0;               // 0 to 1
    // A steering wheel's pedals, 0 to 1: they press the buttons that accelerate and brake in the game's own controller
    // configuration `game_config` (1 to 5, A to E; 0: not known, taken as A), whichever those are.
    float gas = 0, brake = 0;
    int game_config = 0;
    // The controls on the screen (touch_controls.hpp): the controls held (bit c: Control c), and the configuration's own
    // buttons for the nitrous, two of them at once, and the gears.
    uint32_t controls = 0;
    bool nitrous = false, nitrous2 = false, gear_down = false, gear_up = false;
};
// The DualShock 3 as the game reads it (pad.cpp's PadState). A control bound
// to a trigger (pad:LT, pad:RT) is held from a sixteenth of its pull and
// takes its pressure from it, so that throttle and brake can be held part
// way; any other input presses its button all the way. A key bound to a
// stick's direction pushes that stick all the way. Of two keys held for
// opposite directions the one pressed last counts: no stick or D-pad goes
// both ways, and changing from one to the other overlaps.
PadState compose(const ControlTable& t, const HostInput& in);
// The same as a steering wheel does it (usb_wheel.hpp), for the game's own wheel driver: `pad` is compose's of `in`
// without its pedals. The pedals are the wheel's, or how far the configuration's accelerator and brake are pressed.
WheelState compose_wheel(const PadState& pad, const HostInput& in);

}  // namespace rr7
