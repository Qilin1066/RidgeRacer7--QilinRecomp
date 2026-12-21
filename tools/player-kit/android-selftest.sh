#!/bin/bash
# Runs the APK's on-device toolchain check (DeviceBuild.selfTest) on the
# connected device or emulator and fails unless it passes; on a failure, shows
# what the system logged and how the bundled compiler runs by hand.
#   android-selftest.sh <the -android-selftest.apk>
set -euo pipefail
[ "$#" -eq 1 ] || { echo "usage: $0 <the -android-selftest.apk>" >&2; exit 2; }
apk=$1
aapt=aapt
adb_command=adb
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}
if [ -n "$sdk" ]; then
    for candidate in "$sdk/build-tools/35.0.0/aapt" "$sdk/build-tools/35.0.0/aapt.exe"; do
        if [ -x "$candidate" ]; then aapt=$candidate; break; fi
    done
    if ! command -v "$adb_command" >/dev/null 2>&1; then
        for candidate in "$sdk/platform-tools/adb" "$sdk/platform-tools/adb.exe"; do
            if [ -x "$candidate" ]; then adb_command=$candidate; break; fi
        done
    fi
fi
# These arguments are for Android's shell. Git Bash must leave its absolute paths alone.
adb_shell() { MSYS2_ARG_CONV_EXCL='*' "$adb_command" shell "$@"; }

pkg=$("$aapt" dump badging "$apk" | sed -n "s/^package: name='\([^']*\)'.*/\1/p")
[[ "$pkg" == *.device ]] || { echo "android-selftest: no *.device package in $apk" >&2; exit 1; }
"$adb_command" install -r "$apk"
activity=$(adb_shell cmd package resolve-activity --brief -c android.intent.category.LAUNCHER "$pkg" | tr -d '\r' | tail -1)
[[ "$activity" == "$pkg/"* ]] || { echo "android-selftest: no launcher activity for $pkg" >&2; exit 1; }
echo "Self-test of $pkg ($activity)"
log_since=$(adb_shell date +%s | tr -d '\r' || true)
# A previous process could still recreate the log or receive the launch intent without running onCreate.
adb_shell am force-stop "$pkg"
adb_shell run-as "$pkg" rm -f files/device-build.log
if ! launch=$(adb_shell am start -W -n "$activity" --ez qilin.selftest true 2>&1 | tr -d '\r') ||
        ! grep -Fxq 'Status: ok' <<< "$launch"; then
    printf 'android-selftest: could not start %s\n%s\n' "$activity" "$launch" >&2
    exit 1
fi
log=
missing_process=0
for _ in $(seq 1 360); do
    sleep 10
    log=$(adb_shell run-as "$pkg" cat files/device-build.log 2>/dev/null | tr -d '\r' || true)
    grep -Eq '^SELFTEST (OK$|FAILED:)' <<< "$log" && break
    if adb_shell pidof "$pkg" >/dev/null 2>&1; then
        missing_process=0
    else
        missing_process=$((missing_process + 1))
        if (( missing_process >= 2 )); then
            echo "android-selftest: $pkg exited before reporting a result or the device disconnected" >&2
            break
        fi
    fi
done
echo "$log"
grep -Fxq 'SELFTEST OK' <<< "$log" && exit 0

echo "::group::Diagnostics"
apk_path=$(adb_shell pm path "$pkg" | tr -d '\r' | sed -n 's/^package://p' | head -1 || true)
adb_shell getprop ro.product.cpu.abilist || true
adb_shell getprop ro.dalvik.vm.native.bridge || true
if [[ -n "$apk_path" ]]; then
    apk_dir=$(dirname "$apk_path")
    lib=$(adb_shell ls -d "$apk_dir"/lib/'*' | tr -d '\r' | head -1 || true)
    if [[ -n "$lib" ]]; then
        adb_shell run-as "$pkg" ls -l "$lib" || true
        for args in "version" "clang --version" "clang -### -c -x c++ /dev/null -o /dev/null"; do
            echo "--- zig $args"
            adb_shell run-as "$pkg" sh -c "'cd files && HOME=\$PWD ZIG_GLOBAL_CACHE_DIR=\$PWD/zig-cache $lib/libqilin_clang.so $args; echo exit \$?'" 2>&1 | tail -25 || true
        done
    fi
fi
echo "--- kernel: seccomp (the system call Android's app filter refused)"
"$adb_command" root > /dev/null 2>&1 && sleep 5 && "$adb_command" wait-for-device && adb_shell dmesg | grep -aiE "type=1326|seccomp|audit.*syscall" | tail -20 || echo "(no root)"
echo "--- logcat"
logcat_args=(-d)
if [[ "$log_since" =~ ^[0-9]+$ ]]; then logcat_args=(-t "$log_since.000"); fi
"$adb_command" logcat "${logcat_args[@]}" | grep -aiE "seccomp|SIGSYS|disallowed|syscall|F DEBUG|F libc|type=1326" | tail -60 || true
echo "::endgroup::"
exit 1
