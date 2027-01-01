#!/usr/bin/env python3
"""Every library function the game's program calls has a handler in the runtime, and only one.

The games' imports are those recomp/src/import_names.cpp names; one with no handler ends the game when it is called. (58 were
without: the network's, the on-screen keyboard's.) Of two, only the first in find_native_import's order is ever called: the
other is somebody's work that does nothing. The same goes for the system calls. cellResc is the European disc's, for a PAL
television's picture, which the port's display never is (docs/elf-analysis.md).
"""
import collections
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parents[2]
named = set(re.findall(r'\{"(\w+)",\s*0x[0-9a-fA-F]{8}u?,\s*"(\w+)"', (root / "recomp/src/import_names.cpp").read_text(encoding="utf-8")))
provided, calls = collections.Counter(), collections.Counter()
for source in (root / "ridgeracer7/src").glob("*.cpp"):
    text = re.sub(r"//[^\n]*", "", source.read_text(encoding="utf-8"))
    provided.update(re.findall(r'\{"(\w+)",\s*"(\w+)",\s*[^{}"]+\}', text))
    for table in re.findall(r"NativeSystemCall \w+\[\] = \{(.*?)\};", text, re.S):
        calls.update(re.findall(r"\{(\d+),", table))
if len(named) < 200 or len(provided) < 200 or len(calls) < 50:
    sys.exit(f"FAIL: the tables weren't found ({len(named)} named, {len(provided)} provided, {len(calls)} system calls)")
missing = sorted(f"{library} {name}" for library, name in named - provided.keys() if library != "cellResc")
if missing:
    sys.exit("FAIL: the runtime has no handler for " + ", ".join(missing))
twice = [" ".join(key) for key, count in provided.items() if count > 1] + [f"system call {key}" for key, count in calls.items() if count > 1]
if twice:
    sys.exit("FAIL: more than one handler for " + ", ".join(sorted(twice)))
print(f"{len(named)} named, all provided, each once; {len(calls)} system calls, each once")
