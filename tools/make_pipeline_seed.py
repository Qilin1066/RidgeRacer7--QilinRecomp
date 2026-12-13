#!/usr/bin/env python3
"""Generate or validate the pipeline seed for this renderer."""
from pathlib import Path

from pipeline_seed_common import main

if __name__ == "__main__":
    raise SystemExit(main(version_header=Path(__file__).resolve().parents[1] / "ridgeracer7/src/renderer_pipelines.hpp"))
