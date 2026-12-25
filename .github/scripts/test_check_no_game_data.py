#!/usr/bin/env python3
"""check_no_game_data.py against made-up files: each kind it must find, and what it must let through.

  python3 .github/scripts/test_check_no_game_data.py
"""
import contextlib
import io
import pathlib
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import check_no_game_data as check


def program():
    return b"SCE\0" + bytes(0x100)


def disc():
    image = bytearray(0x8800)
    image[0x8001:0x8006] = b"CD001"
    return bytes(image)


class Judge(unittest.TestCase):
    def test_found_by_name(self):
        for name in ("a.ISO", "dir/b.pkg", "EBOOT.elf", "x.sprx", "l.rap", "film.PAM", "PARAM.SFO", "app.apk", "k.jks"):
            self.assertIsNotNone(check.judge(name, b"text"), name)

    def test_found_by_content_under_another_name(self):
        cases = {"encrypted PS3 program": program(), "disc image": disc(), "PS3 package": b"\x7fPKG" + bytes(64),
                 "PARAM.SFO": b"\0PSF" + bytes(64),
                 "ELF": b"\x7fELF" + bytes(64), "ZIP": b"PK\x03\x04" + bytes(64),
                 "lifted": b"// Lifted from the game's program by qilin: do not share.\nint a;\n",
                 "binary": b"\x12\x34\x00\x56"}
        for expected, data in cases.items():
            reason = check.judge("docs/notes.txt", data)
            self.assertIsNotNone(reason, expected)
            self.assertIn(expected, reason)

    def test_large_text(self):
        big = b"0x00000000,\n" * 100000
        self.assertIsNotNone(check.judge("docs/table.inc", big))
        with unittest.mock.patch.dict(check.LARGE_OK, {"docs/table.inc": 8 << 20}):
            self.assertIsNone(check.judge("docs/table.inc", big))

    def test_let_through(self):
        self.assertIsNone(check.judge("a.cpp", b"int main() {}\n"))
        self.assertIsNone(check.judge("notes.md", b"MZ, PK and SCE are only words here\n"))
        self.assertIsNone(check.judge("empty", b""))
        self.assertIsNone(check.judge("app.ico", b"\x00\x00\x01\x00" + bytes(100)))
        self.assertIsNotNone(check.judge("app.ico", b"\x00\x00\x01\x00" + bytes(300 << 10)))
        self.assertIsNotNone(check.judge("app.ico", program()))


class Repository(unittest.TestCase):
    def run_check(self, root, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = check.main(["--root", str(root), *args])
        return code, out.getvalue()

    def test_deleted_file_is_still_found_in_the_history(self):
        with tempfile.TemporaryDirectory() as folder:
            root = pathlib.Path(folder)

            def git(*args):
                subprocess.run(["git", "-C", folder, "-c", "user.name=test", "-c", "user.email=test@example.invalid",
                                "-c", "commit.gpgsign=false", "-c", "core.autocrlf=false", *args],
                               check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

            git("init")
            (root / "read me.txt").write_text("hello\n")
            git("add", ".")
            git("commit", "-m", "one")
            self.assertEqual(self.run_check(root)[0], 0)

            (root / "notes é.txt").write_bytes(program())
            code, text = self.run_check(root, "--worktree")
            self.assertEqual(code, 1)
            self.assertIn("an encrypted PS3 program", text)
            self.assertEqual(self.run_check(root)[0], 0)  # not committed yet

            git("add", ".")
            git("commit", "-m", "two")
            git("rm", "-q", "notes é.txt")
            git("commit", "-m", "three")
            self.assertEqual(self.run_check(root, "--worktree")[0], 0)
            code, text = self.run_check(root)
            self.assertEqual(code, 1)
            self.assertIn("an encrypted PS3 program", text)


if __name__ == "__main__":
    unittest.main()
