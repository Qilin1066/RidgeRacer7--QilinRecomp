// cellSysutil: the console's settings a game may read.
//
// The language, which button confirms, the nickname, the user's name and the
// time zone are the settings menu's "Game" page ([console] in the settings
// file: settings.hpp, given before the game starts); the rest are the fixed
// values below, a console set up in the United States.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "computer_time_zone.hpp"
#include "kernel.hpp"
#include "renderer.hpp"
#include "settings.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// The parameters' numbers (the SDK's CELL_SYSUTIL_SYSTEMPARAM_ID_...).
constexpr uint32_t kLanguage = 0x0111, kEnterButton = 0x0112, kNickname = 0x0113, kDateFormat = 0x0114, kTimeFormat = 0x0115, kTimeZone = 0x0116,
                   kSummerTime = 0x0117, kParentalLevel = 0x0121, kRestrictLevelZero = 0x0123, kUserName = 0x0131,
                   kHasNetworkAccount = 0x0141;
constexpr uint64_t kErrorValue = 0x8002b102u, kErrorSize = 0x8002b103u, kErrorBusy = 0x8002b105u;
constexpr uint64_t kDialogParam = 0x8002b301u, kDialogNotOpen = 0x8002b302u, kDiscParam = 0x8002bd03u;

bool guest_range(uint32_t address, uint32_t size) {
    return address != 0 && uint64_t{address} + size <= (uint64_t{1} << 32);
}

// The fixed ones (the settings' are console_settings()). The date and time formats' numbers are kept as they were: their
// meanings aren't confirmed by a public header, so they aren't offered as settings.
struct FixedSettings {
    int32_t date_format = 2;   // month, day, year
    int32_t time_format = 0;   // the clock's format
    int32_t summer_time = 0;
    int32_t parental_level = 0;  // off
};
constexpr FixedSettings g_settings;

// cellSysutilGetSystemParamInt(id, int* value)
void cellSysutilGetSystemParamInt(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    if (!guest_range(out, sizeof(uint32_t))) {
        c.r[3] = kErrorValue;
        return;
    }
    int32_t value;
    switch (id) {
    case kLanguage: value = console_settings().language; break;
    case kEnterButton: value = console_settings().enter_button; break;
    case kDateFormat: value = g_settings.date_format; break;
    case kTimeFormat: value = g_settings.time_format; break;
    case kTimeZone: value = console_time_zone_minutes(); break;
    case kSummerTime: value = console_summer_time_minutes() ? 1 : 0; break;
    case kParentalLevel: value = g_settings.parental_level; break;
    case kRestrictLevelZero:
    case kHasNetworkAccount: value = 0; break;
    default: c.r[3] = kErrorValue; return;
    }
    const RendererGuestWrite write(out, sizeof(uint32_t));
    store32(out, static_cast<uint32_t>(value));
    c.r[3] = kOk;
}

// cellSysutilGetSystemParamString(id, char* buffer, size)
void cellSysutilGetSystemParamString(Cpu& c) {
    const uint32_t id = static_cast<uint32_t>(c.r[3]), buffer = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]);
    const std::string* value;
    uint32_t required_size;
    switch (id) {
    case kNickname: value = &console_settings().nickname; required_size = 128; break;
    case kUserName: value = &console_settings().user_name; required_size = 64; break;
    default: c.r[3] = kErrorValue; return;
    }
    if (!guest_range(buffer, required_size)) {
        c.r[3] = kErrorValue;
        return;
    }
    if (size != required_size) {
        c.r[3] = kErrorSize;
        return;
    }
    const auto prefix = utf8_prefix(*value, size - 1);
    const RendererGuestWrite write(buffer, size);
    auto* const out = guest_memory() + buffer;
    std::memcpy(out, prefix.data(), prefix.size());
    std::memset(out + prefix.size(), 0, size - prefix.size());
    c.r[3] = kOk;
}

// cellDiscGameGetBootDiscInfo(CellDiscGameSystemFileParam* param)
// For a game started from a disc: the disc's title id (ten bytes, with its zero) and, after two
// bytes of padding, its parental level, both from the disc's PARAM.SFO.
void cellDiscGameGetBootDiscInfo(Cpu& c) {
    const uint32_t param = static_cast<uint32_t>(c.r[3]);
    if (!guest_range(param, 32)) {
        c.r[3] = kDiscParam;
        return;
    }
    const RendererGuestWrite write(param, 32);
    std::memset(guest_memory() + param, 0, 32);
    std::memcpy(guest_memory() + param, game().title_id.data(), std::min<size_t>(game().title_id.size(), 9));
    store32(param + 12, game().parental_level);
    c.r[3] = kOk;
}

// The system's events for a game (the player asks to quit, the system menu opens): the game registers up
// to four functions, and calls cellSysutilCheckCallback every frame, which calls them for each event that
// has happened since. Events are put here by the runtime (system_event); so far nothing sends one.
struct Callback {
    uint32_t function = 0, user = 0;
};
struct Event {
    Callback callback;
    uint64_t status, parameter;
};
std::mutex g_callbacks_mutex;
std::array<Callback, 4> g_callbacks;
std::deque<Event> g_events;
// Whether there is anything for cellSysutilCheckCallback to do: a dialog open or an event waiting. The game calls it every
// frame, and nearly every time there is nothing.
std::atomic<bool> g_attention{false};

// cellSysutilRegisterCallback(slot, function, user data), cellSysutilUnregisterCallback(slot)
void cellSysutilRegisterCallback(Cpu& c) {
    const uint32_t slot = static_cast<uint32_t>(c.r[3]);
    const auto function = static_cast<uint32_t>(c.r[4]);
    if (slot >= g_callbacks.size() || (function && !guest_range(function, 8))) {
        c.r[3] = kErrorValue;
        return;
    }
    const std::lock_guard lock(g_callbacks_mutex);
    g_callbacks[slot] = {function, static_cast<uint32_t>(c.r[5])};
    c.r[3] = kOk;
}
void cellSysutilUnregisterCallback(Cpu& c) {
    const uint32_t slot = static_cast<uint32_t>(c.r[3]);
    if (slot >= g_callbacks.size()) {
        c.r[3] = kErrorValue;
        return;
    }
    const std::lock_guard lock(g_callbacks_mutex);
    g_callbacks[slot] = {};
    c.r[3] = kOk;
}

// ---- the message dialog (cellMsgDialog...) ----
// The system's dialog over the game's picture: a message, and perhaps buttons for the player. As in the system, opening one
// returns at once, and the player's answer reaches the game's function at a later cellSysutilCheckCallback. The dialog is
// shown by the window's thread: over the game's picture, as the console does, where its menu can draw (system_dialog), else
// in a message box of the host's own (take_dialog, main.cpp), which takes no controller.
struct Dialog {
    bool open = false, waiting = false, answered = false;
    uint32_t type = 0, function = 0, user = 0;
    int32_t answer = 0;
    std::string text;
    uint64_t id = 0;
    std::optional<uint64_t> close_at;
};
Dialog g_dialog;  // guarded by g_callbacks_mutex
uint64_t g_dialog_id = 0;
uint64_t g_dialog_shown = 0;  // the last one system_dialog gave
bool g_dialog_drawn = false;  // (system_dialog_drawn)

// The dialog's buttons, from its type (bits 4 to 6): 1 yes and no, 2 OK. *0 is taken as OK too, a stated reading of this first
// version of the call (cellMsgDialogOpen, before Open2): the game opens its notice at start-up with 0 and then waits for the
// dialog's function to be called, with no other way to end it (it never aborts it), so the player must be able to dismiss it.*
uint32_t dialog_buttons(uint32_t type) {
    const uint32_t buttons = (type >> 4) & 7;
    return buttons == 0 ? 2 : buttons;
}

// Opens the dialog, if none is open (else busy).
void open_dialog(Cpu& c, uint32_t type, std::string text, uint32_t function, uint32_t user) {
    const std::lock_guard lock(g_callbacks_mutex);
    if (g_dialog.open) {
        c.r[3] = kErrorBusy;
        return;
    }
    g_dialog = {true, true, false, type, function, user, 0, std::move(text), ++g_dialog_id, {}};
    g_attention = true;
    qilin::rt::log("the game opens a dialog (type %#x): \"%s\"", type, g_dialog.text.c_str());
    c.r[3] = kOk;
}

// cellMsgDialogOpen(type, const char* message, function, user data, extra parameter)
void cellMsgDialogOpen(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), message = static_cast<uint32_t>(c.r[4]);
    const uint32_t function = static_cast<uint32_t>(c.r[5]);
    if (!message || dialog_buttons(type) > 2 || (function && !guest_range(function, 8))) {
        c.r[3] = kDialogParam;
        return;
    }
    const char* const p = reinterpret_cast<const char*>(guest_memory() + message);
    const size_t limit = static_cast<size_t>(std::min<uint64_t>(512, (uint64_t{1} << 32) - message));
    const auto* const terminator = static_cast<const char*>(std::memchr(p, 0, limit));
    if (!terminator) {
        c.r[3] = kDialogParam;
        return;
    }
    open_dialog(c, type, std::string(p, terminator), function, static_cast<uint32_t>(c.r[6]));
}

// cellMsgDialogOpenErrorCode(error, function, user data, extra parameter): the system's own message for an error, with OK.
// The game opens one when a save or the network fails (its dialog at 002338e0); it stopped the game. The console's text
// for each code is the system's; the code is shown as the console shows it beside that text.
void cellMsgDialogOpenErrorCode(Cpu& c) {
    const uint32_t error = static_cast<uint32_t>(c.r[3]), function = static_cast<uint32_t>(c.r[4]);
    if (function && !guest_range(function, 8)) {
        c.r[3] = kDialogParam;
        return;
    }
    char text[96];
    std::snprintf(text, sizeof text, "An error occurred. (%08X)", error);
    open_dialog(c, 2u << 4, text, function, static_cast<uint32_t>(c.r[5]));  // (OK)
}

// cellMsgDialogAbort(): the dialog goes at once, its function not called (the game clears its own dialog's state after
// this: 00233a0c). A window the host already shows for it is left to the player; its answer is then ignored.
void cellMsgDialogAbort(Cpu& c) {
    const std::lock_guard lock(g_callbacks_mutex);
    if (!g_dialog.open) {
        c.r[3] = kDialogNotOpen;
        return;
    }
    qilin::rt::log("the game takes its dialog away");
    g_dialog = {};
    c.r[3] = kOk;
}

// cellMsgDialogClose(delay in milliseconds): the dialog goes, and its function is told: no button (-1).
void cellMsgDialogClose(Cpu& c) {
    const std::lock_guard lock(g_callbacks_mutex);
    if (!g_dialog.open || g_dialog.answered) {
        c.r[3] = kDialogNotOpen;
        return;
    }
    const double delay = c.f[1];
    if (!std::isfinite(delay)) {
        c.r[3] = kDialogParam;
        return;
    }
    const uint64_t now = system_time();
    const double microseconds = std::max(0.0, delay) * 1000;
    const uint64_t room = UINT64_MAX - now;
    g_dialog.close_at = microseconds >= static_cast<double>(room) ? UINT64_MAX : now + static_cast<uint64_t>(microseconds);
    c.r[3] = kOk;
}

void complete_due_dialog() {
    if (!g_dialog.answered && g_dialog.close_at && system_time() >= *g_dialog.close_at) {
        g_dialog.waiting = false;
        g_dialog.answered = true;
        g_dialog.answer = -1;
    }
}

// The on-screen keyboard, which a player closes at once: this port has none. The program opens it in one place (0003ae34, called
// from 00045100 alone, in the class of the online results): up to 128 letters, to go with a result on PlayStation Network. What is
// written is shown there and kept nowhere, no save has it, and without the network there is nobody to send it to: nothing is
// lost by it. No name is asked for so: the player's comes from the console's settings (the menu's Game page).
// Its events are told from the next cellSysutilCheckCallback on: the game sets the function they go to after it opens it.
constexpr uint64_t kKeyboardLoaded = 0x0502, kKeyboardFinished = 0x0503, kKeyboardUnloaded = 0x0504;
constexpr uint32_t kKeyboardCancelled = 1;
bool g_keyboard = false, g_keyboard_starts = false;  // open; and its first events are still to be told (g_callbacks_mutex)

// cellOskDialogLoadAsync(memory container, const CellOskDialogParam*, const CellOskDialogInputFieldInfo*)
void cellOskDialogLoadAsync(Cpu& c) {
    const std::lock_guard lock(g_callbacks_mutex);
    if (g_keyboard) {
        c.r[3] = kErrorBusy;
        return;
    }
    qilin::rt::log("the game opens the on-screen keyboard, which this port hasn't: it is told the player closed it");
    g_keyboard = g_keyboard_starts = g_attention = true;
    c.r[3] = kOk;
}

// cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* {result, characters, text})
void cellOskDialogUnloadAsync(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[3]);
    {
        const std::lock_guard lock(g_callbacks_mutex);
        if (!g_keyboard) {
            c.r[3] = kErrorValue;
            return;
        }
        g_keyboard = false;
    }
    if (guest_range(out, 12)) store32(out, kKeyboardCancelled);
    system_event(kKeyboardUnloaded, 0);
    c.r[3] = kOk;
}

// cellSysutilCheckCallback(): calls each registered function(status, parameter, user data) for each event waiting.
void cellSysutilCheckCallback(Cpu& c) {
    if (!g_attention) {
        c.r[3] = kOk;
        return;
    }
    // A dialog's answer first: its own function(button, user data).
    {
        Dialog done;
        {
            const std::lock_guard lock(g_callbacks_mutex);
            complete_due_dialog();
            if (g_dialog.open && g_dialog.answered) {
                done = std::move(g_dialog);
                g_dialog = {};
            }
        }
        if (done.open && done.function) {
            const uint64_t toc = c.r[2], lr = c.lr;
            c.r[3] = static_cast<uint64_t>(static_cast<int64_t>(done.answer));
            c.r[4] = done.user;
            c.r[2] = load32(done.function + 4);
            c.hooks->call(c, load32(done.function));
            c.r[2] = toc;
            c.lr = lr;
        }
    }
    std::deque<Event> events;
    {
        const std::lock_guard lock(g_callbacks_mutex);
        if (std::exchange(g_keyboard_starts, false))
            for (const uint64_t status : {kKeyboardLoaded, kKeyboardFinished})
                for (const Callback& callback : g_callbacks)
                    if (callback.function) g_events.push_back({callback, status, 0});
        events.swap(g_events);
        g_attention = g_dialog.open;
    }
    for (const Event& event : events) {
        const auto [function, user] = event.callback;
        const uint64_t toc = c.r[2], lr = c.lr;
        c.r[3] = event.status;
        c.r[4] = event.parameter;
        c.r[5] = user;
        c.r[2] = load32(function + 4);
        c.hooks->call(c, load32(function));
        c.r[2] = toc;
        c.lr = lr;
    }
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellSysutil", "cellMsgDialogOpen", cellMsgDialogOpen},
    {"cellSysutil", "cellOskDialogLoadAsync", cellOskDialogLoadAsync},
    {"cellSysutil", "cellOskDialogUnloadAsync", cellOskDialogUnloadAsync},
    {"cellSysutil", "cellMsgDialogClose", cellMsgDialogClose},
    {"cellSysutil", "cellMsgDialogOpenErrorCode", cellMsgDialogOpenErrorCode},
    {"cellSysutil", "cellMsgDialogAbort", cellMsgDialogAbort},
    {"cellSysutil", "cellSysutilRegisterCallback", cellSysutilRegisterCallback},
    {"cellSysutil", "cellSysutilUnregisterCallback", cellSysutilUnregisterCallback},
    {"cellSysutil", "cellSysutilCheckCallback", cellSysutilCheckCallback},
    {"cellSysutil", "cellDiscGameGetBootDiscInfo", cellDiscGameGetBootDiscInfo},
    {"cellSysutil", "cellSysutilGetSystemParamInt", cellSysutilGetSystemParamInt},
    {"cellSysutil", "cellSysutilGetSystemParamString", cellSysutilGetSystemParamString},
};

}  // namespace

int32_t console_time_zone_minutes() {
    const int32_t set = console_settings().time_zone;
    return set == kComputerTimeZone ? computer_time_zone().standard : set;
}
// (SUMMERTIME is 0 or 1, as cellSysutilGetSystemParamInt gives it: on, the clock is an hour ahead, not a minute.)
int32_t console_summer_time_minutes() {
    if (console_settings().time_zone == kComputerTimeZone) return computer_time_zone().summer;
    return g_settings.summer_time ? 60 : 0;
}

uint64_t take_dialog(std::string& text, uint32_t& buttons) {
    const std::lock_guard lock(g_callbacks_mutex);
    complete_due_dialog();
    if (!g_dialog.open || !g_dialog.waiting || g_dialog_drawn) return 0;
    text = g_dialog.text;
    buttons = dialog_buttons(g_dialog.type);
    g_dialog.waiting = false;
    g_dialog_shown = 0;
    return g_dialog.id;
}
void answer_dialog(uint64_t id, int32_t button) {
    const std::lock_guard lock(g_callbacks_mutex);
    complete_due_dialog();
    if (!g_dialog.open || g_dialog.id != id || g_dialog.waiting || g_dialog.answered) return;
    g_dialog.answered = true;
    g_dialog.answer = button;
    qilin::rt::log("the player answers the dialog: %d", button);
}

void system_dialog_drawn(bool can) {
    const std::lock_guard lock(g_callbacks_mutex);
    const bool drawn = can && !std::getenv("RR7_ANSWER");
    if (!drawn && g_dialog.open && !g_dialog.answered && g_dialog.id == g_dialog_shown) g_dialog.waiting = true;  // (the message box's after all)
    g_dialog_drawn = drawn;
}
bool system_dialog(SystemDialog& shown) {
    const std::lock_guard lock(g_callbacks_mutex);
    complete_due_dialog();
    // (One that a message box has already is that one's.)
    if (!g_dialog_drawn || !g_dialog.open || g_dialog.answered || (!g_dialog.waiting && g_dialog.id != g_dialog_shown)) return false;
    g_dialog.waiting = false;
    g_dialog_shown = g_dialog.id;
    if (shown.id != g_dialog.id) shown = {g_dialog.id, g_dialog.text, dialog_buttons(g_dialog.type) == 1};
    return true;
}

void system_event(uint64_t status, uint64_t parameter) {
    const std::lock_guard lock(g_callbacks_mutex);
    for (const Callback& callback : g_callbacks)
        if (callback.function) g_events.push_back({callback, status, parameter}), g_attention = true;
}

std::span<const NativeImport> sysutil_imports() { return kImports; }

}  // namespace rr7
