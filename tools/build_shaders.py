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
# (sources, generated file, shaders)
GROUPS = [
    (ROOT / "host/shaders", ROOT / "host/src/shaders.inc", HOST_SHADERS),
]

if __name__ == "__main__":
    sys.exit(main(ROOT, GROUPS))
