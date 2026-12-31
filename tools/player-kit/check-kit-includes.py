#!/usr/bin/env python3
"""The headers a kit gives the player's compiler: every one the lifted code reads, and no other.

  check-kit-includes.py                                               kit-headers.txt itself
  check-kit-includes.py --copy <kit/include> [<a folder of lifted code> ...]   its headers copied there, and checked (without their comments: one reworded builds nothing again)
  check-kit-includes.py <kit/include> [<a folder of lifted code> ...]   a kit's include folder

kit-headers.txt (beside this) is the list every kit is made from. Each header is part of a compiled
file's key on the player's computer or phone, so one that nothing reads has the whole game built again
whenever it changes; and one that is missing would first be told by a player's compiler.
What the recompiler writes into the lifted code is read from its source, as no game's code is at hand
where a download is made; folders of lifted code given besides are read as they are. Then what those
headers include themselves. The exit code is 1 when a header is missing, or listed and never read.
"""
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MADE = {"functions.hpp", "module.hpp", "arm_functions.hpp", "ee_lifted.hpp", "lifted.hpp", "sound_lifted.hpp"}  # by the lifts, beside their files
MARKS = {"qilin/rt/coverage.hpp"}  # only in what `qilin lift --coverage` writes, for tests: no kit's
WRITTEN = re.compile(r'#\s*include (?:\\"([^"\\]+)\\"|<([^>\n]+\.h[px]*)>)')  # in a string of the recompiler's
NAMED = re.compile(r'^(?!\s*#).*?"((?:[\w.-]+/)+[\w.-]+\.hpp)"', re.M)  # one named elsewhere in it, for an include "{}"
RAW = re.compile(r'R"([^()\\\s]{0,16})\((.*?)\)\1"', re.S)
INCLUDE = re.compile(r'^\s*#\s*include\s*(?:"([^"]+)"|<([^>\n]+\.hpp)>)', re.M)


def read(path):
    return path.read_text(encoding="utf-8", errors="replace")


def names(pattern, text):
    return [quoted or angled for quoted, angled in pattern.findall(text)]


def listed():
    """{a header as the lifted code names it: the file it is}, from kit-headers.txt."""
    headers = {}
    for line in read(HERE / "kit-headers.txt").splitlines():
        if line and not line.startswith("#"):
            headers[line.split("/include/", 1)[1] if "/include/" in line else line.rsplit("/", 1)[1]] = ROOT / line
    return headers


def look(find, folders=()):
    """What is read, {header: who includes it}, and what of it `find` (a name to a file, or None) doesn't have."""
    wanted = {}
    sources = {source: read(source) for source in sorted((ROOT / "recomp/src").rglob("*.[chi]*"))}
    for source, text in sources.items():
        for name in names(WRITTEN, text) + [n for _, raw in RAW.findall(text) for n in names(INCLUDE, raw)]:
            if not name.endswith(".h") or find(name): wanted.setdefault(name, f"what {source.name} writes")
    if [wanted.pop(name) for name in list(wanted) if "{" in name]:
        for source, text in sources.items():
            for name in NAMED.findall(text):
                wanted.setdefault(name, f"what {source.name} names")
    if not wanted.keys() - MADE:
        sys.exit("check-kit-includes: the includes the recompiler writes weren't found in recomp/src: this check needs a look")
    for name in names(INCLUDE, read(HERE / "link_check.cpp")):  # (the kits' own test, compiled as lifted code is)
        wanted.setdefault(name, "link_check.cpp")
    for folder in map(pathlib.Path, folders):
        files = sorted(folder.glob("*.[ch]pp"))
        if not files:
            sys.exit(f"check-kit-includes: no lifted code in {folder}")
        for file in files:
            for name in names(INCLUDE, read(file)):
                if not (folder / name).is_file():
                    wanted.setdefault(name, f"{folder.name}/{file.name}")
    for name in MADE | MARKS:
        wanted.pop(name, None)
    lacking, left = {}, list(wanted)
    while left:
        name = left.pop()
        header = find(name)
        if not header:
            lacking[name] = wanted[name]
            continue
        for inner in names(INCLUDE, read(header)):
            # (Beside the header itself, or from the include folder, as the compiler looks.)
            beside = name.rpartition("/")[0] + "/" + inner if "/" in name else inner
            found = beside if ".." not in inner and find(beside) else inner
            if found not in wanted:
                wanted[found] = name
                left.append(found)
    return wanted, lacking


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


def main():
    arguments = sys.argv[1:]
    copy = arguments[:1] == ["--copy"]
    if copy:
        arguments.pop(0)
    if copy and not arguments or arguments and arguments[0].startswith("-"):
        sys.exit(__doc__)
    headers = listed()
    bad = False
    if arguments:
        include = pathlib.Path(arguments[0])
        if copy:
            for name, file in headers.items():
                (include / name).parent.mkdir(parents=True, exist_ok=True)
                (include / name).write_text(without_comments(file.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")
        wanted, lacking = look(lambda name: include / name if (include / name).is_file() else None, arguments[1:])
        where = "the kit's include folder"
    else:
        wanted, lacking = look(lambda name: headers[name] if name in headers and headers[name].is_file() else None)
        where = "kit-headers.txt"
        for name in sorted(headers.keys() - wanted.keys()):
            print(f"check-kit-includes: {name} is in kit-headers.txt, and no lifted code reads it", file=sys.stderr)
            bad = True
    for name, by in sorted(lacking.items()):
        print(f"check-kit-includes: {name} (included by {by}) is missing from {where}", file=sys.stderr)
    sys.exit(1 if lacking or bad else 0)


if __name__ == "__main__":
    main()
