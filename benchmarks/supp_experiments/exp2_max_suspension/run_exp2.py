#!/usr/bin/env python3
"""
Experiment 2 Runner: Maximum Continuous Suspension Intervals, Threshold Certification,
and Observer Comparison.

Reproducible entry point from repository root:
    python benchmarks/supp_experiments/exp2_max_suspension/run_exp2.py
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import platform
import statistics
import subprocess
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[2]


def discover_ptpn_bin(explicit: Optional[str] = None) -> Path:
    if explicit:
        p = Path(explicit)
        if not p.is_absolute():
            p = REPO_ROOT / p
        return p
    env_bin = os.environ.get("PTPN_BIN")
    if env_bin:
        return Path(env_bin)
    candidates = [
        REPO_ROOT / "build-vs" / "Release" / "ptpn.exe",
        REPO_ROOT / "build-vs" / "Release" / "ptpn",
        REPO_ROOT / "build" / "Release" / "ptpn.exe",
        REPO_ROOT / "build" / "ptpn.exe",
        REPO_ROOT / "build" / "ptpn",
    ]
    for cand in candidates:
        if cand.exists():
            return cand
    raise FileNotFoundError("Could not locate ptpn binary; build Release first or pass --ptpn")


def detect_romeo() -> Dict[str, Any]:
    for cand in ("romeo", "mercutio", "mercutio-tctl"):
        try:
            proc = subprocess.run([cand, "--version"], capture_output=True, text=True, timeout=5)
            return {
                "available": proc.returncode == 0,
                "binary": cand,
                "version": proc.stdout.strip() or proc.stderr.strip(),
                "exit_status": proc.returncode,
            }
        except (FileNotFoundError, OSError, subprocess.TimeoutExpired):
            continue
    return {
        "available": False,
        "binary": None,
        "version": None,
        "exit_status": "not_installed_ptpn_three_mode_comparison_only",
    }


def git_commit_hash() -> str:
    try:
        proc = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT, capture_output=True, text=True, timeout=5)
        return proc.stdout.strip() if proc.returncode == 0 else "unknown"
    except Exception:
        return "unknown"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def rel_posix(path: Path) -> str:
    try:
        return path.resolve().relative_to(REPO_ROOT.resolve()).as_posix()
    except ValueError:
        return path.name


def run_ptpn_once(ptpn_bin: Path, model_path: Path, extra_args: List[str], timeout_sec: float) -> Dict[str, Any]:
    with tempfile.TemporaryDirectory() as tmpdir:
        metrics_file = Path(tmpdir) / "metrics.json"
        cmd = [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(model_path),
            "--diagnostics",
            "json",
            "--export-metrics",
            str(metrics_file),
            *extra_args,
        ]
        t0 = time.perf_counter()
        try:
            proc = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, timeout=timeout_sec)
            wall_ms = (time.perf_counter() - t0) * 1000.0
        except subprocess.TimeoutExpired:
            return {"ok": False, "timed_out": True, "exit_code": None, "wall_ms": timeout_sec * 1000.0}

        metrics_json: Optional[Dict[str, Any]] = None
        if metrics_file.exists():
            try:
                metrics_json = json.loads(metrics_file.read_text(encoding="utf-8"))
            except json.JSONDecodeError:
                metrics_json = None

        return {
            "ok": (metrics_json is not None) and ("tasks" in metrics_json),
            "timed_out": False,
            "exit_code": proc.returncode,
            "wall_ms": wall_ms,
            "metrics": metrics_json,
            "stderr": proc.stderr.strip()[:500] if proc.stderr else "",
        }


def run_ptpn_timed(
    ptpn_bin: Path, model_path: Path, extra_args: List[str], repeats: int = 5, timeout_sec: float = 30.0
) -> Dict[str, Any]:
    warm = run_ptpn_once(ptpn_bin, model_path, extra_args, timeout_sec)
    if warm["timed_out"] or not warm["ok"]:
        warm["wall_ms_median"] = ""
        return warm

    actual_repeats = 1 if warm["wall_ms"] > 1000.0 else max(1, repeats)
    run_times: List[float] = []
    last = warm
    for _ in range(actual_repeats):
        cur = run_ptpn_once(ptpn_bin, model_path, extra_args, timeout_sec)
        if cur["timed_out"] or not cur["ok"]:
            cur["wall_ms_median"] = ""
            return cur
        run_times.append(round(cur["wall_ms"], 3))
        last = cur

    last["wall_ms_median"] = round(statistics.median(run_times), 3)
    return last


def task_by_name(metrics: Dict[str, Any], name: str) -> Dict[str, Any]:
    for t in metrics.get("tasks", []):
        if t.get("name") == name:
            return t
    raise KeyError(f"Task {name} not found in metrics")


def build_minimal_cases(minimal_dir: Path) -> Dict[str, Path]:
    minimal_dir.mkdir(parents=True, exist_ok=True)
    models = {
        "01_deadline_met_susp_violated": {
            "graph": {"name": "Exp2_Case1_DeadlineMetThresholdExceeded"},
            "configuration": {
                "num_cpus": 1,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["L"],
                "end": ["L", "H"],
                "periodic": [
                    {"task": "L", "period": 20, "offset": 0},
                    {"task": "H", "period": 20, "offset": 1},
                ],
            },
            "nodes": [
                {"id": "L", "type": "task", "priority": 1, "core": 0, "deadline": 7, "time": [[4, 4, True]], "locks": []},
                {"id": "H", "type": "task", "priority": 2, "core": 0, "deadline": 3, "time": [[2, 2, True]], "locks": []},
            ],
            "edges": [],
        },
        "02_cumulative_vs_single_max": {
            "graph": {"name": "Exp2_Case2_TwoPreemptions"},
            "configuration": {
                "num_cpus": 1,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["L"],
                "end": ["L", "H1", "H2"],
                "periodic": [
                    {"task": "L", "period": 20, "offset": 0},
                    {"task": "H1", "period": 20, "offset": 1},
                    {"task": "H2", "period": 20, "offset": 4},
                ],
            },
            "nodes": [
                {"id": "L", "type": "task", "priority": 1, "core": 0, "deadline": 10, "time": [[4, 4, True]], "locks": []},
                {"id": "H1", "type": "task", "priority": 2, "core": 0, "deadline": 5, "time": [[1, 1, True]], "locks": []},
                {"id": "H2", "type": "task", "priority": 3, "core": 0, "deadline": 5, "time": [[1, 1, True]], "locks": []},
            ],
            "edges": [],
        },
        "03a_simultaneous_direct_LH": {
            "graph": {"name": "Exp2_Case3a_DirectCompetition"},
            "configuration": {
                "num_cpus": 1,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["H", "L"],
                "end": ["H", "L"],
            },
            "nodes": [
                {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
            ],
            "edges": [],
        },
        "03b_explicit_req_LH": {
            "graph": {"name": "Exp2_Case3b_ExplicitRequest"},
            "configuration": {
                "num_cpus": 1,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["Req"],
                "end": ["H", "L"],
            },
            "nodes": [
                {"id": "Req", "type": "task", "priority": 3, "core": 0, "time": [[0, 0, True]], "locks": []},
                {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
            ],
            "edges": [
                {"source": "Req", "target": "L", "label": "0"},
                {"source": "Req", "target": "H", "label": "0"},
            ],
        },
        "04_zero_duration_merge": {
            "graph": {"name": "Exp2_Case4_ZeroDurationMerge"},
            "configuration": {
                "num_cpus": 2,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["L"],
                "end": ["L", "H2"],
                "periodic": [
                    {"task": "L", "period": 20, "offset": 0},
                    {"task": "H1", "period": 20, "offset": 1},
                ],
            },
            "nodes": [
                {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                {"id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
                {"id": "Z", "type": "task", "priority": 2, "core": 1, "time": [[0, 0, True]], "locks": []},
                {"id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
            ],
            "edges": [
                {"source": "H1", "target": "Z", "label": "0"},
                {"source": "Z", "target": "H2", "label": "0"},
            ],
        },
        "05_permanent_suspension": {
            "graph": {"name": "Exp2_Case5_PermanentSuspension"},
            "configuration": {
                "num_cpus": 1,
                "cores_per_cpu": 1,
                "shared_locks": [],
                "policy": "fixed",
                "start": ["L"],
                "end": ["L", "H"],
                "periodic": [
                    {"task": "L", "period": 20, "offset": 0},
                    {"task": "H", "period": 4, "offset": 1},
                ],
            },
            "nodes": [
                {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[4, 4, True]], "locks": []},
            ],
            "edges": [],
        },
    }
    out: Dict[str, Path] = {}
    for cid, payload in models.items():
        p = minimal_dir / f"{cid}.json"
        p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        out[cid] = p
    return out


def mode_flags(mode: str, target_task: str, theta: float, extra: Optional[List[str]] = None) -> List[str]:
    flags = [
        "--check-max-suspension",
        "--max-suspension-task",
        target_task,
        "--max-suspension-threshold",
        str(theta),
    ]
    if mode == "keep_susp_clocks":
        flags.append("--keep-suspension-clocks")
    elif mode == "passive_observer":
        flags.extend(["--suspension-observer", target_task])
    if extra:
        flags.extend(extra)
    return flags


def run_minimal_suite(
    ptpn_bin: Path, minimal_paths: Dict[str, Path], results_dir: Path, repeats: int, timeout_sec: float
) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
    checks: List[Tuple[str, str, float, List[str], str]] = [
        ("01_deadline_met_susp_violated", "L", 1.0, [], "violated"),
        ("01_deadline_met_susp_violated", "L", 2.0, [], "safe"),
        ("02_cumulative_vs_single_max", "L", 1.0, [], "safe"),
        ("02_cumulative_vs_single_max", "L", 0.5, [], "violated"),
        ("03a_simultaneous_direct_LH", "L", 0.0, [], "safe"),
        ("03b_explicit_req_LH", "L", 0.0, [], "safe"),
        ("04_zero_duration_merge", "L", 1.5, [], "violated"),
        ("05_permanent_suspension", "L", 10.0, [], "violated"),
        ("05_permanent_suspension", "L", 10.0, ["--max-states", "2"], "undecided"),
    ]

    summary_rows: List[Dict[str, Any]] = []
    traces_json: List[Dict[str, Any]] = []
    for cid, target_task, theta, extra, expected_verdict in checks:
        model_path = minimal_paths[cid]
        for mode in ("projected_lp", "keep_susp_clocks", "passive_observer"):
            flags = mode_flags(mode, target_task, theta, extra)
            res = run_ptpn_timed(ptpn_bin, model_path, flags, repeats=repeats, timeout_sec=timeout_sec)
            assert res["ok"], f"{cid} {mode} failed: {res.get('stderr')}"
            m = res["metrics"]
            t = task_by_name(m, target_task)
            sm = t["suspension"]
            assert sm["verdict"] == expected_verdict, (
                f"{cid} theta={theta} {mode}: expected {expected_verdict}, got {sm['verdict']} ({sm.get('verdict_reason')})"
            )

            # Case-specific physical metric assertions
            if cid == "01_deadline_met_susp_violated":
                assert m["schedulable"] is True and t["wcrt"] == 6
                assert abs(sm["max_continuous_lb"] - 2.0) < 1e-6
            elif cid == "02_cumulative_vs_single_max":
                assert t["worst_interference"] == 2 and abs(sm["max_continuous_ub"] - 1.0) < 1e-6
            elif cid in ("03a_simultaneous_direct_LH", "03b_explicit_req_LH"):
                assert t["worst_initial_wait"] == 2 and abs(sm["max_continuous_ub"] - 0.0) < 1e-6
            elif cid == "04_zero_duration_merge":
                assert abs(sm["max_continuous_lb"] - 2.0) < 1e-6
                if mode in ("keep_susp_clocks", "passive_observer"):
                    assert sm["raw_vs_merged_discrepancy"] is True
                    assert abs(sm["raw_clock_ub"] - 1.0) < 1e-6
            elif cid == "05_permanent_suspension" and "--max-states" not in extra:
                assert sm["permanent_suspension_certified"] is True

            summary_rows.append(
                {
                    "case_id": cid,
                    "target_task": target_task,
                    "threshold": theta,
                    "extra_flags": " ".join(extra),
                    "mode": mode,
                    "verdict": sm["verdict"],
                    "verdict_reason": sm.get("verdict_reason", ""),
                    "max_continuous_lb": sm["max_continuous_lb"],
                    "max_continuous_ub": sm["max_continuous_ub"],
                    "attainment": sm["attainment"],
                    "raw_clock_ub": "" if sm["raw_clock_ub"] is None else sm["raw_clock_ub"],
                    "raw_vs_merged_discrepancy": sm["raw_vs_merged_discrepancy"],
                    "lp_queries_used": sm["lp_queries_used"],
                    "prefix_verified": sm["prefix_verified"],
                    "scg_states": m["states"],
                    "scg_edges": m["transitions"],
                    "peak_clock_dim": m["peak_clock_dim"],
                    "peak_projected_susp_dims": m["peak_projected_suspension_dims"],
                    "peak_kept_susp_dims": m["peak_kept_suspension_dims"],
                    "wall_ms_median": res["wall_ms_median"],
                }
            )
            traces_json.append(
                {
                    "case_id": cid,
                    "target_task": target_task,
                    "threshold": theta,
                    "extra_flags": extra,
                    "mode": mode,
                    "input_rel": rel_posix(model_path),
                    "model_sha256": sha256_file(model_path),
                    "suspension": sm,
                    "report_header": {
                        "states": m["states"],
                        "transitions": m["transitions"],
                        "peak_clock_dim": m["peak_clock_dim"],
                        "peak_projected_suspension_dims": m["peak_projected_suspension_dims"],
                        "peak_kept_suspension_dims": m["peak_kept_suspension_dims"],
                        "states_with_projected_suspension": m["states_with_projected_suspension"],
                    },
                }
            )

    (results_dir / "exp2_minimal_traces.json").write_text(json.dumps(traces_json, indent=2), encoding="utf-8")
    if summary_rows:
        with (results_dir / "exp2_minimal_summary.csv").open("w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=list(summary_rows[0].keys()))
            w.writeheader()
            w.writerows(summary_rows)

    return summary_rows, traces_json


def run_benchmark_comparison(
    ptpn_bin: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> List[Dict[str, Any]]:
    targets: List[Tuple[str, Path, str, List[float]]] = [
        ("hw_abf", REPO_ROOT / "test" / "fixtures" / "motivating-examples" / "hw.json", "F", [2.0, 3.0, 4.0]),
    ]
    for sb in ("a", "b", "c", "d", "e", "f"):
        sb_path = REPO_ROOT / "test" / "fixtures" / "s-bench" / f"{sb}.json"
        targets.append((f"sbench_{sb}", sb_path, "F", [2.0, 5.0]))

    rows: List[Dict[str, Any]] = []
    for bench_id, model_path, target_task, thetas in targets:
        mhash = sha256_file(model_path)
        tdg = json.loads(model_path.read_text(encoding="utf-8"))
        num_tasks = sum(1 for n in tdg.get("nodes", []) if n.get("type", "task") == "task")
        for theta in thetas:
            mode_verdicts: Dict[str, str] = {}
            mode_bounds: Dict[str, Tuple[Any, Any]] = {}
            for mode in ("projected_lp", "keep_susp_clocks", "passive_observer"):
                flags = mode_flags(mode, target_task, theta, ["--max-states", "200000"])
                res = run_ptpn_timed(ptpn_bin, model_path, flags, repeats=repeats, timeout_sec=timeout_sec)
                timed_out = bool(res["timed_out"])
                ok = bool(res["ok"])
                if not ok:
                    rows.append(
                        {
                            "benchmark": bench_id,
                            "num_tasks": num_tasks,
                            "target_task": target_task,
                            "threshold": theta,
                            "mode": mode,
                            "verdict": "",
                            "verdict_reason": "",
                            "max_continuous_lb": "",
                            "max_continuous_ub": "",
                            "attainment": "",
                            "raw_clock_ub": "",
                            "raw_vs_merged_discrepancy": "",
                            "lp_queries_used": "",
                            "prefix_verified": "",
                            "scg_states": "",
                            "scg_edges": "",
                            "peak_clock_dim": "",
                            "peak_projected_susp_dims": "",
                            "peak_kept_susp_dims": "",
                            "states_with_projected_susp": "",
                            "peak_memory_kb": "",
                            "exploration_ms": "",
                            "metrics_ms": "",
                            "wall_ms_median": "",
                            "timed_out": "true" if timed_out else "false",
                            "model_sha256": mhash,
                        }
                    )
                    continue

                m = res["metrics"]
                t = task_by_name(m, target_task)
                sm = t["suspension"]
                mode_verdicts[mode] = sm["verdict"]
                mode_bounds[mode] = (sm["max_continuous_lb"], sm["max_continuous_ub"])

                rows.append(
                    {
                        "benchmark": bench_id,
                        "num_tasks": num_tasks,
                        "target_task": target_task,
                        "threshold": theta,
                        "mode": mode,
                        "verdict": sm["verdict"],
                        "verdict_reason": sm.get("verdict_reason", ""),
                        "max_continuous_lb": sm["max_continuous_lb"],
                        "max_continuous_ub": sm["max_continuous_ub"],
                        "attainment": sm["attainment"],
                        "raw_clock_ub": "" if sm["raw_clock_ub"] is None else sm["raw_clock_ub"],
                        "raw_vs_merged_discrepancy": sm["raw_vs_merged_discrepancy"],
                        "lp_queries_used": sm["lp_queries_used"],
                        "prefix_verified": sm["prefix_verified"],
                        "scg_states": m["states"],
                        "scg_edges": m["transitions"],
                        "peak_clock_dim": m["peak_clock_dim"],
                        "peak_projected_susp_dims": m["peak_projected_suspension_dims"],
                        "peak_kept_susp_dims": m["peak_kept_suspension_dims"],
                        "states_with_projected_susp": m["states_with_projected_suspension"],
                        "peak_memory_kb": m["peak_memory_kb"],
                        "exploration_ms": m["exploration_ms"],
                        "metrics_ms": m["metrics_ms"],
                        "wall_ms_median": res["wall_ms_median"],
                        "timed_out": "false",
                        "model_sha256": mhash,
                    }
                )
            if len(mode_verdicts) == 3:
                assert len(set(mode_verdicts.values())) == 1, (
                    f"Mode verdict mismatch on {bench_id} theta={theta}: {mode_verdicts}"
                )

    if rows:
        with (results_dir / "exp2_observer_comparison.csv").open("w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            w.writeheader()
            w.writerows(rows)
    return rows


def write_report(
    results_dir: Path, minimal_rows: List[Dict[str, Any]], comp_rows: List[Dict[str, Any]], meta: Dict[str, Any]
) -> None:
    lines = [
        "# Experiment 2 Report: Maximum Continuous Suspension & Threshold Queries",
        "",
        f"- **Git Commit**: `{meta['git_commit']}`",
        f"- **Romeo Stopwatch Tool Status**: `{meta['romeo']['exit_status']}`",
        "- **Query Modes Compared**: `projected_lp` (default projection + path LP), `keep_susp_clocks` (`--keep-suspension-clocks`), `passive_observer` (`--suspension-observer <task>`)",
        "",
        "## 1. Minimal Acceptance Summary",
        "",
        "| Case | Task | Theta | Flags | Mode | Verdict | Max Cont [LB, UB] | Raw Clock UB | Discrepancy | States | Edges | LP Queries |",
        "| :--- | :--- | ---: | :--- | :--- | :--- | :--- | ---: | :--- | ---: | ---: | ---: |",
    ]
    for r in minimal_rows:
        if r["mode"] == "projected_lp" or r["raw_vs_merged_discrepancy"]:
            lines.append(
                f"| `{r['case_id']}` | `{r['target_task']}` | {r['threshold']} | `{r['extra_flags']}` | "
                f"`{r['mode']}` | **{r['verdict']}** | [{r['max_continuous_lb']}, {r['max_continuous_ub']}] | "
                f"{r['raw_clock_ub']} | {r['raw_vs_merged_discrepancy']} | {r['scg_states']} | {r['scg_edges']} | {r['lp_queries_used']} |"
            )

    lines.extend(
        [
            "",
            "## 2. ABF & S-Bench 3-Way Observer Cost and Verdict Comparison",
            "",
            "| Benchmark | Task | Theta | Mode | Verdict | Max Cont | Raw UB | Proj / Kept Dims | Peak Dim | States | Edges | Wall (ms) |",
            "| :--- | :--- | ---: | :--- | :--- | ---: | ---: | :--- | ---: | ---: | ---: | ---: |",
        ]
    )
    for r in comp_rows:
        lines.append(
            f"| `{r['benchmark']}` | `{r['target_task']}` | {r['threshold']} | `{r['mode']}` | **{r['verdict']}** | "
            f"{r['max_continuous_ub']} | {r['raw_clock_ub']} | {r['peak_projected_susp_dims']} / {r['peak_kept_susp_dims']} | "
            f"{r['peak_clock_dim']} | {r['scg_states']} | {r['scg_edges']} | {r['wall_ms_median']} |"
        )
    lines.append("")
    (results_dir / "REPORT.md").write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run Experiment 2 Max Continuous Suspension Suite")
    parser.add_argument("--ptpn", default=None, help="Path to ptpn CLI binary")
    parser.add_argument("--repeats", type=int, default=5, help="Timing repeats per run after warmup")
    parser.add_argument("--timeout", type=float, default=30.0, help="Subprocess timeout in seconds")
    args = parser.parse_args()

    ptpn_bin = discover_ptpn_bin(args.ptpn)
    results_dir = SCRIPT_DIR / "results"
    results_dir.mkdir(parents=True, exist_ok=True)
    minimal_dir = SCRIPT_DIR / "cases" / "minimal"

    print(f"[EXP2] Using ptpn binary: {rel_posix(ptpn_bin)}")
    minimal_paths = build_minimal_cases(minimal_dir)
    minimal_rows, _traces = run_minimal_suite(ptpn_bin, minimal_paths, results_dir, args.repeats, args.timeout)
    print(f"[EXP2] Minimal acceptance checks passed ({len(minimal_rows)} rows)")

    comp_rows = run_benchmark_comparison(ptpn_bin, results_dir, args.repeats, args.timeout)
    print(f"[EXP2] ABF & S-Bench 3-way comparison completed ({len(comp_rows)} rows)")

    meta = {
        "experiment": "Exp2_Max_Continuous_Suspension",
        "git_commit": git_commit_hash(),
        "platform": platform.platform(),
        "python_version": platform.python_version(),
        "ptpn_rel": rel_posix(ptpn_bin),
        "time_unit": "abstract integer time unit matching input JSON",
        "warmup_runs": 1,
        "measured_repeats": args.repeats,
        "timeout_sec": args.timeout,
        "romeo": detect_romeo(),
    }
    (results_dir / "exp2_run_metadata.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    write_report(results_dir, minimal_rows, comp_rows, meta)
    print(f"[EXP2] All outputs written to {rel_posix(results_dir)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
