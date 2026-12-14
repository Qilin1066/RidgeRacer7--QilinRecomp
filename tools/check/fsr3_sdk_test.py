"""Offline regressions for the shared FSR3 generator."""
import hashlib
from pathlib import Path
import struct
from subprocess import CompletedProcess
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import fsr3_sdk as sdk


def shader(*instructions):
    words = [0x07230203, 0x00010300, 0, 100, 0]
    for op, *args in instructions:
        words.extend((((len(args) + 1) << 16) | op, *args))
    return struct.pack(f"<{len(words)}I", *words)


class Fsr3SdkTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def test_replaces_damaged_pin_only_after_digest_verification(self):
        path = self.root / "lib/header.hlsl"
        path.parent.mkdir()
        path.write_bytes(b"corrupt")
        expected = b"valid"
        with patch.object(sdk, "FILES", {"lib/header.hlsl": hashlib.sha256(expected).hexdigest()}):
            with patch.object(sdk, "download", return_value=b"wrong"):
                with self.assertRaises(SystemExit):
                    sdk.fetch_sdk(self.root, False)
            self.assertEqual(path.read_bytes(), b"corrupt")
            with patch.object(sdk, "download", return_value=expected):
                sdk.fetch_sdk(self.root, False)
            self.assertEqual(path.read_bytes(), expected)
            with patch.object(sdk, "download") as fetch:
                sdk.fetch_sdk(self.root, False)
                fetch.assert_not_called()

    def test_only_missing_includes_are_ignored(self):
        with patch.object(sdk, "download", side_effect=HTTPError("test", 404, "missing", {}, None)):
            self.assertFalse(sdk.probe(self.root, "missing.hlsl"))
        with patch.object(sdk, "download", side_effect=HTTPError("test", 503, "unavailable", {}, None)):
            with self.assertRaises(HTTPError):
                sdk.probe(self.root, "pending.hlsl")

    def test_dxc_cannot_reuse_previous_compiler_output(self):
        (self.root / "out.spv").write_bytes(shader((16, 1, 17, 8, 8, 1)))
        with patch.object(sdk.subprocess, "run", return_value=CompletedProcess([], 0, "", "")):
            with self.assertRaises(FileNotFoundError):
                sdk.compile_pass("dxc", self.root, "test.hlsl", {}, self.root)

    def test_corrupt_instructions_and_missing_local_dimensions(self):
        for transform in (sdk.widen_writes, sdk.image_formats, sdk.reflect):
            with self.subTest(transform=transform.__name__):
                with self.assertRaisesRegex(ValueError, "complete SPIR-V word"):
                    transform(b"bad")
                with self.assertRaisesRegex(ValueError, "incomplete SPIR-V instruction"):
                    transform(shader((0,))[:-4] + b"\0\0\0\0")
                with self.assertRaisesRegex(ValueError, "missing operands"):
                    transform(shader((99, 1, 2)))
        with self.assertRaisesRegex(ValueError, "no valid local"):
            sdk.reflect(shader((16, 1, 17, 8, 0, 1)))
        self.assertEqual(sdk.reflect(shader((16, 1, 17, 8, 8, 1), (71, 3, 34, 0), (59, 2, 3, 0))),
                         ((8, 8, 1), []))

    def test_float3_written_after_same_value_is_stored(self):
        source = shader((22, 1, 32), (23, 2, 1, 3), (80, 2, 3, 7, 8, 9),
                        (62, 4, 3), (99, 5, 6, 3))
        changed = sdk.decode_spirv(sdk.widen_writes(source))
        self.assertIn(0x3F800000, changed)
        self.assertEqual(changed[-1], 102)
        self.assertEqual(changed[3], 103)

    def test_cpp_binding_names_are_escaped(self):
        self.assertEqual(sdk.c_string('a"\\\ncafé'), '"a\\042\\134\\012caf\\303\\251"')


if __name__ == "__main__":
    unittest.main()
