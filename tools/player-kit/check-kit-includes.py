#!/usr/bin/env python3
"""Whether a kit's include folder has every header the player's lifted code includes.

  check-kit-includes.py <kit/include> [<a folder of lifted code> ...]
  check-kit-includes.py --fill <runtime/include> <kit/include>

The kits hold only those headers, and --fill puts them there, without their comments: every
header in the folder is part of every compiled file's key in the player's cache, so that a header only the
runtime uses, or a comment reworded, had an update compile the whole game again. What `qilin lift` writes is read
from its source, as no game's code is at hand where a download is made; folders of lifted code given
besides are read as they are. Then what those headers include themselves. A header the kit lacks is
named, and the exit code is 1: without this the first to know would be a player's compiler.
"""
import pathlib
import re
import sys

RECOMPILER = pathlib.Path(__file__).resolve().parents[2] / "recomp/src"
MADE = set()  # headers the lift itself writes beside its files: none now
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


# A piece of C++ in which a comment can't start, or a comment. (A number first: 1'000'000 has no character literals.)
PIECE = re.compile(
    r"""(?P<comment>//(?:[^\\\n]|\\\n|\\.)*|/\*.*?\*/)"""
    r"""|(?P<raw>\b(?:u8|[uUL])?R"(?P<mark>[^()\\\s]*)\(.*?\)(?P=mark)")"""
    r"""|(?P<number>\b\.?\d(?:'?\w|[eEpP][+-]|\.)*)"""
    r"""|(?P<text>"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*')""",
    re.S,
)


def without_comments(source):
    """The same code with each comment one space (as the compiler reads it), the lines left empty by that gone."""
    code = PIECE.sub(lambda m: " " if m.group("comment") is not None else m.group(0), source.replace("\r\n", "\n"))
    lines, raw = [], None
    for line in code.split("\n"):
        # (Lines inside a raw string are its text.)
        if raw is None:
            line = line.rstrip()
            if not line:
                continue
            if m := re.search(r'\bR"([^()\\\s]*)\((?!.*\)\1")', line):
                raw = ")" + m.group(1) + '"'
        elif raw in line:
            raw, line = None, line.rstrip()
        lines.append(line)
    return "\n".join(lines) + "\n"


def fill(headers, include):
    """Copies the headers lifted code includes, and those they include, from the runtime's to a kit's folder."""
    if include.exists() and any(include.iterdir()):
        sys.exit(f"check-kit-includes: {include} isn't empty")
    while lacking := missing(include):
        for name, by in sorted(lacking.items()):
            source = headers / name
            if not source.is_file():
                sys.exit(f"check-kit-includes: {name} (included by {by}) isn't in {headers}")
            target = include / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(without_comments(source.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    if sys.argv[1] == "--fill":
        if len(sys.argv) != 4:
            sys.exit(__doc__)
        fill(pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3]))
        return
    lacking = missing(pathlib.Path(sys.argv[1]), sys.argv[2:])
    for name, by in sorted(lacking.items()):
        print(f"check-kit-includes: {name} (included by {by}) is missing from the kit's include folder", file=sys.stderr)
    sys.exit(1 if lacking else 0)


if __name__ == "__main__":
    main()
