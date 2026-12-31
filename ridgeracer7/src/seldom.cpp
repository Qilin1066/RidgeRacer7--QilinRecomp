// What the game asks of the system only where hardly any player gets to: signed in to PlayStation Network (matching,
// scores, messages, signalling, sockets), at the system's on-screen keyboard, or on its way out by its own exit().
//
// Every import and system call the game's program can reach was looked for in the runtime's tables; these were the ones
// left, and each stopped the game by name. The network ones come after a sign-in np.cpp never reports, so an answer of
// "offline" is what a console would give if one were reached all the same; none of them hides anything that was done.
//
// Runtime code: no std::format.
#include <atomic>
#include <cstring>

#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

namespace rr7 {

namespace {

constexpr uint64_t kNpInvalidArgument = 0x8002aa03u, kNpOffline = 0x8002aa0cu, kNpNotMatch = 0x8002a609u;
constexpr uint64_t kKeyboardUnknown = 0x8002b503u;  // CELL_OSKDIALOG_ERROR_UNKNOWN
constexpr uint64_t kEbadf = 0x8001002Au, kEspipe = 0x8001002Cu;

bool spans(uint32_t address, uint64_t size) { return address && address + size <= (uint64_t{1} << 32); }

void said_once(std::atomic<bool>& said, const char* what) {
    if (!said.exchange(true)) qilin::rt::log("%s", what);
}

// Any of sceNp's functions beyond np.cpp's.
void np_offline(Cpu& c) {
    static std::atomic<bool> said{false};
    said_once(said, "the game asks PlayStation Network for something: told that the console is offline");
    c.r[3] = kNpOffline;
}

// sceNpUtilCmpNpId(const SceNpId* a, const SceNpId* b): 0 where they are the same player's: the name (16 bytes) and the
// 8 bytes of options after its terminator.
void sceNpUtilCmpNpId(Cpu& c) {
    const auto a = static_cast<uint32_t>(c.r[3]), b = static_cast<uint32_t>(c.r[4]);
    if (!spans(a, 36) || !spans(b, 36)) {
        c.r[3] = kNpInvalidArgument;
        return;
    }
    const uint8_t* const m = guest_memory();
    c.r[3] = std::memcmp(m + a, m + b, 16) == 0 && std::memcmp(m + a + 20, m + b + 20, 8) == 0 ? kOk : kNpNotMatch;
}

// socket and the calls on one: none can be opened with no network.
void no_socket(Cpu& c) { c.r[3] = ~uint64_t{0}; }

// cellOskDialogLoadAsync, cellOskDialogUnloadAsync: the system's keyboard, which isn't here. The game takes a failure to
// open it as the player having written nothing.
void no_keyboard(Cpu& c) {
    static std::atomic<bool> said{false};
    said_once(said, "the game asks for the system's on-screen keyboard, which isn't here: told that it didn't open");
    c.r[3] = kKeyboardUnknown;
}

// One character's UTF-8 (0 bytes for half a surrogate pair).
uint32_t utf8(uint32_t code, uint8_t* out) {
    if (code < 0x80) return out[0] = static_cast<uint8_t>(code), 1;
    if (code < 0x800) return out[0] = static_cast<uint8_t>(0xc0 | (code >> 6)), out[1] = static_cast<uint8_t>(0x80 | (code & 63)), 2;
    if (code >= 0xd800 && code < 0xe000) return 0;
    if (code < 0x10000)
        return out[0] = static_cast<uint8_t>(0xe0 | (code >> 12)), out[1] = static_cast<uint8_t>(0x80 | ((code >> 6) & 63)), out[2] = static_cast<uint8_t>(0x80 | (code & 63)), 3;
    out[0] = static_cast<uint8_t>(0xf0 | (code >> 18)), out[1] = static_cast<uint8_t>(0x80 | ((code >> 12) & 63));
    out[2] = static_cast<uint8_t>(0x80 | ((code >> 6) & 63)), out[3] = static_cast<uint8_t>(0x80 | (code & 63));
    return 4;
}

// The character at `at`, and how many 16-bit units it has (a pair's two).
uint32_t utf16(uint32_t at, uint32_t units_left, uint32_t& units) {
    const uint8_t* const m = guest_memory();
    const auto unit = [&](uint32_t i) { return static_cast<uint32_t>(m[at + 2 * i] << 8 | m[at + 2 * i + 1]); };
    const uint32_t first = unit(0);
    units = 1;
    if (first < 0xd800 || first >= 0xdc00 || units_left < 2) return first;
    const uint32_t second = unit(1);
    if (second < 0xdc00 || second >= 0xe000) return first;
    units = 2;
    return 0x10000 + ((first - 0xd800) << 10) + (second - 0xdc00);
}

// UTF16toUTF8(const uint16_t* character, uint8_t* utf8, size_t* its length): one character; how many units it took
// (0: not one).
void UTF16toUTF8(Cpu& c) {
    const auto from = static_cast<uint32_t>(c.r[3]), to = static_cast<uint32_t>(c.r[4]), length = static_cast<uint32_t>(c.r[5]);
    c.r[3] = 0;
    if (!spans(from, 2) || !spans(length, 4)) return;
    uint32_t units = 0;
    uint8_t bytes[4];
    const uint32_t n = utf8(utf16(from, spans(from, 4) ? 2 : 1, units), bytes);
    if (n && spans(to, n)) {
        const RendererGuestWrite access(to, n);
        std::memcpy(guest_memory() + to, bytes, n);
    }
    const RendererGuestWrite access(length, 4);
    store32(length, n);
    c.r[3] = n ? units : 0;
}

// UCS2stoUTF8s(const uint16_t* text, size_t* its characters, uint8_t* utf8, size_t* its room): both counts become what was
// read and written. 0: all of it; 1: something that is no character; 2: no room for the rest.
void UCS2stoUTF8s(Cpu& c) {
    const auto from = static_cast<uint32_t>(c.r[3]), from_count = static_cast<uint32_t>(c.r[4]), to = static_cast<uint32_t>(c.r[5]), to_count = static_cast<uint32_t>(c.r[6]);
    if (!spans(from_count, 4) || !spans(to_count, 4)) {
        c.r[3] = 1;
        return;
    }
    const uint32_t count = load32(from_count), room = load32(to_count);
    uint32_t read = 0, written = 0;
    c.r[3] = 0;
    if ((count && !spans(from, uint64_t{count} * 2)) || (room && !spans(to, room))) {
        c.r[3] = 1;
    } else {
        if (count) renderer_guest_access(from, uint64_t{count} * 2);
        const RendererGuestWrite access(to, room);
        while (read < count) {
            uint32_t units = 0;
            uint8_t bytes[4];
            const uint32_t n = utf8(utf16(from + 2 * read, 1, units), bytes);
            if (!n || n > room - written) {
                c.r[3] = n ? 2 : 1;
                break;
            }
            std::memcpy(guest_memory() + to + written, bytes, n);
            ++read, written += n;
        }
    }
    {
        const RendererGuestWrite access(from_count, 4);
        store32(from_count, read);
    }
    const RendererGuestWrite access(to_count, 4);
    store32(to_count, written);
}

constexpr NativeImport kImports[] = {
    {"sceNp", "sceNpUtilCmpNpId", sceNpUtilCmpNpId},
    {"sys_net", "socket", no_socket},
    {"sys_net", "bind", no_socket},
    {"sys_net", "sendto", no_socket},
    {"sys_net", "recvfrom", no_socket},
    {"sys_net", "socketclose", no_socket},
    {"cellSysutil", "cellOskDialogLoadAsync", no_keyboard},
    {"cellSysutil", "cellOskDialogUnloadAsync", no_keyboard},
    {"cellL10n", "UTF16toUTF8", UTF16toUTF8},
    {"cellL10n", "UCS2stoUTF8s", UCS2stoUTF8s},
};

// The C library's own files 0 to 2, a console's terminal: the only ones it gives these calls (every other file goes
// through cellFs). The game's exit() closes them first of all, which stopped it with these calls' names in place of
// whatever it was ending for.
bool terminal(Cpu& c) {
    if (static_cast<uint32_t>(c.r[3]) <= 2) return true;
    c.r[3] = kEbadf;
    return false;
}

// sys_fs_close(fd)
void sys_fs_close(Cpu& c) {
    if (terminal(c)) c.r[3] = kOk;
}

// sys_fs_read(fd, buffer, bytes, uint64_t* read), sys_fs_write(fd, buffer, bytes, uint64_t* written): nobody types; what is
// written goes where sys_tty_write's does.
void sys_fs_read(Cpu& c) {
    if (!terminal(c)) return;
    const auto out = static_cast<uint32_t>(c.r[6]);
    if (!spans(out, 8)) {
        c.r[3] = kEfault;
        return;
    }
    const RendererGuestWrite access(out, 8);
    store64(out, 0);
    c.r[3] = kOk;
}
void sys_fs_write(Cpu& c) {
    if (!terminal(c)) return;
    const auto buffer = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[6]);
    const uint64_t bytes = c.r[5];
    if (!spans(out, 8) || (bytes && (bytes > UINT32_MAX || !spans(buffer, bytes)))) {
        c.r[3] = kEfault;
        return;
    }
    tty_text(static_cast<uint32_t>(c.r[3]), buffer, static_cast<uint32_t>(bytes));
    const RendererGuestWrite access(out, 8);
    store64(out, bytes);
    c.r[3] = kOk;
}

// sys_fs_lseek(fd, offset, from where, uint64_t* position): a terminal has no places.
void sys_fs_lseek(Cpu& c) {
    if (terminal(c)) c.r[3] = kEspipe;
}

constexpr NativeSystemCall kCalls[] = {
    {802, sys_fs_read},
    {803, sys_fs_write},
    {804, sys_fs_close},
    {818, sys_fs_lseek},
};

}  // namespace

std::span<const NativeImport> seldom_imports() { return kImports; }
std::span<const NativeSystemCall> seldom_system_calls() { return kCalls; }

void (*seldom_offline(std::string_view library))(Cpu&) {
    return library == "sceNp" || library == "sceNpMatchingInt" ? np_offline : nullptr;
}

}  // namespace rr7
