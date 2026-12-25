#!/usr/bin/env python3
"""Stage an Android APK that builds the player’s Ridge Racer 7 disc on-device."""
import argparse
import fnmatch
import hashlib
import os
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


# Headers the lifted code (C++ over the C++ and C libraries, and the processor's intrinsics) never reads, which the
# phone unpacked and read through all the same after every app update: Android's own interfaces (graphics, media,
# camera), the kernel's for devices, libc++'s copies for C++03, and the intrinsics of processors no phone has.
UNUSED_SYSTEM = ("EGL", "GLES", "GLES2", "GLES3", "KHR", "OMXAL", "SLES", "aaudio", "amidi", "camera", "c++/v1/__cxx03", "drm",
                 "media", "misc", "mtd", "rdma", "scsi", "sound", "unicode", "video", "vk_video", "vulkan", "xen")
UNUSED_COMPILER = ("altivec.h", "andes_vector.h", "arm_mve.h", "arm_cde.h", "arm_cmse.h", "hexagon_*", "htm*", "hvx_*", "larchintrin.h",
                   "lasxintrin.h", "lsxintrin.h", "msa.h", "openmp_wrappers/*", "ppc_wrappers/*", "llvm_libc_wrappers/*", "riscv_*",
                   "s390intrin.h", "sifive_vector.h", "vecintrin.h", "velintrin*", "wasm_simd128.h", "*spirv*")


def system_headers(folder, triple):
    """The NDK's headers lifted code can read, for one processor: (file, name) pairs."""
    others = {t for t in ("aarch64-linux-android", "arm-linux-androideabi", "i686-linux-android", "riscv64-linux-android",
                          "x86_64-linux-android") if t != triple}
    for path in sorted(folder.rglob("*")):
        name = path.relative_to(folder).as_posix()
        if path.is_file() and name.split("/")[0] not in others and not any(name.startswith(u + "/") for u in UNUSED_SYSTEM):
            yield path, name


def compiler_headers(folder):
    """The same of the compiler's own."""
    for path in sorted(folder.rglob("*")):
        name = path.relative_to(folder).as_posix()
        if path.is_file() and not any(fnmatch.fnmatchcase(name, u) for u in UNUSED_COMPILER):
            yield path, name


def check_headers(kit, prebuilt, triple):
    """The kit's headers hold all that the lifted code's lead to: preprocessed by the NDK's clang with nothing else to read."""
    names = [p.relative_to(kit / "include").as_posix() for p in sorted((kit / "include").rglob("*.hpp"))]
    system = kit / "sysroot/usr/include"
    subprocess.run([str(prebuilt / "bin/clang++"), f"--target={triple}33", "-std=c++23", "-O2", "-w", "-nostdinc",
                    "-isystem", str(system / "c++/v1"), "-isystem", str(kit / "clang/include"),
                    "-isystem", str(system / triple), "-isystem", str(system), "-I", str(kit / "include"),
                    "-E", "-x", "c++", "-", "-o", os.devnull],
                   input="".join(f'#include "{n}"\n' for n in ["qilin/rt/cpu.hpp", *names]), text=True, check=True)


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
    staged = builder / "headers"
    wanted = [(path, f"include/{path.relative_to(kit / 'include').as_posix()}") for path in sorted((kit / "include").rglob("*")) if path.is_file()]
    wanted += [(path, f"clang/include/{name}") for path, name in compiler_headers(headers)]
    wanted += [(path, f"sysroot/usr/include/{name}") for path, name in system_headers(sysroot / "usr/include", triple)]
    for path, name in wanted:
        (staged / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, staged / name)
    check_headers(staged, prebuilt, triple)
    with zipfile.ZipFile(assets / "device-kit.zip", "w", compression=zipfile.ZIP_DEFLATED, strict_timestamps=False) as archive:
        for _, name in wanted:
            archive.write(staged / name, name)
        shutil.rmtree(staged)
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
        # (Only the headers the lifted code reads, without their comments: each decides whether an update compiles the
        # game again on the phone.)
        subprocess.run([sys.executable, str(Path(__file__).resolve().with_name("check-kit-includes.py")), "--fill",
                        str(root / "runtime/include"), str(kit / "include")], check=True)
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
