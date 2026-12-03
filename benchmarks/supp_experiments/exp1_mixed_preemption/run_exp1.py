#!/usr/bin/env python3
"""
Experiment 1 Runner: Mixed Preemption Semantics, Blocking, Paired Scaling Sweep, and Edit Effort.

Reproducible entry point from repository root:
    python benchmarks/supp_experiments/exp1_mixed_preemption/run_exp1.py
"""

from __future__ import annotations

import argparse
import copy
import csv
import hashlib
import json
import math
import os
import platform
import random
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[2]
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from edit_effort import detect_verifyta, run_edit_effort_study  # noqa: E402


# ---------------------------------------------------------------------------
# Helpers: binary discovery, git info, hashing, JSON serialization
# ---------------------------------------------------------------------------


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
    raise FileNotFoundError("Could not locate ptpn executable; build Release first or pass --ptpn")


def git_commit_hash() -> str:
    try:
        proc = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            timeout=5,
        )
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


def format_time_field(val: Any) -> Any:
    if val is None or val == "inf":
        return val if val == "inf" else ""
    return val


def is_spin_segment(node: Dict[str, Any], seg_idx: int) -> bool:
    locks = node.get("locks", [])
    if seg_idx % 2 == 1:
        lock_pos = seg_idx // 2
        if lock_pos < len(locks) and str(locks[lock_pos]).startswith("spin"):
            return True
    return False


def segment_interval_and_pre(node: Dict[str, Any], seg: Any) -> Tuple[int, int, bool]:
    task_default = bool(node.get("preemptible", True))
    if isinstance(seg, list):
        smin = int(seg[0])
        smax = int(seg[1])
        pre = bool(seg[2]) if len(seg) >= 3 else task_default
        return smin, smax, pre
    if isinstance(seg, dict):
        smin = int(seg.get("min", 0))
        smax = int(seg.get("max", smin))
        pre = bool(seg.get("preemptible", task_default))
        return smin, smax, pre
    raise ValueError(f"Unsupported segment representation: {seg!r}")


def set_segment_preemptible(node: Dict[str, Any], seg_idx: int, value: bool) -> None:
    seg = node["time"][seg_idx]
    if isinstance(seg, list):
        smin, smax, _ = segment_interval_and_pre(node, seg)
        node["time"][seg_idx] = [smin, smax, bool(value)]
    elif isinstance(seg, dict):
        seg["preemptible"] = bool(value)


def eligible_segments(tdg: Dict[str, Any]) -> List[Tuple[int, str, int, int, int]]:
    """
    Return eligible segments as tuples:
        (wcet_ub, task_id, seg_idx, core, wcet_lb)
    Eligibility rule: same-core task node, positive duration (wcet_ub > 0),
    not a spin-wait segment, and originally preemptible.
    """
    out: List[Tuple[int, str, int, int, int]] = []
    for node in tdg.get("nodes", []):
        if node.get("type", "task") != "task":
            continue
        core = int(node.get("core", -1))
        if core < 0:
            continue
        tid = str(node["id"])
        for seg_idx, seg in enumerate(node.get("time", [])):
            if is_spin_segment(node, seg_idx):
                continue
            smin, smax, pre = segment_interval_and_pre(node, seg)
            if smax > 0 and pre:
                out.append((smax, tid, seg_idx, core, smin))
    out.sort(key=lambda item: (item[0], item[1], item[2]))
    return out


# ---------------------------------------------------------------------------
# CLI Execution with Warmup, Repeats, and Timeout Guard
# ---------------------------------------------------------------------------


def run_ptpn_once(
    ptpn_bin: Path,
    model_path: Path,
    extra_args: List[str],
    timeout_sec: float,
) -> Dict[str, Any]:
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
            proc = subprocess.run(
                cmd,
                cwd=REPO_ROOT,
                capture_output=True,
                text=True,
                timeout=timeout_sec,
            )
            wall_ms = (time.perf_counter() - t0) * 1000.0
        except subprocess.TimeoutExpired:
            return {
                "ok": False,
                "timed_out": True,
                "exit_code": None,
                "wall_ms": timeout_sec * 1000.0,
                "error": f"timeout>{timeout_sec}s",
            }

        diag_json: Optional[Dict[str, Any]] = None
        if proc.stdout.strip():
            try:
                diag_json = json.loads(proc.stdout)
            except json.JSONDecodeError:
                diag_json = None

        metrics_json: Optional[Dict[str, Any]] = None
        if metrics_file.exists():
            try:
                metrics_json = json.loads(metrics_file.read_text(encoding="utf-8"))
            except json.JSONDecodeError:
                metrics_json = None

        return {
            "ok": (not False) and (metrics_json is not None) and ("tasks" in metrics_json),
            "timed_out": False,
            "exit_code": proc.returncode,
            "wall_ms": wall_ms,
            "diagnostics": diag_json,
            "metrics": metrics_json,
            "stderr": proc.stderr.strip()[:500] if proc.stderr else "",
        }


def run_ptpn_timed(
    ptpn_bin: Path,
    model_path: Path,
    extra_args: List[str],
    repeats: int = 5,
    timeout_sec: float = 30.0,
) -> Dict[str, Any]:
    warm = run_ptpn_once(ptpn_bin, model_path, extra_args, timeout_sec)
    if warm["timed_out"] or not warm["ok"]:
        warm["wall_ms_median"] = ""
        warm["wall_ms_runs"] = []
        warm["repeats_executed"] = 0
        return warm

    actual_repeats = 1 if warm["wall_ms"] > 1000.0 else max(1, repeats)
    run_times: List[float] = []
    last = warm
    for _ in range(actual_repeats):
        cur = run_ptpn_once(ptpn_bin, model_path, extra_args, timeout_sec)
        if cur["timed_out"] or not cur["ok"]:
            cur["wall_ms_median"] = ""
            cur["wall_ms_runs"] = run_times
            cur["repeats_executed"] = len(run_times)
            return cur
        run_times.append(round(cur["wall_ms"], 3))
        last = cur

    last["wall_ms_median"] = round(statistics.median(run_times), 3)
    last["wall_ms_runs"] = run_times
    last["repeats_executed"] = actual_repeats
    return last


# ---------------------------------------------------------------------------
# Minimal Acceptance Cases
# ---------------------------------------------------------------------------


def build_minimal_cases(minimal_dir: Path) -> List[Dict[str, Any]]:
    minimal_dir.mkdir(parents=True, exist_ok=True)
    specs = [
        (
            "01_preemptible_LH",
            {
                "graph": {"name": "Exp1_Case1_Preemptible_LH"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["L"],
                    "end": ["L", "H"],
                    "periodic": [{"task": "H", "period": 20, "offset": 1}],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [],
            },
            [],
            "L@0 [4,4,true], H@1 [2,2,true]",
        ),
        (
            "02_nonpreemptible_LH",
            {
                "graph": {"name": "Exp1_Case2_NonPreemptible_LH"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["L"],
                    "end": ["L", "H"],
                    "periodic": [{"task": "H", "period": 20, "offset": 1}],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, False]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [],
            },
            [],
            "L@0 [4,4,false], H@1 [2,2,true]",
        ),
        (
            "03_simultaneous_release_LH",
            {
                "graph": {"name": "Exp1_Case3_Simultaneous_LH"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["L", "H"],
                    "end": ["L", "H"],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, False]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [],
            },
            [],
            "Both L [4,4,false] and H [2,2,true] ready at t=0",
        ),
        (
            "04_split_boundary_LH",
            {
                "graph": {"name": "Exp1_Case4_SplitBoundary_LH"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["L_seg1"],
                    "end": ["L_seg2", "H"],
                    "periodic": [{"task": "H", "period": 20, "offset": 1}],
                    "chains": [{"id": "L", "tasks": ["L_seg1", "L_seg2"], "deadline": 10}],
                },
                "nodes": [
                    {"id": "L_seg1", "type": "task", "priority": 1, "core": 0, "time": [[2, 2, False]], "locks": []},
                    {"id": "L_seg2", "type": "task", "priority": 1, "core": 0, "time": [[2, 2, False]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [{"source": "L_seg1", "target": "L_seg2", "label": "0"}],
            },
            [],
            "L split into two NP [2,2] segments; H@1 preempts at t=2 segment boundary",
        ),
        (
            "05_equal_priority_pos_AB",
            {
                "graph": {"name": "Exp1_Case5_EqualPriorityPos"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["A", "B"],
                    "end": ["A", "B"],
                },
                "nodes": [
                    {"id": "A", "type": "task", "priority": 5, "core": 0, "time": [[2, 2, False]], "locks": []},
                    {"id": "B", "type": "task", "priority": 5, "core": 0, "time": [[3, 3, False]], "locks": []},
                ],
                "edges": [],
            },
            ["--tie", "arbitrary"],
            "Equal-priority positive-duration NP segments under Arbitrary tie",
        ),
        (
            "06_equal_priority_zero_Z1Z2",
            {
                "graph": {"name": "Exp1_Case6_EqualPriorityZero"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["Z1", "Z2"],
                    "end": ["Z1", "Z2"],
                },
                "nodes": [
                    {"id": "Z1", "type": "task", "priority": 5, "core": 0, "time": [[0, 0, True]], "locks": []},
                    {"id": "Z2", "type": "task", "priority": 5, "core": 0, "time": [[0, 0, True]], "locks": []},
                ],
                "edges": [],
            },
            ["--tie", "arbitrary"],
            "Zero-duration co-instantaneous tie event ordering",
        ),
        (
            "07_self_reenabling_L",
            {
                "graph": {"name": "Exp1_Case7_SelfReEnabling_L"},
                "configuration": {
                    "num_cpus": 1,
                    "cores_per_cpu": 1,
                    "shared_locks": [],
                    "policy": "fixed",
                    "start": ["L"],
                    "end": ["L", "H"],
                    "periodic": [
                        {"task": "L", "period": 4, "offset": 0},
                        {"task": "H", "period": 16, "offset": 2},
                    ],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, False]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [],
            },
            [],
            "Self-re-enabling NP L (period 4) vs waiting H@2: fresh L_2 re-arbitrates at t=4",
        ),
    ]

    built: List[Dict[str, Any]] = []
    for case_id, model, flags, desc in specs:
        path = minimal_dir / f"{case_id}.json"
        path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")
        built.append(
            {
                "case_id": case_id,
                "path": path,
                "flags": flags,
                "description": desc,
            }
        )
    return built


def task_map(metrics: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    return {t["name"]: t for t in metrics.get("tasks", [])}


def chain_map(metrics: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    return {c["id"]: c for c in metrics.get("chains", [])}


def verify_minimal_acceptance(case_id: str, metrics: Dict[str, Any]) -> None:
    tmap = task_map(metrics)
    cmap = chain_map(metrics)
    if case_id == "01_preemptible_LH":
        assert tmap["H"]["wcrt"] == 2 and tmap["H"]["worst_initial_wait"] == 0
        assert tmap["L"]["wcrt"] == 6 and tmap["L"]["worst_interference"] == 2
        assert tmap["L"]["max_preemptions"] == 1
    elif case_id == "02_nonpreemptible_LH":
        assert tmap["L"]["wcrt"] == 4 and tmap["L"]["worst_interference"] == 0
        assert tmap["H"]["wcrt"] == 5 and tmap["H"]["bcrt"] == 2
        assert tmap["H"]["worst_initial_wait"] == 3 and tmap["H"]["worst_blocking"] == 3
    elif case_id == "03_simultaneous_release_LH":
        assert tmap["H"]["wcrt"] == 2 and tmap["H"]["worst_initial_wait"] == 0
        assert tmap["L"]["wcrt"] == 6 and tmap["L"]["worst_initial_wait"] == 2
        assert tmap["L"]["max_preemptions"] == 0
    elif case_id == "04_split_boundary_LH":
        assert tmap["L_seg1"]["wcrt"] == 2
        assert tmap["H"]["wcrt"] == 3 and tmap["H"]["worst_initial_wait"] == 1
        assert tmap["L_seg2"]["wcrt"] == 4 and tmap["L_seg2"]["worst_initial_wait"] == 2
        assert cmap["L"]["wcrt"] == 6
    elif case_id == "05_equal_priority_pos_AB":
        assert tmap["A"]["bcrt"] == 2 and tmap["A"]["wcrt"] == 5 and tmap["A"]["max_preemptions"] == 0
        assert tmap["B"]["bcrt"] == 3 and tmap["B"]["wcrt"] == 5 and tmap["B"]["max_preemptions"] == 0
    elif case_id == "06_equal_priority_zero_Z1Z2":
        assert tmap["Z1"]["wcrt"] == 0 and tmap["Z2"]["wcrt"] == 0
    elif case_id == "07_self_reenabling_L":
        assert tmap["H"]["wcrt"] == 4 and tmap["H"]["worst_initial_wait"] == 2
        assert tmap["L"]["wcrt"] == 6 and tmap["L"]["bcrt"] == 4 and tmap["L"]["worst_initial_wait"] == 2


def run_minimal_suite(
    ptpn_bin: Path, minimal_dir: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
    specs = build_minimal_cases(minimal_dir)
    traces_out: List[Dict[str, Any]] = []
    summary_rows: List[Dict[str, Any]] = []

    for spec in specs:
        res = run_ptpn_timed(ptpn_bin, spec["path"], spec["flags"], repeats=repeats, timeout_sec=timeout_sec)
        assert res["ok"], f"Minimal case {spec['case_id']} failed: {res.get('stderr')}"
        metrics = res["metrics"]
        verify_minimal_acceptance(spec["case_id"], metrics)

        traces_out.append(
            {
                "case_id": spec["case_id"],
                "description": spec["description"],
                "input_rel": rel_posix(spec["path"]),
                "model_sha256": sha256_file(spec["path"]),
                "cli_flags": spec["flags"],
                "states": metrics["states"],
                "transitions": metrics["transitions"],
                "peak_clock_dim": metrics.get("peak_clock_dim"),
                "peak_memory_kb": metrics.get("peak_memory_kb"),
                "wall_ms_median": res["wall_ms_median"],
                "tasks": metrics["tasks"],
                "chains": metrics.get("chains", []),
            }
        )
        for t in metrics["tasks"]:
            summary_rows.append(
                {
                    "case_id": spec["case_id"],
                    "entity_kind": "task",
                    "entity_id": t["name"],
                    "bcrt": format_time_field(t.get("bcrt")),
                    "wcrt": format_time_field(t.get("wcrt")),
                    "worst_initial_wait": format_time_field(t.get("worst_initial_wait")),
                    "worst_interference": format_time_field(t.get("worst_interference")),
                    "worst_blocking": format_time_field(t.get("worst_blocking")),
                    "max_preemptions": t.get("max_preemptions", ""),
                    "scg_states": metrics["states"],
                    "scg_edges": metrics["transitions"],
                    "peak_clock_dim": metrics.get("peak_clock_dim", ""),
                    "witness_trace": "; ".join(
                        f"{s['transition']}({s['duration']})" for s in t.get("worst_case_trace", [])
                    ),
                }
            )
        for c in metrics.get("chains", []):
            summary_rows.append(
                {
                    "case_id": spec["case_id"],
                    "entity_kind": "chain",
                    "entity_id": c["id"],
                    "bcrt": format_time_field(c.get("bcrt")),
                    "wcrt": format_time_field(c.get("wcrt")),
                    "worst_initial_wait": "",
                    "worst_interference": "",
                    "worst_blocking": "",
                    "max_preemptions": "",
                    "scg_states": metrics["states"],
                    "scg_edges": metrics["transitions"],
                    "peak_clock_dim": metrics.get("peak_clock_dim", ""),
                    "witness_trace": "; ".join(
                        f"{s['transition']}({s['duration']})" for s in c.get("worst_case_trace", [])
                    ),
                }
            )

    (results_dir / "exp1_minimal_traces.json").write_text(
        json.dumps(traces_out, indent=2), encoding="utf-8"
    )
    if summary_rows:
        with (results_dir / "exp1_minimal_summary.csv").open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(summary_rows[0].keys()))
            writer.writeheader()
            writer.writerows(summary_rows)

    return traces_out, summary_rows


# ---------------------------------------------------------------------------
# Paired Sweep (S-Bench & L-Bench)
# ---------------------------------------------------------------------------


def core_task_counts(tdg: Dict[str, Any]) -> Dict[int, int]:
    counts: Dict[int, int] = {}
    for node in tdg.get("nodes", []):
        if node.get("type", "task") != "task":
            continue
        c = int(node.get("core", -1))
        if c >= 0:
            counts[c] = counts.get(c, 0) + 1
    return counts


def select_protected_segments(
    elig: List[Tuple[int, str, int, int, int]], ratio_pct: int, mode: str, seed: Optional[int]
) -> List[Tuple[int, str, int, int, int]]:
    m = len(elig)
    k = math.floor((ratio_pct / 100.0) * m)
    if k <= 0:
        return []
    if mode == "shortest":
        return elig[:k]
    rng = random.Random(seed)
    chosen_indices = sorted(rng.sample(range(m), k))
    return [elig[i] for i in chosen_indices]


def run_paired_sweep(
    ptpn_bin: Path, sweep_dir: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]], List[Dict[str, Any]]]:
    sweep_dir.mkdir(parents=True, exist_ok=True)
    bench_inputs: List[Tuple[str, str, Path]] = []
    for name in ("a", "b", "c", "d", "e", "f"):
        bench_inputs.append(("s-bench", f"s_{name}", REPO_ROOT / "test" / "fixtures" / "s-bench" / f"{name}.json"))
    for name in ("pipeline-10t-2c", "pipeline-20t-4c", "pipeline-30t-6c"):
        bench_inputs.append(("l-bench", name, REPO_ROOT / "test" / "fixtures" / "l-bench" / f"{name}.json"))

    sweep_schedule: List[Tuple[int, str, Optional[int]]] = [
        (0, "baseline", None),
        (25, "shortest", None),
        (25, "random", 1),
        (25, "random", 2),
        (25, "random", 3),
        (50, "shortest", None),
        (50, "random", 1),
        (50, "random", 2),
        (50, "random", 3),
    ]

    cli_flags = ["--max-states", "200000"]
    sys_rows: List[Dict[str, Any]] = []
    task_rows: List[Dict[str, Any]] = []
    manifest: List[Dict[str, Any]] = []

    for group, base_id, base_path in bench_inputs:
        base_tdg = json.loads(base_path.read_text(encoding="utf-8"))
        elig = eligible_segments(base_tdg)
        c_counts = core_task_counts(base_tdg)
        core_counts_str = ";".join(f"c{c}:{cnt}" for c, cnt in sorted(c_counts.items()))
        total_tasks = sum(c_counts.values())

        for ratio_pct, sel_mode, seed in sweep_schedule:
            chosen = select_protected_segments(elig, ratio_pct, sel_mode, seed)
            seed_suffix = f"_seed{seed}" if seed is not None else ""
            variant_id = f"{base_id}_p{ratio_pct}_{sel_mode}{seed_suffix}"

            mod_tdg = copy.deepcopy(base_tdg)
            nodes_by_id = {n["id"]: n for n in mod_tdg.get("nodes", [])}
            chosen_pairs = []
            prot_per_core: Dict[int, int] = {}
            prot_per_task: Dict[str, int] = {}
            for wcet_ub, tid, seg_idx, core, _wcet_lb in chosen:
                set_segment_preemptible(nodes_by_id[tid], seg_idx, False)
                chosen_pairs.append(f"{tid}[{seg_idx}](c{core},u={wcet_ub})")
                prot_per_core[core] = prot_per_core.get(core, 0) + 1
                prot_per_task[tid] = prot_per_task.get(tid, 0) + 1

            variant_path = sweep_dir / f"{variant_id}.json"
            variant_path.write_text(json.dumps(mod_tdg, indent=2) + "\n", encoding="utf-8")
            mhash = sha256_file(variant_path)

            run_res = run_ptpn_timed(ptpn_bin, variant_path, cli_flags, repeats=repeats, timeout_sec=timeout_sec)
            timed_out = bool(run_res["timed_out"])
            ok = bool(run_res["ok"])
            metrics = run_res.get("metrics") or {}

            manifest.append(
                {
                    "bench_group": group,
                    "base_case": base_id,
                    "base_rel": rel_posix(base_path),
                    "variant_id": variant_id,
                    "variant_rel": rel_posix(variant_path),
                    "model_sha256": mhash,
                    "ratio_pct": ratio_pct,
                    "selection_mode": sel_mode,
                    "seed": seed,
                    "eligible_segs": len(elig),
                    "protected_segs": len(chosen),
                    "rounding_rule": "floor",
                    "protected_segments": chosen_pairs,
                    "cli_flags": cli_flags,
                    "ok": ok,
                    "timed_out": timed_out,
                    "exit_code": run_res.get("exit_code"),
                }
            )

            sys_row = {
                "bench_group": group,
                "base_case": base_id,
                "variant_id": variant_id,
                "policy": mod_tdg.get("configuration", {}).get("policy", "fixed"),
                "ratio_pct": ratio_pct,
                "selection_mode": sel_mode,
                "seed": "" if seed is None else seed,
                "total_tasks": total_tasks,
                "core_task_counts": core_counts_str,
                "eligible_segs": len(elig),
                "protected_segs": len(chosen),
                "rounding_rule": "floor",
                "protected_list": ";".join(chosen_pairs),
                "scg_states": metrics.get("states", "") if ok else "",
                "scg_edges": metrics.get("transitions", "") if ok else "",
                "peak_clock_dim": metrics.get("peak_clock_dim", "") if ok else "",
                "peak_memory_kb": metrics.get("peak_memory_kb", "") if ok else "",
                "lowering_ms": metrics.get("lowering_ms", "") if ok else "",
                "exploration_ms": metrics.get("exploration_ms", "") if ok else "",
                "metrics_ms": metrics.get("metrics_ms", "") if ok else "",
                "wall_ms_median": run_res.get("wall_ms_median", "") if ok else "",
                "exact": metrics.get("exact", "") if ok else "",
                "truncated": metrics.get("truncated", "") if ok else "",
                "schedulable": metrics.get("schedulable", "") if ok else "",
                "cli_exit_code": run_res.get("exit_code", "") if not timed_out else "",
                "timed_out": "true" if timed_out else "false",
                "model_sha256": mhash,
            }
            sys_rows.append(sys_row)

            if ok:
                for t in metrics.get("tasks", []):
                    core = int(t.get("core", -1))
                    verdict = t.get("verdict") if t.get("deadline", 0) > 0 else "no_deadline"
                    task_rows.append(
                        {
                            "bench_group": group,
                            "base_case": base_id,
                            "variant_id": variant_id,
                            "ratio_pct": ratio_pct,
                            "selection_mode": sel_mode,
                            "seed": "" if seed is None else seed,
                            "task_id": t["name"],
                            "core": core,
                            "core_task_count": c_counts.get(core, ""),
                            "priority": t.get("priority", ""),
                            "protected_in_task": prot_per_task.get(t["name"], 0),
                            "bcrt": format_time_field(t.get("bcrt")),
                            "wcrt": format_time_field(t.get("wcrt")),
                            "worst_initial_wait": format_time_field(t.get("worst_initial_wait")),
                            "worst_interference": format_time_field(t.get("worst_interference")),
                            "worst_blocking": format_time_field(t.get("worst_blocking")),
                            "slack": format_time_field(t.get("slack")) if t.get("deadline", 0) > 0 else "",
                            "verdict": verdict,
                            "witness_steps": len(t.get("worst_case_path", [])),
                        }
                    )

    if sys_rows:
        with (results_dir / "exp1_paired_sweep_system.csv").open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(sys_rows[0].keys()))
            writer.writeheader()
            writer.writerows(sys_rows)
    if task_rows:
        with (results_dir / "exp1_paired_sweep_tasks.csv").open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(task_rows[0].keys()))
            writer.writeheader()
            writer.writerows(task_rows)

    return sys_rows, task_rows, manifest


# ---------------------------------------------------------------------------
# Separate Added Segment-Boundary Experiments (not mixed into existing-boundary sweep)
# ---------------------------------------------------------------------------


def run_split_boundary_pairs(
    ptpn_bin: Path, split_dir: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> List[Dict[str, Any]]:
    split_dir.mkdir(parents=True, exist_ok=True)
    # 1. Minimal L/H pair: unsplit preemptible vs unsplit NP vs split 2+2 NP boundary
    # 2. S-Bench a.json: baseline A[3,5,true] vs unsplit NP A[3,5,false] vs split A_s1[2,3,false]->A_s2[1,2,false]
    s_a_path = REPO_ROOT / "test" / "fixtures" / "s-bench" / "a.json"
    s_a_base = json.loads(s_a_path.read_text(encoding="utf-8"))

    s_a_np = copy.deepcopy(s_a_base)
    s_a_np["graph"]["name"] = "s_a_unsplit_np"
    for n in s_a_np["nodes"]:
        if n["id"] == "A":
            set_segment_preemptible(n, 0, False)

    s_a_split = copy.deepcopy(s_a_base)
    s_a_split["graph"]["name"] = "s_a_added_split_boundary"
    new_nodes = []
    for n in s_a_split["nodes"]:
        if n["id"] == "A":
            new_nodes.append({"id": "A_seg1", "type": "task", "priority": n["priority"], "core": n["core"], "time": [[2, 3, False]], "locks": []})
            new_nodes.append({"id": "A_seg2", "type": "task", "priority": n["priority"], "core": n["core"], "time": [[1, 2, False]], "locks": []})
        else:
            new_nodes.append(n)
    s_a_split["nodes"] = new_nodes
    s_a_split["configuration"]["periodic"] = [
        {"task": "A_seg1", "period": p["period"]} if p["task"] == "A" else p
        for p in s_a_split["configuration"]["periodic"]
    ]
    new_edges = []
    for e in s_a_split["edges"]:
        if e["source"] == "A":
            new_edges.append({"source": "A_seg2", "target": e["target"], "label": e["label"]})
        elif e["target"] == "A":
            new_edges.append({"source": e["source"], "target": "A_seg1", "label": e["label"]})
        else:
            new_edges.append(e)
    new_edges.append({"source": "A_seg1", "target": "A_seg2", "label": "0"})
    s_a_split["edges"] = new_edges
    s_a_split["configuration"]["chains"] = [{"id": "A_chain", "tasks": ["A_seg1", "A_seg2"]}]

    cases: List[Tuple[str, str, Dict[str, Any], str]] = []
    minimal_dir = SCRIPT_DIR / "cases" / "minimal"
    for cid, variant, fname, tfocus in [
        ("minimal_LH", "preemptible_unsplit", "01_preemptible_LH.json", "H"),
        ("minimal_LH", "np_unsplit", "02_nonpreemptible_LH.json", "H"),
        ("minimal_LH", "np_split_added_boundary", "04_split_boundary_LH.json", "H"),
    ]:
        cases.append((cid, variant, json.loads((minimal_dir / fname).read_text(encoding="utf-8")), tfocus))

    cases.append(("s_bench_a", "preemptible_unsplit", s_a_base, "B"))
    cases.append(("s_bench_a", "np_unsplit", s_a_np, "B"))
    cases.append(("s_bench_a", "np_split_added_boundary", s_a_split, "B"))

    rows: List[Dict[str, Any]] = []
    for pair_group, variant_label, tdg, focus_task in cases:
        vpath = split_dir / f"{pair_group}_{variant_label}.json"
        vpath.write_text(json.dumps(tdg, indent=2) + "\n", encoding="utf-8")
        res = run_ptpn_timed(ptpn_bin, vpath, ["--max-states", "200000"], repeats=repeats, timeout_sec=timeout_sec)
        ok = bool(res["ok"])
        metrics = res.get("metrics") or {}
        tmap = task_map(metrics) if ok else {}
        ft = tmap.get(focus_task, {})
        rows.append(
            {
                "pair_group": pair_group,
                "variant": variant_label,
                "focus_high_task": focus_task,
                "focus_wcrt": format_time_field(ft.get("wcrt")) if ok else "",
                "focus_bcrt": format_time_field(ft.get("bcrt")) if ok else "",
                "focus_initial_wait": format_time_field(ft.get("worst_initial_wait")) if ok else "",
                "focus_blocking": format_time_field(ft.get("worst_blocking")) if ok else "",
                "scg_states": metrics.get("states", "") if ok else "",
                "scg_edges": metrics.get("transitions", "") if ok else "",
                "peak_clock_dim": metrics.get("peak_clock_dim", "") if ok else "",
                "wall_ms_median": res.get("wall_ms_median", "") if ok else "",
                "model_sha256": sha256_file(vpath),
            }
        )

    if rows:
        with (results_dir / "exp1_split_boundary_pairs.csv").open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            writer.writeheader()
            writer.writerows(rows)
    return rows


# ---------------------------------------------------------------------------
# Report Generation
# ---------------------------------------------------------------------------


def write_report(
    results_dir: Path,
    minimal_rows: List[Dict[str, Any]],
    sys_rows: List[Dict[str, Any]],
    task_rows: List[Dict[str, Any]],
    split_rows: List[Dict[str, Any]],
    edit_rows: List[Dict[str, Any]],
    meta: Dict[str, Any],
) -> None:
    lines: List[str] = [
        "# Experiment 1 Report: Mixed Preemption Semantics, Blocking, and Model Edit Effort",
        "",
        f"- **Git Commit**: `{meta['git_commit']}`",
        f"- **Time Unit**: {meta['time_unit']}",
        f"- **Verifyta Status**: `{meta['verifyta']['exit_status']}` (static C-TPN constructions only)",
        f"- **Rounding Rule**: `floor` on eligible same-core positive-duration preemptible segments",
        "",
        "## 1. Minimal Acceptance Verification",
        "",
        "| Case | Entity | BCRT | WCRT | Initial Wait | Interference | Blocking | SCG States | Edges |",
        "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for r in minimal_rows:
        lines.append(
            f"| `{r['case_id']}` | `{r['entity_id']}` ({r['entity_kind']}) | {r['bcrt']} | {r['wcrt']} | "
            f"{r['worst_initial_wait']} | {r['worst_interference']} | {r['worst_blocking']} | "
            f"{r['scg_states']} | {r['scg_edges']} |"
        )

    lines.extend(
        [
            "",
            "## 2. Added Segment-Boundary Pairs (Separate from Existing-Boundary Edits)",
            "",
            "| Pair Group | Variant | Focus Task | BCRT | WCRT | Initial Wait | Blocking | States | Edges |",
            "| :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
    )
    for r in split_rows:
        lines.append(
            f"| `{r['pair_group']}` | `{r['variant']}` | `{r['focus_high_task']}` | {r['focus_bcrt']} | "
            f"{r['focus_wcrt']} | {r['focus_initial_wait']} | {r['focus_blocking']} | "
            f"{r['scg_states']} | {r['scg_edges']} |"
        )

    lines.extend(
        [
            "",
            "## 3. Paired Preemption Sweep Summary (S-Bench & L-Bench)",
            "",
            "| Group | Variant | Protected / Eligible | Core Task Counts | States | Edges | Peak Dim | Mem (KB) | Wall (ms) | Exact |",
            "| :--- | :--- | ---: | :--- | ---: | ---: | ---: | ---: | ---: | :--- |",
        ]
    )
    for r in sys_rows:
        if r["selection_mode"] in ("baseline", "shortest"):
            lines.append(
                f"| `{r['bench_group']}` | `{r['variant_id']}` | {r['protected_segs']} / {r['eligible_segs']} | "
                f"`{r['core_task_counts']}` | {r['scg_states']} | {r['scg_edges']} | {r['peak_clock_dim']} | "
                f"{r['peak_memory_kb']} | {r['wall_ms_median']} | {r['exact']} |"
            )

    base_task_map = {
        (t["base_case"], t["task_id"]): t for t in task_rows if int(t["ratio_pct"]) == 0
    }
    shift_rows = [
        t
        for t in task_rows
        if int(t["ratio_pct"]) != 0
        and (t["base_case"], t["task_id"]) in base_task_map
        and (
            t["wcrt"] != base_task_map[(t["base_case"], t["task_id"])]["wcrt"]
            or t["worst_blocking"] != base_task_map[(t["base_case"], t["task_id"])]["worst_blocking"]
        )
    ]
    lines.extend(
        [
            "",
            "### 3b. Observed Task-Level WCRT & Blocking Shifts Across Paired Variants",
            "",
            "| Variant | Task | Base WCRT -> Var WCRT | Base Blocking -> Var Blocking | Var Initial Wait |",
            "| :--- | :--- | :--- | :--- | ---: |",
        ]
    )
    for t in shift_rows:
        b = base_task_map[(t["base_case"], t["task_id"])]
        lines.append(
            f"| `{t['variant_id']}` | `{t['task_id']}` | {b['wcrt']} -> {t['wcrt']} | "
            f"{b['worst_blocking']} -> {t['worst_blocking']} | {t['worst_initial_wait']} |"
        )

    lines.extend(
        [
            "",
            "## 4. Formal Edit-Effort Comparison (`N in {4, 8, 16}`, Trajectory-Verified)",
            "",
            "| N | Base Pair Wires | Band | k | Formalism | Manual Edits | Expanded Refs | Other Tasks | Total Pair Wires |",
            "| ---: | ---: | :--- | ---: | :--- | ---: | ---: | ---: | ---: |",
        ]
    )
    for r in edit_rows:
        if r["band"] in ("low_k1", "mid_k1", "high_k1", "mid_multi_half"):
            lines.append(
                f"| {r['N_tasks']} | {r['base_priority_pairs']} | `{r['band']}` | {r['k_toggled']} | "
                f"{r['formalism']} | {r['manual_edits']} | {r['expanded_refs']} | "
                f"{r['other_tasks_touched']} | {r['total_priority_pair_wires']} |"
            )

    lines.append("")
    (results_dir / "REPORT.md").write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run Experiment 1 Mixed Preemption Suite")
    parser.add_argument("--ptpn", default=None, help="Path to ptpn CLI binary")
    parser.add_argument("--repeats", type=int, default=5, help="Timing repeats per case after warmup")
    parser.add_argument("--timeout", type=float, default=30.0, help="Subprocess timeout in seconds")
    args = parser.parse_args()

    ptpn_bin = discover_ptpn_bin(args.ptpn)
    results_dir = SCRIPT_DIR / "results"
    results_dir.mkdir(parents=True, exist_ok=True)
    minimal_dir = SCRIPT_DIR / "cases" / "minimal"
    sweep_dir = SCRIPT_DIR / "cases" / "sweep"
    split_dir = SCRIPT_DIR / "cases" / "split_boundary"

    print(f"[EXP1] Using ptpn binary: {rel_posix(ptpn_bin)}")
    _traces, minimal_rows = run_minimal_suite(ptpn_bin, minimal_dir, results_dir, args.repeats, args.timeout)
    print(f"[EXP1] Minimal acceptance checks passed ({len(minimal_rows)} rows)")

    sys_rows, task_rows, sweep_manifest = run_paired_sweep(
        ptpn_bin, sweep_dir, results_dir, args.repeats, args.timeout
    )
    print(f"[EXP1] Paired sweep completed ({len(sys_rows)} system variants)")

    split_rows = run_split_boundary_pairs(ptpn_bin, split_dir, results_dir, args.repeats, args.timeout)
    print(f"[EXP1] Split-boundary pairs completed ({len(split_rows)} variants)")

    edit_rows = run_edit_effort_study(results_dir)
    print(f"[EXP1] Edit-effort comparison completed ({len(edit_rows)} rows)")

    meta = {
        "experiment": "Exp1_Mixed_Preemption",
        "git_commit": git_commit_hash(),
        "platform": platform.platform(),
        "python_version": platform.python_version(),
        "ptpn_rel": rel_posix(ptpn_bin),
        "time_unit": "abstract integer time unit matching input JSON",
        "rounding_rule": "floor",
        "warmup_runs": 1,
        "measured_repeats": args.repeats,
        "adaptive_repeat_threshold_ms": 1000.0,
        "timeout_sec": args.timeout,
        "verifyta": detect_verifyta(),
        "sweep_manifest": sweep_manifest,
    }
    (results_dir / "exp1_run_metadata.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    write_report(results_dir, minimal_rows, sys_rows, task_rows, split_rows, edit_rows, meta)
    print(f"[EXP1] All outputs written to {rel_posix(results_dir)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
