#!/usr/bin/env python3
"""Stage an Android APK that builds the player’s Ridge Racer 7 disc on-device."""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile


# Each ABI: zig 0.17.1's executable for that CPU's Linux (unmodified), clang's names for it.
# x86_64 is the emulator's: CI's self-test APK, which runs without ARM translation.
ABIS = {
    "arm64-v8a": {"zig": "e7eef14c4b674845fa65bbd6ad0dbf82037f6cb4364db7973ed23579a5fc26c0",
                  "triple": "aarch64-linux-android", "clang_arch": "aarch64", "elf_machine": 183},
    "x86_64": {"zig": "58959f01285c05a74276f09327b551d42ed6006bf325a78dc661a024e314987b",
               "triple": "x86_64-linux-android", "clang_arch": "x86_64", "elf_machine": 62},
}


def ndk_revision(properties):
    revisions = []
    for line in properties.splitlines():
        key, sep, value = line.partition("=")
        if sep and key.strip() == "Pkg.Revision":
            revisions.append(value.strip())
    return revisions[0] if len(revisions) == 1 else None


def package_device_builder(kit, build, compiler, ndk, abi="arm64-v8a"):
    spec = ABIS[abi]
    recompiler = build / "qilin"
    with recompiler.open("rb") as executable:
        header = executable.read(64)
    # ELF64, little endian. The e_type and e_machine fields follow the 16-byte identification.
    if (len(header) != 64 or header[:6] != b"\x7fELF\x02\x01"
            or int.from_bytes(header[16:18], "little") not in (2, 3)
            or int.from_bytes(header[18:20], "little") != spec["elf_machine"]):
        raise ValueError(f"The recompiler at {recompiler} is not an ELF executable for {abi}.")
    with compiler.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != spec["zig"]:
            raise ValueError(f"Use the unmodified Zig 0.17.1 Linux executable for {abi}.")
    if ndk_revision((ndk / "source.properties").read_text(encoding="utf-8")) != "29.0.14206865":
        raise ValueError("The device builder requires the Android NDK r29 used for the game runtime.")
    # (The Linux host's, by name: a second host's folder or a .DS_Store stopped it with "too many values to unpack".)
    prebuilt = ndk / "toolchains/llvm/prebuilt/linux-x86_64"
    if not prebuilt.is_dir():
        raise ValueError(f"The NDK at {ndk} has no toolchains/llvm/prebuilt/linux-x86_64: the device builder is made on Linux.")
    sysroot = prebuilt / "sysroot"
    clang = prebuilt / "lib/clang/21"
    triple = spec["triple"]
    lib = sysroot / "usr/lib" / triple
    # The compiler's own headers (its intrinsics), from zig's release beside the executable:
    # the NDK's are its clang 21's, and zig's clang 22 doesn't have some builtins they use.
    headers = compiler.parent / "lib/include"
    if not (headers / "arm_neon.h").is_file():
        raise ValueError(f"Zig's lib/include folder is missing beside {compiler}: use its whole release.")
    builder = kit / "device-builder"
    native = builder / "jniLibs" / abi
    native.mkdir(parents=True)
    shutil.copy2(compiler, native / "libqilin_clang.so")
    shutil.copy2(recompiler, native / "libqilin_lift.so")
    assets = builder / "assets"
    assets.mkdir()
    shutil.copytree(kit / "LICENSES", assets / "licenses")
    shutil.copy2(kit / "LICENSE.txt", assets / "licenses/Project.txt")
    shutil.copy2(compiler.with_name("LICENSE"), assets / "licenses/Zig.txt")
    shutil.copy2(ndk / "NOTICE.toolchain", assets / "licenses/NDK.txt")
    with zipfile.ZipFile(assets / "device-kit.zip", "w", compression=zipfile.ZIP_DEFLATED, strict_timestamps=False) as archive:
        for source, prefix in ((kit / "include", "include"),
                               (headers, "clang/include"),
                               (sysroot / "usr/include", "sysroot/usr/include")):
            for path in sorted(source.rglob("*")):
                if path.is_file():
                    archive.write(path, prefix + "/" + path.relative_to(source).as_posix())
        archive.write(build / "kit/libridgeracer7_kit.a", "runtime.a")
        archive.write(build / "kit/libridgeracer7_libs.a", "libs.a")
        # The self-test's program (DeviceBuild.selfTest): the lifted code's stand-ins, linked as the game is.
        archive.write(Path(__file__).resolve().parent / "link_check.cpp", "selftest/link_check.cpp")
        archive.write(clang / f"lib/linux/libclang_rt.builtins-{spec['clang_arch']}-android.a", "builtins.a")
        prefix = f"sysroot/usr/lib/{triple}"
        archive.write(clang / f"lib/linux/{spec['clang_arch']}/libunwind.a", f"{prefix}/libunwind.a")
        for name in ("libc++_static.a", "libc++abi.a"):
            archive.write(lib / name, f"{prefix}/{name}")
        for name in ("crtbegin_so.o", "crtend_so.o", "libandroid.so", "liblog.so",
                     "libOpenSLES.so", "libdl.so", "libm.so", "libc.so"):
            archive.write(lib / "33" / name, f"{prefix}/33/{name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--sdl", type=Path, required=True)
    parser.add_argument("--licenses", type=Path, required=True)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--device-zig", type=Path, required=True)
    parser.add_argument("--abi", choices=sorted(ABIS), default="arm64-v8a")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    if args.output.exists():
        parser.error("choose a new path for the Android project")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    source = root / "tools/player-kit/android"

    def ignore_local_gradle_files(folder, names):
        relative = Path(folder).relative_to(source)
        if relative == Path("."):
            return {".gradle", "build", "local.properties"}.intersection(names)
        return {"build"}.intersection(names) if relative == Path("app") else ()

    with tempfile.TemporaryDirectory(dir=args.output.parent) as temporary:
        kit = Path(temporary) / "project"
        shutil.copytree(source, kit, ignore=ignore_local_gradle_files)
        # (The headers the lifted code reads, and no others: each is part of the phone's kept files' keys.)
        subprocess.run([sys.executable, str(root / "tools/player-kit/check-kit-includes.py"), "--copy", str(kit / "include")], check=True)
        project = args.sdl / "android-project"
        shutil.copytree(project / "app/src/main/java/org", kit / "app/src/main/java/org")
        shutil.copytree(project / "gradle", kit / "gradle")
        (kit / "gradle/wrapper/gradle-wrapper.properties").write_text(
            "distributionBase=GRADLE_USER_HOME\ndistributionPath=wrapper/dists\n"
            "distributionUrl=https\\://services.gradle.org/distributions/gradle-8.12-bin.zip\n"
            "distributionSha256Sum=7a00d51fb93147819aab76024feece20b6b84e420694101f276be952e08bef03\n"
            "zipStoreBase=GRADLE_USER_HOME\nzipStorePath=wrapper/dists\n", encoding="utf-8")
        shutil.copytree(args.licenses, kit / "LICENSES")
        shutil.copy2(root / "LICENSE", kit / "LICENSE.txt")
        try:
            package_device_builder(kit, args.build, args.device_zig, args.ndk, args.abi)
        except ValueError as error:
            parser.error(str(error))
        (kit / "device-builder/abi.txt").write_text(args.abi + "\n", encoding="utf-8")
        kit.rename(args.output)
    print(args.output)


if __name__ == "__main__":
    main()
