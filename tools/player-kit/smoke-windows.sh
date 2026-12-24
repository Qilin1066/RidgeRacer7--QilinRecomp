#!/bin/bash
# Checks a built Windows download on Windows, as smoke-linux.sh and
# check-macos.sh check theirs, without a disc and without starting the
# launcher's window or the game (Git's bash, as GitHub's runners have it):
#   tools/player-kit/smoke-windows.sh <download.zip>
#
# Unpacks it into a folder with a space and an accented letter in its name,
# then: the recompiler starts and keeps the launcher's identify contract on
# a stand-in folder; the bundled compiler, with build-flags.txt as the
# launcher reads it, compiles the stand-in for the lifted code
# (link_check.cpp) and links it with the kit's library and the game's icon
# and manifest; and the program that makes starts, loading every library it
# links, and stops at once with its usage.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <download.zip>" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
. "$here/smoke-flags.sh"
fail() { echo "smoke test: $*" >&2; exit 1; }
zip=$(cygpath -m "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")")
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
top="$scratch/a player's fold$(printf '\303\251')r"
mkdir "$top"
# Windows' own tar reads a zip (the runners' Git bash has no unzip), from inside
# the folder: its name needn't pass through a program's arguments.
(cd "$top" && "$(cygpath -u "$SYSTEMROOT")/System32/tar.exe" -xf "$zip")
set -- "$top"/*
[ $# -eq 1 ] && [ -d "$1" ] || fail "the download should hold one folder"
# Windows' own form of the path: the compiler isn't an MSYS program.
kit=$(cygpath -m "$1/kit")

"$kit/qilin.exe" --version
mkdir "$scratch/standin"
code=0
"$kit/qilin.exe" identify "$(cygpath -m "$scratch/standin")" --json > "$scratch/identify.json" || code=$?
[ "$code" -eq 2 ] && grep -q '"ok": false' "$scratch/identify.json" || { cat "$scratch/identify.json"; fail "qilin identify said $code"; }
echo "recompiler: ok"

flag() { smoke_flag_value "$1" "$kit/build-flags.txt" || true; }
cxxflags=$(flag cxxflags) ldflags=$(flag ldflags) libs=$(flag libs) native=$(flag native)
[ -n "$cxxflags" ] && [ -n "$libs" ] || fail "build-flags.txt has no cxxflags or libs"
compiler="$kit/$(smoke_flag_value compiler "$kit/game.txt")"
cp "$here/link_check.cpp" "$scratch/link_check.cpp"
cd "$scratch"
smoke_build "$kit" '' "$cxxflags ${native:--march=native}" '' "$compiler" '' -c link_check.cpp -o link_check.o
smoke_build "$kit" '' "$ldflags" "$libs" "$compiler" '' -o ridgeracer7.exe link_check.o
code=0
./ridgeracer7.exe > run.txt 2>&1 || code=$?
[ "$code" -eq 2 ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "ridgeracer7.exe ended with $code, not its usage"; }
echo "smoke test: passed"
