#!/usr/bin/env python3
"""Compile host/shaders/ (the window's picture) to SPIR-V and write
host/src/shaders.inc. (The game's own shaders will be translated from its
files at build time, not kept here.) The same script as the other Qilin recomps'.

The generated file is committed, so building the game needs no shader
compiler; run this (it needs glslangValidator) after changing a shader.

The header records a SHA-256 of every source in host/shaders/. `--check`
(CI) fails if that hash doesn't match the sources, meaning someone changed a
shader without regenerating. It needs no compiler, because SPIR-V bytes
differ between glslang versions. If glslangValidator is installed, it also
compiles each shader, so a broken one fails too.
"""
import pathlib
import sys

from shader_build_common import main

ROOT = pathlib.Path(__file__).resolve().parent.parent
# (source, name in shaders.inc, extra glslang arguments)
HOST_SHADERS = [
    ("present.vert", "kPresentVert", []),
    ("plain.frag", "kPlainFrag", []),
    ("crt.frag", "kCrtFrag", []),
]
# SMAA's three passes, each a vertex and a fragment shader from the one source; FSR's two (host/src/post_shaders.inc,
# from host/shaders/post: its own group, as the sister recomps have it; without it that file was neither checked nor
# made again here).
POST_SHADERS = [
    ("smaa.glsl", f"kSmaa{p}{stage.capitalize()}", [f"-DPASS={p}", "-DVERTEX" if stage == "vert" else "-DFRAGMENT", "-S", stage])
    for p in (1, 2, 3) for stage in ("vert", "frag")
] + [
    ("fsr.comp", "kFsrEasu", ["-DEASU"]),
    ("fsr.comp", "kFsrRcas", ["-DRCAS"]),
]
# (sources, generated file, shaders). A group's hash covers every file under its folder, subfolders too: the host's
# covers host/shaders/post as well.
GROUPS = [
    (ROOT / "host/shaders", ROOT / "host/src/shaders.inc", HOST_SHADERS),
    (ROOT / "host/shaders/post", ROOT / "host/src/post_shaders.inc", POST_SHADERS),
]

if __name__ == "__main__":
    sys.exit(main(ROOT, GROUPS))
