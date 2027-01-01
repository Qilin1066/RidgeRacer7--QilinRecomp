"""Check that the validation tools cannot pass after silently skipping input."""
from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
import http.client
import runpy
import shutil
import ssl
import sys
from tempfile import TemporaryDirectory
import unittest
import urllib.error
from unittest.mock import patch

import validate_shaders
import verify_decoder
import verify_spu_decoder
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import shader_build_common


class ValidationInputsTest(unittest.TestCase):
    def test_host_shader_check_requires_complete_generated_header(self):
        source = ("// Generated fixture\n#pragma once\n#include <cstdint>\n"
                  "inline constexpr uint32_t kFixture[] = {"
                  "0x07230203, 0x00010600, 0x00000000, 0x00000001, 0x00000000, 0x00010000,};\n")
        self.assertIn("kFixture", shader_build_common.check_generated(source, ["kFixture"], "fixture.inc"))
        for malformed in (source.replace("#include <cstdint>\n", ""), source + "unparsed trailing content\n",
                          source.replace("inline constexpr", "unexpected\ninline constexpr")):
            with self.subTest(text=malformed), self.assertRaises(ValueError):
                shader_build_common.check_generated(malformed, ["kFixture"], "fixture.inc")

    def test_decoder_sweeps_require_samples(self):
        for decoder, option in ((verify_decoder, "--per-xo"), (verify_decoder, "--per-primary"),
                                (verify_spu_decoder, "--per-opcode")):
            with self.subTest(option=option), patch.object(
                    sys, "argv", ["verify", "--qilin", "fixture", "--sweep", option, "0"]):
                with redirect_stderr(StringIO()) as diagnostic, self.assertRaises(SystemExit) as stopped:
                    decoder.main()
                self.assertEqual(stopped.exception.code, 2)
                self.assertIn(option, diagnostic.getvalue())

    def test_empty_instruction_list_cannot_pass(self):
        for decoder in (verify_decoder, verify_spu_decoder):
            with self.subTest(decoder=decoder), patch.object(
                    sys, "argv", ["verify", "--qilin", "fixture", "--game", "fixture"]), patch.object(
                    decoder, "find_objdump", return_value="fixture"), patch.object(
                    decoder.subprocess, "run", return_value=SimpleNamespace(stdout="")):
                with self.assertRaisesRegex(SystemExit, "returned no .* instructions"):
                    decoder.main()

    def test_short_disassembly_stops_before_comparison(self):
        for decoder in (verify_decoder, verify_spu_decoder):
            with self.subTest(decoder=decoder), patch.object(
                    decoder.subprocess, "run", return_value=SimpleNamespace(stdout="")):
                with self.assertRaisesRegex(SystemExit, "returned 0 .* instructions for 1 words"):
                    decoder.run_qilin("fixture", [0], 0x10000)

    def test_powerpc_reference_keeps_tab_delimited_operands(self):
        output = " 10000:\t38 60 00 01\taddi\tr3,\tr0, 1\n"
        with patch.object(verify_decoder.subprocess, "run", return_value=SimpleNamespace(stdout=output)):
            self.assertEqual(verify_decoder.run_objdump("fixture", [0x38600001], 0x10000), ["addi r3,r0,1"])

    def test_incomplete_reference_disassembly_reports_the_missing_address(self):
        for decoder in (verify_decoder, verify_spu_decoder):
            with self.subTest(decoder=decoder), patch.object(
                    decoder.subprocess, "run", return_value=SimpleNamespace(stdout="header only")):
                with self.assertRaisesRegex(SystemExit, "fixture.*missing instruction at 0x10000"):
                    decoder.run_objdump("fixture", [0], 0x10000)

    def test_reference_disassembly_cannot_silently_replace_an_instruction(self):
        duplicate = " 10000:\t00 00 00 00\t.word 0\n" * 2
        for decoder in (verify_decoder, verify_spu_decoder):
            with self.subTest(decoder=decoder), patch.object(
                    decoder.subprocess, "run", return_value=SimpleNamespace(stdout=duplicate)):
                with self.assertRaisesRegex(SystemExit, "fixture.*duplicate instruction at 0x10000"):
                    decoder.run_objdump("fixture", [0], 0x10000)

    def test_each_shader_declaration_has_one_table_entry(self):
        def module(name, words="0x07230203u,"):
            return f"const uint32_t kSpirv{name}[] = {{{words}}};\n"

        def row(name, *variants):
            tail = "".join(f", kSpirv{variant}" for variant in variants)
            return f"{{0x0000000000000001ull, true, 0x00000100u, kSpirv{name}, std::size(kSpirv{name}){tail}}},\n"

        declarations = module("0") + module("1")
        for malformed in (declarations + row("0") * 2, declarations + row("0") + row("2"),
                          declarations + module("2v3") + row("0") + row("1"),
                          declarations + row("0", "0v4") + row("1"),
                          declarations + module("1v4") + row("0", "1v4") + row("1"),
                          module("0") * 2 + row("0"), module("0", "0x07230203u, stray,") + row("0")):
            with self.subTest(text=malformed), self.assertRaises(ValueError):
                validate_shaders.shader_modules(malformed)
        parsed, _ = validate_shaders.shader_modules(declarations + module("1v12") + row("0") + row("1", "1v12"))
        self.assertEqual(set(parsed), {"0", "1", "1v12"})

    def test_shader_words_written_as_string_literals_are_read(self):
        # As lift_files.cpp's spirv_definition writes them: an array's last byte is its literal's own closing zero.
        def module(literals, sizes, words=2):
            members = " ".join(f"char p{i}[{size}];" for i, size in enumerate(sizes))
            return (f"const union {{ struct {{ {members} }} bytes; uint32_t words[{words}]; }} kSpirv0 = {{{{\n    {literals}}}}};\n"
                    "    {0x0000000000000001ull, true, 0x00000100u, kSpirv0.words, 2, {kSpirv0.words, nullptr}},\n")

        for literals, sizes in ((r'"\3\2#\7}8\1"', [8]), (r'"\3\2#\7"' + '\n    ' + r'"}8\1"', [8]), (r'"\3\2#\7}8\001"', [8])):
            with self.subTest(text=literals):
                parsed, rows = validate_shaders.shader_modules(module(literals, sizes))
                self.assertEqual(parsed, {"0": "0x07230203u,0x0001387du,"})
                self.assertEqual(len(rows), 1)
        parsed, _ = validate_shaders.shader_modules(module(r'"ab",' + '\n    ' + r'"\1\2\3\4"', [3, 5]))
        self.assertEqual(parsed, {"0": "0x01006261u,0x00040302u,"})
        for malformed in (module(r'"\3\2#\7}8\1"', [7]), module(r'"\3\2#\7}8\1"', [8], 3), module(r'"\3\2#\7}8\9"', [8])):
            with self.subTest(text=malformed), self.assertRaises(ValueError):
                validate_shaders.shader_modules(malformed)

    def test_ndk_revision_matches_one_complete_property(self):
        script = Path(__file__).resolve().parents[1] / "player-kit" / "package-android.py"
        revision = runpy.run_path(str(script))["ndk_revision"]
        self.assertEqual(revision("Pkg.Revision = 29.0.14206865\n"), "29.0.14206865")
        self.assertNotEqual(revision("Pkg.Revision = 29.0.142068650\n"), "29.0.14206865")
        self.assertIsNone(revision("# Pkg.Revision = 29.0.14206865\n"))
        self.assertIsNone(revision("Pkg.Revision = 29.0.14206865\nPkg.Revision = 1\n"))

    def test_android_package_skips_local_gradle_state(self):
        script = Path(__file__).resolve().parents[1] / "player-kit" / "package-android.py"
        main = runpy.run_path(str(script))["main"]
        with TemporaryDirectory() as folder:
            root = Path(folder)
            project = root / "tools/player-kit/android"
            for name in ("app/src/main/AndroidManifest.xml", "app/build/outputs/old.apk",
                         ".gradle/cache", "build/old.log", "local.properties"):
                fixture = project / name
                fixture.parent.mkdir(parents=True, exist_ok=True)
                fixture.touch()
            # The real script that fills the kit's headers, with what it reads: the recompiler's source and the runtime's headers.
            repo = Path(__file__).resolve().parents[2]
            for name in ("check-kit-includes.py", "kit-headers.txt", "link_check.cpp"):
                shutil.copy(repo / "tools/player-kit" / name, root / "tools/player-kit")
            shutil.copytree(repo / "recomp/src", root / "recomp/src")
            shutil.copytree(repo / "runtime/include", root / "runtime/include")
            (root / "LICENSE").touch()
            (root / "licenses").mkdir()
            sdl = root / "sdl/android-project"
            (sdl / "app/src/main/java/org").mkdir(parents=True)
            (sdl / "gradle/wrapper").mkdir(parents=True)
            destination = root / "out"
            args = [str(script), str(root), "--sdl", str(root / "sdl"), "--licenses", str(root / "licenses"),
                    "--ndk", str(root), "--device-zig", str(root), "--abi", "x86_64", "--output", str(destination)]
            with patch.dict(main.__globals__, {"__file__": str(root / "tools/player-kit/package-android.py"),
                                                "package_device_builder": lambda kit, *_: (kit / "device-builder").mkdir()}), \
                    patch.object(sys, "argv", args), patch("builtins.print"):
                main()
            self.assertTrue((destination / "app/src/main/AndroidManifest.xml").is_file())
            self.assertEqual((destination / "device-builder/abi.txt").read_text(encoding="utf-8"), "x86_64\n")
            self.assertTrue((destination / "include/qilin/rt/cpu.hpp").is_file())
            for name in ("app/build", ".gradle", "build", "local.properties"):
                self.assertFalse((destination / name).exists(), name)

    def test_android_package_rejects_a_recompiler_for_the_wrong_abi(self):
        script = Path(__file__).resolve().parents[1] / "player-kit" / "package-android.py"
        package = runpy.run_path(str(script))["package_device_builder"]
        with TemporaryDirectory() as folder:
            root = Path(folder)
            header = bytearray(64)
            header[:6] = b"\x7fELF\x02\x01"
            header[16:20] = b"\x03\x00\xb7\x00"  # ET_DYN, EM_AARCH64
            (root / "qilin").write_bytes(header)
            with self.assertRaisesRegex(ValueError, "ELF executable for x86_64"):
                package(root, root, root / "zig", root, "x86_64")
            self.assertFalse((root / "device-builder").exists())

    def test_download_tries_again(self):
        class Answer:
            def __init__(self, data):
                self.data = data

            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

            def read(self):
                if isinstance(self.data, Exception):
                    raise self.data
                return self.data

        def refused(code):
            return urllib.error.HTTPError("https://example.invalid/a", code, "refused", None, None)

        def tried(answers):
            with patch.object(shader_build_common.urllib.request, "urlopen", side_effect=answers) as urlopen, \
                 patch.object(shader_build_common.time, "sleep") as sleep, patch.object(shader_build_common.sys, "stderr", StringIO()):
                try:
                    data = shader_build_common.download("https://example.invalid/a")
                except OSError as error:
                    data = error
                return data, urlopen.call_count, [call.args[0] for call in sleep.call_args_list]

        # A busy server, a connection refused, one broken off in the middle: again, each time after a longer pause.
        broken = http.client.IncompleteRead(b"par")
        self.assertEqual(tried([refused(503), urllib.error.URLError(ConnectionResetError()), Answer(broken), Answer(b"whole")]),
                         (b"whole", 4, [3, 10, 30]))
        self.assertEqual(tried([refused(429), Answer(b"whole")]), (b"whole", 2, [3]))
        # Not without end, and not for an answer that stays the same.
        error, tries, _ = tried([refused(503)] * 9)
        self.assertEqual((error.code, tries), (503, 4))
        for lasting in (refused(404), refused(403), urllib.error.URLError(ssl.SSLCertVerificationError("not trusted"))):
            error, tries, _ = tried([lasting] * 9)
            self.assertIs(error, lasting)
            self.assertEqual(tries, 1)


if __name__ == "__main__":
    unittest.main()
