#!/bin/bash
# Builds the Android APK that recompiles the player's own disc on the phone:
# the game's runtime and the recompiler cross-built for Android (ARM64), zig's
# compiler for ARM64 Linux to compile the generated code there, and the app
# (tools/player-kit/android) that runs them (DeviceBuild.java).
#
#   build-android-apk.sh <version> <output folder>
#
# Writes <PACKAGE>-<version>-android.apk (ARM64, release, signed when
# QILIN_KEYSTORE is set) and <PACKAGE>-<version>-android-selftest.apk (x86_64,
# debug: CI's emulator check, LauncherActivity's qilin.selftest extra, which
# runs without ARM translation; under it zig's static compiler doesn't start)
# to the output folder.
#
# Environment:
#   ANDROID_HOME   the Android SDK, with build-tools 35.0.0 and platform 35
#   ANDROID_NDK    NDK r29 (29.0.14206865), the one the runtime is built with
#   DEVICE_ZIG     zig 0.17.1's executable for aarch64 Linux (checked by package-android.py)
#   DEVICE_ZIG_X86_64  the same for x86_64 Linux, for the self-test APK
#   QILIN_KEYSTORE, QILIN_KEYSTORE_PASSWORD, QILIN_KEY_ALIAS, QILIN_KEY_PASSWORD
#                  the release key (app/build.gradle); unset, the release APK is unsigned
set -euo pipefail
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# = 2 ] || { echo "usage: $0 <version> <output folder>" >&2; exit 2; }
version=$1
case $version in
    ""|*/*|*\\*|*[[:cntrl:]]*)
        echo "build-android-apk: version must be a nonempty label without path separators or control characters" >&2
        exit 1 ;;
esac
root=$(cd "$(dirname "$0")/../.." && pwd)
here=$root/tools/player-kit
builds=${QILIN_ANDROID_BUILD:-$root/build-android}

# This project's part: the archive of the runtime and the programs the APK carries.
kit_targets="ridgeracer7_kit ridgeracer7_kit_link_check qilin"

. "$here/games.sh"
. "$here/licenses.sh"
case $version in  # versions made only of digits and dots are releases
    *[!0-9.]*) code=1 ;;  # a development build
    *) if [[ ! $version =~ ^0*([0-9]{1,4})(\.([0-9]{1,3})(\.([0-9]{1,3}))?)?$ ]]; then
           echo "build-android-apk: invalid numeric version $version" >&2
           exit 1
       fi
       # Base 10 keeps components with leading zeroes, such as 1.08.0, valid.
       code=$(( 10#${BASH_REMATCH[1]} * 1000000 + 10#${BASH_REMATCH[3]:-0} * 1000 + 10#${BASH_REMATCH[5]:-0} ))
       if (( code < 1 || code > 2147483647 )); then
           echo "build-android-apk: version $version is outside the Android versionCode range" >&2
           exit 1
       fi ;;
esac

# Work on the output filesystem so publishing each complete APK is a rename.
out=$(mkdir -p "$2" && cd "$2" && pwd)
stage=$(mktemp -d "$out/.qilin-apk.XXXXXX")
trap 'rm -rf "$stage"' EXIT

# The Android project for one ABI, built with gradle's tasks: build_apk <abi> <zig> <tasks...>
build_apk() {
    abi=$1; zig=$2; shift 2
    build=$builds/$abi
    "$here/try-again.sh" cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static \
        -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON
    # shellcheck disable=SC2086
    cmake --build "$build" --target $kit_targets --parallel "$(nproc)"
    python3 "$here/check-android-lib.py" --ndk "$ANDROID_NDK" --abi "$abi" "$build/libridgeracer7_kit_link_check.so"
    rm -rf "$stage/licences-$abi"
    project_licenses "$stage/licences-$abi"
    project=$stage/project-$abi
    python3 "$here/package-android.py" "$build" --sdl "$build/_deps/sdl3-src" --licenses "$stage/licences-$abi" \
        --ndk "$ANDROID_NDK" --device-zig "$zig" --abi "$abi" --output "$project"
    if [ "$abi" = x86_64 ]; then  # the self-test APK: its tracer, for a program the system call filter stops
        # (One folder: none wrote the tracer to /libqilin_trace.so, more than one to a path with a line end in it.)
        trace_dir=$(find "$project" -type d -path "*jniLibs/x86_64")
        if [ -z "$trace_dir" ] || [ "$(printf '%s\n' "$trace_dir" | wc -l)" -ne 1 ]; then
            echo "build-android-apk: expected one jniLibs/x86_64 folder in $project, found: ${trace_dir:-none}" >&2; exit 1
        fi
        "$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android33-clang" -O2 -Wall -Werror \
            "$here/android/selftest-trace.c" -o "$trace_dir/libqilin_trace.so"
    fi
    cp "$build/_deps/sdl3-src/android-project/gradlew" "$project/"
    chmod +x "$project/gradlew"
    (cd "$project" && "$here/try-again.sh" ./gradlew --no-daemon --max-workers 2 -PqilinVersion="$version" -PqilinVersionCode="$code" \
        -PqilinNdk="$ANDROID_NDK" -PqilinAbi="$abi" "$@")
}

build_apk arm64-v8a "$DEVICE_ZIG" assembleRelease
apks=$stage/project-arm64-v8a/app/build/outputs/apk
release=$apks/release/app-release.apk
[ -f "$release" ] || release=$apks/release/app-release-unsigned.apk
build_apk x86_64 "$DEVICE_ZIG_X86_64" assembleDebug
selftest=$stage/project-x86_64/app/build/outputs/apk/debug/app-debug.apk
"$ANDROID_HOME/build-tools/35.0.0/zipalign" -c -P 16 4 "$release"
"$ANDROID_HOME/build-tools/35.0.0/zipalign" -c -P 16 4 "$selftest"
if [ -n "${QILIN_KEYSTORE:-}" ]; then
    "$ANDROID_HOME/build-tools/35.0.0/apksigner" verify --print-certs "$release"
fi
release_out=$out/$PACKAGE-$version-android.apk
selftest_out=$out/$PACKAGE-$version-android-selftest.apk
if [ -d "$release_out" ] || [ -d "$selftest_out" ]; then
    echo "build-android-apk: an APK destination is a directory" >&2
    exit 1
fi
mv -fT -- "$release" "$release_out"
mv -fT -- "$selftest" "$selftest_out"
ls -l "$out"
