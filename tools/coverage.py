#!/usr/bin/env python3
"""Which of the game's functions no run has entered.

A build lifted with `qilin lift --coverage` writes the functions it enters to
the file named in RR7_COVERAGE (runtime/include/qilin/rt/coverage.hpp). This
puts the files of several runs together and lists what is left:

    python tools/coverage.py <the build's generated sources> <run file>...
        [--missing <file>]   every function never entered, one a line
        [--only <file>]      count only the functions listed there

It prints how many of the PPU's functions and of each SPU program's were
entered, and the longest stretches of code none was entered in.
"""
import argparse
import pathlib
import re
import sys


def generated(folder):
    ppu, spu = set(), set()
    for path in sorted(pathlib.Path(folder).glob("*.cpp")):
        text = path.read_text(encoding="utf-8", errors="replace")
        ppu.update(int(a, 16) for a in re.findall(r"\bentered\(0x([0-9A-Fa-f]+)u\)", text))
        spu.update((int(p), int(a, 16)) for p, a in re.findall(r"\bentered_spu\((\d+)u?, 0x([0-9A-Fa-f]+)u\)", text))
    return ppu, spu


def entered(files):
    ppu, spu = set(), set()
    for name in files:
        for line in pathlib.Path(name).read_text(encoding="ascii").splitlines():
            words = line.split()
            if len(words) == 2 and words[0] == "ppu":
                ppu.add(int(words[1], 16))
            elif len(words) == 3 and words[0] == "spu":
                spu.add((int(words[1], 16), int(words[2], 16)))
            elif words:
                sys.exit(f"{name}: not a line of a run's file: {line}")
    return ppu, spu


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("sources")
    p.add_argument("runs", nargs="+")
    p.add_argument("--missing")
    p.add_argument("--only")
    a = p.parse_args()
    ppu, spu = generated(a.sources)
    if not ppu:
        sys.exit(f"{a.sources}: no marks there (lift the game with --coverage)")
    if a.only:
        wanted = {int(w, 16) for w in pathlib.Path(a.only).read_text().split()}
        ppu &= wanted
    seen_ppu, seen_spu = entered(a.runs)
    print(f"PPU: {len(ppu & seen_ppu)} of {len(ppu)} functions entered")
    for program in sorted({p for p, _ in spu}):
        all_of = {f for q, f in spu if q == program}
        print(f"SPU program {program}: {len({f for q, f in seen_spu if q == program} & all_of)} of {len(all_of)}")
    stretches, run = [], []
    for f in sorted(ppu):
        if f in seen_ppu:
            stretches.append(run)
            run = []
        else:
            run.append(f)
    stretches.append(run)
    print("the longest stretches with none entered:")
    for s in sorted((s for s in stretches if s), key=len, reverse=True)[:20]:
        print(f"  {s[0]:08x} to {s[-1]:08x}: {len(s)} functions")
    if a.missing:
        lines = [f"ppu {f:08x}" for f in sorted(ppu - seen_ppu)] + [f"spu {q} {f:05x}" for q, f in sorted(spu - seen_spu)]
        pathlib.Path(a.missing).write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
