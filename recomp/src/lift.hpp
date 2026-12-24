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
};
using EffectsTable = std::unordered_map<uint32_t, RegisterEffects>;

struct LiftInput {
    uint32_t start = 0;
    std::vector<std::pair<uint32_t, ppu::Insn>> insns;  // the instructions reached, by address
    std::vector<JumpTable> tables;
    std::vector<uint32_t> landing_pads;         // where the guest's unwinder enters the function (nothing in it branches there)
    uint32_t falls_into = 0;                    // the next function, if execution runs into it
    std::function<bool(uint32_t)> is_function;  // a known function start (tail and call targets)
    bool keep_pc = false;                       // note each instruction's address in Cpu::pc before it touches memory (for finding faults: slower)
    bool keep_registers = false;                // and write the registers back to the Cpu there too, so a fault's report can show them (slower still)
    // The program's functions' effects (register_effects): a call to one of them writes back and reads again only what
    // it may read or write. Without (or with keep_registers), every call syncs every register.
    const EffectsTable* effects = nullptr;
    bool rr7_camera_update = false;
    // The C library's memcpy (recognised by its bytes: main.cpp's cmd_lift): lifted as a call of the host's
    // (qilin/rt/native_calls.hpp), the lifted body kept for a call whose two ranges overlap.
    bool native_copy = false;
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
};

std::string fn_name(uint32_t address);  // "fn_00010200"

// Is this instruction in the current slice?
bool in_slice(const ppu::Insn& in, std::string* why = nullptr);

Lifted lift(const LiftInput& f);

// The input for one of Cfg's functions.
LiftInput lift_input(const Cfg& cfg, const Function& f);

// Every function's effects over the whole program, to a fixed point over its calls. A function that may call through a
// register, call the system, call a hook, throw (__builtin_eh_return's epilogue), or that has landing pads, or that
// calls a function not among `functions` or not lifted, may read and write everything. (A trap doesn't come back:
// what it would read is nobody's.) Functions that aren't lifted have no entry.
EffectsTable register_effects(const std::vector<LiftInput>& functions);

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

}  // namespace qilin
