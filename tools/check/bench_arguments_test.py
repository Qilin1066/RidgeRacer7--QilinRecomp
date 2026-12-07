"""Invalid frame limits must fail before guest allocation and renderer startup."""
import subprocess
import sys

for arguments in (["--frames", value] for value in ("0", "", "abc", "1junk", "-1", "4294967296", "+1")):
    result = subprocess.run([sys.argv[1], *arguments], capture_output=True, timeout=10)
    if result.returncode != 2 or b"--frames requires" not in result.stderr:
        raise SystemExit(f"{arguments!r}: expected a frame-limit error, got {result.returncode}")
print("benchmark frame limit regressions passed")
