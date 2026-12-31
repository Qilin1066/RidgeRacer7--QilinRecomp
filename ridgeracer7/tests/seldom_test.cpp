// seldom.cpp: every import and system call the game can still reach that nothing else provides has an answer, and it is
// the one an offline console gives.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

namespace {
std::array<uint8_t, 1024> memory{};
bool writing = false;
std::string printed;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}
uint64_t run(void (*handler)(rr7::Cpu&), std::initializer_list<uint64_t> args) {
    check(handler != nullptr, "a call with no answer stops the game");
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    handler(cpu);
    return cpu.r[3];
}
uint64_t import(std::string_view library, std::string_view name, std::initializer_list<uint64_t> args = {}) {
    for (const auto& i : rr7::seldom_imports())
        if (library == i.library && name == i.name) return run(i.handler, args);
    return run(rr7::seldom_offline(library), args);
}
uint64_t system_call(uint32_t number, std::initializer_list<uint64_t> args) {
    for (const auto& i : rr7::seldom_system_calls())
        if (i.number == number) return run(i.handler, args);
    check(false, "a system call with no answer stops the game");
    return 0;
}
void text16(uint32_t at, std::initializer_list<uint16_t> units) {
    for (const uint16_t u : units) memory.at(at) = static_cast<uint8_t>(u >> 8), memory.at(at + 1) = static_cast<uint8_t>(u), at += 2;
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t load32(uint32_t at) {
    return static_cast<uint32_t>(memory.at(at)) << 24 | static_cast<uint32_t>(memory.at(at + 1)) << 16 | static_cast<uint32_t>(memory.at(at + 2)) << 8 | memory.at(at + 3);
}
void store32(uint32_t at, uint32_t v) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(at + i) = static_cast<uint8_t>(v >> (24 - 8 * i));
}
void store64(uint32_t at, uint64_t v) { store32(at, static_cast<uint32_t>(v >> 32)), store32(at + 4, static_cast<uint32_t>(v)); }
void renderer_guest_access(uint32_t, uint64_t) { check(!writing, "memory is read before a write guard is taken"); }
RendererGuestWrite::RendererGuestWrite(uint32_t, uint64_t) { check(!writing, "two write guards at once: the game would hang"), writing = true; }
RendererGuestWrite::~RendererGuestWrite() { writing = false; }
void tty_text(uint32_t, uint32_t buffer, uint32_t length) { printed.append(reinterpret_cast<const char*>(memory.data()) + buffer, length); }
}  // namespace rr7

int main() {
    constexpr uint64_t offline = 0x8002aa0cu;
    // The network: whatever is asked of it.
    for (const char* name : {"sceNpScoreInit", "sceNpBasicRegisterHandler", "sceNpSignalingCreateCtx", "sceNpMatchingCreateCtx", "sceNpManagerGetOnlineName"})
        check(import("sceNp", name) == offline, "PlayStation Network is offline");
    check(import("sceNpMatchingInt", "sceNpMatchingJoinRoomGUI") == offline, "matching is offline");
    check(rr7::seldom_offline("cellGcmSys") == nullptr, "nothing else is answered so");
    for (const char* name : {"socket", "bind", "sendto", "recvfrom", "socketclose"}) check(static_cast<int32_t>(import("sys_net", name)) == -1, "no socket");
    check(import("cellSysutil", "cellOskDialogLoadAsync") != 0 && import("cellSysutil", "cellOskDialogUnloadAsync") != 0, "no keyboard opens");

    std::memcpy(memory.data() + 32, "PLAYER", 6), std::memcpy(memory.data() + 80, "PLAYER", 6);
    check(import("sceNp", "sceNpUtilCmpNpId", {32, 80}) == 0, "the same player");
    memory[84] = 'X';
    check(import("sceNp", "sceNpUtilCmpNpId", {32, 80}) != 0 && import("sceNp", "sceNpUtilCmpNpId", {0, 80}) != 0, "another player, and none");

    // Text: a letter, an accent, a kana, a pair, half a pair.
    text16(128, {'A', 0xe9, 0x30a2, 0xd83c, 0xdfc1, 0xdfc1});
    const auto one = [](uint32_t at, uint32_t units, std::string_view bytes) {
        std::memset(memory.data() + 256, 0, 16);
        return import("cellL10n", "UTF16toUTF8", {at, 256, 288}) == units && rr7::load32(288) == bytes.size() && !std::memcmp(memory.data() + 256, bytes.data(), bytes.size());
    };
    check(one(128, 1, "A") && one(130, 1, "\xc3\xa9") && one(132, 1, "\xe3\x82\xa2") && one(134, 2, "\xf0\x9f\x8f\x81") && one(138, 0, ""), "one character to UTF-8");
    rr7::store32(300, 3), rr7::store32(304, 32);
    check(import("cellL10n", "UCS2stoUTF8s", {128, 300, 256, 304}) == 0 && rr7::load32(300) == 3 && rr7::load32(304) == 6 &&
              !std::memcmp(memory.data() + 256, "A\xc3\xa9\xe3\x82\xa2", 6), "a text to UTF-8");
    rr7::store32(300, 3), rr7::store32(304, 4);
    memory[260] = 0x55;
    check(import("cellL10n", "UCS2stoUTF8s", {128, 300, 256, 304}) == 2 && rr7::load32(300) == 2 && rr7::load32(304) == 3 && memory[260] == 0x55, "no room: nothing past it");

    // The game's exit(): its C library closes files 0 to 2 before the process ends.
    for (uint32_t fd = 0; fd < 3; ++fd) check(system_call(804, {fd}) == 0, "the terminal closes");
    check(system_call(804, {3}) != 0, "no other file is the C library's");
    std::memcpy(memory.data() + 400, "abort\n", 6);
    check(system_call(803, {1, 400, 6, 416}) == 0 && rr7::load32(420) == 6 && printed == "abort\n", "what it prints is in the log");
    check(system_call(802, {0, 400, 6, 416}) == 0 && rr7::load32(420) == 0, "nobody types");
    check(system_call(818, {1, 0, 0, 416}) != 0, "a terminal has no places");
    return 0;
}
