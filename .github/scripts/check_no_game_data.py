#!/usr/bin/env python3
"""Fails if the repository holds anything made from a game: disc images, the console's
programs and packages, the game's own files, lifted code, or any binary or oversized file nobody has listed here.

  python3 .github/scripts/check_no_game_data.py            every file of every commit HEAD reaches
  python3 .github/scripts/check_no_game_data.py --worktree the files on disk git would take
                                                           (tracked, or new and not ignored)

A file deleted by a later commit is still published, so the default looks through the whole
history (CI fetches all of it). Files are judged by content as well as by name, so a renamed
disc image is found too. Only paths and reasons are printed, never contents.
"""
import argparse
import pathlib
import subprocess
import sys

# Names that are never committed, whatever is in them: disc images, the console's executables, packages, licences and system
# software, archives, saves, app packages and signing keys, and the formats the game keeps its data in.
EXTENSIONS = {
    "disc image": "iso 66600 bin dec ird",
    "console executable or module": "self sprx prx elf",
    "console package, licence or system software": "pkg rap rif edat sdat pup",
    "archive or package": "zip 7z rar gz xz zst tar apk aab dmg",
    "program or library": "exe dll so dylib a lib obj o pdb class jar",
    "save or memory dump": "sav mem dmp raw pfd",
    "signing key": "keystore jks p12 pfx pem key",
    "game file": "dat nub pam at3 sfo sfb gtf gmo vpo fpo",
}
BY_EXTENSION = {"." + e: kind for kind, names in EXTENSIONS.items() for e in names.split()}

# First bytes. (A disc image is told by its volume descriptor, below.)
MAGICS = [
    (b"SCE\0", "an encrypted PS3 program"), (b"\x7fPKG", "a PS3 package"), (b"NPD\0", "a PS3 licensed file"), (b"SCEUF\0", "PS3 system software"),
    (b"\0PSF", "a PARAM.SFO"), (b".SFB", "a PS3_DISC.SFB"), (b"PAMF", "a PS3 film"), (b"3IRD", "a disc's key file"),
    (b"\x7fELF", "an ELF program"), (b"MZ", "a Windows program"), (b"PK\x03\x04", "a ZIP archive"),
    (b"7z\xbc\xaf\x27\x1c", "a 7-Zip archive"), (b"\x1f\x8b", "a gzip archive"),
    (b"\xcf\xfa\xed\xfe", "a Mach-O program"), (b"\xca\xfe\xba\xbe", "a Mach-O program or Java class"),
]
# What qilin puts on the first line of everything it writes from the game (recomp/src/main.cpp).
LIFTED = (b"// Lifted from the game's program by qilin", b"// Lifted from one of the game's SPU programs by qilin",
          b"// Translated from the game's shaders by qilin", b"// The functions qilin doesn't lift yet")

# The binary files that belong here: kind of name, first bytes, largest size.
BINARY_OK = {".ico": (b"\x00\x00\x01\x00", 256 << 10), ".png": (b"\x89PNG\r\n\x1a\n", 512 << 10)}
# Text over 1 MiB that belongs here, with a ceiling each: none so far.
LARGE = 1 << 20
LARGE_OK = {}


def looks_like_disc(data):
    """An ISO 9660 volume descriptor at sector 16."""
    return data[0x8001:0x8006] == b"CD001"


def judge(path, data):
    """What is wrong with this file, or None."""
    suffix = pathlib.PurePosixPath(path).suffix.lower()
    if suffix in BY_EXTENSION:
        return f"{BY_EXTENSION[suffix]} ({suffix})"
    if looks_like_disc(data):
        return "a disc image"
    for magic, what in MAGICS:
        if data.startswith(magic) and b"\0" in data[:4096]:
            return what
    if data.startswith(LIFTED):
        return "code lifted from a game"
    if b"\0" in data:
        magic, limit = BINARY_OK.get(suffix, (None, 0))
        if magic is None or not data.startswith(magic):
            return "a binary file of a kind not listed in this check"
        if len(data) > limit:
            return f"a {suffix} of {len(data)} bytes (the limit is {limit})"
    elif len(data) > LARGE_OK.get(path, LARGE):
        return f"{len(data)} bytes of text (the limit is {LARGE_OK.get(path, LARGE)})"
    return None


def git(root, *args, stdin=None):
    return subprocess.run(["git", "-C", str(root), *args], input=stdin, stdout=subprocess.PIPE, check=True).stdout


def history(root):
    """(path, contents) of every blob in every commit HEAD reaches, each blob once per path it had."""
    if git(root, "rev-parse", "--is-shallow-repository").strip() == b"true":
        sys.exit("check_no_game_data: this clone is shallow, so its history can't be checked (fetch-depth: 0)")
    paths = {}
    # -m --root: merges and the first commit list their files too. core.quotePath off, NUL between fields.
    raw = git(root, "log", "--format=", "--raw", "-z", "-m", "--root", "--no-renames", "--no-abbrev", "HEAD")
    fields = raw.split(b"\0")
    i = 0
    while i + 1 < len(fields):
        record = fields[i].strip()
        if not record.startswith(b":"):
            i += 1
            continue
        _, mode, _, blob, status = record.split()
        if status != b"D" and mode != b"160000":
            paths[(blob, fields[i + 1])] = None
        i += 2
    cat = subprocess.Popen(["git", "-C", str(root), "cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    for blob, path in paths:
        cat.stdin.write(blob + b"\n")
        cat.stdin.flush()
        header = cat.stdout.readline().split()
        if len(header) != 3:
            sys.exit(f"check_no_game_data: git has no object {blob.decode()}")
        data = cat.stdout.read(int(header[2]))
        cat.stdout.read(1)
        yield path.decode("utf-8", "replace"), data
    cat.stdin.close()
    cat.stdout.close()
    cat.wait()


def worktree(root):
    names = git(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
    for name in sorted(set(filter(None, names.split(b"\0")))):
        path = name.decode("utf-8", "replace")
        file = pathlib.Path(root) / path
        if file.is_file():
            yield path, file.read_bytes()


def main(argv=None):
    parser = argparse.ArgumentParser(description="Fails if game data or unlisted binaries are in the repository.")
    parser.add_argument("--worktree", action="store_true", help="check the files on disk instead of the history")
    parser.add_argument("--root", type=pathlib.Path, default=pathlib.Path(__file__).resolve().parents[2])
    args = parser.parse_args(argv)
    count, bad = 0, {}
    for path, data in (worktree if args.worktree else history)(args.root):
        count += 1
        reason = judge(path, data)
        if reason:
            bad[(path, reason)] = None
    where = "on disk" if args.worktree else "in the history"
    for path, reason in bad:
        print(f"{path}: {reason}")
    if bad:
        print(f"check_no_game_data: {len(bad)} of {count} files {where} must not be published")
        return 1
    if not count:
        print("check_no_game_data: found no files to check")
        return 1
    print(f"check_no_game_data: {count} files {where}, no game data")
    return 0


if __name__ == "__main__":
    sys.exit(main())
