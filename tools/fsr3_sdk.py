"""Compile AMD FidelityFX FSR 3.1.6 (FidelityFX SDK v2.4.0, MIT) to SPIR-V.

Writes, into --out (the runtime builds no shaders; the files aren't committed:
CMake fetches the published ones, pinned in ridgeracer7/src/fsr3/third_party.txt,
whose SHA-256s are updated when they're rebuilt):
  fsr3_upscale_spirv.inc  every upscaler pass but the debug view, in an LDR and
                          an HDR variant where the two differ;
  fsr3_fg_spirv.inc       every frame-generation pass (optical flow, then frame
                          interpolation) but the debug view.
Each pass is emitted as fsr3_<pass>[] (the SPIR-V words), fsr3_<pass>_local_size[3],
fsr3_<pass>_bindings[] ({set, binding, kind}, read back from the SPIR-V) and
fsr3_<pass>_names[] (the HLSL name of each binding, in the same order).

The SDK files and DXC are fetched from GitHub at the versions pinned below and
checked against their SHA-256s. Run from anywhere:

    python3 tools/fsr3_sdk.py [--work DIR] [--out DIR] [--dxc PATH] [--spirv-val PATH]

--work holds the downloads (default build/fsr3_sdk), --out the output (default
build/fsr3_sdk/out). spirv-val (SPIRV-Tools, in
the Vulkan SDK) checks each module when it's given or on PATH. --pin prints the
SHA-256 table for the files the passes include, for updating the pins."""
import argparse
import hashlib
import io
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

from shader_build_common import checked_words, write_bytes, write_generated

ROOT = Path(__file__).resolve().parents[1]

SDK_TAG = "v2.4.0"
SDK_COMMIT = "7539ae8b6568ad29ed78a753404351daf3b5cca7"
SDK_RAW = f"https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/{SDK_COMMIT}/"

DXC_VERSION = "v1.10.2611"
DXC = {
    "Windows": ("https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.10.2611/dxc_2026_11_26.zip",
                "c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113", "bin/x64/dxc.exe"),
    "Linux": ("https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.10.2611/linux_dxc_2026_11_25.x86_x64.tar.gz",
              "71ee050836a94a9086dd8dfae37c7aa82e7bec55743f4601c3c38d6fb648f005", "bin/dxc"),
}

K = "Kits/FidelityFX/"
UP = K + "upscalers/fsr3/"
FG = K + "framegeneration/fsr3/"

# Every file the passes include, with its SHA-256 (python3 tools/fsr3_sdk.py --pin).
FILES = {
    "Kits/FidelityFX/docs/license.md": "32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb",
    "Kits/FidelityFX/api/internal/gpu/ffx_common_types.h": "30b4f299e48eddaa64d9ad56c259fc13688fa5bc5735475c84d9ae10fd94907c",
    "Kits/FidelityFX/api/internal/gpu/ffx_core.h": "db3268fc71b7663ca4b51504998602dde9e91262385efbf81acdc9a790133a4d",
    "Kits/FidelityFX/api/internal/gpu/ffx_core_cpu.h": "f22644d3942e7ae05c9986d93e8c1527effb9741e4f6e4766d15a6be40cee96f",
    "Kits/FidelityFX/api/internal/gpu/ffx_core_gpu_common.h": "2df061c94b04bb4dedb6931a9e8241c1aa94eae826c506a75851a7f72ea4f4e8",
    "Kits/FidelityFX/api/internal/gpu/ffx_core_gpu_common_half.h": "1f7368a8cd327c87c6b8031cf8c2aa32a6c46bb39d8fadf151212dcfd5d61900",
    "Kits/FidelityFX/api/internal/gpu/ffx_core_hlsl.h": "c14a6bcb12f40284412b54c584bc86d424e5231fc579211008bcda547c3d5d05",
    "Kits/FidelityFX/api/internal/gpu/ffx_core_portability.h": "217281792d09b88ad122055a6361a9303ccbce22238172fa6b30df7978d38968",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation.h": "720ae3c8ffd4ead803128d47f56c67e66fa0d926f271794ad4c8210cbf81b010",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_callbacks_hlsl.h": "b2c7644b206d538fbcac2e4f1b35b3af7fc75b63f3ac38b270070ffe12c1693b",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_common.h": "5779ae7b19938d820ce2beb25a1d47620d4f34c330de8ec6e8c1b30da96f2533",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid.h": "b0fb4338ea5c4b15de71e22e882a5d1c48b9c4b1ac74edd49d519c39c52d8a6a",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_compute_inpainting_pyramid.h": "4dfec81e9da16484c5a71e1b507cddce6ad6f8b3908bc5ebafd2a355bfef928e",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_disocclusion_mask.h": "e156ca8598ef92fa6925bfa51932668a558692a3fe361117f3308ebe2ba87733",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_game_motion_vector_field.h": "0483ed3d215cea3238a4f2b4b320bd86f2444e389b72f8844b5d23c412592dc1",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_inpainting.h": "46f5a5fe4188565a2fe30a5c00c7d1996f1c4a50f751f608dc1ea026b542aa57",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_optical_flow_vector_field.h": "7fde4ed3c927457a2f5ebaa18bad50e20f282e3d3622be2b3c73cb5498fa28c8",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_reconstruct_dilated_velocity_and_previous_depth.h": "891192c74a20a06d5f83257f02b8b70c1837eb08e18acd113da3cc96f6962d7c",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_reconstruct_previous_depth.h": "a88e3c02a913d174f0db13e260c03cac356db1296b8aeef45f5d23432da0faf5",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_resources.h": "f36b388fc733363fff0e0007d16ac69a9ee16eb3eb4357d9e68261208a0e2156",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/ffx_frameinterpolation_setup.h": "2fb61ed0264534f254465e69763b190e7ff8953696fe1264c2e3a0b498ff7758",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_callbacks_hlsl.h": "4fc10dd23ac5d923309f05a6f476e760d97c89f45cc6947ffe3417fac0f4d7fe",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_common.h": "8eb5ac2032c2a9b3c6bdcc9badd1034c41f9d8ffc1cb57c52ad7c726ff3b7667",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_compute_luminance_pyramid.h": "054f800edb3ef704e8df631d4b7eb979e25da307cd69cb6e4491b8d2caa64f8b",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_compute_optical_flow_v5.h": "513841786f7ab3cc81dd62f49851660b61f1d6d37912b4317f4401ff9fb0825b",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_compute_scd_divergence.h": "a4e57ff611e85b7e436e8f27fd201f9e76fcf75bdb19d22c46b64d7e414b8ce3",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_filter_optical_flow_v5.h": "acd462dfe85d1487b74c727abfaf311602fbd47c6d7a88e0b86713a50cd8904d",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_generate_scd_histogram.h": "2f01747c9784055836449cc6d5ee72da6a35edea75d1840d0ec8c1928391a2c9",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_prepare_luma.h": "611da9fef5880103a49e3e0864c6ca8e39675a90137a84dacdbc387a7e761e9b",
    "Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/ffx_opticalflow_scale_optical_flow_advanced_v5.h": "73a40e7419edb3b4df539d5e8bf980995a9a018850bcf7db0aa37f0356dc9b3e",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass.hlsl": "d77fc8b7964541ead4f949dd0aaf14f7074cb6c1353eaa4d28544bfbfb22e6d0",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_compute_inpainting_pyramid_pass.hlsl": "6110c2e9c124cbffbfeb8ce1be2f3af659396b926e7f23087977f441940722b0",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_disocclusion_mask_pass.hlsl": "f3d4fb828e41acde4231b2e84a82598c1b0478cfec9eeb246cc29c77ef7dd60c",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_game_motion_vector_field_pass.hlsl": "24f81f154caa8fc5d16e85f88ff95c57e6efc3687cb22cd617b84fc0ceea7be1",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_inpainting_pass.hlsl": "a7b76063cbc089568ba479cc9338831cb23a4c090ff7740c8271baca15c18135",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_optical_flow_vector_field_pass.hlsl": "db91ea6099a46e9c741422e579a67d37ddcfc456750246d6d6666edaf3077f8a",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_pass.hlsl": "cb6dfea9d25e8261b8599b0cbeefe1ab82625d7219d81b14955c34c57ebe324a",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_reconstruct_and_dilate_pass.hlsl": "3837cb9a4189066a008fee398dd06e563d100a10b7df4a7689394b2a3b95e6bf",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_reconstruct_previous_depth_pass.hlsl": "4d3f1e123777dd54734f469aee71487a9de1cce11da877e2247f6fcbc8e6caab",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_setup_pass.hlsl": "3fe17accbd59a33209893475c8e3016ca66614e370f09c4eab848a557ac36685",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_compute_luminance_pyramid_pass.hlsl": "40b219141c1f76db05b21cb317fdd82473b543cc98c579d1e1535882339b050f",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.hlsl": "b7c96ac4f49ccac1019c07c16675ace639d16c5e09587060388a9f9ee60ef25b",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_compute_scd_divergence_pass.hlsl": "c5503f08a736542bfafffaf8c8864ab341eb4d4f7d02b6ec4cea2d31d6a7e0ce",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_filter_optical_flow_pass_v5.hlsl": "f7c976b33f59c62c5107c79a2af605ce6c224c557b25239d18bd82cb42b60d83",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_generate_scd_histogram_pass.hlsl": "c7763a1c7967d466aa6c17e6fd4efc3f52ca940ca804f7b569ccd0b79ecb7a3c",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_prepare_luma_pass.hlsl": "456d647ef971d55984fbe4c46ef34b696a2fb4f7256f13da1c67f6bbf15ee196",
    "Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_scale_optical_flow_advanced_pass_v5.hlsl": "35dde5a6a349b377f125a47fc8853b203ee01ca908cc8b5565e8a3984139d278",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr1/ffx_fsr1.h": "328ee880b26f400f7d8e59ffcdf55b83ae71d6de759e72f106a3c8cfc0d4cc8e",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_accumulate.h": "d3d47fbf9c83bddbeb6f0d0f05f648b739a7edfaee287ea38fb18bf53ed478a3",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h": "61bf134d78b72ab81a7e39ce9481d73027f91941137bb6d69e4354830b476901",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_common.h": "b4ee5b5dbf10df0e81d704cfff92507231fb3e3b93f06b9bfa8490f316e7bb66",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_instability.h": "ea921c3af883fa5ef20d214749b269d793668ea916d97a749dd86c3320ad1d46",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h": "3f3362c5115688ad5a868c497c4ce45d0e0019cac51dac277e2f918dac76c242",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h": "12e14745f8da1df56546873726c6f5ea10e26a944ebaff982fa10f18084280bb",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h": "1346c7dd03c39430bcac4e482fb4a33b3e45af76ecfb214cd61b833b036c59ee",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_rcas.h": "7942c22fdaafaaf7648c20877104160e76d3fa2ab810a7f763e906bf7e3c36ba",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h": "2d6f878fd59444d767ff02214256ed93e8fd3a5b4b423bd1a90c9821b757b327",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h": "4190a25578ed28f56a83b1ed3c1cbd239cf73b622ff4819b8e8fc89e3eade433",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_sample.h": "4446848fedae924d28235839c5d2884c3daaa9f02d34f64912a96b670d285f03",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change.h": "09097c77256ce5a0a43c286eb3d6e2a5568be7905d9b7374058135df18c2210e",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change_pyramid.h": "69c7d21737ff16affe10fe27053b762debe535f304a451832dc20beadfe56301",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_upsample.h": "ccff9b22f7051b864d46d1d11a8efd0a0b8dd96d0cb2b94515e61df579deaf60",
    "Kits/FidelityFX/upscalers/fsr3/include/gpu/spd/ffx_spd.h": "4d3b02d58b215f7d0d3fcdc4cabfa8f2cd03a8efdde12f770c2142b1ccc81033",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_accumulate_pass.hlsl": "a9970dd929cda29a15acf1546a999db2ad2c49d8bf5a58a93797db09cbaf4fb1",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_autogen_reactive_pass.hlsl": "aca5c8f4ea09bd799a907319b4f8b57db254f085a48a3968e83d0e3f548bf199",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_luma_instability_pass.hlsl": "5f2d50ea07bc46d9d27adc508ab013c6dc5137d4be67626ffaf4ef2593f5698a",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_luma_pyramid_pass.hlsl": "3d5be83c9d7ec601af52708788a8fc991c529a2e29fe4e340dc4b840a7154bc4",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_prepare_inputs_pass.hlsl": "5312aed3cb16d0d639b33b9d36476d253e58342df2d7d2030ba5690a982f40d6",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_prepare_reactivity_pass.hlsl": "27b2f4ee4aca425d4e7b60925e80a4aae7057781044d08db4cacae3d183565d3",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_rcas_pass.hlsl": "699fb6c19ceb57ebdffaedb2c50d9b1a6d4e9990ddd383056e70346aa484079d",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_shading_change_pass.hlsl": "30ae2b27d3a3fc520510be169e50a1a5ec937b505ee0a169fa82293e81c0e0eb",
    "Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_shading_change_pyramid_pass.hlsl": "76b0e8fb9b9ead2516db1efb4239116c2ca0973c1c589d86f25a5adc6f8c17e4",
}

# Register classes are moved apart so that no two share a Vulkan binding.
SHIFTS = {"b": 0, "s": 8, "t": 16, "u": 64}

UP_FIXED = {
    "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS": 1,  # motion at render resolution
    "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS": 0,
    "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH": 0,
    "FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE": 0,  # the reference filter, as AMD picks off RDNA
}
FG_FIXED = {
    "FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS": 1,
    "FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS": 0,
    "FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH": 0,
}

# (name, source, extra defines)
UP_PASSES = [
    ("prepare_inputs", "ffx_fsr3upscaler_prepare_inputs_pass", {}),
    ("luma_pyramid", "ffx_fsr3upscaler_luma_pyramid_pass", {}),
    ("shading_change_pyramid", "ffx_fsr3upscaler_shading_change_pyramid_pass", {}),
    ("shading_change", "ffx_fsr3upscaler_shading_change_pass", {}),
    ("prepare_reactivity", "ffx_fsr3upscaler_prepare_reactivity_pass", {}),
    ("luma_instability", "ffx_fsr3upscaler_luma_instability_pass", {}),
    ("accumulate", "ffx_fsr3upscaler_accumulate_pass", {"FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING": 0}),
    ("accumulate_sharpen", "ffx_fsr3upscaler_accumulate_pass", {"FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING": 1}),
    ("rcas", "ffx_fsr3upscaler_rcas_pass", {}),
    ("autogen_reactive", "ffx_fsr3upscaler_autogen_reactive_pass", {}),
]
FG_PASSES = [
    ("of_prepare_luma", "ffx_opticalflow_prepare_luma_pass"),
    ("of_compute_luminance_pyramid", "ffx_opticalflow_compute_luminance_pyramid_pass"),
    ("of_generate_scd_histogram", "ffx_opticalflow_generate_scd_histogram_pass"),
    ("of_compute_scd_divergence", "ffx_opticalflow_compute_scd_divergence_pass"),
    ("of_compute_optical_flow", "ffx_opticalflow_compute_optical_flow_advanced_pass_v5"),
    ("of_filter_optical_flow", "ffx_opticalflow_filter_optical_flow_pass_v5"),
    ("of_scale_optical_flow", "ffx_opticalflow_scale_optical_flow_advanced_pass_v5"),
    ("fi_reconstruct_and_dilate", "ffx_frameinterpolation_reconstruct_and_dilate_pass"),
    ("fi_setup", "ffx_frameinterpolation_setup_pass"),
    ("fi_reconstruct_previous_depth", "ffx_frameinterpolation_reconstruct_previous_depth_pass"),
    ("fi_game_motion_vector_field", "ffx_frameinterpolation_game_motion_vector_field_pass"),
    ("fi_optical_flow_vector_field", "ffx_frameinterpolation_optical_flow_vector_field_pass"),
    ("fi_disocclusion_mask", "ffx_frameinterpolation_disocclusion_mask_pass"),
    ("fi_interpolation", "ffx_frameinterpolation_pass"),
    ("fi_inpainting_pyramid", "ffx_frameinterpolation_compute_inpainting_pyramid_pass"),
    ("fi_inpainting", "ffx_frameinterpolation_inpainting_pass"),
    ("fi_game_vector_field_inpainting_pyramid", "ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass"),
]


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def download(url):
    req = urllib.request.Request(url, headers={"User-Agent": "fsr3_sdk.py"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def roots():
    return [f"{UP}internal/shaders/{src}.hlsl" for _, src, _ in UP_PASSES] + \
           [f"{FG}internal/shaders/{src}.hlsl" for _, src in FG_PASSES]


def fetch_sdk(src, pinning):
    """Fetches the pinned files into src (or, pinning, the include closure of the passes)."""
    # (Pinning keeps the licence too: it isn't in the shaders' includes, and a table pasted from --pin fetched without it.)
    todo = list(FILES) if not pinning else roots() + [K + "docs/license.md"]
    seen = {}
    while todo:
        rel = todo.pop()
        if rel in seen:
            continue
        path = src / rel
        data = path.read_bytes() if path.is_file() else None
        if data is None or (not pinning and sha256(data) != FILES[rel]):
            data = download(SDK_RAW + rel)
            if not pinning and sha256(data) != FILES[rel]:
                sys.exit(f"{rel}: downloaded SHA-256 {sha256(data)}, expected {FILES[rel]}")
            path.parent.mkdir(parents=True, exist_ok=True)
            write_bytes(path, data)
        seen[rel] = sha256(data)
        if not pinning:
            continue
        for inc in re.findall(rb'^\s*#\s*include\s+"([^"]+)"', data, re.M):
            inc = inc.decode()
            for base in (Path(rel).parent, Path(K + "api/internal/gpu"), Path(UP + "include/gpu"), Path(FG + "include/gpu")):
                cand = os.path.normpath(base / inc).replace(os.sep, "/")
                if cand == ".." or cand.startswith(("../", "/")) or ":" in cand:
                    raise ValueError(f"{rel}: include {inc!r} escapes the SDK")
                if cand in seen or cand in todo:
                    break
                if probe(src, cand):
                    todo.append(cand)
                    break
    return seen


def probe(src, rel):
    """Whether rel exists in the SDK: GLSL-only and console headers don't."""
    if (src / rel).exists():
        return True
    try:
        data = download(SDK_RAW + rel)
    except urllib.error.HTTPError as error:
        if error.code == 404:
            return False
        raise
    (src / rel).parent.mkdir(parents=True, exist_ok=True)
    write_bytes(src / rel, data)
    return True


def fetch_dxc(work):
    system = platform.system()
    if system not in DXC:
        sys.exit("no pinned DXC for this OS: pass --dxc")
    url, digest, exe = DXC[system]
    library = Path(exe).with_name("dxcompiler.dll") if system == "Windows" else Path("lib/libdxcompiler.so")
    cache = work / f"dxc-{DXC_VERSION}"
    installed = cache / "installed"

    def complete(folder):
        return all(path.is_file() and path.stat().st_size > 0 for path in (folder / exe, folder / library))

    for folder in (installed, cache):
        if complete(folder):
            return str(folder / exe)
    data = download(url)
    if sha256(data) != digest:
        sys.exit(f"{url}: SHA-256 mismatch")
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=cache, prefix=".extract-") as scratch:
        root = Path(scratch) / "dxc"
        root.mkdir()
        if url.endswith(".zip"):
            with zipfile.ZipFile(io.BytesIO(data)) as z:
                z.extractall(root)
        else:
            with tarfile.open(fileobj=io.BytesIO(data)) as t:
                t.extractall(root, filter="data")
        if not complete(root):
            raise ValueError(f"{url}: the DXC archive lacks the compiler or its library")
        os.chmod(root / exe, 0o755)
        try:
            root.rename(installed)
        except OSError:
            if not complete(installed):
                raise
    return str(installed / exe)


def compile_pass(dxc, src, hlsl, defines, tmp):
    gpu = [src / K / "api/internal/gpu", src / UP / "include/gpu", src / FG / "include/gpu"]
    out = tmp / "out.spv"
    out.unlink(missing_ok=True)
    cmd = [dxc, "-spirv", "-fspv-target-env=vulkan1.1", "-T", "cs_6_2", "-E", "CS", "-HV", "2021", "-O3",
           "-fvk-use-dx-layout",
           # Unknown storage-image formats, so a view of any format binds (DXC's own would be named from the
           # HLSL type: a float4 is Rgba32f). DXC's validator rejects them on atomic images: see image_formats.
           "-fspv-use-unknown-image-format", "-Vd", "-Fo", str(out)]
    for reg, shift in SHIFTS.items():
        cmd += [f"-fvk-{reg}-shift", str(shift), "0"]
    # SPD's quad operations would need VK_KHR_compute_shader_derivatives: it uses shared memory instead.
    for k, v in {"FFX_GPU": 1, "FFX_HLSL": 1, "FFX_HALF": 0, "FFX_SPD_NO_WAVE_OPERATIONS": 1, **defines}.items():
        cmd.append(f"-D{k}={v}")
    for d in gpu:
        cmd += ["-I", str(d)]
    cmd.append(str(src / hlsl))
    r = subprocess.run(cmd, capture_output=True, encoding="utf-8", errors="replace")
    if r.returncode:
        sys.exit(f"dxc failed on {hlsl} {defines}:\n{r.stdout}{r.stderr}")
    spv = image_formats(widen_writes(out.read_bytes()))
    out.write_bytes(spv)
    return spv


# Minimum lengths for the instructions inspected or rewritten below.
_MIN_WORDS = {5: 3, 16: 3, 17: 2, 21: 4, 22: 3, 23: 4, 25: 9, 26: 2,
              27: 3, 28: 4, 29: 3, 30: 2, 32: 4, 43: 4, 59: 4, 60: 6,
              61: 4, 71: 3, 98: 5, 99: 4}


def decode_spirv(spv):
    if len(spv) % 4:
        raise ValueError("FSR3: compiler output is missing a complete SPIR-V word")
    words = checked_words(struct.unpack(f"<{len(spv) // 4}I", spv), "FSR3")
    offset = 5
    while offset < len(words):
        op, count = words[offset] & 0xFFFF, words[offset] >> 16
        if count < _MIN_WORDS.get(op, 1):
            raise ValueError(f"FSR3: instruction {op} at word {offset} is missing operands")
        offset += count
    return words


def widen_writes(spv):
    """Frame interpolation writes rw_output as a float3 (RWTexture2D<float3>), which leaves alpha
    undefined in an RGBA view (VUID-vkCmdDispatch-OpImageWrite-08795). This makes every
    3-component float write to a storage image a 4-component one with alpha 1."""
    words = list(decode_spirv(spv))
    bound = words[3]
    float32 = vec4 = one = None
    vec3, result_type, writes = set(), {}, []
    i = 5
    while i < len(words):
        op, n = words[i] & 0xFFFF, words[i] >> 16
        if op == 22 and words[i + 2] == 32:  # OpTypeFloat 32
            float32 = (words[i + 1], i + n)
        elif op == 23 and float32 and words[i + 2] == float32[0]:  # OpTypeVector of float
            if words[i + 3] == 3:
                vec3.add(words[i + 1])
            elif words[i + 3] == 4:
                vec4 = words[i + 1]
        elif op == 43 and float32 and words[i + 1] == float32[0] and words[i + 3] == 0x3F800000:
            one = words[i + 2]  # OpConstant float 1.0
        elif op == 99:  # OpImageWrite image coordinate texel
            writes.append(i)
        elif n >= 3 and words[i + 1] in vec3:
            # Typed result instructions carry the type ID first. An OpStore
            # can use the same value ID without defining its type again.
            result_type[words[i + 2]] = words[i + 1]
        i += n
    widen = [at for at in writes if result_type.get(words[at + 3]) in vec3]
    if not widen:
        return spv
    extra = []
    if vec4 is None:
        vec4, bound = bound, bound + 1
        extra += [(4 << 16) | 23, vec4, float32[0], 4]
    if one is None:
        one, bound = bound, bound + 1
        extra += [(4 << 16) | 43, float32[0], one, 0x3F800000]
    out, last = [], 0
    for at in widen:  # before each write: %w = OpCompositeConstruct %v4float %texel %float_1
        out += words[last:at] + [(5 << 16) | 80, vec4, bound, words[at + 3], one]
        words[at + 3] = bound
        bound, last = bound + 1, at
    out += words[last:]
    words = out[:float32[1]] + extra + out[float32[1]:]
    words[3] = bound
    return struct.pack(f"<{len(words)}I", *words)


def image_formats(spv):
    """Gives the storage images used atomically the format atomics need (R32ui or R32i),
    and declares the capabilities that reading and writing the others then need."""
    words = list(decode_spirv(spv))
    images, ints, ptrs, var_type, loaded, atomic, caps = {}, {}, {}, {}, {}, set(), set()
    accesses = []  # (capability, image type)
    first_cap = None
    i = 5
    while i < len(words):
        op, n = words[i] & 0xFFFF, words[i] >> 16
        if op == 17:  # OpCapability
            caps.add(words[i + 1])
            first_cap = i if first_cap is None else first_cap
        elif op == 21:  # OpTypeInt
            ints[words[i + 1]] = words[i + 3]
        elif op == 25 and words[i + 7] == 2:  # OpTypeImage, Sampled 2: a storage image
            images[words[i + 1]] = i
        elif op == 32:  # OpTypePointer
            ptrs[words[i + 1]] = words[i + 3]
        elif op == 59:  # OpVariable
            var_type[words[i + 2]] = ptrs.get(words[i + 1])
        elif op == 61:  # OpLoad
            loaded[words[i + 2]] = words[i + 1]
        elif op == 60:  # OpImageTexelPointer
            atomic.add(var_type.get(words[i + 3]))
        elif op == 98:  # OpImageRead
            accesses.append((55, loaded.get(words[i + 3])))
        elif op == 99:  # OpImageWrite
            accesses.append((56, loaded.get(words[i + 1])))
        i += n
    for image in atomic & images.keys():
        at = images[image]
        if words[at + 8] == 0:
            if words[at + 2] not in ints:
                sys.exit("an atomic image of floats")
            words[at + 8] = 24 if ints[words[at + 2]] else 33  # R32i, R32ui
    need = sorted({cap for cap, image in accesses if image in images and words[images[image] + 8] == 0} - caps)
    for cap in need:  # StorageImageReadWithoutFormat, StorageImageWriteWithoutFormat
        words[first_cap:first_cap] = [(2 << 16) | 17, cap]
    return struct.pack(f"<{len(words)}I", *words)


KINDS = ("FSR3_SAMPLED", "FSR3_STORAGE_IMAGE", "FSR3_UNIFORM", "FSR3_SAMPLER", "FSR3_STORAGE_BUFFER")


def reflect(spv):
    """Returns (local size, [(set, binding, kind, name)]) from a SPIR-V module."""
    words = decode_spirv(spv)
    names, deco, types, ptrs, variables, block = {}, {}, {}, {}, [], set()
    local = None
    i = 5
    while i < len(words):
        op, n = words[i] & 0xFFFF, words[i] >> 16
        a = words[i + 1:i + n]
        if op == 5:  # OpName
            names[a[0]] = struct.pack(f"<{n - 2}I", *a[1:]).split(b"\0")[0].decode()
        elif op == 16 and a[1] == 17:  # OpExecutionMode LocalSize
            local = tuple(a[2:5])
        elif op == 71:  # OpDecorate
            if a[1] in (33, 34):
                if len(a) < 3:
                    raise ValueError("FSR3: incomplete descriptor decoration")
                deco.setdefault(a[0], {})[a[1]] = a[2]
            elif a[1] == 3:  # BufferBlock
                block.add(a[0])
        elif op in (25, 26, 27, 28, 29, 30):
            types[a[0]] = (op, a[1:])
        elif op == 32:  # OpTypePointer
            ptrs[a[0]] = (a[1], a[2])
        elif op == 59:  # OpVariable
            variables.append((a[0], a[1], a[2]))
        i += n
    out = []
    for ptype, var, storage in variables:
        if var not in deco or 33 not in deco[var]:
            continue
        t = ptrs[ptype][1]
        if types.get(t, (0,))[0] in (28, 29):
            sys.exit(f"{names.get(var)}: descriptor arrays aren't handled")
        op, args = types.get(t, (0, ()))
        if storage == 0 and op == 25:
            if args[1] == 5:  # Dim Buffer
                sys.exit(f"{names.get(var)}: texel buffers aren't handled")
            kind = 0 if args[5] == 1 else 1
        elif storage == 0 and op == 26:
            kind = 3
        elif storage == 2 and t not in block:
            kind = 2
        elif storage in (2, 12):
            kind = 4
        else:
            sys.exit(f"{names.get(var)}: unhandled resource (storage {storage}, type op {op})")
        out.append((deco[var].get(34, 0), deco[var][33], kind, names.get(var, f"id{var}")))
    out.sort()
    seen = set()
    for s, b, _, name in out:
        if (s, b) in seen:
            sys.exit(f"{name}: binding {s}.{b} used twice")
        seen.add((s, b))
    if local is None or len(local) != 3 or any(size == 0 for size in local):
        raise ValueError("FSR3: compute shader has no valid local workgroup size")
    return local, out


def emit(lines, name, spv, local, binds, note):
    lines.append(f"// {note}")
    lines.append(f"static const uint32_t fsr3_{name}[] = {{")
    words = struct.unpack(f"<{len(spv) // 4}I", spv)
    for j in range(0, len(words), 8):
        lines.append("    " + " ".join(f"0x{w:08x}," for w in words[j:j + 8]))
    lines.append("};")
    lines.append(f"static const uint32_t fsr3_{name}_local_size[3] = {{{local[0]}, {local[1]}, {local[2]}}};")
    lines.append(f"static const Fsr3Binding fsr3_{name}_bindings[] = {{")
    lines += [f"    {{{s}, {b}, {KINDS[k]}}}," for s, b, k, _ in binds]
    lines.append("};")
    lines.append(f"static const char* const fsr3_{name}_names[] = {{")
    lines += [f"    {c_string(n)}," for *_, n in binds]
    lines.append("};")
    lines.append("")


def c_string(text):
    return '"' + "".join(chr(byte) if 32 <= byte <= 126 and byte not in (34, 92)
                         else f"\\{byte:03o}" for byte in text.encode("utf-8")) + '"'


def header(what):
    return ["// Generated by tools/fsr3_sdk.py from AMD FidelityFX SDK " + SDK_TAG + " (MIT);",
            f"// {what}. DXC {DXC_VERSION}, Vulkan 1.1, D3D cbuffer packing,",
            "// storage images of unknown format (but atomic ones: R32ui/R32i). Don't edit.",
            "// Include fsr3_spirv_types.hpp first, then this inside a namespace.", ""]


def defs(d):
    return " ".join(f"{k.split('OPTION_')[-1]}={v}" for k, v in d.items())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", type=Path, default=ROOT / "build/fsr3_sdk")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--dxc")
    ap.add_argument("--spirv-val", dest="spirv_val", default=shutil.which("spirv-val"))
    ap.add_argument("--pin", action="store_true")
    args = ap.parse_args()
    src = args.work / f"FidelityFX-SDK-{SDK_COMMIT[:12]}"
    if args.pin:
        for rel, digest in sorted(fetch_sdk(src, True).items()):
            print(f'    "{rel}": "{digest}",')
        return
    fetch_sdk(src, False)
    # docs/license.md puts the SDK's sources under MIT by listing them; check that each used file is listed.
    licence = (src / K / "docs/license.md").read_text(encoding="utf-8")
    if "These source files" not in licence:  # (a traceback, IndexError, when the wording changed)
        sys.exit("the SDK's docs/license.md no longer lists its MIT sources the way this script reads them")
    mit = licence.split("These source files", 1)[1]
    for rel in FILES:
        if not rel.endswith("license.md") and f"- `{rel.replace('/', chr(92))}`" not in mit:
            sys.exit(f"{rel} isn't listed under the MIT licence")
    dxc = args.dxc or fetch_dxc(args.work)
    args.work.mkdir(parents=True, exist_ok=True)

    def build(hlsl, defines):
        with tempfile.TemporaryDirectory(dir=args.work, prefix="pass-") as scratch:
            tmp = Path(scratch)
            spv = compile_pass(dxc, src, hlsl, defines, tmp)
            if args.spirv_val:
                r = subprocess.run([args.spirv_val, "--target-env", "vulkan1.1", str(tmp / "out.spv")],
                                   capture_output=True, encoding="utf-8", errors="replace")
                if r.returncode:
                    sys.exit(f"spirv-val failed on {hlsl} {defines}:\n{r.stdout}{r.stderr}")
        return spv, *reflect(spv)

    up = header("FSR 3.1.6 upscaler: render-resolution unjittered motion, depth not inverted, 32-bit math")
    for name, hlsl, extra in UP_PASSES:
        path = f"{UP}internal/shaders/{hlsl}.hlsl"
        variants = []
        for hdr in (0, 1):
            d = {**UP_FIXED, **extra, "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT": hdr}
            variants.append((d, build(path, d)))
        if variants[0][1][0] == variants[1][1][0]:
            d, (spv, local, binds) = variants[0]
            del d["FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT"]
            emit(up, name, spv, local, binds, f"{hlsl}.hlsl, LDR and HDR: {defs(d)}")
        else:
            for (d, (spv, local, binds)), suffix in zip(variants, ("ldr", "hdr")):
                emit(up, f"{name}_{suffix}", spv, local, binds, f"{hlsl}.hlsl: {defs(d)}")
    fg = header("FSR 3.1.6 frame generation: render-resolution unjittered motion, depth not inverted, 32-bit math")
    for name, hlsl in FG_PASSES:
        path = f"{FG}internal/shaders/{hlsl}.hlsl"
        d = FG_FIXED if name.startswith("fi_") else {}
        emit(fg, name, *build(path, d), f"{hlsl}.hlsl: {defs(d) or 'no options'}")
    OUT = args.out or args.work / "out"
    OUT.mkdir(parents=True, exist_ok=True)
    for fname, lines in (("fsr3_upscale_spirv.inc", up), ("fsr3_fg_spirv.inc", fg)):
        write_generated(OUT / fname, lines[:-1])
        print(f"wrote {OUT / fname}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"fsr3_sdk: {error}")
