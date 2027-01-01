// The settings menu over the game, as the other Qilin recomps have it: F1 or
// Escape (a controller: Back and Start together, which alone are SELECT and
// START) open and close it. It has Controls, Display and Game pages, and
// Close and Quit top right; while it's open the game is paused (pause.hpp),
// and closing it saves the settings (settings.hpp). A hint says how to open
// it for the first seconds of a run. F3 shows the frame times.
//
// Controls are set by pressing them: Add on a DualShock 3 control's row, then
// the key, the pad's button or a click. The picture's settings show at once
// (Look at the picture hides the menu until any key or button); the graphics
// device and the console's settings wait for the next start.
//
// Dear ImGui (MIT) with its SDL3 backend for input and its Vulkan backend
// drawing over the picture (display.hpp's overlay, inside the window's
// presentation, which the main loop calls holding the GPU's queue).
// Everything here runs on the main thread, but the files it writes (the settings, F9's capture): those are written by
// qilin::host::file_worker()'s thread, and what it says of them comes back through a mailbox. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "qilin/host/capture.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/menu_shortcut.hpp"
#include "banner.hpp"
#include "machine.hpp"
#include "save_screens.hpp"
#include "save_files.hpp"
#include "save_zip.hpp"
#include "settings.hpp"
#include "menu_touch.hpp"
#include "touch_controls.hpp"

// A phone or tablet: the menu without what only a computer has (a window, screens to choose, F keys).
// Defined by hand too, to draw that menu in a test (menu_layout_test.cpp).
#if (defined(QILIN_IOS) || defined(__ANDROID__)) && !defined(QILIN_MENU_HANDHELD)
#define QILIN_MENU_HANDHELD 1
#endif

struct ImDrawList;
struct ImFont;
union SDL_Event;
enum ImGuiKey : int;

namespace rr7 {

class MenuPads;  // (menu_pads.hpp: not here, as it has ImGui with it)

// The settings written on the file worker's thread (qilin/host/file_worker.hpp), not the caller's: the main loop polls
// the window and presents, and the write's sync stopped the picture each time F3, F11, the window's size or closing the
// menu saved. Asked again before it began, only the newest is written. `failed` is given the file's name, on the worker.
void save_settings_later(const std::filesystem::path& folder, const Settings& s, std::function<void(const std::string& where)> failed = {});

class Menu {
public:
    // Without a window there is no menu (ok() is false); the game runs as before.
    // `queue`: the lock the GPU's queue is used under (main.cpp's).
    Menu(qilin::host::Display& display, Settings& settings, std::filesystem::path folder, std::mutex& queue);
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    bool ok() const { return ok_; }
    // Open and showing: the game is paused under it, and is given no input.
    bool is_open() const { return open_; }
    // The window closed with the menu open: its changes saved, as its own Close saves them.
    void save_if_open() { if (open_) save(); }
    // Once per pass of the main loop, after the display's poll: opens once
    // the game's frames have stopped, builds the menu's (or the hint's, or
    // the frame times') drawing.
    void tick();
    // The graphics device lost, and there again: before Display::graphics_gone, and after its graphics_back. An open menu
    // stays open.
    void graphics_gone();
    void graphics_back();
    bool quit_requested() const { return quit_; }
    // The menu opened by the program, pausing the game, with `why` beside it (a controller unplugged, the computer slept). Open already: `why` alone.
    void pause_for(const std::string& why);
    // The game's Delete Data: the menu opens at the screen for it (savedata.cpp's delete_screen), and closes as the player goes
    // back. Each pass of the main loop.
    void look_for_screens();
    void look_for_deletion();
    // Text shown in the window's corner for a while (what the settings file had wrong, at the start).
    void two_play_begin();  // the split screen's two: whose controller is whose
    void notify(const std::string& text, uint64_t ms = 20000);
    void unsay(const std::string& text);  // (that notice alone)
    // Why the game stands still, beside that until the next call; "": it goes on.
    void pause_note(const std::string& why);
    // The game is drawn more carefully than usual after its graphics driver stopped (graphics_care.hpp): the Display page says so,
    // with a button that calls `undo`. Empty: it isn't.
    void drawn_carefully(std::function<void()> undo) { draw_as_usual_ = std::move(undo); }
    // Why the picture isn't as wide as the settings ask (the Display page says it); "": it is.
    void width_refused(const std::string& why) { width_refused_ = why; }
    // FSR 3 rests (settings.hpp's fsr3_rests): said beside it, and the picture is smoothed by SMAA.
    void fsr3_resting(bool rests) { fsr3_resting_ = rests; }
    // Whether the race can be as wide as this screen, an ultrawide one: the menu asks once, and changes nothing by itself.
    void width_on_offer(bool can) { width_on_offer_ = can; }
    // Whether the controls changed since the last call (the main loop's table of them is rebuilt).
    bool take_controls_changed();
    // What the fingers on the controls drawn on the screen press (main.cpp adds it to the controller's).
    TouchState touch_state() const { return open_ || opening_ ? TouchState{} : touch_.state(); }
    // F9's capture for a report (captures/capture-<date>-<time>.tar in the data folder: the next frames as PNG, the log,
    // the settings and what the program knows of the machine). `source` gives the game's last picture (RGBA8, its size)
    // or false when there is none yet; the main loop calls frame_shown() after each new one is shown.
    void set_frame_source(std::function<bool(std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height)> source) { frame_source_ = std::move(source); }
    void frame_shown(uint64_t flips);  // `flips`: the game's so far, without the pictures made between them
    // As F9 does (RR7_CAPTURE, a development aid, asks so at a flip).
    void request_capture();

private:
    friend struct MenuLayoutTest;
    bool handle(const void* sdl_event);
    void toggle();
    void close();
    void save();
    void follow_scale();
    void draw_menu();
    void draw_deletion();
    void controls_page();
    void display_page();
    void game_page();
    void draw_hint();
    void draw_banner();
    void save_recovery();
    void list_zips();
    void take_zips();
    void screenshot();
    std::string details();
    void copy_details();
    bool key_bound(const char* name) const;
    // Escape, Android's Back and a controller's Start with a list, a question, a field or a slider in use, or the controls
    // being moved: they close that, not the menu. True: done.
    bool close_what_is_on_top();
    ImGuiKey back_button() const;         // the controller's that goes back: B (Circle), or Cross on a console set so
    bool answered_no(const char* label);  // a question's first answer, the one that loses nothing, by every way back too
    std::string close_label() const;
    uint32_t game_pad_buttons(uint32_t controller, uint32_t buttons);
    bool take_capture_frame();
    void finish_capture();
    void draw_frame_times();
    void bind(const Binding& b);
    // Fingers: the controller drawn on the screen (touch_controls.hpp), and the menu itself (menu_touch.hpp).
    bool finger(const SDL_Event& e);
    bool controller_connected() const;
    bool controller_in_use() const;
    void menu_controllers();
    std::unique_ptr<MenuPads> menu_pads_;
    void pedals();
    const char* pedal_note_ = nullptr;
    void place_touch();         // the layout for the window as it is now
    bool update_touch();        // once a picture: whether any of it shows
    void menu_finger_input();   // the menu's finger to ImGui, before its frame
    void menu_finger_scroll();  // and what it scrolls, in it
    void draw_touch(ImDrawList* to, const TouchLayout& l, bool whole) const;
    void touch_settings();
    bool small_button(const char* label) const;  // a table's; larger where a finger works the menu

    qilin::host::Display& display_;
    Settings& s_;
    std::filesystem::path folder_;
    std::mutex& queue_;
    bool ok_ = false, opening_ = false, open_ = false, quit_ = false, close_asked_ = false;
    bool start_drawing();  // ImGui's Vulkan side, and the overlay
    bool sdl_backend_ = false, vulkan_backend_ = false;
    float scaled_dpi_ = 0.0f;  // what the style is scaled for: the display's scale, and the settings' menu_scale
    unsigned scaled_for_ = 0;
    unsigned zoom(unsigned set) const;  // the menu's size, percent, with this in the settings
    VkFormat overlay_format_ = VK_FORMAT_UNDEFINED;
    bool hint_ = false, drawn_ = false, peek_ = false, controls_changed_ = false;
    uint64_t hint_until_ = 0;  // SDL ticks (ms)
    // F9: pending frames, captured PNGs, the last capture activity and the result banner.
    std::function<bool(std::vector<uint8_t>&, uint32_t&, uint32_t&)> frame_source_;
    unsigned frames_wanted_ = 0;
    qilin::host::CaptureFrames frames_;  // (raw, made into PNGs on the file worker's thread)
    uint64_t capture_last_frame_ms_ = 0, frames_shown_ = 0;
    // The overlay drawn last was F3's frame times alone, and for which picture.
    bool only_times_ = false;
    uint64_t times_drawn_at_ = 0;
    void overlay_use();
    bool capture_stuck_ = false;
    void opened();         // the game's frames have stopped: the menu is there
    void say_at_start();
    struct Over {
        bool hint = false, times = false;
    };
    Over over_picture(bool banner);  // which of the hint and F3's times are drawn beside what else is
    Banner banner_;
    float banner_height_ = 0;  // the notice over the open menu's foot, whose last rows scroll clear of it
    std::function<void()> draw_as_usual_;  // (drawn_carefully)
    std::string width_refused_;
    uint64_t opening_since_ = 0;
    // Setting a control by pressing it.
    int capture_ = -1;           // the row being set (a Control, or Settings::kMuteRow), or -1
    uint64_t capture_until_ = 0;
    uint32_t capture_held_ = 0;  // the pad's buttons held when it began (they don't count)
    qilin::MenuShortcut menu_shortcut_;  // Back and Start together
    std::vector<SaveCopy> save_copies_;
    SaveZips save_zips_;  // (saves brought in a zip: save_zip.hpp)
    std::optional<size_t> zip_asked_;  // the one the player is asked about
    bool zips_wanted_ = false;  // the file worker is still looking at them
    std::vector<std::string> restores_asked_;
    bool save_copies_read_ = false;
    std::string restore_note_, data_note_;
    // The screen for deleting saves: shown in place of the pages until it is answered for good.
    DeleteScreen deletion_;
    uint64_t deletion_answered_ = 0;  // its id, once the player has answered it
    bool deleting_ = false, deletion_back_ = false;
    // The list to pick a save from, and the system's own question, each in place of the pages too, until it is answered.
    PickScreen pick_;
    SystemDialog dialog_;
    uint64_t pick_answered_ = 0, dialog_answered_ = 0;
    bool picking_ = false, asking_ = false, screens_drawn_ = false;
    bool fsr3_resting_ = false;
    bool width_on_offer_ = false, offering_ = false;  // (width_on_offer)
    void look_for_offer();
    void draw_offer();
    std::string pick_name_, pick_label_;
    void look_for_pick();
    void look_for_dialog();
    void draw_pick();
    void draw_dialog();
    void begin_screen(const char* name);
    bool backed_out();       // B, newly pressed, with no question up
    void room_for_notice();  // a screen's last rows scroll clear of a notice over its foot
    void leave_pick();       // the game's list answered with nothing, where nobody can see it any more
    void not_drawn();        // the menu can't be drawn from now on
    // The console's fonts behind the menu's own, as far as `text` needs them; whether all of it can be shown then.
    bool can_show(const std::string& text);
    size_t fonts_tried_ = 0;
    bool box_asked_ = false;  // a question the fonts can't show is the computer's message box's
    std::string delete_save_;         // the one asked about
    bool delete_games_own_ = false;
    double delete_asked_at_ = 0;      // when, on ImGui's clock
    std::string delete_label_;
    bool wait_release_ = false;  // after a pad button was taken: gamepad navigation back once it (capture_held_) is let go
    void toggle_mute();
    uint32_t mute_held_ = 0;     // the pads' buttons held at the last look for the player's mute
    void live_input();
    void second_player_settings();
    bool testing_ = false;       // its part of the page is open: drawn all the time
    bool was_testing_ = false;   // and was when the menu was last drawn: the controller is the test's, and moves nothing here
    bool test_over_ = false;     // B held for a second: ended
    uint64_t ending_ms_ = 0;     // since when B is held
    // An open menu that nobody touches is drawn four times a second.
    uint64_t active_ms_ = 0, built_ms_ = 0;
    bool resting_ = false, banner_shown_ = false, banner_changed_ = false;
    // The controls on the screen moved by a finger or the mouse, over the paused game.
    void draw_arranging();
    void move_part(float x, float y);
    TouchArea touch_area() const;
    bool arranging_ = false;
    unsigned moving_ = kTouchPartCount;  // the part held, and by which finger (0: the mouse)
    uint64_t moving_by_ = 0;
    float grab_x_ = 0, grab_y_ = 0;
    TouchArea arranging_window_;
    // F3: what holds the frame rate back, looked at once a second.
    const char* held_back();
    uint64_t looked_ms_ = 0, waited_ns_ = 0;
    const char* held_back_ = nullptr;
    struct TouchPicture {  // what the controls look like: drawn again only as it changes
        TouchLayout layout;
        TouchControls::Show show = TouchControls::Show::None;
        TouchControls::Stick stick;
        uint32_t pressed = 0;
        uint32_t pad = 0;
        float brake = 0, gas = 0;
        unsigned opacity = 0;
        bool operator==(const TouchPicture&) const = default;
    };
    TouchControls touch_;
    TouchPicture touch_drawn_;
    ImFont* touch_font_ = nullptr;  // sharp at any size
    MenuTouch menu_touch_;
    MenuTouch::Step menu_step_;
    unsigned scroll_window_ = 0;    // the ImGui window the finger scrolls (its id; 0: none yet)
#if defined(QILIN_MENU_HANDHELD)
    const bool touch_device_ = true;
#else
    const bool touch_device_ = false;
#endif
    bool touch_last_ = false;       // the player's last input was a finger's
    bool pad_last_ = false;         // ... or a controller's, and which one's
    bool pad_menu_ = false;         // the menu was opened by one: it says which buttons work it
    // The game's own rate, for F3 beside the pictures made between its own: over the last second or so.
    uint64_t rate_from_ms_ = 0, rate_from_flips_ = 0;
    double game_fps_ = 0;
    bool page_free_ = false, page_back_ = false;  // as the last picture of the page ended: LB and RB, and B, were the page's
    int page_ = 0, page_asked_ = -1;              // the page shown, and the one a button asks for (until it's there)
    // The display the window was on, until the player says that they see the new one: it goes back by itself.
    std::string display_before_;
    uint64_t display_until_ = 0;
    std::string window_was_on_;  // (not always the one the settings name: dragged to another)
    void display_back();
    bool choose_display(const std::string& to);
    std::string window_display() const;
    std::string display_name(uint32_t on, std::string name) const;  // `name` where that one isn't there
    // What waits for the next start: as the game has it, and as it was when the menu opened.
    Settings started_;
    std::string waiting_at_open_;
    std::string waiting() const;
    std::vector<std::string> sound_devices_;
    bool sound_devices_read_ = false;
    void time_zone_row();
    bool finger_menu_ = false;      // the menu was opened by one: laid out for fingers until it closes
    bool focus_next_ = false;  // focus the settings window at the next draw (each visit's first)
    bool finger_sized_ = false;     // the style is
    uint64_t touch_try_until_ = 0;  // the controls shown over the menu while their settings change
    std::string note_;           // said in the table, at the row it is of (what moved where)
    int note_row_ = -1;
    // What the file worker's jobs have to say (a failed save, where a capture went), shown by tick().
    struct Mailbox {
        std::mutex mutex;
        std::string text;
        uint64_t ms = 0;
        std::optional<SaveZips> zips;  // (list_zips)
    };
    std::shared_ptr<Mailbox> mail_ = std::make_shared<Mailbox>();
};

}  // namespace rr7
