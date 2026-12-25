#!/usr/bin/env python3
"""Whether a kit's include folder has every header the player's lifted code includes.

  check-kit-includes.py <kit/include> [<a folder of lifted code> ...]

The kits hold only those headers (CMakeLists.txt's list, package-ios-kit.sh's), as each
is part of a compiled file's key in the player's cache. What `qilin lift` writes is read
from its source, as no game's code is at hand where a download is made; folders of lifted code given
besides are read as they are. Then what those headers include themselves. A header the kit lacks is
named, and the exit code is 1: without this the first to know would be a player's compiler.
"""
import pathlib
import re
import sys

RECOMPILER = pathlib.Path(__file__).resolve().parents[2] / "recomp/src"
MADE = {"functions.hpp"}  # by the lift itself, beside its files
WRITTEN = re.compile(r'#include \\"([^"\\]+)\\"')  # in a string of the recompiler's
INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)


def read(path):
    return path.read_text(encoding="utf-8", errors="replace")


def missing(include, folders=()):
    """{header: who includes it} for those not in `include`."""
    wanted = {}
    for source in sorted(RECOMPILER.rglob("*.[chi]*")):
        for name in WRITTEN.findall(read(source)):
            wanted.setdefault(name, f"what {source.name} writes")
    if "qilin/rt/cpu.hpp" not in wanted:
        sys.exit(f"check-kit-includes: the includes the recompiler writes weren't found in {RECOMPILER}: this check needs a look")
    for folder in map(pathlib.Path, folders):
        files = sorted(folder.glob("*.[ch]pp"))
        if not files:
            sys.exit(f"check-kit-includes: no lifted code in {folder}")
        for file in files:
            for name in INCLUDE.findall(read(file)):
                wanted.setdefault(name, f"{folder.name}/{file.name}")
    lacking, left = {}, [n for n in wanted if n not in MADE]
    while left:
        name = left.pop()
        header = include / name
        if not header.is_file():
            lacking[name] = wanted[name]
            continue
        for inner in INCLUDE.findall(read(header)):
            # (Beside the header itself, or from the include folder, as the compiler looks.)
            beside = header.parent / inner
            found = beside.relative_to(include).as_posix() if beside.is_file() and ".." not in inner else inner
            if found not in wanted:
                wanted[found] = name
                left.append(found)
    return lacking


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    lacking = missing(pathlib.Path(sys.argv[1]), sys.argv[2:])
    for name, by in sorted(lacking.items()):
        print(f"check-kit-includes: {name} (included by {by}) is missing from the kit's include folder", file=sys.stderr)
    sys.exit(1 if lacking else 0)


if __name__ == "__main__":
    main()
