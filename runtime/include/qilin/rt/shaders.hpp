// What the translated shaders give the runtime: every one of the game's
// vertex and fragment programs as SPIR-V, found by its key.
//
// `qilin shaders <game> --out <folder>` writes the definitions
// (shaders.cpp) from the player's own copy; they are never part of this
// repository. What each program expects of the renderer is
// recomp/src/rsx_spirv.hpp's.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace qilin::rt {

// Give an alternate fragment shader its own pipeline key, while preserving the keys of the original shaders.
constexpr uint64_t fragment_texture_key(uint64_t program_key, uint32_t cube_textures) {
    return program_key ^ (0x9e3779b97f4a7c15ull * (1ull + cube_textures));
}

// How many forms a program can have, the plain one among them (rsx_spirv.hpp's Variant), and the number of the one round a
// cylinder, which a vertex and a fragment program are always drawn in together, and of a vertex program's for points of a size.
inline constexpr unsigned kShaderForms = 6, kWrapForm = 4, kPointsForm = 5;

struct TranslatedShader {
    uint64_t key;      // the microcode hash (inline constants left out), adjusted for alternate texture dimensions
    bool vertex;
    uint32_t address;  // where its compiled form lies in the program
    const uint32_t* spirv;
    size_t spirv_words;
    uint32_t inputs, outputs, textures, cube_textures;
    const uint32_t* constant_slots;  // a fragment program's inline constants: each one's offset in its microcode, in bytes
    size_t constant_slot_count;
    // Its forms for draw state the plain one can't serve, by number (rsx_spirv.hpp's Variant: 0 is the plain one, `spirv`;
    // a fragment program's 1 has flat colours, 2 two-sided ones, 3 both; a vertex program's 1 writes clip distances, 2 is the motion form;
    // either's 4 is the one round a cylinder; a vertex program's 5 gives points a size), each
    // null where the program has none (it needs none, or nothing draws with it;
    // or the table was written before there was such a form).
    const uint32_t* variant_spirv[kShaderForms];
    size_t variant_words[kShaderForms];
    uint32_t clip_planes;  // a vertex program's: the user clip planes whose distances it writes (bit n for plane n)
    // A vertex program's constants read, [first, end): all 468 if it indexes them; end 0 where not known (a table written
    // before they were recorded) or none are read, when the renderer gives it all of them.
    uint32_t constants_first, constants_end;
    std::optional<uint64_t> texture_source_key{};  // the original shader's key for an alternate texture form
};

extern const TranslatedShader kTranslatedShaders[];
extern const size_t kTranslatedShaderCount;

}  // namespace qilin::rt
