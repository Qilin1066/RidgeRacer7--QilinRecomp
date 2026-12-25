// The SPU lifter: one function of one SPU program, as the control-flow pass
// found it (spu_cfg.hpp), to a C++ function.
//
// The shape is the PPU lifter's (lift.hpp), and simpler: an SPU has no
// condition register and no table of contents, calls are `brsl` and returns
// `bi $0`. A lifted function is `void fn_XXXXX(Spu& s)`. The registers it
// uses are locals: within a function they live in the host's vector
// registers. Those it needs from its caller are read from the Spu at its
// start; before a call, tail call or return, those it changed that anything
// after may read are written back; after a call, those the callee may have
// changed that are still needed are read again (SpuCfg::sync, from the whole
// program's flow; a branch through a register counts as reading and changing
// all). Each instruction is one call of a helper in
// runtime/include/qilin/rt/spu.hpp. Constants are followed through the
// function (`ilhu` then `iohl` is one constant, and a load from the program's
// read-only data is the data), so a shuffle by a known control is the host's
// own; and the compiler's moves are copies.
// A register whose preferred word is read has that word in a local of its
// own too (`p3`), made from its operands' words where that is cheaper than
// from the vector: sums, compares, and the word a pointer points at.
//
// A program's functions call each other by name. A branch through a
// register goes to `call(s, target, pc)`, which the program's file defines:
// a switch over its function starts. Channels and stops go to the Spu's
// hooks. As with the PPU, a function is lifted whole or not at all:
// `spu_in_slice` says which instructions the lifter knows.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "spu.hpp"
#include "spu_cfg.hpp"

namespace qilin {

struct SpuLifted {
    bool ok = false;
    std::string code;  // the definition, when ok
    std::string why;   // why not, when !ok
    uint32_t why_at = 0;
    bool host_loops = false;  // it calls host versions of its loops: its file includes qilin/rt/spu_loops.hpp
};

// "fn_03010": a function's name in its program's lifted code.
std::string spu_fn_name(uint32_t address);

// Whether the lifter knows this instruction. `why`, if given, is set when it doesn't.
bool spu_in_slice(const spu::Insn& in, std::string* why = nullptr);

SpuLifted spu_lift(const SpuCfg& cfg, const SpuFunction& f);

// One instruction that is not a branch, as the line the lifter writes for it: for the lifter's own
// test, which runs single instructions. Nothing if the lifter doesn't know it, or it is a branch.
std::optional<std::string> spu_lift_one(const spu::Insn& in, uint32_t pc);

}  // namespace qilin
