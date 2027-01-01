#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "kernel.hpp"
#include "renderer.hpp"
#include "settings.hpp"

namespace {
std::array<uint8_t, 2048> memory{};
uint64_t now = 0;
bool enqueue_from_callback = false;
std::pair<uint32_t, uint64_t> last_write{};
rr7::ConsoleSettings console{2, 0, -60, "Test PS3", "Driver"};
using Registers = std::array<uint64_t, 5>;
std::vector<Registers> callbacks;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

void callback(rr7::Cpu& cpu, uint32_t target) {
    callbacks.push_back({target, cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5]});
    if (enqueue_from_callback) {
        enqueue_from_callback = false;
        rr7::system_event(0x404, 0x405);
    }
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args = {}, double f1 = 0) {
    static const qilin::rt::CpuHooks hooks{callback, nullptr, nullptr, nullptr, nullptr};
    rr7::Cpu cpu;
    cpu.hooks = &hooks;
    cpu.f[1] = f1;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    for (const auto table : {rr7::sysutil_imports(), rr7::net_imports(), rr7::np_imports()}) {
        for (const auto& import : table) {
            if (name != import.name) continue;
            import.handler(cpu);
            return cpu.r[3];
        }
    }
    check(false, "missing system utility import");
    return 0;
}
}

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
ContentFile find_content(const std::string&) { return {}; }
uint64_t system_time() { return now; }
const GameInfo& game() {
    static const GameInfo info{"BLUS30001", 7, {}, {}, {}};
    return info;
}
const ConsoleSettings& console_settings() {
    return console;
}
uint32_t load32(uint32_t address) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < 4; ++i) value = (value << 8) | memory.at(address + i);
    return value;
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - i * 8));
}
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) { last_write = {address, bytes}; }
RendererGuestWrite::~RendererGuestWrite() = default;
}

int main() {
    constexpr auto get_int = "cellSysutilGetSystemParamInt";
    constexpr auto get_text = "cellSysutilGetSystemParamString";
    constexpr auto disc = "cellDiscGameGetBootDiscInfo";
    constexpr auto reg = "cellSysutilRegisterCallback";
    constexpr auto poll = "cellSysutilCheckCallback";
    constexpr auto open = "cellMsgDialogOpen";
    constexpr auto close = "cellMsgDialogClose";

    check(call(get_int, {0x111, 4}) == 0 && rr7::load32(4) == 2, "language");
    check(last_write == std::pair<uint32_t, uint64_t>{4, 4}, "system integer query guards its output");
    check(call(get_int, {0x116, 4}) == 0 && rr7::load32(4) == uint32_t(-60), "time zone");
    {
        const int32_t was = std::exchange(console.time_zone, rr7::kComputerTimeZone);
        const rr7::ComputerTimeZone here = rr7::computer_time_zone();
        check(call(get_int, {0x116, 4}) == 0 && rr7::load32(4) == uint32_t(here.standard) && rr7::console_time_zone_minutes() == here.standard, "the computer's time zone");
        check(call(get_int, {0x117, 4}) == 0 && rr7::load32(4) == (here.summer ? 1u : 0u) && rr7::console_summer_time_minutes() == here.summer, "and its summer time");
        console.time_zone = was;
    }
    check(call(get_int, {0x123, 4}) == 0 && rr7::load32(4) == 0, "parental restrictions");
    check(call(get_int, {0x141, 4}) == 0 && rr7::load32(4) == 0, "offline account flag");
    check(call(get_int, {0x000, 4}) == 0x8002b102 && call(get_int, {0x111, 0}) == 0x8002b102 &&
          call(get_int, {0x111, UINT32_MAX}) == 0x8002b102, "invalid integer queries");
    std::fill(memory.begin() + 16, memory.begin() + 145, uint8_t{0xcc});
    check(call(get_text, {0x113, 16, 127}) == 0x8002b103 && memory[16] == 0xcc, "nickname buffer size");
    check(call(get_text, {0x000, 16, 128}) == 0x8002b102 && call(get_text, {0x113, 0, 128}) == 0x8002b102,
          "invalid string queries");
    check(call(get_text, {0x113, 16, 128}) == 0 &&
          std::memcmp(memory.data() + 16, "Test PS3", 9) == 0 && memory[143] == 0 && memory[144] == 0xcc, "nickname bounds");
    check(last_write == std::pair<uint32_t, uint64_t>{16, 128}, "system string query guards its entire output buffer");
    check(call(get_text, {0x131, 16, 64}) == 0 && std::memcmp(memory.data() + 16, "Driver", 7) == 0, "user name");
    console.user_name = std::string(61, 'x') + "\xe4\xbf\x9d";
    check(call(get_text, {0x131, 16, 64}) == 0 && memory[76] == 'x' && memory[77] == 0 && memory[79] == 0,
          "a UTF-8 character that crosses the end of the output field is omitted whole");
    check(call(disc, {0}) == 0x8002bd03 && call(disc, {UINT32_MAX}) == 0x8002bd03, "invalid disc destination");
    check(call(disc, {160}) == 0 && rr7::load32(172) == 7 && std::memcmp(memory.data() + 160, "BLUS30001", 10) == 0, "disc info");
    check(last_write == std::pair<uint32_t, uint64_t>{160, 32}, "disc query guards its entire output structure");

    rr7::store32(200, 1000);
    rr7::store32(204, 1100);
    rr7::store32(208, 1008);
    rr7::store32(212, 1108);
    rr7::system_event(1, 2);
    check(call(reg, {0, UINT32_MAX, 33}) == 0x8002b102, "invalid callback descriptor");
    check(call(reg, {0, 200, 33}) == 0 && call(poll) == 0 && callbacks.empty(), "event predates registration");
    rr7::system_event(3, 4);
    check(call(reg, {0, 208, 44}) == 0, "replace callback");
    enqueue_from_callback = true;
    check(call(poll) == 0 && callbacks.size() == 1 && callbacks[0] == Registers{1000, 1100, 3, 4, 33}, "original callback");
    check(call(poll) == 0 && callbacks.size() == 2 && callbacks[1] == Registers{1008, 1108, 0x404, 0x405, 44},
          "event from callback runs during the next check");

    std::fill(memory.begin() + 300, memory.begin() + 812, 'x');
    check(call(open, {0, 0, 200, 12}) == 0x8002b301 && call(open, {0, 300, 200, 12}) == 0x8002b301,
          "missing or unterminated dialog");
    std::memcpy(memory.data() + 300, "OK?", 4);
    check(call(open, {0, 300, 200, 12}) == 0 && call(open, {0, 300, 200, 12}) == 0x8002b105, "busy dialog");
    std::string text;
    uint32_t buttons = 0;
    const uint64_t first = rr7::take_dialog(text, buttons);
    check(first && text == "OK?" && buttons == 2 && !rr7::take_dialog(text, buttons), "legacy OK dialog shown once");
    check(call(close, {}, std::numeric_limits<double>::infinity()) == 0x8002b301, "invalid close delay");
    check(call(close, {}, 25) == 0, "schedule close");
    now = 24999;
    check(call(poll) == 0 && callbacks.size() == 2, "callback waits for delay");
    now = 25000;
    check(call(poll) == 0 && callbacks.size() == 3 && callbacks.back()[2] == UINT64_MAX, "scheduled close dispatched once");
    check(call(close) == 0x8002b302 && call(open, {0x10, 300, 200, 12}) == 0, "reopen dialog");
    const uint64_t second = rr7::take_dialog(text, buttons);
    rr7::answer_dialog(first, 1);
    check(second && second != first && buttons == 1 && call(poll) == 0 && callbacks.size() == 3, "ignore obsolete host answer");
    rr7::answer_dialog(second, 2);
    rr7::answer_dialog(second, 1);
    check(call(poll) == 0 && callbacks.size() == 4 && callbacks.back()[2] == 2, "reply dispatched once");

    {
        // Drawn over the picture, where a controller answers it: then no message box is asked for.
        rr7::SystemDialog drawn;
        const size_t so_far = callbacks.size();
        check(!rr7::system_dialog(drawn), "no dialog to draw");
        rr7::system_dialog_drawn(true);
        check(call(open, {0x10, 300, 200, 12}) == 0 && !rr7::take_dialog(text, buttons), "drawn: the message box gets none");
        check(rr7::system_dialog(drawn) && drawn.id && drawn.text == "OK?" && drawn.yes_no && rr7::system_dialog(drawn), "there until it is answered");
        rr7::answer_dialog(drawn.id, 3);
        check(!rr7::system_dialog(drawn) && call(poll) == 0 && callbacks.size() == so_far + 1 && callbacks.back()[2] == 3, "backed out of: the game is told once");
        check(call(open, {0x20, 300, 200, 12}) == 0 && rr7::system_dialog(drawn) && !drawn.yes_no, "the next, with OK alone");
        check(call(close) == 0 && !rr7::system_dialog(drawn) && call(poll) == 0 && callbacks.size() == so_far + 2, "taken away by the game: gone from the picture");
        check(call(open, {0x20, 300, 200, 12}) == 0 && rr7::system_dialog(drawn), "a third");
        rr7::system_dialog_drawn(false);
        const uint64_t left = rr7::take_dialog(text, buttons);
        check(!rr7::system_dialog(drawn) && left == drawn.id, "the menu gone: the message box has it");
        rr7::system_dialog_drawn(true);
        check(!rr7::system_dialog(drawn) || drawn.id != left, "one the message box shows isn't drawn too");
        rr7::system_dialog_drawn(false);
        check(!rr7::take_dialog(text, buttons), "nor asked for twice");
        rr7::answer_dialog(left, 1);
        check(call(poll) == 0 && callbacks.size() == so_far + 3 && callbacks.back()[2] == 1, "and its answer counts");
        callbacks.resize(so_far);
    }

    constexpr auto net_init = "cellNetCtlInit", net_term = "cellNetCtlTerm", net_state = "cellNetCtlGetState",
                   net_info = "cellNetCtlGetInfo", net_nat = "cellNetCtlGetNatInfo",
                   add_handler = "cellNetCtlAddHandler", del_handler = "cellNetCtlDelHandler",
                   load_net = "cellNetCtlNetStartDialogLoadAsync", abort_net = "cellNetCtlNetStartDialogAbortAsync",
                   unload_net = "cellNetCtlNetStartDialogUnloadAsync";
    constexpr uint32_t state = 1536, result = 1552, params = 1568;
    rr7::store32(state, 99);
    check(call(net_state, {state}) == 0x80130101 && rr7::load32(state) == 99, "offline state needs initialization");
    check(call(net_init) == 0 && call(net_state, {UINT32_MAX}) == 0x80130107 &&
          call(net_state, {state}) == 0 && rr7::load32(state) == 0, "reports disconnected offline state");
    rr7::store32(state, 17);
    check(call(net_info, {16, state}) == 0x80130108 && rr7::load32(state) == 17 &&
          call(net_info, {27, state}) == 0x80130106, "network info validates code and preserves disconnected output");
    check(call(net_info, {2, UINT32_MAX - 4}) == 0x80130107 && call(net_info, {2, state}) == 0 &&
          rr7::load32(state) == 0x02000000 && rr7::load32(state + 4) == 0x00010000,
          "virtual MAC fills only its expected fields");
    rr7::store32(state + 16, 0xcafebabe);
    rr7::store32(state, 12);
    check(call(net_nat, {state}) == 0x8013010b, "invalid NAT structure size");
    rr7::store32(state, 16);
    check(call(net_nat, {state}) == 0 && rr7::load32(state + 4) == 0 &&
          rr7::load32(state + 16) == 0xcafebabe, "short NAT ABI has no mapped address");
    rr7::store32(state, 20);
    check(call(net_nat, {state}) == 0 && rr7::load32(state + 16) == 0, "full NAT ABI has no offline mapping");

    check(call(add_handler, {0, 1, state}) == 0x80130107 && call(add_handler, {200, 1, 0}) == 0x80130107,
          "validate handler and result addresses");
    for (uint32_t id = 0; id < 4; ++id)
        check(call(add_handler, {200, id, state}) == 0 && rr7::load32(state) == id, "allocate distinct handler slots");
    check(call(add_handler, {208, 0, state}) == 0x80130103 && call(del_handler, {0xffffffffu}) == 0x80130105 &&
          call(del_handler, {2}) == 0 && call(del_handler, {2}) == 0x80130104 &&
          call(add_handler, {208, 0, state}) == 0 && rr7::load32(state) == 2, "bounded handler registry reuses deleted slots");
    check(call(net_term) == 0 && call(net_init) == 0 && call(del_handler, {0}) == 0x80130104,
          "network termination clears registered handlers");

    rr7::store32(params, 12);
    rr7::store32(params + 4, 2);
    rr7::store32(result, 8);
    check(call(load_net, {params}) == 0x8013010a && call(abort_net) == 0x80130109 &&
          call(unload_net, {result}) == 0x80130109, "dialog validation does not change idle state");
    rr7::store32(params + 4, 1);
    check(call(load_net, {params}) == 0 && call(load_net, {params}) == 0x80130109 &&
          callbacks.size() == 4 && call(poll) == 0 && callbacks.size() == 6 &&
          callbacks[4][2] == 0x801 && callbacks[5][2] == 0x802, "offline dialog queues loaded and finished in order");
    check(call(unload_net, {result}) == 0 && rr7::load32(result + 4) == 0x80130190 &&
          call(poll) == 0 && callbacks.size() == 7 && callbacks.back()[2] == 0x803,
          "ordinary offline dialog unload reports cancellation");
    check(call(load_net, {params}) == 0 && call(abort_net) == 0 &&
          call(unload_net, {result}) == 0 && rr7::load32(result + 4) == 0x80130191 &&
          call(poll) == 0 && callbacks.size() == 10, "explicit abort survives unload and emits each event once");
    check(call(net_term) == 0, "terminate offline network");

    constexpr auto np_init = "sceNpInit", np_term = "sceNpTerm", np_status = "sceNpManagerGetStatus";
    check(call(np_init, {0, state}) == 0x8002aa03 && call(np_init, {128 * 1024, 0}) == 0x8002aa03 &&
          call(np_init, {128 * 1024, UINT32_MAX - 16}) == 0x8002aa03, "invalid NP memory layouts return an error");
    check(call(np_init, {128 * 1024 - 1, state}) == 0x8002aa0f && call(np_init, {128 * 1024, state}) == 0 &&
          call(np_init, {0, 0}) == 0x8002aa02, "NP distinguishes an insufficient pool from a live session");
    check(call(np_status, {0}) == 0x8002aa03 && call(np_status, {UINT32_MAX}) == 0x8002aa03 &&
          call(np_status, {state}) == 0 && rr7::load32(state) == UINT32_MAX, "NP offline status checks its guest output");
    constexpr std::array offline_queries{"sceNpManagerGetNetworkTime", "sceNpManagerGetOnlineId",
                                         "sceNpManagerGetNpId", "sceNpManagerGetPsHandle"};
    for (const auto query : offline_queries)
        check(call(query, {0}) == 0x8002aa03 && call(query, {state}) == 0x8002aa0c &&
              rr7::load32(state) == UINT32_MAX, "NP offline queries preserve guest output");
    check(call(np_term) == 0 && call(offline_queries.front(), {state}) == 0x8002aa01,
          "NP offline queries honor teardown");
    // What needs a connection answers that there is none (each ended the game).
    for (const char* name : {"sceNpScoreInit", "sceNpBasicGetEvent", "sceNpMatchingCreateCtx", "sceNpSignalingCreateCtx"})
        check(call(name, {state}) == 0x8002aa0c, "a network service is offline");
    for (const char* name : {"socket", "bind", "sendto", "recvfrom", "socketclose"}) check(static_cast<int64_t>(call(name)) < 0, "sockets fail");

    // The on-screen keyboard is one the player closes. The game sets the function for its events only after opening it, and
    // unloads it from that function.
    constexpr auto open_keyboard = "cellOskDialogLoadAsync", close_keyboard = "cellOskDialogUnloadAsync";
    check(call(close_keyboard, {result}) != 0, "no keyboard to close");
    const size_t keyboard_from = callbacks.size();
    check(call(open_keyboard, {0, params, params}) == 0 && call(open_keyboard, {0, params, params}) != 0, "one keyboard at a time");
    check(call(reg, {3, 200, 33}) == 0 && call(poll) == 0, "the function for its events, set after");
    const auto told = [&](size_t from, uint64_t status) {
        return std::any_of(callbacks.begin() + static_cast<std::ptrdiff_t>(from), callbacks.end(), [&](const Registers& r) { return r[2] == status && r[4] == 33; });
    };
    check(told(keyboard_from, 0x502) && told(keyboard_from, 0x503), "the keyboard is loaded and finished with");
    rr7::store32(result, 0);
    const size_t closed = callbacks.size();
    check(call(close_keyboard, {result}) == 0 && rr7::load32(result) == 1 && call(poll) == 0 && told(closed, 0x504), "the keyboard is cancelled, then gone");

    // The system's error dialog (OK) and taking a dialog away (both stopped the game).
    constexpr auto open_error = "cellMsgDialogOpenErrorCode", abort_dialog = "cellMsgDialogAbort";
    check(call(abort_dialog) == 0x8002b302, "abort with no dialog");
    check(call(open_error, {0x8002b402u, UINT32_MAX, 55}) == 0x8002b301, "error dialog with a bad function");
    check(call(open_error, {0x8002b402u, 200, 55}) == 0 && call(open_error, {1, 200, 55}) == 0x8002b105, "error dialog, busy");
    const size_t before = callbacks.size();
    const uint64_t third = rr7::take_dialog(text, buttons);
    check(third && buttons == 2 && text.find("8002B402") != std::string::npos, "error dialog shown with its code and OK");
    rr7::answer_dialog(third, 1);
    check(call(poll) == 0 && callbacks.size() == before + 1 && callbacks.back()[0] == 1000 && callbacks.back()[2] == 1 && callbacks.back()[3] == 55,
          "error dialog answered");
    check(call(open_error, {1, 200, 0}) == 0 && call(abort_dialog) == 0 && call(poll) == 0 && callbacks.size() == before + 1,
          "abort closes without calling the dialog's function");
    check(call(open, {0, 300, 200, 12}) == 0 && call(abort_dialog) == 0, "a dialog opens after an abort");
}
