#!/usr/bin/env python3
"""Every library function the game's program calls has a handler in the runtime.

The games' imports are those recomp/src/import_names.cpp names; one with no handler ends the game when it is called. (58 were
without: the network's, the on-screen keyboard's.) cellResc is the European disc's, for a PAL television's picture, which the
port's display never is (docs/elf-analysis.md).
"""
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parents[2]
named = set(re.findall(r'\{"(\w+)",\s*0x[0-9a-fA-F]{8}u?,\s*"(\w+)"', (root / "recomp/src/import_names.cpp").read_text(encoding="utf-8")))
provided = set()
for source in (root / "ridgeracer7/src").glob("*.cpp"):
    provided |= set(re.findall(r'\{"(\w+)",\s*"(\w+)",\s*[^{}]+\}', source.read_text(encoding="utf-8")))
if len(named) < 200 or len(provided) < 200:
    sys.exit(f"FAIL: the tables weren't found ({len(named)} named, {len(provided)} provided)")
missing = sorted(f"{library} {name}" for library, name in named - provided if library != "cellResc")
if missing:
    sys.exit("FAIL: the runtime has no handler for " + ", ".join(missing))
print(f"{len(named)} named, all provided")
