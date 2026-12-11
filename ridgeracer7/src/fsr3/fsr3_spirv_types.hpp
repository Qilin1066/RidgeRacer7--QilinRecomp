// FSR 3.1.6 (AMD FidelityFX SDK v2.4.0, MIT: third_party.txt): what
// tools/fsr3_sdk.py records beside each pass's SPIR-V in fsr3_upscale_spirv.inc
// and fsr3_fg_spirv.inc. Include those inside this namespace, after this header.
#pragma once

#include <cstdint>

namespace rr7::fsr3 {

// The Vulkan descriptor type of a binding.
enum Fsr3BindingKind : uint8_t {
    FSR3_SAMPLED,         // VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE (a Texture2D)
    FSR3_STORAGE_IMAGE,   // VK_DESCRIPTOR_TYPE_STORAGE_IMAGE (a RWTexture2D, format unknown)
    FSR3_UNIFORM,         // VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER (a cbuffer, D3D packing)
    FSR3_SAMPLER,         // VK_DESCRIPTOR_TYPE_SAMPLER
    FSR3_STORAGE_BUFFER,  // VK_DESCRIPTOR_TYPE_STORAGE_BUFFER (a [RW]StructuredBuffer)
};

struct Fsr3Binding {
    uint8_t set, binding, kind;
};

}  // namespace rr7::fsr3
