"""Exercise seed verification and explicit recovery of interrupted GX journals."""
from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import pipeline_seed_common as seed


class PipelineSeedTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def test_gx_records_and_recovery(self):
        shape = (13, 70)
        header = seed.GX_HEADER.pack(b"POPKEYS1", *shape)
        uber = bytes(14)
        specialised = b"\1" + bytes(293)
        self.assertEqual(seed.gx_records(header + uber + specialised, "good", shape), [uber, specialised])
        for damaged in (header + uber + specialised[:-1], header + uber + b"\2"):
            with self.assertRaisesRegex(ValueError, "byte 30"):
                seed.gx_records(damaged, "incomplete", shape)
            output = StringIO()
            with redirect_stderr(output):
                self.assertEqual(seed.gx_records(damaged, "incomplete", shape, recover=True), [uber])
            self.assertIn("complete prefix", output.getvalue())
        with self.assertRaisesRegex(ValueError, "13/70"):
            seed.gx_records(seed.GX_HEADER.pack(b"POPKEYS1", 12, 70), "older", shape)

    def test_rr7_rejects_wrong_version_and_bad_checksum(self):
        record = bytes(range(64))
        blob = seed.RR7_HEADER.pack(b"RR7PKEYS", 2, 1, seed.fnv64(record)) + record
        self.assertEqual(seed.rr7_records(blob, "good", 2), [record])
        with self.assertRaisesRegex(ValueError, "expected 1"):
            seed.rr7_records(blob, "good", 1)
        with self.assertRaisesRegex(ValueError, "damaged"):
            seed.rr7_records(blob[:-1] + b"\0", "damaged", 2)

    def test_cpp_seed_checks_the_entire_initializer(self):
        target = self.root / "seed.inc"
        valid = "// test\nstatic const unsigned char kPipelineSeed[] = {0x12, 0x34,};\n"
        target.write_text(valid, encoding="utf-8")
        self.assertEqual(seed.read_seed(target), b"\x12\x34")
        for damaged in (valid.replace("0x12", "0x123"), valid.replace("0x34,", "word,"), valid[:-3], valid + "trailing"):
            target.write_text(damaged, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "invalid generated"):
                seed.read_seed(target)

    def test_merge_preserves_order_and_existing_seed_on_error(self):
        target, first, second = (self.root / name for name in ("seed.inc", "first.keys", "second.keys"))
        shape = (13, 70)
        header = seed.GX_HEADER.pack(b"POPKEYS1", *shape)
        one, two = bytes(14), b"\0" + b"\1" * 13
        first.write_bytes(header + two + one)
        second.write_bytes(header + one)
        args = ["make_pipeline_seed.py", str(target), str(first), str(second)]
        with patch.object(sys, "argv", args):
            self.assertEqual(seed.main(gx_shape=shape), 0)
            self.assertEqual(seed.read_seed(target), header + two + one)
            second.write_bytes(header + b"\1")
            with redirect_stderr(StringIO()):
                self.assertEqual(seed.main(gx_shape=shape), 1)
            self.assertEqual(seed.read_seed(target), header + two + one)

    def test_no_journals_leaves_the_seed(self):
        target = self.root / "seed.inc"
        target.write_text("kept", encoding="utf-8")
        with patch.object(sys, "argv", ["make_pipeline_seed.py", str(target)]), redirect_stderr(StringIO()):
            with self.assertRaises(SystemExit) as stopped:
                seed.main(gx_shape=(13, 70))
        self.assertEqual(stopped.exception.code, 2)
        self.assertEqual(target.read_text(encoding="utf-8"), "kept")

    def test_empty_journal_leaves_the_seed(self):
        target, journal = (self.root / name for name in ("seed.inc", "empty.keys"))
        target.write_text("kept", encoding="utf-8")
        journal.write_bytes(seed.GX_HEADER.pack(b"POPKEYS1", 13, 70))
        output = StringIO()
        with patch.object(sys, "argv", ["make_pipeline_seed.py", str(target), str(journal)]), redirect_stderr(output):
            self.assertEqual(seed.main(gx_shape=(13, 70)), 1)
        self.assertIn("no complete pipeline records", output.getvalue())
        self.assertEqual(target.read_text(encoding="utf-8"), "kept")

    def test_output_cannot_replace_a_journal_or_version_header(self):
        header, journal = (self.root / name for name in ("pipelines.hpp", "sample.keys"))
        version = "constexpr uint32_t kPipelineKeyVersion = 2;\n"
        record = bytes(range(64))
        original = seed.RR7_HEADER.pack(b"RR7PKEYS", 2, 1, seed.fnv64(record)) + record
        for target in (journal, header):
            with self.subTest(target=target), redirect_stderr(StringIO()) as output:
                header.write_text(version, encoding="utf-8")
                journal.write_bytes(original)
                with patch.object(sys, "argv", ["make_pipeline_seed.py", str(target), str(journal)]):
                    self.assertEqual(seed.main(version_header=header), 1)
                self.assertIn("would replace an input", output.getvalue())
                self.assertEqual(journal.read_bytes(), original)
                self.assertEqual(header.read_text(encoding="utf-8"), version)

    def test_version_uses_the_declaration(self):
        header = self.root / "pipelines.hpp"
        header.write_text("// kPipelineKeyVersion = 1;\ninline constexpr uint32_t kPipelineKeyVersion = 2;\n", encoding="utf-8")
        self.assertEqual(seed.version_from(header), 2)
        for bad in ("0", "4294967296"):
            header.write_text(f"constexpr uint32_t kPipelineKeyVersion = {bad};\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "positive 32-bit"):
                seed.version_from(header)


if __name__ == "__main__":
    unittest.main()
