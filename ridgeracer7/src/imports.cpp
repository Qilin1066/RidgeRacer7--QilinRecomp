// The imported system functions this runtime provides, by the SDK's names.
//
// One function here for each the game calls, added as the game reaches it:
// a call to one that isn't here stops the game and names it (machine.cpp).
// Each does what the system's function does, as far as the game can tell;
// none answers with a guess. Arguments are in r3 onwards, the result in r3.
#include <cstring>

#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

// sys_initialize_tls(thread id, the thread-local image's address, its size in the file, its size in memory)
//
// Gives the calling thread its thread-local storage: a copy of the image,
// zeroes after it, and r13 pointing 0x7000 past its start (compiled code
// reaches a thread-local variable at r13 - 0x7000 + its offset).
void sys_initialize_tls(Cpu& c) {
    const uint32_t image = static_cast<uint32_t>(c.r[4]), file_size = static_cast<uint32_t>(c.r[5]), memory_size = static_cast<uint32_t>(c.r[6]);
    if (c.r[13] != 0) {  // already set up (the start-up code calls it once for the first thread)
        c.r[3] = kOk;    // (r3 was left as the thread id, which reads as an error)
        return;
    }
    if (file_size > memory_size) qilin::rt::fatal("sys_initialize_tls: an image of %u bytes for %u bytes of thread-local storage", file_size, memory_size);
    const uint32_t block = allocate(memory_size, 16);
    std::memcpy(guest_memory() + block, guest_memory() + image, file_size);
    c.r[13] = block + 0x7000u;
    c.r[3] = kOk;
}

// sys_time_get_system_time(): microseconds since the system started.
void sys_time_get_system_time(Cpu& c) { c.r[3] = system_time(); }

// sys_ppu_thread_get_id(sys_ppu_thread_t* id): the calling thread's.
void sys_ppu_thread_get_id(Cpu& c) {
    if (!static_cast<uint32_t>(c.r[3])) {  // (written at guest address 0: a fault)
        c.r[3] = kEfault;
        return;
    }
    store64(static_cast<uint32_t>(c.r[3]), current_thread());
    c.r[3] = kOk;
}

// sys_process_exit(status): the process ends.
void sys_process_exit(Cpu& c) {
    const auto code = static_cast<int>(c.r[3]);
    report_game_ended(code);
    exit_process(code);
}

// sys_prx_exitspawn_with_level(level): the libraries' (PRX modules') end before the process's, which the game's exit() calls
// first (000103c8, from its exit at 000103f0) and then goes on to end the process. The system's libraries are the
// runtime's own here and there are no modules of the game's to end: nothing to do. (It stopped the game as it ended,
// with "doesn't provide yet" in place of the game's own exit.)
void sys_prx_exitspawn_with_level(Cpu& c) { c.r[3] = kOk; }

// cellSysmoduleLoadModule(id), cellSysmoduleUnloadModule(id)
// On a console these load one of the system's libraries into the process. Here every system
// library is part of the runtime already, so there is nothing to load: the call succeeds, and
// each of the library's functions is provided, or stops the game by name, when it is called.
void cellSysmoduleLoadModule(Cpu& c) {
    qilin::rt::log("the game loads system module %#x", static_cast<uint32_t>(c.r[3]));
    c.r[3] = kOk;
}
void cellSysmoduleUnloadModule(Cpu& c) {
    qilin::rt::log("the game unloads system module %#x", static_cast<uint32_t>(c.r[3]));
    c.r[3] = kOk;
}

// ---- cellL10n: text from one encoding to another ----

constexpr uint64_t kConverted = 0, kSourceIllegal = 1, kNoRoom = 2;

// One character of UTF-16 at `source` (of `units` left) as UTF-8 in `bytes`; the units it took, or 0 where it is no character.
uint32_t utf8_of(uint32_t source, uint64_t units, bool pairs, uint8_t (&bytes)[4], uint32_t& size) {
    const auto unit = [&](uint32_t i) { return static_cast<uint32_t>(guest_memory()[source + 2 * i] << 8 | guest_memory()[source + 2 * i + 1]); };
    uint32_t ch = unit(0), took = 1;
    if (ch >= 0xd800 && ch < 0xe000) {
        if (!pairs || ch >= 0xdc00 || units < 2 || (unit(1) & 0xfc00) != 0xdc00) return 0;
        ch = 0x10000 + ((ch & 0x3ff) << 10) + (unit(1) & 0x3ff), took = 2;
    }
    size = ch < 0x80 ? 1 : ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
    if (size == 1) return bytes[0] = static_cast<uint8_t>(ch), took;
    for (uint32_t i = size - 1; i; --i, ch >>= 6) bytes[i] = static_cast<uint8_t>(0x80 | (ch & 0x3f));
    bytes[0] = static_cast<uint8_t>((0xf00 >> size) | ch);
    return took;
}

bool guest_has(uint32_t address, uint64_t size) { return address && address + size <= (uint64_t{1} << 32); }

// UCS2stoUTF8s(const uint16_t* source, uint32_t* its characters, uint8_t* out, uint32_t* its room): both counts become what
// was used. (After the game's text entry, sysutil.cpp.)
void UCS2stoUTF8s(Cpu& c) {
    const auto source = static_cast<uint32_t>(c.r[3]), units_at = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]), room_at = static_cast<uint32_t>(c.r[6]);
    c.r[3] = kSourceIllegal;
    if (!guest_has(units_at, 4) || !guest_has(room_at, 4)) return;
    const uint32_t units = load32(units_at), room = load32(room_at);
    if (!guest_has(source, uint64_t{units} * 2) || (room && !guest_has(out, room))) return;
    uint32_t read = 0, written = 0;
    uint64_t result = kConverted;
    for (; read < units; ++read) {
        uint8_t bytes[4];
        uint32_t size = 0;
        if (!utf8_of(source + 2 * read, units - read, false, bytes, size)) {
            result = kSourceIllegal;
            break;
        }
        if (size > room - written) {
            result = kNoRoom;
            break;
        }
        std::memcpy(guest_memory() + out + written, bytes, size);
        written += size;
    }
    store32(units_at, read);
    store32(room_at, written);
    c.r[3] = result;
}

// UTF16toUTF8(const uint16_t* source, uint32_t* the units it took, uint8_t* out, uint32_t* the bytes written): one character.
void UTF16toUTF8(Cpu& c) {
    const auto source = static_cast<uint32_t>(c.r[3]), units_at = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]), size_at = static_cast<uint32_t>(c.r[6]);
    c.r[3] = kSourceIllegal;
    if (!guest_has(source, 4) || !guest_has(units_at, 4) || !guest_has(out, 4) || !guest_has(size_at, 4)) return;
    uint8_t bytes[4];
    uint32_t size = 0;
    const uint32_t took = utf8_of(source, 2, true, bytes, size);
    if (!took) return;
    std::memcpy(guest_memory() + out, bytes, size);
    store32(units_at, took);
    store32(size_at, size);
    c.r[3] = kConverted;
}

constexpr NativeImport kImports[] = {
    {"cellL10n", "UCS2stoUTF8s", UCS2stoUTF8s},
    {"cellL10n", "UTF16toUTF8", UTF16toUTF8},
    {"sysPrxForUser", "sys_initialize_tls", sys_initialize_tls},
    {"cellSysmodule", "cellSysmoduleLoadModule", cellSysmoduleLoadModule},
    {"cellSysmodule", "cellSysmoduleUnloadModule", cellSysmoduleUnloadModule},
    {"sysPrxForUser", "sys_time_get_system_time", sys_time_get_system_time},
    {"sysPrxForUser", "sys_ppu_thread_get_id", sys_ppu_thread_get_id},
    {"sysPrxForUser", "sys_process_exit", sys_process_exit},
    {"sysPrxForUser", "sys_prx_exitspawn_with_level", sys_prx_exitspawn_with_level},
};

}  // namespace

void (*find_native_import(std::string_view library, std::string_view name))(Cpu&) {
    for (const std::span<const NativeImport> table : {std::span<const NativeImport>(kImports), sync_imports(), sysutil_imports(), pad_imports(), usbd_imports(), mempool_imports(), thread_imports(), gcm_imports(), savedata_imports(), film_imports(), atrac_imports(), rtc_imports(), spu_imports(), audio_imports(), np_imports(), net_imports(), fs_imports(), gamedata_imports(), spurs_imports(), font_imports(), video_imports()})
        for (const NativeImport& import : table)
            if (library == import.library && name == import.name) return import.handler;
    return nullptr;
}

}  // namespace rr7
