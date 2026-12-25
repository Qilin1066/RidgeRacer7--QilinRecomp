#!/bin/sh
# Builds the Windows download, as Toy Commander's and Rhythm Heaven Fever's:
#   tools/player-kit/package.sh <version> <out.zip>
#
# Cross-compiles on Linux with llvm-mingw, then lays out:
#   RidgeRacer7--QilinRecomp/Play Ridge Racer 7.exe, README.txt, LICENSES/
#   RidgeRacer7--QilinRecomp/kit/  qilin.exe, lib/libridgeracer7_kit.a (the game's program),
#                                  lib/libridgeracer7_libs.a (its runtime and libraries), lib/icon.o,
#                                  include/, build-flags.txt, game.txt, files.txt, VERSION,
#                                  toolchain/ (llvm-mingw, trimmed)
# Nothing in it is made from the game: the player's PC lifts the code and translates the shaders of their own
# EBOOT.elf and compiles that code with the bundled compiler (Play Ridge Racer 7.exe, the launcher:
# tools/player-kit/launcher, which reads kit/game.txt).
#
# Environment:
#   LLVM_MINGW_CROSS    the Linux-hosted llvm-mingw release, unpacked
#   LLVM_MINGW_WINDOWS  the x86_64 Windows-hosted release of the same version, unpacked
#   BUILD_DIR           where to build (default build-player-kit)
#   CMAKE_EXTRA         more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
version=$1
out=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
. "$here/games.sh"
. "$here/licenses.sh"
build=${BUILD_DIR:-$root/build-player-kit}
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
pkg="$stage/$PACKAGE"

# shellcheck disable=SC2086
"$here/try-again.sh" cmake -S "$root" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$here/mingw-cross.cmake" \
      -DCMAKE_BUILD_TYPE=Release -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_launcher ridgeracer7_kit ridgeracer7_kit_link_check --parallel
cmake --install "$build" --component "$game" --prefix "$pkg"
# (Only the headers the lifted code reads, without their comments: each decides whether an update compiles the game again.)
python3 "$here/check-kit-includes.py" --fill "$root/runtime/include" "$pkg/kit/include"

"$here/trim-toolchain.sh" "$LLVM_MINGW_WINDOWS" "$pkg/kit/toolchain"
cp "$build/qilin_launcher.exe" "$pkg/Play $TITLE.exe"
cp "$root/recomplauncher.json" "$pkg/recomplauncher.json"
# What the launcher needs to know about the game (games.sh), and the compiler: the bundled llvm-mingw.
GAME_TXT_CRLF=1 write_game_txt "$pkg/kit/game.txt" "$EXE" "toolchain/bin/x86_64-w64-mingw32-clang++.exe"
# (Filled to a file first: sh has no pipefail, and a template that couldn't be read shipped an empty README.)
fill "$here/README.txt.in" > "$pkg/README.filled"
sed 's/$/\r/' "$pkg/README.filled" > "$pkg/README.txt" && rm "$pkg/README.filled"
printf '%s\n' "$version" > "$pkg/kit/VERSION"

# Every licence of what's included, by component: the project's and its libraries' (licenses.sh), and llvm-mingw's.
lic="$pkg/LICENSES"
crlf=1 project_licenses "$lic"
mkdir -p "$lic/llvm-mingw"
mv "$pkg/kit/toolchain/licenses/"* "$lic/llvm-mingw/"
rmdir "$pkg/kit/toolchain/licenses"

# Every file the release holds (itself too): the launcher removes anything else from kit\ and LICENSES\, which an older
# version unpacked over this one left behind (tools/player-kit/launcher/tidy.hpp).
# Build the manifest only after a complete file scan.
(cd "$pkg" && find . -type f) > "$stage/files.raw"
printf '%s\n' './kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e 's|^\./||' -e 's/$/\r/' "$stage/files.sorted" > "$pkg/kit/files.txt"

# Create beside the destination so a failed pack leaves its previous archive intact.
archive_stage=$(mktemp -d "$(dirname "$out")/.qilin-package.XXXXXXXX")
(cd "$stage" && zip -q -r -9 "$archive_stage/package.zip" "$PACKAGE")
mv -fT "$archive_stage/package.zip" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
