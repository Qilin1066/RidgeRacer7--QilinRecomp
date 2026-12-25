#!/usr/bin/env python3
"""The headers put in the players' downloads (tools/player-kit/check-kit-includes.py --fill): the ones
lifted code reads and no others, their comments gone and their code whole."""
import importlib.util
import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/player-kit/check-kit-includes.py"
spec = importlib.util.spec_from_file_location("check_kit_includes", SCRIPT)
kit = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(kit)

CASES = [
    ("int a;  // one\nint b;\n", "int a;\nint b;\n"),
    ("// whole line\n\n\nint a;\n", "int a;\n"),
    ("int/* between */a;\n", "int a;\n"),
    ("/* over\n   lines */ int a;\n", "  int a;\n"),
    ('const char* s = "// no comment /* nor this */";  // but this\n', 'const char* s = "// no comment /* nor this */";\n'),
    ('const char* s = "\\"//";\n', 'const char* s = "\\"//";\n'),
    ("char c = '\"';  // a quote\nchar d = '\\'';\n", "char c = '\"';\nchar d = '\\'';\n"),
    ("int n = 1'000'000;  // it's many\nint m = 0xAB'CDu;\n", "int n = 1'000'000;\nint m = 0xAB'CDu;\n"),
    ('auto r = R"x(// kept\n\n  )" still )x";  // gone\nint a;\n', 'auto r = R"x(// kept\n\n  )" still )x";\nint a;\n'),
    ("int a;  // goes on \\\n   here\nint b;\n", "int a;\nint b;\n"),
    ("#define A \\\n    1 // x\n", "#define A \\\n    1\n"),
    ("int q = a / b / c;\r\n", "int q = a / b / c;\n"),
]


def main():
    wrong = 0
    for source, expected in CASES:
        if (got := kit.without_comments(source)) != expected:
            print(f"without_comments({source!r}) gave {got!r}, not {expected!r}", file=sys.stderr)
            wrong += 1
    with tempfile.TemporaryDirectory() as folder:
        include = pathlib.Path(folder) / "include"
        kit.fill(ROOT / "runtime/include", include)
        names = {p.relative_to(include).as_posix() for p in include.rglob("*") if p.is_file()}
        for name in ("qilin/rt/cpu.hpp", "qilin/rt/spu.hpp", "qilin/rt/lifted.hpp", "qilin/rt/shaders.hpp"):
            if name not in names:
                print(f"{name} isn't in the kit", file=sys.stderr)
                wrong += 1
        # The runtime's own: a change of one mustn't have the players' code compiled again.
        for name in ("qilin/rt/report.hpp", "qilin/rt/dispatch.hpp", "qilin/path.hpp"):
            if name in names:
                print(f"{name} is in the kit, and no lifted code reads it", file=sys.stderr)
                wrong += 1
        if kit.missing(include):
            print(f"the kit lacks {kit.missing(include)}", file=sys.stderr)
            wrong += 1
        for name in names:
            text = (include / name).read_text(encoding="utf-8")
            if kit.without_comments(text) != text:
                print(f"{name} still has a comment", file=sys.stderr)
                wrong += 1
    if wrong:
        sys.exit(1)
    print("kit headers: all checks passed")


if __name__ == "__main__":
    main()
