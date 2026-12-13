"""Exercise the trace reader and run the reporting CLI on synthetic traces."""
import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import frame_trace as trace


def event(ms, thread, kind, key=0, arg=0):
    return (ms * 1_000_000, thread, key, arg, kind, 0)


def encode(events, names=()):
    table = bytearray()
    for space, key, name in names:
        text = name.encode("utf-8")
        table.extend(trace.NAME.pack(space, key, len(text)))
        table.extend(text)
    return (trace.HEADER.pack(b"RR7TRACE", 1, len(names), len(events), 0) +
            bytes(table) + b"".join(trace.EVENT.pack(*item) for item in events))


class FrameTraceTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name)
        self.source = self.folder / "trace.bin"

    def cli(self, *args):
        return subprocess.run([sys.executable, trace.__file__, str(self.source), *args],
                              capture_output=True, text=True, check=False)

    def test_truncated_tables(self):
        valid = encode([event(10, 1, 3)], [(0, 1, "known")])
        for malformed in (valid[:8], valid[:34], valid[:-1], valid + b"x"):
            with self.subTest(size=len(malformed)):
                self.source.write_bytes(malformed)
                with self.assertRaises(SystemExit) as exc:
                    trace.read(self.source)
                self.assertIn(str(self.source), str(exc.exception))

    def test_delayed_events_and_stable_timestamp_ties(self):
        delayed = [event(0, 2, 4), event(100, 2, 5), event(150, 2, 6),
                   event(10, 9, 3), event(100, 1, 3)]
        self.source.write_bytes(encode(delayed))
        read_events, count, *_ = trace.read(self.source)
        self.assertEqual(count, len(delayed))
        self.assertEqual(list(read_events()), sorted(delayed, key=lambda item: item[0]))
        self.assertEqual(list(read_events()), list(read_events()))

    def test_released_holder_and_open_intervals(self):
        self.source.write_bytes(encode([
            event(0, trace.RSX, 9, arg=1), event(5, 1, 3), event(10, 2, 4),
            event(15, 1, 6), event(18, 3, 3), event(30, 2, 5),
            event(32, trace.RSX, 7, key=1), event(40, trace.RSX, 9, arg=2),
        ]))
        table = self.folder / "stats.csv"
        result = self.cli("--csv", str(table))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"00000002 waited while 00000001\s+held one:\s+5\.0")
        self.assertRegex(result.stdout, r"00000002 waited while 00000003\s+held one:\s+12\.0")
        with table.open(encoding="utf-8", newline="") as rows:
            row, = csv.DictReader(rows)
        self.assertEqual(row["RSX commands (put)"], "8.000")
        self.assertEqual(row["00000002 running the game's code"], "10.000")

    def test_csv_names_and_invalid_cli_limits(self):
        name = 'render "test", café'
        self.source.write_bytes(encode([
            event(0, trace.RSX, 9), event(4, 1, 10, key=1),
            event(8, 1, 11), event(20, trace.RSX, 9),
        ], [(1, 1, name)]))
        table = self.folder / "quoted.csv"
        result = self.cli("--csv", str(table))
        self.assertEqual(result.returncode, 0, result.stderr)
        with table.open(encoding="utf-8", newline="") as rows:
            row, = csv.DictReader(rows)
        self.assertEqual(row[f"task {name}"], "4.000")
        for options in (("--slow", "nan"), ("--slow", "-1"), ("--top", "-1")):
            self.assertEqual(self.cli(*options).returncode, 2)


if __name__ == "__main__":
    unittest.main()
