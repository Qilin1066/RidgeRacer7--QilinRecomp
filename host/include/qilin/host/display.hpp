// The window and what's shown in it: SDL3 for the window and its events,
// Vulkan to present. Headless, it draws into an image of its own instead, for
// tests and for machines without a display.
//
// The picture is drawn into the window through a look (plain, or a CRT
// television), at a size the settings choose, and anything drawn over it
// (the settings menu) after. F11 or Alt+Enter switch borderless full screen.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "qilin/host/pad.hpp"
#include "qilin/host/pad_rules.hpp"
#include "qilin/host/player_places.hpp"
#include "qilin/host/frame_times.hpp"
#include "qilin/host/picture.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/host/wheel_effects.hpp"
#include "qilin/host/wheel_pedals.hpp"

struct SDL_Gamepad;

namespace qilin::host {

class Display {
public:
    struct Options {
        const char* title = "Ridge Racer 7";
        uint32_t width = 1280, height = 720;  // the window's, or the headless target's, size
        bool headless = false;
        bool fullscreen = false;              // borderless, at the desktop's mode
        std::string monitor;                  // the display's name; empty or missing: the main one
        static constexpr int kCentered = INT32_MIN;
        int x = kCentered, y = kCentered;     // the window's corner on the desktop, where a display still shows it; else centred
        bool maximized = false;
        bool remembered = false;              // the size is the one the player left: kept, if the display has room for it at all
        bool stick_as_dpad = true;            // the left stick also presses the D-pad's bits past half way
        bool gyro = false;                    // read the pads' gyroscopes (gyro(), below): this game has no use for them
        Picture picture;
    };
    explicit Display(const Options& options);
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    // The graphics device lost (vulkan.hpp): graphics_gone lets go of all that is on it, the window staying as it is (its
    // title says what it waits for, and poll goes on answering it); graphics_back makes it all again, on the device there is
    // now, or says why there is none yet. Nothing is presented between the two. gpu() stays the same object. The overlay is
    // the caller's to take off before and put back after.
    void graphics_gone();
    bool graphics_back(std::string& why);

    // Handle the window's events. False once the player has closed it.
    bool poll();
    // iPadOS and iOS: the app isn't in front (the system's "will enter the background" until "did enter the
    // foreground", as of the last poll). Nothing is presented meanwhile (the system allows no GPU work there): the
    // caller should stop its own drawing too. Always false elsewhere.
    bool in_background() const;
    // iPadOS and Android said since the last call that memory runs out: what can be made again is to be given back, or the
    // system ends the app.
    bool take_low_memory();
    // Android: the window has another surface to draw on (GameActivity's surfaceCreated; any thread). The app coming back in
    // front doesn't always say so: SDL drops a pause and a resume that both wait when the game next looks (a quick switch to
    // another app and back), and the game went on with the surface that was gone.
    static void window_has_new_surface();
    // Run as the app leaves the front, or the system ends it, before the system may stop it (which it does without another
    // word): what is only in memory is written there. Inside poll().
    void set_background_step(std::function<void()> step);
    // The pads' buttons and the mouse's left button held now (PadButton bits),
    // as of the last poll. Every controller connected is read, as one (the
    // sticks and triggers are whichever is pushed furthest). Nothing is held
    // while another window has the keyboard's focus.
    uint32_t buttons() const;
    // What one player's controllers do, as of the last poll, where the game takes two (player_places.hpp): each as the
    // functions here give it of all the controllers together. The mouse's button and the keys are player one's or nobody's:
    // they aren't in it.
    struct PadsHeld {
        uint32_t buttons = 0;
        float left_x = 0, left_y = 0, right_x = 0, right_y = 0;
        float left_trigger = 0, right_trigger = 0, gas = 0, brake = 0;
    };
    PadsHeld player_pads(int player) const;
    // Who the second player is; whether a controller of theirs is connected; whether player one's own is unplugged; whose the controller `id` (SDL's) is (1, 2, or
    // 0: neither's while two play); and the players' order forgotten, to be made anew by the next buttons pressed.
    void set_second_player(SecondPlayer who);
    bool second_player_there() const;
    bool first_player_away() const;
    int player_of(uint32_t id) const;
    void reset_player_order();
    // Physical mouse input also remains available to the settings controls.
    uint32_t buttons_for_menu() const;
    // A key by its SDL name ("X", "Space", "Left Shift"): a code for key_down,
    // or -1 if there's no such key. Whether it's held, as of the last poll
    // (never, headless).
    int key_code(const char* name) const;
    bool key_down(int code) const;
    class KeyboardState {
    public:
        // 0: it isn't. Else a number that is higher the later it was pressed: of two keys for opposite directions, the one
        // pressed last counts.
        uint32_t down(int code) const {
            if (code <= 0 || static_cast<std::size_t>(code) >= tapped_.size()) return 0;
            const auto i = static_cast<std::size_t>(code);
            if (!tapped_[i] && !(i < held_.size() && held_[i] && !consumed_[i])) return 0;
            return i < order_.size() && order_[i] ? order_[i] : 1;
        }

    private:
        friend class Display;
        std::span<const bool> tapped_, consumed_, held_;
        std::span<const uint32_t> order_;
    };
    // A view for several key lookups on the window thread, valid until the next poll.
    KeyboardState keyboard_state() const;
    // The sticks, -1 to 1 each way (y up), dead zone removed.
    void right_stick(float& x, float& y) const;
    void left_stick(float& x, float& y) const;
    // The triggers, 0 (let go) to 1 (pulled all the way), as of the last poll.
    void triggers(float& left, float& right) const;
    // A steering wheel's pedals, 0 (let go) to 1 (down), as of the last poll: apart from the triggers, and from the
    // pads' LT and RT, so that the game's own accelerator and brake can be given them whichever buttons those are.
    void pedals(float& gas, float& brake) const;
    bool has_wheel() const;
    // A short steering-force test on the chosen wheel, or an explanation if the driver could not play it.
    // Its forces turned the other way round if the wheel's driver has left and right that way.
    std::string test_wheel_force(uint32_t id, bool reverse = false);
    void stop_wheel_force_test();
    // A game's own forces on the wheel (wheel_effects.hpp). use_wheel_forces: whether a wheel that can play them is
    // connected, opened for it when wanted and given back when not. play_wheel_forces: these from now on, strength 0 to 1;
    // stopped while the window hasn't the focus. All on the window's thread, once a poll.
    bool use_wheel_forces(bool wanted);
    void play_wheel_forces(const WheelForces& forces, float strength, bool reverse);
    // The controllers connected now.
    unsigned pad_count() const;
    // What has happened to them that the player should be told, since the last call (pad_rules.hpp).
    std::vector<PadNews> take_pad_news();
    // The controller used last (SDL's id; 0: none that is still there), and whether any was used this lately: some phones
    // list one that isn't there.
    uint32_t last_pad() const;
    bool pads_used_within(uint64_t ms) const;
    bool keyboard_used_within(uint64_t ms) const;  // a key pressed in the window
    // Those that may move about a menu: a wheel, which rests where it was left, isn't one.
    std::vector<SDL_Gamepad*> menu_pads() const;
    // All that are open, for a page that tests them, as of the last poll; the player's own pedals too, where no wheel has them.
    std::vector<PadShown> pads_shown() const;
    // Every axis of the wheels, and of what the player's pedals are on or may be while they set them.
    std::vector<AxesShown> axes_shown() const;
    // What is plugged in and can't be played with, a sentence each: not opened yet, or its buttons aren't known. Asked for at
    // each picture that shows it: those not opened are tried again meanwhile.
    std::vector<std::string> unusable_pads() const;
    bool has_joystick() const;  // one that is no controller, which may be pedals, or a wheel
    // A wheel's pedals as the player set them (wheel_pedals.hpp's text; empty: found by themselves), and how much of its turn
    // is full lock, in percent.
    void set_wheel(const std::string& pedals, unsigned turn);
    // The player shows which pedal is which: on, then the step they are at after each poll, and at the last the text to keep.
    void learn_pedals(bool on);
    PedalStep pedal_step() const;
    std::string learnt_pedals() const;
    // Linux: controllers the kernel lists that this account may not read and that reach the game no other way, by name (asked
    // again every three seconds). Always empty elsewhere.
    const std::vector<std::string>& refused_pads();
    // If the mouse moved over the window since the last poll: where, over the
    // picture last presented, -1 to 1 each way (y up; beyond 1 off the picture).
    bool mouse_moved(float& x, float& y) const;
    // The pad's gyroscope, as of the last poll: radians a second about its
    // own axes (x to its right, y up, z towards the player; anticlockwise
    // looking down an axis is positive), as SDL gives them. False (and 0s)
    // without a pad that has one (the first that has, of several).
    bool gyro(float& x, float& y, float& z) const;
    bool has_gyro() const;
    // How far the mouse moved over the window during the last poll (window
    // pixels, y down), and whether its right button is held.
    void mouse_delta(float& dx, float& dy) const;
    bool mouse_right() const;
    // The pointer hidden and held in the window, its movement still
    // reported (for games that steer with the mouse), or let go.
    void capture_mouse(bool on);
    // Rumble on every pad, on or off. While it is on, call it again at each
    // poll: it is asked of the pad a quarter of a second at a time, so that a
    // program that stops stops the rumble. Off while another window has the
    // focus.
    void rumble(bool on);
    // Show a frame of RGBA8 pixels, at `aspect` (displayed width / height);
    // `lines`: the console picture's height in its own pixels (whole
    // multiples and the CRT's raster go by it). Black around it.
    void present(uint32_t width, uint32_t height, const uint8_t* rgba, float aspect, uint32_t lines);
    // Show a sampled colour image with its rendering already submitted to this display's queue.
    // The caller keeps its image, pixels and layout available through present_again. Call again with new_picture
    // false to redraw from a refreshed external image without counting it as another game frame.
    void present_image(VkImage image, VkImageView view, uint32_t width, uint32_t height, float aspect, uint32_t lines,
                       VkImageLayout source_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bool new_picture = true);
    // Two pictures: the television's, placed as above, and a second (the
    // one) in the window's bottom-right corner over it, at the size
    // set_inset gives (not drawn while that is 0). Uploaded, or drawn on this
    // display's GPU (as present_image's).
    struct Frame {
        uint32_t width = 0, height = 0;
        const uint8_t* rgba = nullptr;
        float aspect = 16.0f / 9.0f;
        uint32_t lines = 0;
    };
    void present_pair(const Frame& main, const Frame& second);
    struct Drawn {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
        float aspect = 16.0f / 9.0f;
        uint32_t lines = 0;
    };
    void present_images(const Drawn& main, const Drawn& second);
    // The second picture's width, as a fraction of the window's (clamped to
    // 0.05-0.5; 0: not shown), from the next present.
    void set_inset(float fraction);
    // Where the mouse is, as of the last poll, 0 to 1 across and down: on
    // the second picture as last drawn, or on the main one where the second
    // isn't over it. False when it isn't on that picture.
    bool mouse_on_inset(float& u, float& v) const;
    bool mouse_on_picture(float& u, float& v) const;
    // Whether FSR 1 can be had here (its passes are compute shaders: post.hpp).
    bool fsr_available() const;
    // Whether the window has the keyboard's focus (headless: always).
    bool focused() const;
    // The mouse cursor hidden after three idle seconds over this window, or captured; the mouse brings it back.
    bool cursor_hidden() const;
    // The sticks' dead zone, as a percentage of their travel from the centre (analog.hpp: round, not per axis).
    void set_stick_deadzone(unsigned percent);
    // Show the last picture again: between a slow game's pictures, or for a
    // menu over a paused game. Not a new picture, so not counted in
    // frame_times() (the next new one counts the time since the last).
    void present_again();
    // The time until the next new picture isn't a frame time (a pause).
    void pause_frame_times();
    // The frame times so far forgotten: what comes is drawn or shown another way (a setting changed).
    void forget_frame_times();
    // Nobody can see the window: minimised, or, where the window system says so, wholly covered. And minimised alone.
    bool out_of_sight() const;
    bool minimized() const;
    // The intervals between new pictures presented (present and
    // present_image), over the last 20 s (frame_times.hpp).
    const FrameTimes& frame_times() const;
    // Fullscreen's mode, when it isn't the desktop's (or why it couldn't be
    // even): for the log. Empty otherwise.
    const std::string& mode_note() const;
    // The refresh rate of the screen the window is on, in Hz (0 headless, or not known).
    double refresh_hz() const;
    // Since the last call: frames presented and the time spent waiting to
    // present them (for the previous one to reach the screen, and for a
    // swapchain image): with vsync, mostly the wait for the display.
    struct PresentStats {
        uint32_t presents = 0;
        double wait_ms = 0;  // in all
    };
    PresentStats take_present_stats();
    // The driver's cache for the window's own pipelines (the looks', SMAA's, FSR's, and the menu's, which asks for it): kept on
    // disk by whoever has it. Null, or not set: none. graphics_gone() forgets it: to be set again after graphics_back().
    void set_pipeline_cache(VkPipelineCache cache);
    VkPipelineCache pipeline_cache() const;
    // The lock every use of the GPU's queue takes, when other threads use it
    // too (a renderer submitting its own work): from then on the display
    // takes it only while it uses the queue (recording, submitting and
    // presenting a picture; waiting for the device to be idle), never while
    // it waits for the screen (the last present to be shown, a swapchain
    // image, its own fence), so that the others' submissions don't wait for
    // the screen's refresh. Without one, the caller locks as it sees fit.
    void set_queue_lock(std::mutex* lock);
    // That lock taken by the window's thread, and given back, from outside a picture (the game parked in the background).
    void hold_queue(bool on);
    Gpu& gpu();
    // Headless: the last frame presented, as RGBA8 at the target's size. Opaque black before the first frame.
    std::vector<uint8_t> read_back();
    // Headless: another size from here on, as a window dragged to it (nothing is on it until the next picture is shown:
    // the last one's image may be gone by now).
    void resize_headless(uint32_t width, uint32_t height);
    const std::string& device_name() const;

    // The picture's settings, from the next present.
    void set_picture(const Picture& p);
    const Picture& picture() const;
    bool fullscreen() const;
    void set_fullscreen(bool on);
    // The window for the next start: its place and size as it is, or as it last was before it was maximised, minimised or
    // in full screen (what isn't known is left as given). False without a window.
    bool window_geometry(int& x, int& y, int& width, int& height, bool& maximized) const;
    // Whether the window went into or out of full screen since the last call
    // (F11, Alt+Enter, the window system's own way): for the settings to keep.
    bool take_fullscreen_changed();
    // The displays connected, by name, and moving the window to one (empty: the main one).
    std::vector<std::string> monitors() const;
    void move_to(const std::string& monitor);

    // For a UI drawn over the picture: the SDL window (SDL_Window*), the
    // window images' format and count. Null and 0 when headless.
    void* sdl_window() const;
    VkFormat swap_format() const;
    uint32_t swap_image_count() const;
    // Called with every SDL event (an SDL_Event*) before the display's own
    // handling; true: taken, the display ignores it.
    void set_event_hook(std::function<bool(const void* sdl_event)> hook);
    // What the game may see of a controller's buttons (its SDL id, the PadButton bits held): for a menu that keeps the
    // buttons that open it from the game.
    void set_pad_filter(std::function<uint32_t(uint32_t id, uint32_t buttons)> filter);
    // Called while the window is being moved or resized where the system holds the message pump meanwhile (Windows: poll
    // doesn't return until the mouse is let go), about every 10 ms, to keep presenting then. Never re-entered.
    void set_live_resize(std::function<void()> step);
    // Called inside each present's drawing (dynamic rendering into the window
    // image, after the picture), to draw over it.
    void set_overlay(std::function<void(VkCommandBuffer)> overlay);
    // What the overlay draws from the next present: nothing, something that changes only as new pictures come, or something
    // that moves by itself (as is taken until this is called). A picture that is in the window already is presented again
    // only for the last (at the display's refresh), and otherwise twenty times a second. `uses_queue`: it submits work of its
    // own as it draws, so the queue's lock is held while the picture is recorded, not only while it is submitted.
    enum class Overlay { none, with_pictures, always };
    void set_overlay_use(Overlay use, bool uses_queue);
    // After a pass that had nothing to present, the next poll waits a moment (4 ms at the most) for something to do:
    // through this, which may return sooner (a new picture has come), or asleep.
    void set_idle_wait(std::function<void(std::chrono::nanoseconds)> wait);
    // Waits, until `until` at the longest, for what presenting a new picture waits for: the GPU to finish the window's last
    // one, and with vsync and low_latency for that to have reached the screen. False: not yet, and the program can look at
    // the controllers meanwhile, which they held up. (True also where presenting has an answer of its own: no swapchain, a
    // window put away, a GPU or a screen that takes too long.)
    bool ready_for_picture(std::chrono::steady_clock::time_point until);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Before the display is made: a gamecontrollerdb.txt in `folder` (a UTF-8 path ending in its separator, as SDL_GetBasePath
// gives) is read as SDL starts. Its lines (SDL_GameControllerDB's, or a mapping tool's) give controllers SDL has no layout
// for one, so they can play. SDL_GAMECONTROLLERCONFIG_FILE in the environment, if set, wins. True if there is one.
bool use_controller_db(const char* folder);

}  // namespace qilin::host
