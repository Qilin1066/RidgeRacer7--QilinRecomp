// The whole machine with a program made for the test in the game's place (no game, no window, no graphics card): what the
// runtime does where it used to end the game. The program's one function is this file's.
//   calls     a system call and a floating-point mode the runtime hasn't, and the C library's files as exit() closes them
//   commands  commands the RSX can't go on from, which the game was still writing; and a method the runtime hasn't
//   lost      the same, never put right: the game stops, and says so to a player
//   exit      the game ends itself with an error, after the computer had no memory for it: said as a stop, once
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include "../../recomp/tests/elf_builder.hpp"
#include "elf.hpp"
#include "gcm.hpp"
#include "kernel.hpp"
#include "machine.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/shaders.hpp"
#include "stop_state.hpp"

namespace qilin::rt {
extern const TranslatedShader kTranslatedShaders[] = {{}};
extern const size_t kTranslatedShaderCount = 0;
}  // namespace qilin::rt

namespace {

using namespace std::chrono_literals;
using elfb::kText;
std::string mode;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "machine_test: %s\n", what);
    std::fflush(stderr);
    std::_Exit(1);
}

uint64_t import(std::string_view library, std::string_view name, std::initializer_list<uint64_t> arguments) {
    const auto handler = rr7::find_native_import(library, name);
    check(handler != nullptr, "an import has a handler");
    rr7::Cpu c;
    std::copy(arguments.begin(), arguments.end(), c.r + 3);
    handler(c);
    return c.r[3];
}
uint64_t system_call(uint32_t number, std::initializer_list<uint64_t> arguments = {}) {
    rr7::Cpu c;
    std::copy(arguments.begin(), arguments.end(), c.r + 3);
    c.r[11] = number;
    rr7::guest_hooks().system_call(c, 0x12345678);
    return c.r[3];
}

void calls() {
    check(static_cast<uint32_t>(system_call(801, {0, 0, 0})) == 0x80010003u, "a system call the runtime hasn't answers ENOSYS");
    check(static_cast<uint32_t>(system_call(1023)) == 0x80010003u, "so does one nobody has");
    for (uint32_t fd = 0; fd < 3; ++fd) check(system_call(804, {fd}) == 0, "exit() closes the C library's files");
    rr7::Cpu c;
    c.fpscr = 1;
    rr7::guest_hooks().fpscr_mode(c, 0x12345678);
    check(rr7::find_native_import("cellTest", "nothing") == nullptr, "a name no library has is no function's");
}

constexpr uint32_t kIo = 0x30000000u, kFirst = 0x1000;
uint32_t control;
void put(uint32_t offset) { rr7::store32(control, offset); }
// Waits until the RSX has set the reference to `value`: it has got to that command.
bool reaches(uint32_t value, std::chrono::milliseconds within) {
    for (const auto until = std::chrono::steady_clock::now() + within; std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(1ms))
        if (rr7::load32(control + 8) == value) return true;
    return false;
}
constexpr uint32_t command(uint32_t method, uint32_t count = 1) { return count << 18 | method; }

void commands(bool mended) {
    rr7::commit(kIo, 1u << 20);
    const uint32_t context = rr7::allocate(4, 4);
    check(import("cellGcmSys", "_cellGcmInitBody", {context, 0x10000, 1u << 20, kIo}) == 0, "the RSX is set up");
    control = rr7::rsx_setup().control;
    uint32_t at = kFirst, reference = 1;
    const auto words = [&](std::initializer_list<uint32_t> values) {
        for (const uint32_t v : values) rr7::store32(kIo + at, v), at += 4;
    };
    // A method the runtime hasn't is skipped, as a chip does.
    words({command(0x0050), reference}), put(at);
    check(reaches(reference++, 10s), "the RSX sets a reference");
    words({command(0x3ffc), 7, command(0x0050), reference}), put(at);
    check(reaches(reference++, 10s), "a method the runtime hasn't is skipped");
    // A word that is no command, a return with no call, and arguments past the mapping's end; each the game's to write yet.
    for (const uint32_t wrong : {0xdeadbeefu, 0x00020000u, command(0x0050, 0x7ff)}) {
        if (wrong == command(0x0050, 0x7ff)) {  // (near the mapping's end, by a jump there)
            const uint32_t end = (1u << 20) - 64;
            words({0x20000000u | end}), at = end;
        }
        const uint32_t wrong_at = kIo + at;
        words({wrong, reference});
        put(at);
        check(!reaches(reference, 50ms), "the RSX doesn't go on over it");
        if (!mended) {
            std::this_thread::sleep_for(10s);
            check(false, "the game stops over a word that stays wrong");
        }
        rr7::store32(wrong_at, command(0x0050));
        check(reaches(reference++, 10s), "the RSX goes on once the game has written it");
    }
}

void program(rr7::Cpu& c) {
    if (mode == "calls") calls();
    else if (mode == "commands") commands(true);
    else if (mode == "lost") commands(false);
    else if (mode == "exit") {
        rr7::stop_state::computer_refused.store(true);
        import("sysPrxForUser", "sys_process_exit", {1});
    } else check(false, "calls, commands, lost or exit");
    std::puts("machine_test: ok");
    std::fflush(stdout);
    c.r[3] = 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) mode = argv[1];
    const auto elf = qilin::Elf::parse(elfb::make_elf());
    check(elf.has_value(), "the test's program is read");
    static constexpr qilin::rt::LiftedFunction kFunctions[] = {{kText, program}};
    qilin::rt::set_after_fatal(rr7::say_where_and_state);
    return rr7::run(*elf, kFunctions, {}, {});
}
