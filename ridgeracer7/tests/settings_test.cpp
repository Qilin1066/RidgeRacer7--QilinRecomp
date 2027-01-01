// The settings file (settings.hpp): what's written reads back the same, a line that can't be read is refused with its
// number (and, loading the file, left at its default with the rest kept), the controller is built from the bindings as
// the console reports it, and the pause (pause.hpp) holds a thread and lets it go. No game and no window.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <random>
#include <string>
#include <tuple>
#include <thread>

#include "last_stop.hpp"
#include "let_go.hpp"
#include "pause.hpp"
#include "qilin/host/pad.hpp"
#include "settings.hpp"
#include "stop_state.hpp"

using namespace rr7;
namespace host = qilin::host;

namespace rr7 {
uint32_t current_thread() { return 0; }  // (the kernel's, for kernel_sched.cpp)
}  // namespace rr7

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "settings_test: %s\n", what);
    ++failures;
}

bool refused(const std::string& text, const char* line) {
    Settings s;
    std::string error;
    return !parse_settings(text, s, error) && error.starts_with(line);
}

// Key codes for the test: a name's place in this list, or -1.
constexpr const char* kKeys[] = {"Z", "X", "A", "S", "Q", "W", "1", "2", "C", "V", "Return", "Backspace", "Up", "Down", "Left", "Right",
                                 "I", "K", "J", "L", "Keypad 8", "Keypad 2", "Keypad 4", "Keypad 6", "Left Shift"};
int code_of(const std::string& name) {
    for (int i = 0; i < int(std::size(kKeys)); ++i)
        if (name == kKeys[i]) return i;
    return -1;
}
ControlTable table(const Settings& s) {
    std::vector<std::string> unknown;
    ControlTable t = control_table(s, code_of, unknown);
    check(unknown.empty(), "every default key has a code");
    return t;
}
HostInput keys(std::initializer_list<const char*> held) {
    HostInput in;
    std::vector<int> codes;
    for (const char* h : held) codes.push_back(code_of(h));
    in.key_down = [codes](int code) {
        for (const int c : codes)
            if (c == code) return true;
        return false;
    };
    return in;
}

#include "settings_cross_regressions.inc"

}  // namespace

int main() {
    // The press that closes the menu isn't the game's: no button until all are let go, a second and a half at most.
    {
        rr7::PadState cross;
        cross.digital2 = 0x40, cross.pressure[6] = 255, cross.left_x = 200;
        rr7::LetGo let_go;
        check(let_go.look(cross, 0) == cross, "nothing was asked: the pad as it is");
        let_go.ask();
        const rr7::PadState kept = let_go.look(cross, 5000);
        check(kept.digital2 == 0 && kept.pressure[6] == 0 && kept.left_x == 200, "held since the menu: no button, the stick at once");
        check(let_go.look({}, 5100) == rr7::PadState{} && let_go.look(cross, 5200) == cross, "let go and pressed again: the game's");
        let_go.ask();
        check(let_go.look(cross, 6000) != cross && let_go.look(cross, 7499) != cross && let_go.look(cross, 7500) == cross, "held on: as it is after a second and a half");
        // The gas held as the menu closes, and the brake pressed for a corner: the brake is the game's at once.
        let_go.ask();
        (void)let_go.look(cross, 8000);
        rr7::PadState both = cross;
        both.digital2 |= 0x80, both.pressure[7] = 200;
        const rr7::PadState braked = let_go.look(both, 8100);
        check(braked.digital2 == 0x80 && braked.pressure[7] == 200 && braked.pressure[6] == 0, "another button pressed meanwhile is the game's at once");
    }
    {
        rr7::Settings display;
        display.render_resolution = 3;
        display.anisotropy = 8;
        display.draw_distance = 16;
        const std::string saved = rr7::settings_text(display);
        rr7::set_original_display(display, true);
        check(display.render_resolution == 1 && display.anisotropy == 1, "Original uses native resolution and filtering");
        check(display.draw_distance == 1, "Original draws the game's own distance");
        check(rr7::settings_text(display) == saved, "Original does not change the saved picture settings");
        rr7::set_original_display(display, false);
        check(display.render_resolution == 3 && display.anisotropy == 8 && display.draw_distance == 16, "leaving Original restores the enhanced settings");
    }
    test_cross_game_settings();
    {
        // Two keys for opposite directions, held together as one changes from one to the other: the last one pressed counts.
        rr7::Settings s = default_settings();
        const auto key = [](const char* name) { return rr7::Binding{rr7::Binding::kKey, 0, name}; };
        s.controls[kCtlLeftLeft] = {key("Left")}, s.controls[kCtlLeftRight] = {key("Right")};
        s.controls[kCtlLeft] = {key("Left")}, s.controls[kCtlRight] = {key("Right")};
        const ControlTable t = table(s);
        HostInput in;
        uint32_t left = 0, right = 0;
        in.key_down = [&](int code) { return code == code_of("Left") ? left : code == code_of("Right") ? right : 0u; };
        left = 4, right = 9;
        rr7::PadState pad = compose(t, in);
        check(pad.left_x == 255 && (pad.digital1 & 0xa0) == 0x20, "right pressed after left: right, on the stick and the D-pad");
        left = 12;
        pad = compose(t, in);
        check(pad.left_x < 2 && (pad.digital1 & 0xa0) == 0x80, "left pressed again: left");
        right = 0;
        check(compose(t, in).left_x < 2, "right let go: left still");
    }
    // ---- The file ----
    const Settings d = default_settings();
    const std::string text = settings_text(d);
    Settings back;
    std::string error;
    check(parse_settings(text, back, error), ("the defaults don't read back: " + error).c_str());
    check(settings_text(back) == text, "the defaults read back differently");
    {
        Settings t;
        check(back.time_zone == kComputerTimeZone && text.contains("time_zone = computer\n"), "the time zone is the computer's until another is chosen");
        check(parse_settings("[console]\ntime_zone = -300\n", t, error) && t.time_zone == -300 && settings_text(t).contains("time_zone = -300\n"), "a zone that was chosen stays");
    }
    for (unsigned c = 0; c < kControlCount; ++c) check(!d.controls[c].empty(), "a control with no default");
    check(parse_settings("", back, error) && settings_text(back) == text, "an empty file is the defaults");

    Settings changed = d;
    changed.fullscreen = true;
    changed.monitor = "DELL U2720Q";
    changed.window_width = 1600, changed.window_height = 900;
    changed.scaling = host::Scaling::integer;
    changed.smooth = false;
    changed.smaa = true, changed.fsr = true, changed.sharpness = 35, changed.anisotropy = 8, changed.render_resolution = 3, changed.draw_distance = 16;
    changed.texture_packs = false, changed.dump_textures = true, changed.aspect_ratio = "21:9", changed.interpolate = true;
    changed.wide_offered = true, changed.interpolate_saving = true;
    changed.motion_blur = false;
    changed.fsr3 = "balanced";
    changed.hud = "stretched", changed.hud_placement = "custom", changed.hud_inset_x = 12, changed.hud_inset_y = 25;
    changed.look = host::Look::crt;
    changed.scanlines = 45, changed.mask = 0;
    changed.vsync = false, changed.low_latency = false, changed.match_refresh = false, changed.variable_refresh = true;
    changed.gpu = "NVIDIA GeForce RTX 4070";
    changed.performance_overlay = true;
    changed.stick_deadzone = 10;
    changed.second_player = host::SecondPlayer::first_controller;
    changed.wheel_force = false, changed.wheel_force_strength = 35, changed.wheel_force_reverse = true, changed.wheel_turn = 30;
    changed.wheel_pedals = "030000006d0400004fc2000000000000 2 32767 -32768 030000006d0400004fc2000000000000 3 32767 -32768";
    changed.touch = TouchMode::always, changed.touch_size = 120, changed.touch_opacity = 45, changed.touch_left_handed = true;
    changed.volume = 35, changed.mute_unfocused = true, changed.sound_device = "Speakers (Realtek(R) Audio)";
    changed.language = "japanese";
    changed.enter_button = "circle";
    changed.nickname = "Racing PS3";
    changed.user_name = "Reiko";
    changed.time_zone = -300;
    changed.controls[kCtlCross] = {{Binding::kMouse, 0, {}}, {Binding::kKey, 0, "Left Shift"}};
    changed.controls[kCtlR3].clear();
    check(parse_settings(settings_text(changed), back, error), ("changed settings don't read back: " + error).c_str());
    check(settings_text(back) == settings_text(changed), "changed settings read back differently");
    check(back.window_width == 1600 && back.window_height == 900 && d.window_width == 0, "the window's size as last left");
    check(back.fullscreen && back.monitor == "DELL U2720Q" && back.scaling == host::Scaling::integer && !back.smooth &&
              back.look == host::Look::crt && back.scanlines == 45 && back.mask == 0 && back.smaa && back.fsr && back.sharpness == 35 &&
              back.draw_distance == 16 && back.anisotropy == 8 && back.render_resolution == 3 && !back.texture_packs && back.dump_textures && back.aspect_ratio == "21:9" && back.interpolate,
          "the window and the picture");
    check(back.wide_offered && back.interpolate_saving && !d.wide_offered && !d.interpolate_saving, "the wide picture offered, the pictures in between on the battery saver");
    check(width_to_offer(3440.0f / 1440, 3440.0f / 1440) > 1.3f && width_to_offer(32.0f / 9, 32.0f / 9) == 2.0f && width_to_offer(16.0f / 9, 16.0f / 9) == 1.0f && width_to_offer(1.6f, 1.6f) == 1.0f,
          "an ultrawide screen is offered its width");
    check(width_to_offer(3440.0f / 1440, 16.0f / 9) == 1.0f && width_to_offer(16.0f / 9, 2.4f) == 1.0f, "not a 16:9 window on it");
    check(!back.motion_blur && d.motion_blur, "the game's motion blur can be left out, and is as the game has it by default");
    check(back.fsr3 == "balanced" && fsr3_ratio(back) == 1.7f && fsr3_ratio(d) == 0.0f && d.fsr3 == "off",
          "FSR 3, off by default");
    {
        Settings t;
        check(!parse_settings("[display]\nfsr3 = ultra\n", t, error), "an unknown FSR 3 mode is refused");
        // (FSR 3's frame between each two, a setting to 0.19.2: now the frames drawn between; without FSR 3 it did nothing.)
        check(parse_settings("[display]\ninterpolate = false\nfsr3 = quality\nfsr3_frame_generation = true\n", t, error) && t.interpolate && t.fsr3 == "quality" &&
                  settings_text(t).find("fsr3_frame_generation") == std::string::npos,
              "FSR 3's frame generation is read as the frames drawn between, and not written again");
        check(parse_settings("[display]\ninterpolate = false\nfsr3 = off\nfsr3_frame_generation = true\n", t, error) && !t.interpolate, "...where it was on");
    }
    check(!back.vsync && !back.low_latency && !back.match_refresh && back.variable_refresh && back.gpu == "NVIDIA GeForce RTX 4070" && back.performance_overlay,
          "vsync, the refresh, the device, the frame times");
    check(back.hud == "stretched" && back.hud_placement == "custom" && back.hud_inset_x == 12 && back.hud_inset_y == 25, "the HUD's place");
    check(back.touch == TouchMode::always && back.touch_size == 120 && back.touch_opacity == 45 && back.touch_left_handed, "the controls on the screen");
    check(back.stick_deadzone == 10, "the sticks' dead zone");
    check(back.second_player == host::SecondPlayer::first_controller && d.second_player == host::SecondPlayer::second_controller, "the second player, by default the second controller");
    {
        Settings t;
        for (const auto who : {host::SecondPlayer::none, host::SecondPlayer::second_controller, host::SecondPlayer::first_controller}) {
            changed.second_player = who;
            check(parse_settings(settings_text(changed), t, error) && t.second_player == who, "each choice of the second player reads back");
        }
        changed.second_player = host::SecondPlayer::first_controller;
        // A file from before there was one, and its other settings; one with a choice this version doesn't know.
        std::string old = settings_text(changed);
        const size_t at = old.find("second_player = ");
        old.erase(at, old.find('\n', at) + 1 - at);
        check(parse_settings(old, t, error) && t.second_player == host::SecondPlayer::second_controller && t.stick_deadzone == 10, "a file without the setting: the default, the rest kept");
        std::vector<std::string> errors;
        t = parse_settings_keeping_going("[controls]\nsecond_player = both\nstick_deadzone = 10\n", errors);
        check(errors.size() == 1 && t.second_player == host::SecondPlayer::second_controller && t.stick_deadzone == 10, "a choice that isn't one: said, the default, the rest kept");
        check(!parse_settings("[controls]\nsecond_player = off\nsecond_player = off\n", t, error), "the second player set twice, as every other setting");
    }
    check(!back.wheel_force && back.wheel_force_strength == 35 && back.wheel_force_reverse, "the steering wheel's forces");
    check(back.wheel_turn == 30 && back.wheel_pedals == changed.wheel_pedals, "the steering wheel's turn and pedals");
    check(back.volume == 35 && back.mute_unfocused && back.sound_device == "Speakers (Realtek(R) Audio)", "the sound");
    check(back.controls[kCtlR3].empty() && back.controls[kCtlCross].size() == 2, "the controls");
    const ConsoleSettings console = console_of(back);
    check(console.language == 0 && console.enter_button == 0 && console.time_zone == -300 && console.nickname == "Racing PS3" &&
              console.user_name == "Reiko",
          "the console's settings in the SDK's numbers (Japanese 0, circle 0)");
    const ConsoleSettings us = console_of(d);
    check(us.language == 1 && us.enter_button == 1 && us.time_zone == kComputerTimeZone, "by default, a US console: English (US) 1, cross 1, in the computer's time zone");
    set_console_settings(console);
    check(console_settings().nickname == "Racing PS3", "the console's settings, given to the system");
    {
        Settings no_fsr3 = back;
        no_fsr3.fsr3 = "off";
        const host::Picture p = picture_of(no_fsr3);
        check(p.scaling == host::Scaling::integer && !p.smooth && p.look == host::Look::crt && p.scanlines == 0.45f && p.mask == 0.0f &&
                  !p.vsync && !p.match_refresh && p.variable_refresh && p.smaa && p.fsr && p.sharpness == 0.35f && !p.low_latency,
              "the picture as the display takes it");
        Settings with = back;
        with.fsr3 = "native";
        check(!picture_of(with).smaa, "no SMAA with FSR 3");
        with.smaa = false;
        check(picture_of(with, true).smaa, "SMAA for every picture while FSR 3 rests");
        no_fsr3.smaa = false;
        check(!picture_of(no_fsr3, true).smaa, "and none unasked without it");
        static_assert(fsr3_rests(120, false) && fsr3_rests(75, false) && !fsr3_rests(120, true) && !fsr3_rests(60, false) && !fsr3_rests(0, false));
    }
    {
        Settings t;
        check(parse_settings("[display]\npreset = desktop\nanisotropy = 4\n", t, error) && t.render_resolution == 2 &&
                  t.anisotropy == 4,
              "a preset, and a key after it overriding it");
        check(!parse_settings("[display]\npreset = ultra\n", t, error), "an unknown preset");
    }
    {
        Settings t;
        check(parse_settings("[console]\ntime_zone = +540\n", t, error) && t.time_zone == 540, "a time zone with a plus");
        check(parse_settings("[controls]\ncross = PAD:a , KEY:Space,\n", t, error) && t.controls[kCtlCross].size() == 2 &&
                  t.controls[kCtlCross][0] == Binding{Binding::kPad, host::kPadA, {}} && t.controls[kCtlCross][1].key == "Space",
              "inputs in any case, with spaces and a trailing comma");
        check(parse_settings("[controls]\nstart =\n", t, error) && t.controls[kCtlStart].empty(), "an empty list: unused");
        check(parse_settings("[DISPLAY] # a comment\nVsync = FALSE\n", t, error) && !t.vsync, "names and values in any case, comments");
    }
    check(refused("vsync = true\n", "line 1:"), "a key before any section");
    check(refused("[network]\n", "line 1:"), "a section there isn't");
    check(refused("[display]\nvsync = maybe\n", "line 2:"), "a switch that isn't true or false");
    {
        Settings t;
        check(parse_settings("[display]\nvsync = off\nsmooth = No\nfullscreen = ON\nmenu_language = German\n", t, error) && !t.vsync && !t.smooth && t.fullscreen && t.menu_language == 2,
              "a switch as other programs write it, and a language in capitals");
    }
    check(refused("[display]\n\nscanlines = 101\n", "line 3:"), "scanlines over 100");
    check(refused("[display]\nscaling = zoom\n", "line 2:"), "a scaling there isn't");
    check(refused("[display]\naspect_ratio = 4:3\n", "line 2:"), "a picture narrower than the game's");
    check(refused("[display]\nhud = corners\n", "line 2:"), "a HUD place there isn't");
    check(refused("[display]\nhud_inset_x = 26\n", "line 2:"), "an inset over 25%");
    {
        // The picture's shape: 21:9 is 64:27 (2560 by 1080), 4/3 of 16:9; auto, the screen's, never narrower than 16:9.
        Settings w;
        std::string why;
        check(parse_settings("[display]\naspect_ratio = 64:27\n", w, why) && w.aspect_ratio == "21:9", "64:27 read as 21:9");
        check(std::fabs(widescreen_factor(w, 0.0f) - 4.0f / 3.0f) < 1e-6f, "21:9: 4/3 of 16:9");
        w.aspect_ratio = "32:9";
        check(widescreen_factor(w, 1.0f) == 2.0f, "32:9: twice 16:9");
        w.aspect_ratio = "16:9";
        check(widescreen_factor(w, 3.0f) == 1.0f, "16:9 whatever the screen");
        w.aspect_ratio = "auto";
        check(std::fabs(widescreen_factor(w, 3440.0f / 1440.0f) - (3440.0f / 1440.0f) / (16.0f / 9.0f)) < 1e-6f, "auto: the screen's shape");
        check(widescreen_factor(w, 4.0f / 3.0f) == 1.0f && widescreen_factor(w, 16.0f / 10.0f) == 1.0f, "auto on a narrower screen: 16:9");
        float across = 1.0f, down = 1.0f;
        hud_insets(w, across, down);
        check(across == 0.0f && down == 0.0f, "original placement: no insets");
        w.hud_placement = "custom", w.hud_inset_x = 10, w.hud_inset_y = 25;
        hud_insets(w, across, down);
        check(std::fabs(across - 0.10f) < 1e-6f && std::fabs(down - 0.25f) < 1e-6f, "custom insets, as fractions");
    }
    check(refused("[display]\ninternal_scale = 2\n", "line 2:"), "an enhancement the renderer can't do yet");
    check(refused("[console]\nlanguage = dutch\n", "line 2:"), "a language no disc has");
    {
        Settings french;
        french.language = "french";
        check(console_of(french).language == 2, "French, the European disc's: the SDK's 2");
        french.language = "italian";
        check(console_of(french).language == 5, "Italian: 5");
    }
    check(refused("[console]\nenter_button = square\n", "line 2:"), "a confirming button that isn't cross or circle");
    check(refused("[console]\ntime_zone = 900\n", "line 2:"), "a time zone past +14 hours");
    check(refused("[console]\ntime_zone = -12x\n", "line 2:"), "a time zone that isn't a number");
    check(refused("[console]\nnickname =\n", "line 2:"), "an empty nickname");
    check(refused("[console]\nuser_name = " + std::string(64, 'a') + "\n", "line 2:"), "a user's name over 63 characters");
    check(refused("[controls]\n\ncross = key:Escape\n", "line 3:"), "a key the program keeps");
    check(refused("[controls]\ncross = key:F11\n", "line 2:"), "full screen's key");
    check(refused("[controls]\ncross = key:F9\n", "line 2:"), "the capture's key (the menu takes it first)");
    check(refused("[controls]\ncross = key:AC Back\n", "line 2:") && key_reserved("AC Back"),
          "Android's Back (AC Back: the menu takes it first)");
    check(key_writable(",") && key_writable("Keypad ,") && key_writable("#") && key_writable("Keypad #") &&
          key_writable("Keypad 8"), "the menu can save punctuation keys");
    {
        Settings original = default_settings(), reloaded;
        original.controls[kCtlCross] = {{Binding::kKey, 0, ","}, {Binding::kKey, 0, "Keypad ,"},
                                        {Binding::kKey, 0, "#"}, {Binding::kKey, 0, "Keypad #"},
                                        {Binding::kMouse, 0, {}}};
        std::string binding_error;
        check(parse_settings(settings_text(original), reloaded, binding_error) && reloaded.controls[kCtlCross] == original.controls[kCtlCross],
              "punctuation keys survive settings save and load alongside other bindings");
    }
    check(refused("[controls]\nhome = pad:Guide\n", "line 2:"), "a control the DualShock 3 doesn't have");
    check(refused("[controls]\ncross = pad:Z\n", "line 2:"), "a pad button there isn't");
    check(refused("[controls]\ncross = joystick:1\n", "line 2:"), "a kind of input there isn't");
    check(refused("[controls]\ncross = pad:A\ncross = pad:B\n", "line 3:"), "a control set twice");
    check(refused("[controls]\ncross = pad:A, pad:A\n", "line 2:"), "an input given to one control twice");
    {
        Settings old;
        std::string binding_error;
        check(parse_settings("[controls]\ncross = key:left shift, key:Left Shift, mouse\n", old, binding_error) &&
                  old.controls[kCtlCross].size() == 2 && old.controls[kCtlCross].back().kind == Binding::kMouse,
              "case variants of one key do not discard other bindings in old settings");
    }
    check(Binding{Binding::kKey, 0, "z"} == Binding{Binding::kKey, 0, "Z"},
          "the menu can move a keyboard binding loaded with different capitalization");

    // Saved and loaded through a file (in a folder of the test's own).
    {
        const std::filesystem::path folder = (std::filesystem::temp_directory_path() / "ridgeracer7_settings_test").concat("-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        std::filesystem::create_directories(folder, ec);
        check(!ec, "the test's folder");
        const Settings first = load_settings(folder);  // missing: the defaults, written
        check(settings_text(first) == text && std::filesystem::exists(settings_file(folder)), "a missing file is written with the defaults");
        check(settings_file(folder).filename() == "ridgeracer7.ini", "the file's name");
        check(save_settings(folder, changed), "saved");
        check(settings_text(load_settings(folder)) == settings_text(changed), "loaded as saved");
        check(!std::filesystem::exists(settings_file(folder).string() + ".tmp"), "no temporary file left");
        // Saved by an editor as UTF-16 (either order, with its mark) or with CR alone at line ends: read as written, not
        // every line refused and the defaults written over it.
        const std::string saved = settings_text(changed);
        const auto utf16 = [&](bool big) {
            std::string out = big ? "\xFE\xFF" : "\xFF\xFE";
            for (const char ch : saved) out += big ? std::string{'\0', ch} : std::string{ch, '\0'};
            return out;
        };
        for (const bool big : {false, true}) {
            { std::ofstream(settings_file(folder), std::ios::binary) << utf16(big); }
            std::vector<std::string> problems;
            check(settings_text(load_settings(folder, &problems)) == saved && problems.empty(), big ? "a UTF-16 BE file reads" : "a UTF-16 LE file reads");
        }
        std::string cr = saved;
        std::replace(cr.begin(), cr.end(), '\n', '\r');
        { std::ofstream(settings_file(folder), std::ios::binary) << cr; }
        check(settings_text(load_settings(folder)) == saved, "a file with CR line ends reads");
        check(settings_text_from_file("a\r\nb\rc\n") == "a\nb\nc\n", "CR LF and CR alone are line ends");
        check(settings_text_from_file(std::string("\xFF\xFE\x3D\xD8\x00\xDE\xE9\x00", 8)) == "\xF0\x9F\x98\x80\xC3\xA9",
              "UTF-16 pairs and accents become UTF-8");
        std::filesystem::remove_all(folder, ec);
    }

    // ---- The controller from the bindings ----
    {
        const ControlTable t = table(d);
        HostInput in = keys({});
        PadState p = compose(t, in);
        check(p.digital1 == 0 && p.digital2 == 0 && p.left_x == 128 && p.left_y == 128 && p.right_x == 128 && p.right_y == 128,
              "nothing held: no buttons, the sticks in the middle");
        in.buttons = host::kPadA | host::kPadStart | host::kPadLeft;
        p = compose(t, in);
        check(p.digital2 == 0x40 && p.digital1 == (0x08 | 0x80), "pad A is cross, Start START, Left the D-pad's left");
        check(p.pressure[6] == 255 && p.pressure[1] == 255 && p.pressure[5] == 0, "a button's pressure all the way");
        in = keys({"Z", "Q", "Backspace", "Up"});
        p = compose(t, in);
        check(p.digital2 == (0x40 | 0x04) && p.digital1 == (0x01 | 0x10) && p.pressure[8] == 255 && p.pressure[2] == 255,
              "keys: Z cross, Q L1, Backspace SELECT, Up the D-pad");
        // The triggers: held from a sixteenth of their pull, with it as their pressure; the digital bit alone is not it.
        in = keys({});
        in.right_trigger = 0.5f, in.left_trigger = 0.05f;
        p = compose(t, in);
        check(p.digital2 == 0x02 && p.pressure[11] == 128 && p.pressure[10] == 0, "RT half way: R2 at half pressure; LT under a sixteenth");
        in.buttons = host::kPadLT;
        in.left_trigger = 0.04f;
        p = compose(t, in);
        check(!(p.digital2 & 0x01), "the trigger's past-half-way bit doesn't press L2 on its own");
        in = keys({"1"});
        in.left_trigger = 0.25f;
        p = compose(t, in);
        check((p.digital2 & 0x01) && p.pressure[10] == 255, "a key on L2 presses it all the way, whatever the trigger");
        ControlTable combined = t;
        combined.entries[kCtlCross].pad |= host::kPadLT | host::kPadRT;
        in = keys({});
        in.left_trigger = 0.75f;
        in.right_trigger = 0.25f;
        p = compose(combined, in);
        check(p.pressure[6] == 191, "two trigger bindings use the greater pull");
        in.left_trigger = std::numeric_limits<float>::infinity();
        in.right_trigger = std::numeric_limits<float>::quiet_NaN();
        p = compose(combined, in);
        check(p.digital2 == 0 && p.pressure[6] == 0, "invalid trigger samples report no pressure");
        // The sticks: the controller's as they are, y down; keys push them all the way.
        in = keys({});
        in.left_x = -1.0f, in.left_y = 1.0f, in.right_x = 0.5f;
        p = compose(t, in);
        check(p.left_x == 0 && p.left_y == 0 && p.right_x == 191 && p.right_y == 128, "the controller's sticks");
        in.left_x = std::numeric_limits<float>::quiet_NaN();
        in.left_y = std::numeric_limits<float>::infinity();
        in.right_x = -std::numeric_limits<float>::infinity();
        p = compose(t, in);
        check(p.left_x == 128 && p.left_y == 128 && p.right_x == 128, "invalid analog samples report a neutral stick");
        in = keys({"L", "K", "Keypad 4"});
        p = compose(t, in);
        check(p.left_x == 255 && p.left_y == 255 && p.right_x == 0 && p.right_y == 128 && p.digital1 == 0 && p.digital2 == 0,
              "keys for the sticks, pressing no button");
        // The mouse, when bound; and the changed layout.
        const ControlTable t2 = table(changed);
        in = keys({"Left Shift"});
        check(compose(t2, in).digital2 == 0x40, "Left Shift is cross now");
        in = keys({});
        in.buttons = host::kPadClick;
        check(compose(t2, in).digital2 == 0x40 && compose(t, in).digital2 == 0, "the mouse presses cross where it's bound, and nothing by default");
        in.buttons = host::kPadR3;
        check(compose(t2, in).digital1 == 0 && compose(t, in).digital1 == 0x04, "R3 unbound, and by default pad R3");
        // A key the window system doesn't know is reported, by name.
        Settings odd = d;
        odd.controls[kCtlSquare].push_back({Binding::kKey, 0, "Hyper"});
        std::vector<std::string> unknown;
        control_table(odd, code_of, unknown);
        check(unknown.size() == 1 && unknown[0] == "Hyper", "an unknown key's name");
    }

    // ---- Values in quotes, a byte-order mark ----
    {
        Settings t;
        check(parse_settings("\xEF\xBB\xBF[display]\nvsync = false\n", t, error) && !t.vsync, "a file saved with a byte-order mark");
        check(parse_settings("[sound]\ndevice = Speakers (USB Audio #2)\n", t, error) && t.sound_device == "Speakers (USB Audio",
              "a # outside quotes starts a comment");
        check(parse_settings("[sound]\ndevice = \"Speakers (USB Audio #2)\"   # the second one\n[display]\nmonitor = \"  LG \"\"27\"\" #1 \"\n", t, error) &&
                  t.sound_device == "Speakers (USB Audio #2)" && t.monitor == "  LG \"27\" #1 ",
              "a value in quotes keeps its #, its quotes and its spaces");
        check(refused("[sound]\ndevice = \"Speakers #2\n", "line 2: a value that opens with a quote needs its closing quote"), "a quote left open");
        check(refused("[sound]\ndevice = \"Speakers\" 2\n", "line 2: unexpected text after the closing quote"), "text after a closing quote");
        Settings named = d;
        named.sound_device = "Speakers (Realtek Audio) #2", named.monitor = " DELL #1", named.gpu = "\"Quoted\" GPU";
        check(parse_settings(settings_text(named), t, error) && t.sound_device == named.sound_device && t.monitor == named.monitor && t.gpu == named.gpu,
              "names with a #, a quote or a space at an end read back as they were");
        check(!parse_settings("[display]\nanisotropy = 3\n", t, error) && t.gpu == named.gpu, "a file that doesn't read leaves the settings given untouched");
    }
    // ---- The file in the data folder ----
    {
        // (Named outside the code page, as a Japanese or accented user name makes the data folder's.)
        const std::filesystem::path dir = (std::filesystem::temp_directory_path() / u8"ridgeracer7_settings_test_設定_Ærø").concat("-" + std::to_string(std::random_device{}()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const auto file_text = [&](const char* name) {
            std::ifstream in(dir / name, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const Settings s = load_settings(dir);
        check(settings_text(s) == text && std::filesystem::exists(dir / "ridgeracer7.ini"), "a missing ridgeracer7.ini is written with the defaults");
        Settings edited = s;
        edited.look = host::Look::crt;
        edited.controls[kCtlCross] = {{Binding::kKey, 0, "Q"}};
        const Settings again = save_settings(dir, edited) ? load_settings(dir) : s;
        check(again.look == host::Look::crt && settings_text(again) == settings_text(edited), "saving, then loading, keeps a change");
        check(!std::filesystem::exists(dir / "ridgeracer7.ini.tmp"), "the temporary file is gone");
        {
            const auto legacy_stage = dir / "ridgeracer7.ini.tmp";
            { std::ofstream(legacy_stage, std::ios::binary) << "another writer"; }
            const bool saved = save_settings(dir, edited);
            {
                std::ifstream staged(legacy_stage, std::ios::binary);
                const std::string bytes{std::istreambuf_iterator<char>(staged), {}};
                check(saved && bytes == "another writer", "a settings save leaves another writer's staging file untouched");
            }
            std::filesystem::remove(legacy_stage);
        }
        // A folder nothing can be written in (here: "inside" a file): the defaults, and the game goes on.
        { std::ofstream(dir / "not-a-folder") << "x"; }
        const Settings unwritable = load_settings(dir / "not-a-folder");
        check(settings_text(unwritable) == text, "a folder that can't be written: the defaults, without stopping");
        check(!save_settings(dir / "not-a-folder", edited), "and saving there says it failed");
        // A file with mistakes: the game starts, the good lines kept, the bad ones at their defaults.
        const std::string broken = "[display]\nlook = crt\nvsync = maybe\nanisotropy = 3\n[nonsense]\nvolume = 3\n[sound]\nvolume = 40\n"
                                   "[controls]\ncross = key:Q, pad:Nope\ncircle = key:W\nwarp = key:E\n";
        { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << broken; }
        std::vector<std::string> problems;
        const Settings kept = load_settings(dir, &problems);
        check(kept.look == host::Look::crt && kept.vsync == d.vsync && kept.anisotropy == d.anisotropy && kept.volume == 40 &&
                  kept.controls[kCtlCross] == d.controls[kCtlCross] && kept.controls[kCtlCircle] == std::vector<Binding>{{Binding::kKey, 0, "W"}},
              "a file with mistakes keeps every line that reads; the others (and a whole unknown section) are the defaults");
        check(!problems.empty() && problems[0].find("5 lines") != std::string::npos && problems[0].find("ridgeracer7.ini.bad") != std::string::npos,
              "and the problems are told: five of them");
        check(problems.size() == 5 && problems[1].find("line 3:") != std::string::npos, "the first three by their lines, and that the log has the rest");
        check(file_text("ridgeracer7.ini.bad") == broken, "the file as it was is kept as ridgeracer7.ini.bad");
        Settings reread;
        check(parse_settings(file_text("ridgeracer7.ini"), reread, error) && settings_text(reread) == settings_text(kept), "and ridgeracer7.ini is written back clean");
        {
            // A second damaged file: a copy of its own, the first left as it was.
            const std::string second = "[sound]\nvolume = loud\n";
            { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << second; }
            std::vector<std::string> said;
            const Settings after = load_settings(dir, &said);
            check(after.save_allowed && file_text("ridgeracer7.ini.bad") == broken && file_text("ridgeracer7.ini.bad.1") == second &&
                      !said.empty() && said[0].find("ridgeracer7.ini.bad.1") != std::string::npos,
                  "a second damaged file doesn't take the first one's copy");
            Settings held = after;
            held.volume = 12, held.save_allowed = false;
            const std::string before = file_text("ridgeracer7.ini");
            check(!save_settings(dir, held) && file_text("ridgeracer7.ini") == before, "a run that may not save writes nothing");
        }
        {
            // Cut off by a power cut: the last start's.
            Settings mine = d;
            mine.volume = 33, mine.menu_scale = 150, mine.menu_language = 3, mine.sound_extra_ms = 40;
            check(save_settings(dir, mine) && load_settings(dir).volume == 33 && file_text("ridgeracer7.ini.last") == settings_text(mine),
                  "a good start keeps the file as it was");
            for (const std::string& left : {std::string(), std::string(300, '\0')}) {
                { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << left; }
                std::vector<std::string> said;
                const Settings last = load_settings(dir, &said);
                check(settings_text(last) == settings_text(mine) && !said.empty() && file_text("ridgeracer7.ini") == settings_text(mine),
                      "an empty or zeroed file: the last good start's settings, said so");
            }
            {   // Its beginning alone: every line of it reads, and the rest was at its defaults with nothing said.
                const std::string whole = settings_text(mine);
                { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << whole.substr(0, whole.find("volume = ")); }
                std::vector<std::string> said;
                const Settings last = load_settings(dir, &said);
                check(settings_text(last) == whole && !said.empty() && file_text("ridgeracer7.ini") == whole && file_text("ridgeracer7.ini.last") == whole,
                      "a file cut short: the last good start's settings, said so");
                { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << "[sound]\nvolume = 21\n"; }
                check(load_settings(dir).volume == 21, "a short file of the player's own is taken as it is");
                check(save_settings(dir, mine) && load_settings(dir).volume == 33, "(as it was)");
            }
        }
        {
            Settings own = d, read;
            own.brightness = 120, own.contrast = 90, own.gamma = 150, own.saturation = 0, own.colour_aid = qilin::host::ColourAid::green;
            own.muted = own.mono = own.night_mode = own.touch_feel = true, own.balance = -40;
            own.mute = {{Binding::kPad, qilin::host::kPadMisc, {}}, {Binding::kKey, 0, "M"}};
            own.touch_places = "Gas=0.9000,0.5000;Faces=0.5000,0.7500;";
            check(parse_settings(settings_text(own), read, error) && settings_text(read) == settings_text(own) && read.balance == -40 && read.mute == own.mute &&
                      read.touch_places == own.touch_places && read.colour_aid == own.colour_aid,
                  "the colours, the sound's shape, the mute and the moved controls are kept");
            const qilin::host::Colours plain = qilin::host::colours_of(picture_of(d));
            check(!plain.own && qilin::host::colours_of(picture_of(own)).own, "the default colours are the game's own");
            check(refused("[display]\ngamma = 49\n", "line 2: ") && refused("[display]\ncolour_aid = pink\n", "line 2: ") && refused("[sound]\nbalance = -101\n", "line 2: ") &&
                      refused("[sound]\nbalance = -\n", "line 2: ") && refused("[controls]\ntouch_places = Gas=2,0.5;\n", "line 2: ") &&
                      refused("[controls]\ntouch_places = Horn=0.1,0.5;\n", "line 2: ") && refused("[controls]\nmute_sound = key:F1\n", "line 2: "),
                  "values past their limits are refused");
            set_original_display(own, true);
            check(own.brightness == 100 && own.colour_aid == qilin::host::ColourAid::green, "Original shows the game's own colours");
            set_original_display(own, false);
            check(own.brightness == 120 && own.saturation == 0, "and gives the player's back");
            own.smooth = true, set_original_display(own, true);
            check(own.smooth, "Original doesn't make some of its lines twice as thick as others");
            set_original_display(own, false);
            for (const Level level : {Level::light, Level::balanced, Level::best}) {
                Settings l = own;
                picture_level(l, level);
                check(is_picture_level(l, level) && !is_picture_level(l, level == Level::light ? Level::best : Level::light), "the quick choice in force is known");
                check(l.brightness == own.brightness && l.vsync == own.vsync && (l.render_resolution == 2) == (level == Level::best) && l.smaa == (level != Level::light),
                      "a picture level sets what costs the graphics card, and nothing else");
                l.render_resolution = 3;
                check(!is_picture_level(l, level), "and that none is, once a setting of it is changed");
            }
            own.interpolate = true, own.sound_extra_ms = 50;
            least_delay(own);
            check(!own.interpolate && !own.vsync && own.low_latency && own.sound_extra_ms == 0, "the least delay");
        }
        {
            Settings changed_picture = d;
            changed_picture.smaa = true, changed_picture.volume = 5, changed_picture.window_width = 900, changed_picture.gpu = "A card", changed_picture.menu_scale = 120;
            default_picture(changed_picture);
            check(!changed_picture.smaa && changed_picture.volume == 5 && changed_picture.window_width == 900 && changed_picture.gpu == "A card" &&
                      changed_picture.menu_scale == 120,
                  "the default picture leaves the window, the device and the sound alone");
            Settings t;
            check(refused("[display]\nmenu_scale = 74\n", "line 2: ") && refused("[display]\nmenu_language = klingon\n", "line 2: ") && refused("[sound]\nextra_latency = 101\n", "line 2: ") &&
                      parse_settings("[display]\nmenu_scale = 200\n[sound]\nextra_latency = 100\n", t, error) && t.menu_scale == 200 && t.sound_extra_ms == 100,
                  "the menu's size and the extra latency, within their limits");
        }
        {
            { std::ofstream(dir / "a.log", std::ios::binary) << "0.1 s: started\nstopped: first\nstopped: the disc's gone\n  in here\n"; }
            { std::ofstream(dir / "b.log", std::ios::binary) << "0.1 s: stopped: a line of the log's\nthe process ended with code 0\n"; }
            check(is_stop("stopped: the disc's gone") && !is_stop("stopped: RR7_SECONDS's 40 seconds are over") && !is_stop("  stopped: "), "a timed run's end is no stop");
            check(stop_in_log(dir / "a.log") == "the disc's gone" && stop_in_log(dir / "b.log").empty() && stop_in_log(dir / "none.log").empty(),
                  "what stopped the last run, from its log");
            // The log of the last stop is kept past later runs, and its report is found in it whole.
            keep_stop_log(dir / "a.log", dir / "crash.log");
            keep_stop_log(dir / "b.log", dir / "crash.log");
            check(stop_report(dir / "crash.log") == std::vector<std::string>{"stopped: the disc's gone", "  in here"} && stop_report(dir / "b.log").empty() &&
                      stop_report(dir / "none.log").empty() && !std::filesystem::exists(dir / "crash.log.new"),
                  "a run that ended as asked leaves the last stop's log");
            check(std::filesystem::last_write_time(dir / "crash.log") == std::filesystem::last_write_time(dir / "a.log") && log_time(dir / "crash.log").starts_with("20"), "with its time");
            // A run that ended without a word is told from one that ended as asked, with a stop, or is still at its last files.
            {
                {
                    // A start during the last run's end: as it is each second, who has the folder and what the log says.
                    const auto start = [](std::string_view ends, size_t free_at, size_t given_up_at = 99) {
                        size_t second = 0, shown = 0;
                        const Restart is = take_over([&] { return ++second == free_at; },
                                                     [&] {
                                                         const char at = ends[std::min(second, ends.size()) - 1];
                                                         return at == 'e' ? LogEnd::ending : at == 'r' ? LogEnd::cut : at == 'n' ? LogEnd::none : LogEnd::asked;
                                                     },
                                                     [&] { return ++shown < given_up_at; });
                        return std::tuple(is, second, shown);
                    };
                    check(start("e", 2) == std::tuple(Restart::had, size_t{2}, size_t{0}), "a short end: nothing to see");
                    check(start("eeeeea", 9) == std::tuple(Restart::had, size_t{9}, size_t{6}), "a long one is shown from the third second");
                    check(start("r", 99) == std::tuple(Restart::running, size_t{3}, size_t{0}), "a game that runs is said to");
                    check(start("eeeenr", 99) == std::tuple(Restart::leave, size_t{6}, size_t{3}), "another start had it first: left without a word");
                    check(start("e", 99, 4) == std::tuple(Restart::leave, size_t{6}, size_t{4}), "given up by the player");
                    check(std::get<0>(start("e", 99)) == Restart::still_ending, "not for ever");
                }
                const auto log = [&](const char* name, std::string_view written) { std::ofstream(dir / name, std::ios::binary) << written; return dir / name; };
                const std::string first = "Ridge Racer 7 QilinRecomp 0.20.0 (Windows x86-64)\n";
                const auto cut = log("cut.log", first + "[   1.234] flip 600: 1280x720\r\n[  12.345] watchdog: the game has shown no new frame for 10 s\n");
                check(log_end(cut) == LogEnd::cut && log_end(dir / "a.log") == LogEnd::stopped && log_end(dir / "b.log") == LogEnd::asked && log_end(dir / "none.log") == LogEnd::none,
                      "how a run ended, from its log");
                check(log_end(log("timed.log", first + "stopped: RR7_SECONDS's 5 seconds are over\nthe process ended with code 0\n")) == LogEnd::asked, "a timed run ends as asked");
                check(log_end(log("ending.log", first + "[  61.002] " + std::string(kEnding) + "\n")) == LogEnd::ending, "a run at its last files");
                check(log_end(log("two.log", first + "the process ended with code 0\n\n" + first + "[   0.100] on it goes\n")) == LogEnd::cut, "the last run of a log two are in");
                check(last_lines(cut) == std::vector<std::string>{"Ridge Racer 7 QilinRecomp 0.20.0 (Windows x86-64)", "[   1.234] flip 600: 1280x720",
                                                                  "[  12.345] watchdog: the game has shown no new frame for 10 s"},
                      "its last lines");
                check(without_time("[  12.345] a") == "a" && without_time("[x] a") == "[x] a" && without_time("a") == "a", "a line without its time");
                keep_stop_log(cut, dir / "crash.log", true);
                check(stop_in_log(dir / "crash.log") == "the disc's gone", "a stop's log isn't given up for one without a word");
                keep_stop_log(cut, dir / "other.log");
                check(!std::filesystem::exists(dir / "other.log"), "not kept where it isn't asked for (a phone's)");
                keep_stop_log(cut, dir / "other.log", true);
                check(log_end(dir / "other.log") == LogEnd::cut, "kept where there is no other");
                check(stop_was_shown(log("shown.log", "stopped: x\n  (said on the screen)\n")) && !stop_was_shown(dir / "a.log"), "whether a stop was shown");
            }
        }
        {
            // What a report says of the run: hours in, a clock and counts as large as they come, and only a line's room of each.
            stop_state::Reads reads;
            for (uint64_t i = 0; i < 100; ++i) reads.add("RR7.DAT", i * 0x10000, 0x10000);  // (read on: one place)
            reads.add("intro.pam", 5, 7);
            char places[480];
            reads.write(places, sizeof places);
            check(std::string(places) == "intro.pa 5+7, RR7.DAT 0+640000", "what was read last, the newest first");
            for (uint64_t i = 0; i < 100; ++i) reads.add("RR7.DAT", UINT64_MAX - i * 1000, 1);
            reads.write(places, sizeof places);
            check(std::string(places).starts_with("RR7.DAT ") && std::ranges::count(std::string(places), '+') == 8, "eight places");
            char small[10];
            reads.write(small, sizeof small);
            check(std::strlen(small) < sizeof small, "within its room");
            stop_state::Line line;
            line.set(std::string(398, 'x') + "\xc3\xa9");
            check(std::string(line.text.data()) == std::string(398, 'x'), "cut at a whole letter");
            stop_state::started = std::chrono::steady_clock::now() - std::chrono::hours(100);
            stop_state::flips = 6000000000ull, stop_state::last_flip_ms = stop_state::now_ms();
            stop_state::memory_now(200u << 20, 213u << 20), stop_state::memory_now(100u << 20, 213u << 20);
            std::vector<std::string> said;
            stop_state::report([&](const char* what) { said.emplace_back(what); });
            check(said.size() == 2 && said[0].starts_with("after 100:00:00, at flip 6000000000 (0.0 s") && said[1] == "the game's memory: 100 of 213 MB given (200 at most), 0 requests refused",
                  "a report's lines of the run");
        }
        std::vector<std::string> errors;
        const Settings going = parse_settings_keeping_going(broken, errors);
        check(errors.size() == 5 && settings_text(going) == settings_text(kept), "reading on past mistakes gives the same, with each mistake said");
        // A value that doesn't read, put right on the line below it: the second is taken (it was "set twice").
        const Settings fixed = parse_settings_keeping_going("[sound]\nvolume = loud\nvolume = 50\n[controls]\ncross = pad:Nope\ncross = pad:A\n", errors);
        check(errors.size() == 2 && fixed.volume == 50 && fixed.controls[kCtlCross].size() == 1, "a line put right after one that didn't read is taken");
        check(refused("[controls]\nstick_deadzone = 10\nstick_deadzone = 20\n", "line 3:"), "the dead zone set twice, as every other setting");
        // A misspelt section: its error counts the settings under it that went back to the default.
        parse_settings_keeping_going("[dispaly]\nfullscreen = true\nsmooth = false\n[sound]\nvolume = 40\n", errors);
        check(errors.size() == 1 && errors[0].find("the 2 settings under it") != std::string::npos, "a section that isn't one says how many settings it lost");
        std::string invalid_header = "[sound]\n  [broken";
        invalid_header.push_back('\0');
        invalid_header += "]\nvolume = 13\n[display]\nlook = crt\n";
        const Settings recovered = parse_settings_keeping_going(invalid_header, errors);
        check(errors.size() == 1 && recovered.volume == d.volume && recovered.look == host::Look::crt,
              "an indented invalid section cannot change the preceding section's values");
        const Settings bad_quote = parse_settings_keeping_going(
            "[sound]\n  [broken] = \"unterminated\nvolume = 13\n[display]\nlook = crt\n", errors);
        check(errors.size() == 1 && bad_quote.volume == d.volume && bad_quote.look == host::Look::crt &&
                  errors.front().find("the 1 setting under it") != std::string::npos,
              "an indented section with an unfinished quote cannot put its settings in the previous section");
        const Settings zone = parse_settings_keeping_going("[console]\ntime_zone = -2147483648\ntime_zone = -720\n", errors);
        check(errors.size() == 1 && zone.time_zone == -720, "a huge negative offset is refused before applying its sign");
        { std::ofstream(dir / "ridgeracer7.ini", std::ios::binary) << '#' << std::string(4096, 'x') << "\n[sound]\nvolume = 53\n"; }
        check(load_settings(dir).volume == 53, "a settings file retains its final partial block");
        std::filesystem::remove_all(dir);
    }

    // ---- The pause ----
    {
        check(!pause_requested() && !hold_while_paused(HoldPoint::flip), "no pause: a hold point goes straight on");
        const auto took = [](std::chrono::milliseconds most) {
            const auto from = std::chrono::steady_clock::now();
            wait_for_flip(most);
            return std::chrono::steady_clock::now() - from;
        };
        check(took(std::chrono::seconds(5)) < std::chrono::seconds(4), "the window's wait: at once for a flip that came before it");
        check(took(std::chrono::milliseconds(3)) >= std::chrono::milliseconds(3), "and the whole time when none comes");
        std::thread one_flip([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            hold_while_paused(HoldPoint::flip);
        });
        check(took(std::chrono::seconds(5)) < std::chrono::seconds(4), "and no longer than until one comes");
        one_flip.join();
        request_pause(true);
        std::atomic<bool> through{false}, waited{false};
        std::thread flip([&] {
            waited = hold_while_paused(HoldPoint::flip);
            through = true;
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!held_at(HoldPoint::flip) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(held_at(HoldPoint::flip) && frames_held() && !held_at(HoldPoint::sound), "the flip is held, and only it");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        check(!through, "held while the pause lasts");
        request_pause(false);
        flip.join();
        check(through && waited && !frames_held(), "let go when it ends, saying it waited");

        // Held for a while only (the sound's thread, which closes its device in a long pause).
        check(!held_for(HoldPoint::sound, std::chrono::seconds(5)) && !held_at(HoldPoint::sound), "no pause: not held");
        request_pause(true);
        check(held_for(HoldPoint::sound, std::chrono::milliseconds(5)) && held_at(HoldPoint::sound), "the pause goes on after the time: still held");
        wake_held(HoldPoint::sound);
        const auto from = std::chrono::steady_clock::now();
        check(held_for(HoldPoint::sound, std::chrono::seconds(20)) && std::chrono::steady_clock::now() - from < std::chrono::seconds(10),
              "woken, also before it came to wait");
        request_pause(false);
        check(!held_for(HoldPoint::sound, std::chrono::seconds(5)) && !held_at(HoldPoint::sound), "the pause over: let go");
    }

    // Two who ask for the pause: it lasts until neither does.
    {
        request_pause(true, PauseFor::unfocused);
        request_pause(true);
        request_pause(false);
        check(pause_requested(), "the menu closed while the window hasn't the focus: still paused");
        request_pause(false, PauseFor::unfocused);
        check(!pause_requested(), "and on with it back");
    }

    // The window's place, the pauses, the new pad buttons: read back as written, refused when wrong.
    {
        Settings s = default_settings();
        check(s.window_x == kWindowCentered && !s.window_maximized && !s.pause_unfocused && !s.pause_on_disconnect && s.pause_asleep,
              "the defaults: the middle of the display, no pause of its own but after sleep");
        s.window_x = -1200, s.window_y = 40, s.window_maximized = true, s.pause_unfocused = true, s.pause_asleep = false, s.pause_on_disconnect = true;
        s.controls[kCtlR1] = {Binding{Binding::kPad, host::kPadP1, {}}, Binding{Binding::kPad, host::kPadMisc, {}}, Binding{Binding::kPad, host::kPadTouchpad, {}}};
        Settings again;
        std::string why;
        check(parse_settings(settings_text(s), again, why) && again.window_x == -1200 && again.window_y == 40 && again.window_maximized &&
                  again.pause_unfocused && !again.pause_asleep && again.pause_on_disconnect && again.controls[kCtlR1] == s.controls[kCtlR1],
              "they read back as written");
        check(parse_settings("[display]\nwindow_x = center\n", again, why) && again.window_x == kWindowCentered, "center");
        for (const char* wrong : {"window_x = 40000", "window_y = -", "window_x = left", "window_maximized = 2", "pause_asleep = maybe"})
            check(!parse_settings(std::string("[display]\n") + wrong + "\n", again, why), wrong);
        const std::vector<std::string> differ = settings_changed(s);
        const auto said = [&](const char* line) { return std::find(differ.begin(), differ.end(), line) != differ.end(); };
        s.nickname = "Somebody", s.sound_device = "Somebody's headset";
        check(said("pause_unfocused = true") && said("r1 = pad:P1, pad:Misc, pad:Touchpad") && !said("window_x = -1200") &&
                  settings_changed(s).size() == differ.size() && settings_changed(default_settings()).empty(),
              "the changed settings, without the player's own names or the window's place");
    }

    // A steering wheel's pedals press the buttons that drive in the game's configuration, with their pressure.
    {
        std::vector<std::string> unknown;
        const ControlTable table = control_table(default_settings(), [](const std::string&) { return -1; }, unknown);
        HostInput in;
        in.gas = 0.5f, in.brake = 1.0f;
        const auto pressure = [&](int config, size_t which) { in.game_config = config; return compose(table, in).pressure[which]; };
        // (Pressures: cross 6, circle 5, square 7, L2 10, R2 11.)
        check(pressure(0, 6) == 128 && pressure(0, 7) == 255 && pressure(0, 11) == 0, "A, or not known: cross and square");
        check(pressure(2, 6) == 128 && pressure(2, 5) == 255 && pressure(2, 7) == 0, "B: cross and circle");
        check(pressure(3, 5) == 128 && pressure(3, 6) == 255, "C: circle and cross");
        check(pressure(5, 11) == 128 && pressure(5, 10) == 255 && pressure(5, 6) == 0, "E: R2 and L2");
        in.gas = 0.02f, in.brake = 0;
        check(compose(table, in) == PadState{}, "a pedal at rest that isn't quite at zero presses nothing");
        in.gas = 0.5f, in.buttons = host::kPadA;
        check(pressure(1, 6) == 255, "the button itself pressed too: all the way");
        // As the game's own wheel driver reads it: the pedals as pedals, the wheel finer than the pad's 256 steps.
        in = {};
        in.game_config = 1, in.left_x = 0.1234f;
        PadState pad = compose(table, in);
        in.gas = 0.5f;
        WheelState wheel = compose_wheel(pad, in);
        check(wheel.steer == 0.1234f && wheel.gas == 0.5f && wheel.brake == 0 && !wheel.digital2, "a wheel and its pedal");
        in.buttons = host::kPadA | host::kPadB;
        pad = compose(table, in);
        pad.left_x = 0;  // (a key steering all the way)
        wheel = compose_wheel(pad, in);
        check(wheel.steer <= -1 && wheel.gas == 1 && wheel.digital2 == pad.digital2, "a button accelerates and a key steers beside it");
        in.left_x = in.gas = std::nanf("");
        wheel = compose_wheel(PadState{}, in);
        check(wheel.steer == 0 && wheel.gas == 0, "an axis that isn't a number");
    }

    // Saving: nothing written when the file says it already, another program's change kept beside it, a first start known.
    {
        const auto dir = std::filesystem::temp_directory_path() / ("rr7_settings_save_test_" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(dir);
        const auto file = settings_file(dir);
        const auto read = [](const std::filesystem::path& path) {
            std::ifstream f(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), {});
        };
        Settings s = load_settings(dir);
        check(s.first_start, "no settings file: a first start");
        check(!load_settings(dir).first_start, "with one: not");
        const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(2);
        std::filesystem::last_write_time(file, old);
        const auto stamp = std::filesystem::last_write_time(file);
        check(save_settings(dir, s) && std::filesystem::last_write_time(file) == stamp, "the same settings aren't written again");
        s.render_resolution = 3;
        check(save_settings(dir, s) && !std::filesystem::exists(dir / "ridgeracer7.ini.edited"), "a change is, with nothing kept aside");
        { std::ofstream(file, std::ios::binary) << "[sound]\nvolume = 12\n"; }
        s.volume = 50;
        check(save_settings(dir, s) && read(dir / "ridgeracer7.ini.edited") == "[sound]\nvolume = 12\n" && read(file) == settings_text(s),
              "a file edited meanwhile is kept as .edited");
        check(!lower_render_resolution(dir).empty() && load_settings(dir).render_resolution == 2 && !lower_render_resolution(dir).empty() &&
                  lower_render_resolution(dir).empty() && load_settings(dir).render_resolution == 1 && load_settings(dir).volume == 50,
              "too little graphics memory: one step down each time, to 1x");
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }

    // How to drive (the Controls page and the start hint): the game's own controller configuration (its Options,
    // Controller: A to E), the keys bound now to the buttons it drives with, a rebinding followed. A new save is A:
    // cross accelerates, square brakes, R2 is nitrous (read off the game's screen; R2 held only revved on the grid).
    {
        Settings s = default_settings();
        const std::string help = driving_help(s, 0), hint = start_hint(s, 0);
        check(hint.find("Accelerate: Cross (key Z), brake: Square (key A)") != std::string::npos && hint.find("F1 or Esc") != std::string::npos &&
                  hint.find("new save's configuration A") != std::string::npos && hint.find("Options, Controller") != std::string::npos,
              "not known yet: the start hint names a new save's A, and the game's options");
        check(help.find("configuration A (a new save's") != std::string::npos && help.find("Accelerate: Cross (Z; Pad A)") != std::string::npos &&
                  help.find("Brake: Square (A; Pad X)") != std::string::npos && help.find("D and E accelerate with R2") != std::string::npos &&
                  help.find("Nitrous: R2 (2; Pad RT)") != std::string::npos && help.find("keys J and L") != std::string::npos,
              "not known yet: the driving help names A's buttons, their keys and pad buttons, and D and E");
        check(start_hint(s, 1).find("Accelerate: Cross (key Z), brake: Square (key A) (the game's controller configuration A)") != std::string::npos &&
                  driving_help(s, 1).find("(this save's;") != std::string::npos,
              "A from the save: said as the save's");
        check(start_hint(s, 2).find("Accelerate: Cross (key Z), brake: Circle (key X)") != std::string::npos &&
                  start_hint(s, 3).find("Accelerate: Circle (key X), brake: Cross (key Z)") != std::string::npos &&
                  start_hint(s, 5).find("Accelerate: R2 (key 2), brake: L2 (key 1) (the game's controller configuration E)") != std::string::npos,
              "B, C and E");
        const std::string help_d = driving_help(s, 4);
        check(start_hint(s, 4).find("Accelerate: R2 (key 2), brake: L2 (key 1) (the game's controller configuration D)") != std::string::npos &&
                  help_d.find("Accelerate: R2 (2; Pad RT)") != std::string::npos && help_d.find("Brake: L2 (1; Pad LT) (a controller's triggers part way") != std::string::npos &&
                  help_d.find("Shift up: Square (A; Pad X), down: Cross (Z; Pad A)") != std::string::npos,
              "D: R2 and L2 with their pressure, the shifts on square and cross");
        check(start_hint(s, 9) == start_hint(s, 0), "a configuration out of range is taken as not known");
        s.controls[kCtlCross] = {Binding{Binding::kKey, 0, "Space"}, Binding{Binding::kKey, 0, "Up"}};
        s.controls[kCtlSquare].clear();
        check(driving_help(s, 1).find("Accelerate: Cross (Space / Up).") != std::string::npos &&
                  start_hint(s, 1).find("brake: Square (no key)") != std::string::npos,
              "a rebinding is followed, and a button with no key says so");
        s.enter_button = "circle";
        check(driving_help(s, 1).find("Menus: Circle (X) to confirm, Cross (Space / Up) to go back.") != std::string::npos,
              "the menus' confirming button follows the console's setting");
    }
    // Keys shown by the player's layout (the menu asks SDL): an AZERTY keyboard's key at Z's place is W. The file keeps
    // the place's name; a key the layout has no name for shows that.
    {
        const Settings s = default_settings();
        const KeyLabel azerty = [](const std::string& name) -> std::string {
            if (name == "Z") return "W";
            if (name == "A") return "Q";
            if (name == "Q") return "A";
            if (name == "1") return "";
            return name;
        };
        check(binding_label(Binding{Binding::kKey, 0, "Z"}, azerty) == "W" && binding_label(Binding{Binding::kKey, 0, "Z"}) == "Z" &&
                  binding_label(Binding{Binding::kKey, 0, "1"}, azerty) == "1" && binding_text(Binding{Binding::kKey, 0, "Z"}) == "key:Z",
              "a key's label is the layout's name, the file's name without one; the file keeps the place's");
        check(start_hint(s, 1, azerty).find("Accelerate: Cross (key W), brake: Square (key Q)") != std::string::npos &&
                  driving_help(s, 1, azerty).find("Accelerate: Cross (W; Pad A)") != std::string::npos &&
                  driving_help(s, 4, azerty).find("Brake: L2 (1; Pad LT)") != std::string::npos,
              "the start hint and driving help name the layout's keys");
        check(settings_text(s).find("key:Z") != std::string::npos, "the file still writes the place's name");
    }

    if (failures) return 1;
    std::puts("settings_test: all passed");
    return 0;
}
