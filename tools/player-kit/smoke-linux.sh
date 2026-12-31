#!/bin/sh
# Checks a built Linux download as a player would get it, without a disc
# and without starting the launcher's window or the game, as Toy Commander's
# and Rhythm Heaven Fever's:
#   tools/player-kit/smoke-linux.sh <download.tar.gz> [oldest glibc, default 2.35]
#
# Unpacks it into an empty folder, then: the layout and kit/files.txt (both
# ways); the bundled zig runs, and with build-flags.txt as the launcher
# reads it ($kit, the native line) compiles, links and runs a small C++23
# program; the kit's library links into a game program with empty function
# tables (tools/player-kit/link_check.cpp, as the launcher links the lifted
# code), which started without a folder stops at once with its usage; the
# recompiler starts and answers identify's contract; and the launcher, the
# recompiler and that program need nothing newer than the given glibc, and
# no C++ or SDL library from the system.
# QILIN_ARM64_BASELINE_TEST=1 also runs both programs under QEMU's Cortex-A53
# (without SVE/LSE), so an ARM build runner's extensions cannot hide a bad
# CPU target in the player's compile or the C++ libraries built at link time.
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
tarball=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
floor=${2:-2.35}
here=$(cd "$(dirname "$0")" && pwd)
. "$here/smoke-flags.sh"
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
fail() { echo "smoke test: $*" >&2; exit 1; }

mkdir "$scratch/unpacked"
tar -xzf "$tarball" -C "$scratch/unpacked"
set -- "$scratch"/unpacked/*
[ $# -eq 1 ] && [ -d "$1" ] || fail "the download should hold one folder"
top=$1
kit="$top/kit"
title=$(smoke_flag_value title "$kit/game.txt" || true)
exe=$(smoke_flag_value exe "$kit/game.txt" || true)
[ -n "$title" ] && [ -n "$exe" ] || fail "kit/game.txt has no title or exe"
case $exe in *.exe) fail "game.txt's exe is $exe: no .exe on Linux" ;; esac
grep -qx 'compiler=toolchain/zig/zig' "$kit/game.txt" && grep -qx 'compiler_args=c++' "$kit/game.txt" || fail "game.txt doesn't name zig as the compiler"
grep -qx 'input=either' "$kit/game.txt" || fail "game.txt's input isn't an image or a folder"
for f in "Play $title" README.txt kit/qilin kit/build-flags.txt kit/files.txt kit/VERSION kit/icon.png kit/toolchain/zig/zig \
         kit/include/qilin/rt/cpu.hpp kit/include/qilin/rt/lifted.hpp kit/include/qilin/rt/shaders.hpp kit/lib/libridgeracer7_libs.a; do
    [ -f "$top/$f" ] || fail "no $f"
done
for f in "Play $title" kit/qilin kit/toolchain/zig/zig; do [ -x "$top/$f" ] || fail "$f isn't executable"; done
ls "$kit"/lib/lib*_kit.a > /dev/null || fail "no kit/lib/lib<game>_kit.a"
[ -n "$(ls "$top/LICENSES")" ] || fail "LICENSES is empty"
for f in zig/LICENSE zig/lib/libcxx/LICENSE.TXT SDL3/LICENSE.txt "Dear ImGui/LICENSE.txt" volk/LICENSE.md FreeType/FTL.TXT \
         FFmpeg/COPYING.LGPLv2.1 FFmpeg/README.txt FidelityFX-FSR3/license.md; do
    [ -s "$top/LICENSES/$f" ] || fail "no LICENSES/$f"
done
head -c 8 "$kit/icon.png" | od -An -tx1 | tr -d ' \n' | grep -q '^89504e470d0a1a0a$' || fail "kit/icon.png isn't a PNG"
# files.txt names every file, and only those.
(cd "$top" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) > "$scratch/present.txt"
LC_ALL=C sort "$kit/files.txt" > "$scratch/listed.txt"
cmp -s "$scratch/present.txt" "$scratch/listed.txt" || { diff "$scratch/listed.txt" "$scratch/present.txt" | head -20; fail "kit/files.txt doesn't match the files"; }
echo "layout: ok ($(wc -l < "$kit/files.txt") files)"

# zig, with a cache of its own, as on a player's computer the first time.
export ZIG_GLOBAL_CACHE_DIR="$scratch/zig-cache" ZIG_LOCAL_CACHE_DIR="$scratch/zig-cache"
zig="$kit/toolchain/zig/zig"
"$zig" c++ --version | head -1

# build-flags.txt as the launcher reads it (build.cpp): `name = value`, $kit the kit.
flags_file="$kit/build-flags.txt"
flag() { smoke_flag_value "$1" "$flags_file" || true; }
default_game=$(smoke_flag_value game "$kit/game.txt" || true)
compile_cc() (
    compile_flags=$1
    shift
    smoke_build "$kit" "$default_game" "$compile_flags" '' "$zig" c++ "$@"
)
link_cc() (
    link_game=$1
    shift
    smoke_build "$kit" "${link_game:-$default_game}" "$ldflags" "$libs" "$zig" c++ "$@"
)

cxxflags=$(flag cxxflags)
native=$(flag native)
ldflags=$(flag ldflags)
libs=$(flag libs)
[ -n "$cxxflags" ] && [ -n "$libs" ] || fail "build-flags.txt has no cxxflags or libs"
[ -n "$native" ] || fail "build-flags.txt has no native line"
# The target named, for compiling and linking: not this system's own, whatever it is (CMakeLists.txt).
for f in "$cxxflags" "$ldflags"; do
    case $f in *"-target $(uname -m)-linux-gnu.$floor "*) ;; *) fail "build-flags.txt doesn't name the target (glibc $floor): $f" ;; esac
done
echo "native: $native"

cat > "$scratch/hello.cpp" <<'EOF'
#include <atomic>
#include <cstdio>
#include <expected>
#include <string>
#include <thread>
#include <vector>
static std::expected<int, std::string> half(int n) {
    if (n % 2) return std::unexpected(std::string("odd"));
    return n / 2;
}
int main() {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SVE)
    // Exercise the compiler's advertised instruction set even if this small
    // test's loops would not otherwise be vectorised. This must not reach an
    // ARM64 player whose CPU/kernel does not provide SVE (MetropolisStreetRacer--QilinRecomp#4).
    asm volatile("cntb x9" ::: "x9");
#endif
    std::vector<std::thread> pool;
    std::atomic<int> sum{0};
    for (int i = 0; i < 4; ++i) pool.emplace_back([&sum, i] { sum += i; });
    for (auto& t : pool) t.join();
    const auto h = half(84);
    std::printf("hello %d %s\n", h ? *h + sum.load() : -1, half(3) ? "?" : half(3).error().c_str());
    return 0;
}
EOF
cd "$scratch"
# shellcheck disable=SC2086
compile_cc "$cxxflags $native" -c hello.cpp -o hello.o
# Without the kit's libs: they hold the game's own main (linked whole), which
# the stand-in game below links.
# shellcheck disable=SC2086
compile_cc "$ldflags" -o hello hello.o -lpthread
said=$(./hello) || fail "the compiled program failed (exit $?): $said"
[ "$said" = "hello 48 odd" ] || fail "the compiled program said: $said"
echo "compile, link and run: ok"

# The kit's library with empty function tables: the launcher's link. Started
# with no folder, the stand-in game stops at once with its usage (exit 2,
# ridgeracer7/src/main.cpp), having loaded everything it links.
# shellcheck disable=SC2086
compile_cc "$cxxflags $native" -c "$here/link_check.cpp" -o link_check.o
# shellcheck disable=SC2086
link_cc '' -o "$exe" link_check.o
set +e
"./$exe" > run.txt 2>&1
code=$?
set -e
[ "$code" -eq 2 ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "the stand-in game ended with $code, not its usage"; }
# SDL3 is built without a word when libusb's headers aren't there, and then reads no Switch 2 controller.
grep -aq 'libusb-1\.0\.so' "$exe" || fail "SDL3 in $exe was built without libusb (Switch 2 controllers)"
echo "kit link: ok ($(du -h "$exe" | cut -f1))"

if [ "${QILIN_ARM64_BASELINE_TEST:-0}" = 1 ]; then
    command -v qemu-aarch64 >/dev/null || fail "ARM64 baseline check needs qemu-aarch64"
    # A negative control proves that the emulator really rejects the extension
    # implicated in MetropolisStreetRacer--QilinRecomp#4; merely running on a
    # modern ARM build runner cannot.
    cat > sve-control.cpp <<'EOF'
int main() { asm volatile("cntb x9" ::: "x9"); return 0; }
EOF
    # shellcheck disable=SC2086
    compile_cc "$cxxflags" -mcpu=cortex_x3 -c sve-control.cpp -o sve-control.o
    # shellcheck disable=SC2086
    compile_cc "$ldflags" -o sve-control sve-control.o  # (without the kit's libs, as above)
    set +e
    (ulimit -c 0; qemu-aarch64 -cpu cortex-a53 ./sve-control) > sve-control.txt 2>&1
    code=$?
    set -e
    [ "$code" -eq 132 ] || { cat sve-control.txt; fail "SVE negative control ended with $code instead of SIGILL (132)"; }
    echo "baseline ARM64 negative control: unsupported SVE is rejected"
    [ "$(qemu-aarch64 -cpu cortex-a53 ./hello)" = "hello 48 odd" ] || fail "compiled C++ program does not run on baseline ARM64"
    set +e
    qemu-aarch64 -cpu cortex-a53 "./$exe" > baseline-run.txt 2>&1
    code=$?
    set -e
    [ "$code" -eq 2 ] && grep -q '^usage: ' baseline-run.txt || { cat baseline-run.txt; fail "baseline ARM64 game startup ended with $code, not its usage"; }
    echo "baseline ARM64: compiled C++ and linked runtime run without SVE/LSE"
fi

# The launcher starts, inside a frontend's AppImage too, and says what it can do (no window).
"$top/Play $title" --help | grep -q -e '--setup' || fail "the launcher doesn't start"
APPDIR=/tmp/.mount_smoke LD_LIBRARY_PATH=/tmp/.mount_smoke/usr/lib "$top/Play $title" --help | grep -q -e '--setup' ||
    fail "the launcher doesn't start from an AppImage"
echo "launcher: starts"

# The recompiler starts and answers the launcher's identify contract: JSON
# on standard output, exit 2 for what isn't a game folder (a file, an empty
# folder).
"$kit/qilin" --version
printf '\011\000' > standin.bin
mkdir "empty folder"
for input in standin.bin "empty folder"; do
    set +e
    "$kit/qilin" identify "$input" --json > identify.json 2> identify.log
    code=$?
    set -e
    [ "$code" -eq 2 ] && grep -q '"ok": false' identify.json || { cat identify.json identify.log; fail "qilin identify said $code for $input"; }
done
echo "recompiler: ok"

# Nothing newer than the oldest glibc, and only the system's own libraries.
for f in "$top/Play $title" "$kit/qilin" "$scratch/$exe"; do
    symbols=$(objdump -T "$f") || fail "can't read dynamic symbols from $f"
    newest=$(printf '%s\n' "$symbols" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)
    [ "$(printf '%s\n%s\n' "$newest" "$floor" | sort -V | tail -1)" = "$floor" ] || fail "$(basename "$f") needs glibc $newest (newer than $floor)"
    dynamic=$(readelf -d "$f") || fail "can't read dynamic section from $f"
    needed=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')
    for n in $needed; do
        case $n in
        libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*.so.*) ;;
        *) fail "$(basename "$f") needs $n from the system" ;;
        esac
    done
    echo "$(basename "$f"): glibc $newest at most; needs $needed"
done
echo "smoke test: passed"
