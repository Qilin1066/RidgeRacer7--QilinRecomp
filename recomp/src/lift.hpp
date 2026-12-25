// The PPU lifter: one guest function to one C++ function over qilin::rt::Cpu
// (runtime/include/qilin/rt/cpu.hpp).
//
// Slice 1 (v0.8.0): integer arithmetic and logic in both widths, rotates and
// shifts, compares and the condition register, integer loads and stores (with
// update, indexed, byte-reversed), LR, CTR and XER, traps, system calls, the
// cache and synchronisation instructions that need nothing done, and all
// branches and calls, switches among them. Slice 2 (v0.9.0): floating point,
// bit-exact (runtime/include/qilin/rt/fp.hpp): loads and stores, arithmetic
// in both precisions, the fused forms, conversions, compares, fsel; the time
// base. Slice 3 (v0.10.0): the part of VMX the game uses
// (runtime/include/qilin/rt/vmx.hpp). Anything else (the rest of VMX and
// its two estimates, the FPSCR, the scalar estimates, floating-point record
// forms, atomic sequences, the overflow-enable and string forms) makes the
// function one that isn't lifted yet, with the reason: nothing is skipped
// silently (docs/recompiler-core.md).
#pragma once

#include <bitset>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cfg.hpp"
#include "ppu.hpp"

namespace qilin {

// What a lifted function may do to the guest's registers, as its callers see it (lift.cpp, "what a callee reads and
// writes"): those it may read before writing them, and those it may write, each as one of the lifter's locals (r0-r31,
// f0-f31, v0-v31, cr0-cr7, lr, ctr, so, ov, ca, in that order). Its callees' effects are part of its own.
inline constexpr size_t kRegisterSlots = 109;
struct RegisterEffects {
    std::bitset<kRegisterSlots> reads, writes;
    std::bitset<kRegisterSlots> always;  // written on every way through the function to its return
    std::bitset<kRegisterSlots> after;   // what may be read, once it has returned, before it is written again: all it writes back there
};
struct EffectsTable : std::unordered_map<uint32_t, RegisterEffects> {
    // What a call whose target isn't known (through a register, a system call, a hook) may read: whatever a function
    // that can be called so may read, and the ABI's arguments, for the runtime's own functions.
    std::bitset<kRegisterSlots> unknown_reads;
    std::bitset<kRegisterSlots> unknown_after;  // what may be read after such a call returns
    std::bitset<kRegisterSlots> pad_reads;      // what any landing pad may read: what a throw must leave in the Cpu
};

// A small function's instructions copied into its caller (lift_input), in place of the call: on the caller's own
// locals, with nothing written back or read again. They lie in LiftInput::insns at addresses of their own, from
// kCopies up, past any code's.
inline constexpr uint32_t kCopies = 0x80000000u;
// The largest function copied so. A function that is lifted in a way of its own (native_copy, host_before,
// rr7_distance_loads: main.cpp) must be larger, or its copies would be lifted plainly.
inline constexpr uint32_t kCopyWords = 24;
struct InlineCopy {
    uint32_t call = 0;  // the bl (or b) it stands for, as an address of `insns`
    uint32_t at = 0;    // its first instruction, likewise
    uint32_t of = 0;    // the function's own address
    uint32_t size = 0;  // its length in bytes
    uint32_t back = 0;  // where its return goes on, or 0: out of the function it was copied into (a tail call's copy)
};

// A function the runtime has a host version of (in a header of qilin/rt, called as qilin::rt::<function>(Cpu&)): that runs
// first, and where it returns false the lifted body does the rest. It may read r3 to r10 and what the lifted body
// reads, and may leave registers as they were that the body would write: main.cpp checks that no caller reads one.
struct NativeBody {
    const char* include = nullptr;  // its whole line, as check-kit-includes.py looks for it
    const char* function = nullptr;
};

struct LiftInput {
    uint32_t start = 0;
    std::vector<std::pair<uint32_t, ppu::Insn>> insns;  // the instructions reached, by address
    std::vector<InlineCopy> copies;                     // by `at`
    std::vector<JumpTable> tables;
    std::vector<uint32_t> landing_pads;         // where the guest's unwinder enters the function (nothing in it branches there)
    uint32_t falls_into = 0;                    // the next function, if execution runs into it
    std::function<bool(uint32_t)> is_function;  // a known function start (tail and call targets)
    bool keep_pc = false;                       // note each instruction's address in Cpu::pc before it touches memory (for finding faults: slower)
    bool keep_registers = false;                // and write the registers back to the Cpu there too, so a fault's report can show them (slower still)
    // The program's functions' effects (register_effects): a call to one of them writes back and reads again only what
    // it may read or write. Without (or with keep_registers), every call syncs every register.
    const EffectsTable* effects = nullptr;
    // May be called through a register or by the runtime, after which anything the ABI keeps or returns may be read
    // (register_effects). false only where every caller is among the functions given to it.
    bool called_from_outside = true;
    bool rr7_camera_update = false;
    // The C library's memcpy (recognised by its bytes: main.cpp's cmd_lift): lifted as a call of the host's
    // (qilin/rt/native_calls.hpp), the lifted body kept for a call whose two ranges overlap.
    bool native_copy = false;
    NativeBody native;  // any other such function's
    // Where the function decides, before it has written anything but its stack frame, whether it calls at all: also lift
    // the way that doesn't, on its own (lift.cpp's quick_way), run first. For a function whose calls are the exception.
    bool quick_way = false;
    std::set<uint32_t> left_out;  // (of that way: the instructions not in it, where it gives up)
    std::vector<uint32_t> rr7_distance_loads;
    // Host code run before the instruction at an address (main.cpp's heap index): put in after the lifter's own passes
    // over the text, so it may only set locals the lifted code has already written there (and writes again on every
    // way on), and `declarations` goes before the function.
    std::vector<std::pair<uint32_t, std::string>> host_before;
    std::string declarations;
};

struct Lifted {
    bool ok = false;
    std::string code;  // the definition, when ok
    std::string why;   // why not, when !ok: the first instruction outside the slice
    uint32_t why_at = 0;
    bool catches = false;     // has landing pads, so its body is in a try (docs/recompiler-core.md, "C++ exceptions")
    unsigned eh_returns = 0;  // __builtin_eh_return epilogues in it (the guest's unwinder), each lifted as a GuestUnwind throw
    unsigned narrowed = 0;    // calls whose sync its callee's effects narrowed
    bool quick = false;       // its way without a call lifted on its own too (LiftInput::quick_way)
};

std::string fn_name(uint32_t address);  // "fn_00010200"

// Is this instruction in the current slice?
bool in_slice(const ppu::Insn& in, std::string* why = nullptr);

Lifted lift(const LiftInput& f);

// Is the function a writer of graphics commands, as the SDK's library has a hundred: room for its words between the
// context's `current` (+8) and `end` (+4), or else a call through its `callback` (+12), the one kind of call it makes?
bool writes_commands(const LiftInput& f);

// The input for one of Cfg's functions, with the small functions it calls copied into it.
LiftInput lift_input(const Cfg& cfg, const Function& f);

// Every function's effects over the whole program, to a fixed point over its calls. A function that may call through a
// register, call the system or a hook, or throw (__builtin_eh_return's epilogue) may write everything, and reads there
// what any function called so, or any landing pad, may read; one that calls a function not among `functions` or not
// lifted may read and write everything. (A trap doesn't come back: what it would read is nobody's.) Functions that
// aren't lifted have no entry. `after_outside`: what may be read after a function called from outside returns to
// something not among `functions` (the runtime); by default the ABI's kept registers and results.
std::bitset<kRegisterSlots> abi_after_return();
EffectsTable register_effects(const std::vector<LiftInput>& functions, const std::bitset<kRegisterSlots>& after_outside = abi_after_return());

// Each call of `of` (a function lifted as the host's own, lift.hpp's native_copy) and what follows it reading of the
// `watched` registers (those its lifted body would change and the host's leaves as they were) before writing them:
// - `read`: what the caller's own code reads, forward from the call to its returns, through its later calls (a callee
//   may leave a register as it was);
// - `live`: what is read before the caller's next call or return, counting what that call passes of the argument
//   registers (r3-r10, f1-f13, v2-v13) its callee may read (register_effects' reads, but with a call through a
//   register reading the argument registers rather than everything) and the result registers (r3, r4, f1-f4, v2) a
//   return passes. A register the caller didn't set holds nothing under the ABI there, so only `read` is a reliance
//   on what the callee leaves;
// - with `explain`, `where` says where each is first read, passed or returned.
// `unread`: callers whose lifted text the lifter couldn't read (taken to read everything), not in `sites`.
struct ReadAfter {
    struct Site {
        uint32_t at;
        std::bitset<kRegisterSlots> live, read;
        std::string where;
    };
    std::vector<Site> sites;
    std::vector<uint32_t> unread;
};
ReadAfter read_after_return(const std::vector<LiftInput>& functions, uint32_t of, const std::bitset<kRegisterSlots>& watched, bool explain = false);
// The same for several such functions at once: `replaced` and the answers in the same order.
struct Replaced {
    uint32_t start;
    std::bitset<kRegisterSlots> watched;
};
std::vector<ReadAfter> read_after_return(const std::vector<LiftInput>& functions, const std::vector<Replaced>& replaced, bool wanted_where = false);

}  // namespace qilin
