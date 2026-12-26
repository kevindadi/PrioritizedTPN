#!/usr/bin/env python3
"""Standalone runner for the isolated multi-dimensional scalability benchmark suite."""

from __future__ import annotations

import sys
from pathlib import Path

SUITE_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SUITE_DIR.parent / "_common"))

from runner import run_suite  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(run_suite(SUITE_DIR, default_mode="analyze"))
