"""Checks and publication shared by the Qilin host shader build scripts."""
import argparse
import hashlib
import http.client
import os
import pathlib
import re
import shutil
import socket
import ssl
import stat
import struct
import subprocess
import tempfile
import sys
import time
import urllib.error
import urllib.request

_ARRAY = re.compile(r"inline constexpr uint32_t (\w+)\[\] = \{([^}]*)\};")
_WORDS = re.compile(r"(?:\s*0x[0-9a-fA-F]{8}\s*,)+\s*")
_PROLOGUE = re.compile(r"(?:[ \t]*(?://[^\r\n]*)?\r?\n)*"
                       r"[ \t]*#pragma once[ \t]*\r?\n[ \t]*#include <cstdint>[ \t]*\r?\n")


# C++'s reserved words that GLSL lets a shader use as names. Metal's language is C++, and MoltenVK passes a
# name on as it is: Metal then refuses the whole shader (`register`, in six games' Mac releases).
_CPP_WORDS = frozenset("""alignas alignof and and_eq asm auto bitand bitor catch char char8_t char16_t char32_t class
    compl concept consteval constexpr constinit const_cast co_await co_return co_yield decltype delete dynamic_cast
    enum explicit export extern friend goto inline long mutable namespace new noexcept not not_eq nullptr operator or
    or_eq private protected public register reinterpret_cast requires short signed sizeof static static_assert
    static_cast template this thread_local throw try typedef typeid typename union unsigned using virtual volatile
    wchar_t xor xor_eq""".split())


def refuse_cpp_name(instruction, label):
    """Refuse an OpName or OpMemberName whose name is a reserved word in C++."""
    text = b"".join(struct.pack("<I", w) for w in instruction[2 if instruction[0] & 0xFFFF == 5 else 3:])
    name = text.split(b"\0", 1)[0].decode("utf-8", "replace").split("(", 1)[0]
    if name in _CPP_WORDS:
        raise ValueError(f"{label}: `{name}` is a reserved word in C++, so Apple's Metal refuses the shader: rename it")


def checked_words(words, label):
    if len(words) <= 5 or words[0] != 0x07230203 or words[3] == 0 or words[4] != 0:
        raise ValueError(f"{label}: invalid SPIR-V header")
    offset = 5
    while offset < len(words):
        count = words[offset] >> 16
        if count == 0 or count > len(words) - offset:
            raise ValueError(f"{label}: incomplete SPIR-V instruction at word {offset}")
        if words[offset] & 0xFFFF in (5, 6):  # OpName, OpMemberName
            refuse_cpp_name(words[offset:offset + count], label)
        offset += count
    return words


def check_generated(text, names, target):
    prologue = _PROLOGUE.match(text)
    if not prologue:
        raise ValueError(f"{target}: invalid generated shader header")
    offset = prologue.end()
    arrays = list(_ARRAY.finditer(text, offset))
    if [entry[1] for entry in arrays] != names:
        raise ValueError(f"{target}: generated shader arrays differ from the build list")
    generated = {}
    for entry in arrays:
        if text[offset:entry.start()].strip():
            raise ValueError(f"{target}: unexpected content before {entry[1]}")
        offset = entry.end()
        name, body = entry.groups()
        label = f"{target}: {name}"
        if not _WORDS.fullmatch(body):
            raise ValueError(f"{label}: invalid generated shader words")
        words = tuple(int(word, 16) for word in re.findall(r"0x[0-9a-fA-F]{8}", body))
        generated[name] = checked_words(words, label)
    if text[offset:].strip():
        raise ValueError(f"{target}: unexpected content after the generated shader arrays")
    return generated


def compile_words(compiler, src, out, extra=()):
    # A compiler wrapper may report success without an output. Remove the previous
    # pass before compiling so it cannot be reused for a different shader.
    out.unlink(missing_ok=True)
    command = [compiler, "-V", "--target-env", "vulkan1.3", *extra, "-o", str(out), str(src)]
    run = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         encoding="utf-8", errors="replace")
    if run.returncode:
        raise ValueError(f"{compiler} failed on {src.name} {' '.join(extra)}:\n{run.stdout}")
    binary = out.read_bytes()
    if len(binary) % 4:
        raise ValueError(f"{src}: compiler output is missing a complete SPIR-V word")
    return checked_words(struct.unpack(f"<{len(binary) // 4}I", binary), src)


def write_generated(target, lines):
    write_bytes(target, ("\n".join(lines) + "\n").encode("utf-8"))


def _new_file_mode():
    """What open() would give a new file: 0666 less the umask (NamedTemporaryFile makes 0600)."""
    mask = os.umask(0o022)
    os.umask(mask)
    return 0o666 & ~mask


def write_bytes(target, data):
    if target.is_file() and target.read_bytes() == data:
        return
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=target.parent, prefix=target.name + ".", delete=False) as stream:
            temporary = pathlib.Path(stream.name)
            stream.write(data)
        # The file it replaces keeps its mode; a new one gets an ordinary file's.
        temporary.chmod(stat.S_IMODE(target.stat().st_mode) if target.is_file() else _new_file_mode())
        os.replace(temporary, target)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def sources_hash(src: pathlib.Path, shaders) -> str:
    h = hashlib.sha256(repr(shaders).encode())  # the variants too, not just the files
    for f in sorted(src.rglob("*")):
        if f.is_file():
            h.update(f.relative_to(src).as_posix().encode() + b"\0")
            h.update(f.read_bytes().replace(b"\r\n", b"\n") + b"\0")
    return h.hexdigest()


def _passes(error):
    """Whether a failed download may work a moment later: a busy server (429, 5xx) or a broken connection."""
    if isinstance(error, urllib.error.HTTPError):
        return error.code == 429 or 500 <= error.code < 600
    if isinstance(error, urllib.error.URLError):
        error = error.reason
    return isinstance(error, (ConnectionError, TimeoutError, socket.gaierror, http.client.HTTPException, ssl.SSLError)) and \
        not isinstance(error, (ssl.SSLCertVerificationError, http.client.InvalidURL))


def second_address(url):
    """Another server's address of the same commit's file, for one of raw.githubusercontent.com's, or None.
    (Not this project's own repositories: the other server keeps what it was once asked for.)"""
    file = re.fullmatch(r"https://raw\.githubusercontent\.com/(?!Qilin1066/)([^/]+/[^/]+)/([^/]+)/(.+)", url)
    return f"https://cdn.jsdelivr.net/gh/{file[1]}@{file[2]}/{file[3]}" if file else None


def download(url, agent=None, pauses=(3, 10, 30)):
    """The bytes at `url`: tried again after each of the pauses (seconds) where the failure may pass, from the
    third try on at the second address first. (The callers check the file's hash.)"""
    second = second_address(url)
    for number, pause in enumerate((*pauses, None), 1):
        for address in ((second, url) if second and number > 2 else (url,)):
            request = urllib.request.Request(address, headers={"User-Agent": agent} if agent else {})
            try:
                with urllib.request.urlopen(request, timeout=60) as r:
                    return r.read()
            except (OSError, http.client.HTTPException) as error:
                if address == second:
                    print(f"{address}: {error}", file=sys.stderr)
                    continue
                if pause is None or not _passes(error):
                    raise
                print(f"{url}: {error}; trying again in {pause} s", file=sys.stderr)
                time.sleep(pause)


def third_party(root, src, tmp):
    """Stage verified headers in an include tree isolated from build caches."""
    pins = src / "third_party.txt"
    if not pins.exists():
        return []
    entries = {}
    for number, line in enumerate(pins.read_text(encoding='utf-8').splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        if len(fields) != 3 or not re.fullmatch(r"[0-9a-fA-F]{64}", fields[0]):
            raise ValueError(f"{pins}:{number}: expected SHA-256, relative path and URL")
        digest, path, url = fields
        digest = digest.lower()
        relative = pathlib.PurePosixPath(path)
        if relative.is_absolute() or ".." in relative.parts or not relative.parts or "\\" in path or ":" in path:
            raise ValueError(f"{pins}:{number}: include path must stay inside the dependency folder")
        key = relative.as_posix().casefold()
        if key in entries:
            if entries[key][:2] != (relative, digest):
                raise ValueError(f"{pins}:{number}: conflicting pin for {relative}")
            continue
        entries[key] = (relative, digest, url)

    caches = [build / "_deps" / "qilin_post" for build in sorted(root.glob("build*"))]
    folders = []
    for relative, digest, url in entries.values():
        for cache in caches:
            try:
                data = (cache / relative).read_bytes()
            except (FileNotFoundError, NotADirectoryError, IsADirectoryError, PermissionError):
                continue
            if hashlib.sha256(data).hexdigest() == digest:
                break
        else:
            data = download(url)
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError(f"{url} does not match its pinned SHA-256")
        staged = tmp / "third_party" / relative
        staged.parent.mkdir(parents=True, exist_ok=True)
        staged.write_bytes(data)
        if staged.parent not in folders:
            folders.append(staged.parent)
    return [f"-I{f}" for f in folders]


def find_compiler(root, named):
    named = named or os.environ.get("GLSLANG_VALIDATOR")
    if named:
        path = pathlib.Path(named)
        if path.is_file():
            return str(path.resolve())
        if found := shutil.which(named):
            return found
        raise ValueError(f"no compiler at {named}")
    for name in ("glslangValidator", "glslang"):
        if found := shutil.which(name):
            return found
    exe = ".exe" if os.name == "nt" else ""
    for build in sorted(root.glob("build*")):
        for found in sorted((build / "_deps/glslang-build").rglob("glslang" + exe)):
            if found.is_file():
                return str(found)
    return None


def script_name(root):
    """The script that is running, as a developer would type it (tools/build_shaders.py)."""
    script = pathlib.Path(sys.argv[0] or "build_shaders.py")
    try:
        return script.resolve().relative_to(pathlib.Path(root).resolve()).as_posix()
    except (OSError, ValueError):
        return script.name


def run_group(root, compiler, src, target, shaders, checking, verify_output=False):
    stamp = f"// Sources: {sources_hash(src, shaders)}"
    script = script_name(root)
    if checking:
        existing = target.read_text(encoding="utf-8") if target.is_file() else ""
        if stamp not in existing.splitlines()[:4]:
            raise ValueError(f"{target.relative_to(root)} is out of date: run {script}")
        generated = check_generated(existing, [ident for _, ident, _ in shaders], target.relative_to(root))
    if compiler is None:
        return
    lines = [f"// Generated by {script} from {src.relative_to(root).as_posix()}/: do not edit.",
             stamp, "#pragma once", "#include <cstdint>", ""]
    with tempfile.TemporaryDirectory() as tmp:
        scratch = pathlib.Path(tmp)
        include = third_party(root, src, scratch)
        for name, ident, extra in shaders:
            words = compile_words(compiler, src / name, scratch / "out.spv", [*include, *extra])
            if checking:
                if verify_output and words != generated[ident]:
                    raise ValueError(f"{target.relative_to(root)}: {ident} differs from glslang output")
                continue
            lines.append(f"inline constexpr uint32_t {ident}[] = {{")
            for i in range(0, len(words), 8):
                lines.append("    " + ", ".join(f"0x{w:08x}" for w in words[i:i + 8]) + ",")
            lines.append("};")
    if not checking:
        write_generated(target, lines)


def main(root, groups) -> int:
    parser = argparse.ArgumentParser(description="Build or check the Qilin shader headers.")
    parser.add_argument("--check", action="store_true", help="check sources and generated SPIR-V")
    parser.add_argument("--verify-output", action="store_true",
                        help="check generated SPIR-V against output from the selected compiler")
    parser.add_argument("--compiler", help="glslang executable")
    parser.add_argument("--only", help="a generated file, relative to the repository root")
    args = parser.parse_args()
    if args.only is not None:
        only = args.only.replace("\\", "/")
        groups = [group for group in groups if only in (group[1].name, group[1].relative_to(root).as_posix())]
        if not groups:
            parser.error(f"--only {args.only}: no matching generated shader file")
    try:
        compiler = find_compiler(root, args.compiler)
    except ValueError as error:
        parser.error(str(error))
    if not compiler and (args.verify_output or not args.check):
        parser.error("glslang not found: install it or set --compiler")
    failed = False
    for src, target, shaders in groups:
        try:
            run_group(root, compiler, src, target, shaders, args.check or args.verify_output, args.verify_output)
        except (OSError, ValueError) as error:
            print(f"{pathlib.Path(sys.argv[0] or 'build_shaders').stem}: {error}", file=sys.stderr)
            failed = True
    if not compiler:
        print("glslang not found: checked the hashes and generated SPIR-V structure")
    return 1 if failed else 0
