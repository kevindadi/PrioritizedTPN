#!/usr/bin/env python3
"""Unified CLI entrypoint for PrioritizedTPN multi-tool evaluation suite (E1-E4)."""

import argparse
import os
import subprocess
import sys
from pathlib import Path

EVAL_DIR = Path(__file__).resolve().parent
SCRIPTS_DIR = EVAL_DIR / "scripts"
REPO_ROOT = EVAL_DIR.parents[1]


def _run_py(script: Path, env: dict, desc: str) -> None:
    print(f"\n>>> [{desc}] python3 {script.relative_to(REPO_ROOT)}", flush=True)
    res = subprocess.run([sys.executable, str(script)], env=env, cwd=str(REPO_ROOT))
    if res.returncode != 0:
        raise SystemExit(res.returncode)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Unified runner for PrioritizedTPN multi-tool evaluation (E1-E4) and verification gates."
    )
    parser.add_argument(
        "--probe",
        action="store_true",
        help="Probe hardware, compilers, and configured verification tools -> manifest.json.",
    )
    parser.add_argument(
        "--batches",
        default="",
        help="Comma-separated batches to run (e.g. E1,E2,E3,E4). Empty runs none unless --all is set.",
    )
    parser.add_argument(
        "--all",
        action="store_true",
        help="Run Stage 0 probe, all batches (E1, E2, E3, E4), and verify_results.py.",
    )
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="Run verify_results.py (Gates 1-6) and regenerate SUMMARY_REPORT.md / PAPER_TABLES_READY.md.",
    )
    parser.add_argument(
        "--results-dir",
        default="",
        help="Override output archive directory (sets PTPN_RESULTS_DIR; default: out/benchmarks/multi_tool_eval).",
    )
    parser.add_argument(
        "--tools-root",
        default="",
        help="Root directory containing external tool folders (sets BENCH_TOOLS_ROOT).",
    )
    parser.add_argument(
        "--tools-config",
        default="",
        help="Path to JSON file mapping tool keys (ptpn, ptopner, tina, romeo, oris_home, uppaal) to paths.",
    )
    args = parser.parse_args()

    if not any([args.probe, args.batches, args.all, args.verify_only]):
        args.probe = True

    env = os.environ.copy()
    env.setdefault("PTPN_ROOT", str(REPO_ROOT))
    if args.results_dir:
        env["PTPN_RESULTS_DIR"] = str(Path(args.results_dir).expanduser().resolve())
    else:
        env.setdefault("PTPN_RESULTS_DIR", str(REPO_ROOT / "out" / "benchmarks" / "multi_tool_eval"))
    if args.tools_root:
        env["BENCH_TOOLS_ROOT"] = str(Path(args.tools_root).expanduser().resolve())
    if args.tools_config:
        env["PTPN_TOOLS_CONFIG"] = str(Path(args.tools_config).expanduser().resolve())

    py_path = str(SCRIPTS_DIR)
    if env.get("PYTHONPATH"):
        py_path = f"{py_path}{os.pathsep}{env['PYTHONPATH']}"
    env["PYTHONPATH"] = py_path

    if args.probe or args.all:
        _run_py(SCRIPTS_DIR / "stage0_probe.py", env, "Stage 0 Probe")

    batch_map = {
        "E1": SCRIPTS_DIR / "run_e1.py",
        "E2": SCRIPTS_DIR / "run_e2.py",
        "E3": SCRIPTS_DIR / "run_e3.py",
        "E4": SCRIPTS_DIR / "run_e4.py",
    }
    selected = ["E1", "E2", "E3", "E4"] if args.all else [b.strip().upper() for b in args.batches.split(",") if b.strip()]
    for b in selected:
        if b not in batch_map:
            raise SystemExit(f"Unknown batch '{b}'. Valid choices: E1, E2, E3, E4.")
        _run_py(batch_map[b], env, f"Batch {b}")

    if args.verify_only or args.all:
        _run_py(EVAL_DIR / "verify_results.py", env, "Verification Gates 1-6")


if __name__ == "__main__":
    main()
