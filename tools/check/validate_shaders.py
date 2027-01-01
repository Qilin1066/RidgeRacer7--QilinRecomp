#!/usr/bin/env python3
"""Run Khronos' SPIR-V validator over every translated shader.

    python3 tools/check/validate_shaders.py <folder> --spirv-val <path to spirv-val>

<folder> is where `qilin shaders <game> --out <folder>` wrote shaders.cpp (derived
from the game, so this runs only where the game is). Each module is written to
<folder>/spirv/ and given to `spirv-val --target-env vulkan1.3`, each program's other
forms for draw state (rsx_spirv.hpp's Variant, kSpirv<n>v<form>) too. Exit 0 if every
module passes, 1 otherwise.

spirv-val is SPIRV-Tools' (Khronos); it is no part of the build. Build it from
source (KhronosGroup/SPIRV-Tools with SPIRV-Headers in external/spirv-headers:
`cmake --build <build> --target spirv-val`), or take it from a Vulkan SDK.
"""
import argparse
from collections import Counter
import pathlib
import re
import struct
import subprocess
import sys


def literal_bytes(text):
    """The bytes of C string literals side by side: printable characters as they are, the rest in octal."""
    if not re.fullmatch(r'\s*(?:"(?:[^"\\\n]|\\[0-7]{1,3})*"\s*)+', text):
        raise ValueError("malformed string literals")
    out = bytearray()
    for piece in re.findall(r'"([^"]*)"', text):
        for octal, plain in re.findall(r"\\([0-7]{1,3})|([^\\])", piece):
            out.append(int(octal, 8) if octal else ord(plain))
    return bytes(out)


def literal_module(name, members, count, body):
    """A module as the lift writes it (lift_files.cpp's spirv_definition): arrays of bytes, each ending in its literal's own zero."""
    sizes = [int(size) for size in re.findall(r"char p\d+\[(\d+)\];", members)]
    arrays = re.split(r'(?<="),', body)
    data = b"".join(literal_bytes(array) + b"\0" for array in arrays)
    if len(arrays) != len(sizes) or [len(literal_bytes(array)) + 1 for array in arrays] != sizes or len(data) != 4 * int(count):
        raise ValueError(f"kSpirv{name}'s literals don't have the sizes it gives")
    return "".join(f"0x{word:08x}u," for word in struct.unpack(f"<{count}I", data))


def shader_modules(text):
    entries = re.findall(r"const uint32_t kSpirv(\d+(?:v\d+)?)\[\] = \{([^}]*)\};", text)
    entries += [(name, literal_module(name, members, count, body)) for members, count, name, body in
                re.findall(r'const union \{ struct \{([^}]*)\} bytes; uint32_t words\[(\d+)\]; \} kSpirv(\d+(?:v\d+)?) = '
                           r'\{\{((?:\s*"(?:[^"\\\n]|\\[0-7]{1,3})*",?)+)\}\};', text)]
    modules = dict(entries)
    table = re.findall(r"\{0x([0-9a-f]{16})ull, (true|false), 0x([0-9a-f]{8})u, kSpirv(\d+)(?:\.words)?,([^\n]*)", text)
    rows = [row[:4] for row in table]
    indices = {index for _, _, _, index in rows}
    plain = {key for key in modules if "v" not in key}
    if not rows or len(entries) != len(modules) or len(indices) != len(rows) or indices != plain:
        raise ValueError("no shaders found, or a table that doesn't match their declarations")
    referenced = set(indices)
    for _, _, _, index, tail in table:
        for key in re.findall(r"\bkSpirv(\d+(?:v\d+)?)\b", tail):
            if key.partition("v")[0] != index or key not in modules:
                raise ValueError(f"the table for kSpirv{index} has an invalid reference to kSpirv{key}")
            referenced.add(key)
    if referenced != modules.keys():
        raise ValueError("a shader variant is missing from the table")
    for key, body in modules.items():
        if not re.fullmatch(r"\s*(?:0x[0-9a-f]{8}u\s*,\s*)+", body):
            raise ValueError(f"kSpirv{key} contains malformed shader words")
    return modules, rows


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("folder", type=pathlib.Path)
    ap.add_argument("--spirv-val", required=True)
    args = ap.parse_args()
    # (A wrong folder or spirv-val is said, with exit 1, not a traceback.)
    try:
        text = (args.folder / "shaders.cpp").read_text(encoding="utf-8")
    except (OSError, UnicodeError) as e:
        print(f"{args.folder / 'shaders.cpp'} can't be read ({e}): give the folder `qilin shaders <game> --out` wrote", file=sys.stderr)
        return 1
    try:
        modules, rows = shader_modules(text)
    except ValueError as error:
        print(f"{args.folder / 'shaders.cpp'}: {error}", file=sys.stderr)
        return 1
    out = args.folder / "spirv"
    try:
        out.mkdir(exist_ok=True)
    except OSError as e:
        print(f"{out} can't be made ({e.strerror or e})", file=sys.stderr)
        return 1
    failed = forms = 0
    addresses = Counter(address for _, _, address, _ in rows)
    for shader_key, vertex, address, index in rows:
        # The program's plain form, then its other forms for draw state, each a module of its own.
        for key in [index] + sorted(k for k in modules if k.startswith(index + "v")):
            words = [int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", modules[key])]
            form = key[len(index) + 1:]
            forms += form != ""
            name = f"{'vs' if vertex == 'true' else 'fs'}_{address}"
            if addresses[address] > 1:
                name += f"_{shader_key}"
            path = out / f"{name}{'_' + form if form else ''}.spv"
            try:
                path.write_bytes(struct.pack(f"<{len(words)}I", *words))
            except OSError as e:
                print(f"{path} can't be written ({e.strerror or e})", file=sys.stderr)
                return 1
            try:
                r = subprocess.run([args.spirv_val, "--target-env", "vulkan1.3", str(path)], capture_output=True, text=True)
            except OSError as e:
                print(f"{args.spirv_val} can't be run ({e.strerror or e}): give spirv-val's path with --spirv-val", file=sys.stderr)
                return 1
            if r.returncode != 0 or r.stdout.strip() or r.stderr.strip():
                failed += 1
                print(f"{path.name}:\n{(r.stdout + r.stderr).strip()}")
    print(f"spirv-val: {len(rows)} modules and {forms} other forms of them, {failed} refused")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
