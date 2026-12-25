#!/usr/bin/env python3
"""Whether the host versions of the game's SPU loops (runtime/include/qilin/rt/spu_loops.hpp) do what the lifted loops do.

  spu_loops_check.py <the folder `qilin lift` wrote> <a .cpp to write>

Cuts every loop with a host version out of your own copy's lifted code, puts each in a function of its own, and adds
spu_loops_check.inc, which runs each on made-up registers and memory with the host versions on and off and compares every
register and the whole local store. Compile what it wrote as the lifted code is, with -I runtime/include, and run it. (What it
wrote holds the game's code: keep it out of the repository.)"""
import pathlib
import re
import sys

CALL = re.compile(r"spu::loops::(\w+)\(ls, ([^)]*)\)")


def loops(text):
    lines = text.split("\n")
    for at, line in enumerate(lines):
        if not (call := CALL.search(line)):
            continue
        head = lines[at - 1].split(":")[0]
        if not head.startswith("L_"):
            sys.exit(f"spu_loops_check: no label before {line.strip()}")
        ends = [i for i, l in enumerate(lines) if i > at and re.search(rf"\bgoto {head};", l)]
        if len(ends) != 1:
            sys.exit(f"spu_loops_check: {head} is gone round from {len(ends)} places, not one")
        body = lines[at - 1 : ends[0] + 1]
        inside = {l.split(":")[0] for l in body if l.startswith("L_")}
        # (Other ways out of the loop all end what is compared.)
        body += [f"{g}: ;" for g in sorted({g for l in body for g in re.findall(r"\bgoto (L_\w+);", l)} - inside)]
        yield head, call.group(1), [int(r) for r in re.findall(r"[kr](\d+)", call.group(2))], line, body


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    folder, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    code, table = [], []
    for path in sorted(folder.glob("spu_p*.cpp")):
        text = path.read_text(encoding="utf-8")
        if "spu::loops::" not in text:
            continue
        for head, kernel, registers, call, body in loops(text):
            name = f"{path.stem}_{head}"
            used = sorted({int(r) for l in body for r in re.findall(r"\b[rp](\d+)\b", l)})
            before = [f"    [[maybe_unused]] SpuReg r{n} = r[{n}]; [[maybe_unused]] uint32_t p{n} = r{n}.w[0];" for n in used]
            before += [f"    [[maybe_unused]] uint32_t {hold} = 0;" for hold in sorted(set(re.findall(r"hold_\w+", "\n".join(body))))]
            before += [f"    [[maybe_unused]] SpuReg {select}{{}};" for select in sorted(set(re.findall(r"\bi\d+\b", "\n".join(body))))]
            after = [f"    r[{n}] = r{n}; p[{n}] = p{n};" for n in used]
            code += [f"static void loop_{name}(SpuReg* r, uint32_t* p, uint8_t* ls) {{", *before, *body, *after, "}"]
            code += [f"static void host_{name}(SpuReg* r, uint32_t* p, uint8_t* ls) {{", *before, call, *after, "}"]
            table.append(f'    {{"{kernel}", "{name}", loop_{name}, host_{name}, {{{", ".join(map(str, registers))}}}}},')
    if not table:
        sys.exit(f"spu_loops_check: no loop with a host version in {folder}")
    driver = (pathlib.Path(__file__).parent / "spu_loops_check.inc").read_text(encoding="utf-8")
    includes = '#include "qilin/rt/spu.hpp"\n#include "qilin/rt/spu_fp.hpp"\n#include "qilin/rt/spu_loops.hpp"\nusing namespace qilin::rt;\n\n'
    kinds = "struct Loop {\n    const char* kernel;\n    const char* name;\n    void (*lifted)(SpuReg*, uint32_t*, uint8_t*);\n    void (*host)(SpuReg*, uint32_t*, uint8_t*);\n    int r[24];\n};\n"
    out.write_text(includes + kinds + "\n".join(code) + "\nstatic const Loop kLoops[] = {\n" + "\n".join(table) + "\n};\n" + driver, encoding="utf-8")
    print(f"{len(table)} loops")


if __name__ == "__main__":
    main()
