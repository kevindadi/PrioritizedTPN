#!/usr/bin/env python3
"""Shared lightweight runner library for isolated PrioritizedTPN benchmark suites.

Every benchmark suite under `benchmarks/<suite>/` owns its own `cases/`,
`manifest.json`, `run.py`, and `README.md`, and writes outputs strictly into
`out/benchmarks/<suite>/` (never touching other suites or source folders).
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import statistics
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
PTPN_EXE = "ptpn.exe" if os.name == "nt" else "ptpn"


def resolve_ptpn_bin(explicit: Path | None = None) -> Path:
    if explicit is not None:
        p = explicit.expanduser()
        resolved = (REPO_ROOT / p).resolve() if not p.is_absolute() else p.resolve()
        if not resolved.is_file():
            raise RuntimeError(f"ptpn executable not found: {resolved}")
        return resolved

    env_bin = os.environ.get("PTPN_BIN", "").strip()
    if env_bin:
        p = Path(env_bin).expanduser()
        if p.is_file():
            return p.resolve()

    candidates: list[Path] = []
    marker = REPO_ROOT / ".ptpn-build-dir"
    if marker.is_file():
        raw = marker.read_text(encoding="utf-8", errors="ignore").strip()
        if raw:
            bdir = Path(raw).expanduser()
            bdir = (REPO_ROOT / bdir).resolve() if not bdir.is_absolute() else bdir.resolve()
            candidates.extend([bdir / "bin" / PTPN_EXE, bdir / PTPN_EXE, bdir / "Release" / PTPN_EXE])

    for rel in (
        Path("builds") / "release" / "bin" / PTPN_EXE,
        Path("builds") / "debug" / "bin" / PTPN_EXE,
        Path("builds") / "release" / PTPN_EXE,
        Path("builds") / "debug" / PTPN_EXE,
    ):
        candidates.append((REPO_ROOT / rel).resolve())

    for cand in candidates:
        if cand.is_file():
            return cand

    raise RuntimeError(
        "ptpn executable not found. Build first via `python run.py` (outputs to builds/release/bin/)."
    )


def _parse_dot_counts(dot_path: Path) -> tuple[int | None, int | None, int | None]:
    """Count places (circle/doublecircle), transitions (box), and directed arcs from a .ptpn.dot file."""
    if not dot_path.is_file():
        return None, None, None
    text = dot_path.read_text(encoding="utf-8", errors="ignore")
    places = len(re.findall(r'shape\s*=\s*"?(?:double)?circle"?', text))
    transitions = len(re.findall(r'shape\s*=\s*"?box"?', text))
    arcs = len(re.findall(r"->", text))
    return places, transitions, arcs


def _load_json_safe(path: Path) -> dict[str, Any]:
    if not path.is_file():
        return {}
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
        return {}


def _run_capture(cmd: list[str], *, timeout_sec: int = 300) -> tuple[int, str, float]:
    t0 = time.perf_counter()
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            timeout=timeout_sec,
            check=False,
        )
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        return proc.returncode, (proc.stdout or "") + (proc.stderr or ""), wall_ms
    except subprocess.TimeoutExpired:
        wall_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        return 124, f"timeout after {timeout_sec}s", wall_ms


@dataclass
class BenchRow:
    suite: str
    case_id: str
    group: str
    file: str
    ok: bool = False
    error: str = ""
    tasks: int | None = None
    cpus: int | None = None
    locks: int | None = None
    places: int | None = None
    transitions: int | None = None
    arcs: int | None = None
    t1_transitions: int | None = None
    t2_transitions: int | None = None
    max_active_clocks: int | None = None
    scg_classes: int | None = None
    scg_edges: int | None = None
    scg_truncated: bool = False
    scg_table_bytes: int | None = None
    schedulability: str = ""
    deadlocks: int | None = None
    exact: bool | None = None
    wcrt_exact: bool | None = None
    focus_task: str = ""
    focus_bcrt: Any = None
    focus_wcrt: Any = None
    focus_raw_dbm_max: Any = None
    focus_blocking: Any = None
    focus_interference: Any = None
    focus_spin_wait: Any = None
    focus_preemptions: Any = None
    focus_verdict: str = ""
    focus_starved: bool | None = None
    ms_lower_median: float | None = None
    ms_scg_build: float | None = None
    ms_path_lp: float | None = None
    ms_wall: float | None = None


def _inspect_tdg_counts(path: Path) -> tuple[int, int, int]:
    doc = _load_json_safe(path)
    cfg = doc.get("configuration", {})
    nodes = doc.get("nodes", [])
    n_tasks = sum(1 for n in nodes if n.get("type") in ("task", "isr", "interrupt"))
    n_tasks += len(doc.get("interrupts", [])) + len(cfg.get("interrupts", []))
    n_cpus = cfg.get("num_cpus")
    if n_cpus is None and isinstance(cfg.get("cores"), list):
        n_cpus = len(cfg["cores"])
    n_locks = len(cfg.get("shared_locks", [])) + len(cfg.get("resources", []))
    return n_tasks, int(n_cpus or 1), n_locks


def _format_val(val: Any) -> str:
    if val is None or val == "":
        return "-"
    if isinstance(val, float):
        return f"{val:.2f}"
    return str(val)


def run_suite(
    suite_dir: Path,
    *,
    argv: list[str] | None = None,
    default_mode: str = "analyze",
    lower_repeats: int = 3,
) -> int:
    suite_dir = suite_dir.resolve()
    manifest_path = suite_dir / "manifest.json"
    if not manifest_path.is_file():
        print(f"error: missing manifest.json in {suite_dir}", file=sys.stderr)
        return 1

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    suite_name = str(manifest.get("suite", suite_dir.name))
    description = str(manifest.get("description", f"Isolated benchmark suite: {suite_name}"))
    default_max_states = int(manifest.get("default_max_states", 50_000))
    all_cases: list[dict[str, Any]] = list(manifest.get("cases", []))

    parser = argparse.ArgumentParser(
        prog=f"benchmarks/{suite_name}/run.py",
        description=description,
    )
    parser.add_argument("--ptpn", type=Path, default=None, help="Explicit path to ptpn executable")
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=REPO_ROOT / "out" / "benchmarks" / suite_name,
        help=f"Isolated output directory (default: out/benchmarks/{suite_name})",
    )
    parser.add_argument("--case", nargs="+", default=None, help="Run only matching case IDs (exact or substring)")
    parser.add_argument("--group", nargs="+", default=None, help="Run only matching group names")
    parser.add_argument("-m", "--max-states", type=int, default=0, help="Override state-class cap (0 = manifest default)")
    parser.add_argument("--timeout", type=int, default=300, help="Per-case timeout in seconds (default: 300)")
    parser.add_argument("--no-exact-wcrt", action="store_true", help="Disable Stage 2 Path-LP (fast DBM-only sweep)")
    parser.add_argument("--export-dots", action="store_true", help="Also export .ptpn.dot and .scg.dot artifacts")
    parser.add_argument("--lower-only", action="store_true", help="Run only TDG -> P-TPN lowering (--no-analysis)")
    parser.add_argument("--list", action="store_true", help="List cases in this benchmark suite and exit")
    parser.add_argument("--dry-run", action="store_true", help="Print selected cases without running ptpn")
    args = parser.parse_args(argv)

    selected = all_cases
    if args.group:
        wanted_groups = set(args.group)
        selected = [c for c in selected if c.get("group", "default") in wanted_groups]
    if args.case:
        selected = [
            c
            for c in selected
            if any(pat == c["id"] or pat in c["id"] or pat == Path(c["file"]).stem for pat in args.case)
        ]

    if args.list:
        print(f"Suite: {suite_name} — {description}")
        for c in selected:
            grp = c.get("group", "default")
            print(f"  [{grp:<12}] {c['id']:<34} {c.get('description', '')}")
        print(f"Total: {len(selected)} case(s)")
        return 0

    if not selected:
        print(f"error: no cases matched in suite '{suite_name}'", file=sys.stderr)
        return 1

    if args.dry_run:
        for c in selected:
            print(f"[dry-run] {suite_name}/{c['id']} -> {suite_dir / c['file']}")
        return 0

    try:
        ptpn_bin = resolve_ptpn_bin(args.ptpn)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    out_dir = args.out_dir.expanduser()
    if not out_dir.is_absolute():
        out_dir = (REPO_ROOT / out_dir).resolve()
    else:
        out_dir = out_dir.resolve()
    art_dir = out_dir / "artifacts"
    art_dir.mkdir(parents=True, exist_ok=True)

    rows: list[BenchRow] = []
    print(f"\n=== Benchmark Suite: {suite_name} ({len(selected)} case(s)) ===")
    print(f"ptpn:   {ptpn_bin}")
    print(f"output: {out_dir}\n")

    for c in selected:
        cid = str(c["id"])
        grp = str(c.get("group", "default"))
        rel_file = str(c["file"])
        case_path = (suite_dir / rel_file).resolve()
        if not case_path.is_file():
            rows.append(BenchRow(suite=suite_name, case_id=cid, group=grp, file=rel_file, ok=False, error=f"missing file: {case_path}"))
            print(f"[!] {cid}: MISSING FILE {case_path}")
            continue

        n_tasks, n_cpus, n_locks = _inspect_tdg_counts(case_path)
        mode = "lower_only" if args.lower_only else str(c.get("mode", default_mode))
        case_max_states = args.max_states if args.max_states > 0 else int(c.get("max_states", default_max_states))
        extra_args = [str(x) for x in c.get("extra_args", [])]
        focus_task = str(c.get("focus_task", ""))

        row = BenchRow(
            suite=suite_name,
            case_id=cid,
            group=grp,
            file=rel_file,
            tasks=n_tasks,
            cpus=n_cpus,
            locks=n_locks,
            focus_task=focus_task,
        )

        # Optional pure-lowering benchmark phase (for tdg_to_ptpn or --lower-only)
        ptpn_dot = art_dir / f"{cid}.ptpn.dot"
        if mode in ("lower_only", "lower_and_analyze"):
            lower_cmd = [
                str(ptpn_bin),
                "analyze",
                "-f",
                str(case_path),
                "--no-analysis",
                "--export-ptpn",
                str(ptpn_dot),
            ]
            lower_times: list[float] = []
            last_rc = 0
            last_out = ""
            for _ in range(max(1, lower_repeats)):
                last_rc, last_out, ms = _run_capture(lower_cmd, timeout_sec=args.timeout)
                if last_rc != 0:
                    break
                lower_times.append(ms)
            if last_rc != 0:
                row.error = last_out.strip()[:400]
                rows.append(row)
                print(f"[FAIL] {cid}: {row.error}")
                continue
            row.ms_lower_median = round(statistics.median(lower_times), 2)
            row.places, row.transitions, row.arcs = _parse_dot_counts(ptpn_dot)
            if mode == "lower_only":
                row.ok = True
                row.ms_wall = row.ms_lower_median
                rows.append(row)
                print(
                    f"[ok] {cid:<34} T/C/L={n_tasks}/{n_cpus}/{n_locks}  "
                    f"P/T/A={row.places}/{row.transitions}/{row.arcs}  lower={row.ms_lower_median:.2f}ms"
                )
                continue

        # Analysis phase (SCG + optional Path-LP)
        tel_path = art_dir / f"{cid}.telemetry.json"
        met_path = art_dir / f"{cid}.metrics.json"
        cmd = [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(case_path),
            "-m",
            str(case_max_states),
            "--export-telemetry",
            str(tel_path),
            "--export-metrics",
            str(met_path),
        ]
        if args.no_exact_wcrt and "--no-exact-wcrt" not in extra_args:
            cmd.append("--no-exact-wcrt")
        if args.export_dots:
            cmd.extend(["--export-ptpn", str(ptpn_dot), "--export-scg", str(art_dir / f"{cid}.scg.dot")])
        cmd.extend(extra_args)

        rc, out_text, wall_ms = _run_capture(cmd, timeout_sec=args.timeout)
        row.ms_wall = wall_ms
        if rc != 0:
            row.error = out_text.strip()[:400]
            rows.append(row)
            print(f"[FAIL] {cid}: {row.error}")
            continue

        tel = _load_json_safe(tel_path)
        met = _load_json_safe(met_path)
        if tel:
            row.places = tel.get("net_places", row.places)
            row.transitions = tel.get("net_transitions", row.transitions)
            row.t1_transitions = tel.get("t1_transitions")
            row.t2_transitions = tel.get("t2_transitions")
            row.max_active_clocks = tel.get("max_active_clocks")
            row.scg_classes = tel.get("scg_classes")
            row.scg_edges = tel.get("scg_edges")
            row.scg_truncated = bool(tel.get("truncated", False))
            row.scg_table_bytes = tel.get("scg_table_bytes")
            row.schedulability = str(tel.get("schedulability", ""))
            row.deadlocks = len(tel.get("deadlock_states", []))
            row.exact = tel.get("exact")
            row.wcrt_exact = tel.get("wcrt_exact")
            timing = tel.get("timing_ms", {})
            row.ms_scg_build = timing.get("scg_build_ms")
            row.ms_path_lp = timing.get("path_lp_ms")

        if focus_task:
            tel_tasks = {t.get("name"): t for t in tel.get("tasks", []) if isinstance(t, dict)}
            met_tasks = {t.get("name"): t for t in met.get("tasks", []) if isinstance(t, dict)}
            tt = tel_tasks.get(focus_task) or {}
            mt = met_tasks.get(focus_task) or {}
            row.focus_bcrt = tt.get("bcrt", mt.get("bcrt"))
            row.focus_wcrt = tt.get("wcrt", mt.get("wcrt"))
            raw_b = tt.get("raw_dbm_bound") or {}
            row.focus_raw_dbm_max = raw_b.get("max")
            row.focus_blocking = tt.get("worst_blocking", mt.get("worst_blocking"))
            row.focus_interference = tt.get("worst_interference", mt.get("worst_interference"))
            row.focus_spin_wait = tt.get("worst_spin_wait", mt.get("worst_spin_wait"))
            row.focus_preemptions = tt.get("max_preemptions", mt.get("max_preemptions"))
            verdict = tt.get("verdict")
            row.focus_verdict = "" if verdict is None else str(verdict)
            row.focus_starved = tt.get("non_completion_certified", mt.get("non_completion_certified"))

        if args.export_dots and row.arcs is None:
            _, _, row.arcs = _parse_dot_counts(ptpn_dot)

        row.ok = tel_path.is_file()
        if not row.ok:
            row.error = f"missing telemetry output: {tel_path}"
        rows.append(row)

        focus_note = ""
        if focus_task:
            focus_note = f"  {focus_task}=[{_format_val(row.focus_bcrt)},{_format_val(row.focus_wcrt)}]"
            if row.focus_raw_dbm_max is not None and row.focus_raw_dbm_max != row.focus_wcrt:
                focus_note += f"(dbm={row.focus_raw_dbm_max})"
            if row.focus_blocking:
                focus_note += f" blk={row.focus_blocking}"
            if row.focus_starved:
                focus_note += " STARVED"
        dl_note = f" DL={row.deadlocks}" if row.deadlocks else ""
        print(
            f"[{'ok' if row.ok else 'FAIL'}] {cid:<34} "
            f"P/T={_format_val(row.places)}/{_format_val(row.transitions):<4} "
            f"SCG={_format_val(row.scg_classes)}/{_format_val(row.scg_edges):<10} "
            f"wall={_format_val(row.ms_wall)}ms{focus_note}{dl_note}"
        )

    # Persist isolated JSON + CSV summaries
    summary_json = out_dir / "summary.json"
    summary_csv = out_dir / "summary.csv"
    summary_json.write_text(
        json.dumps(
            {
                "suite": suite_name,
                "description": description,
                "ptpn_bin": str(ptpn_bin),
                "total": len(rows),
                "passed": sum(1 for r in rows if r.ok),
                "failed": sum(1 for r in rows if not r.ok),
                "runs": [asdict(r) for r in rows],
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )

    fieldnames = list(asdict(rows[0]).keys()) if rows else []
    if fieldnames:
        with summary_csv.open("w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=fieldnames)
            w.writeheader()
            for r in rows:
                w.writerow(asdict(r))

    passed = sum(1 for r in rows if r.ok)
    print(f"\nSuite '{suite_name}': {passed}/{len(rows)} passed")
    print(f"  summary JSON: {summary_json}")
    print(f"  summary CSV:  {summary_csv}")
    return 0 if passed == len(rows) else 1
