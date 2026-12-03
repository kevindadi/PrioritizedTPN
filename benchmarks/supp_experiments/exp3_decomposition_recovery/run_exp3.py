#!/usr/bin/env python3
"""
Experiment 3 Runner: Costless Witness Decomposition (R = Q + C + S) and
Fixed Recovery-Cost (delta) Rescheduling & Sensitivity Evaluation.

Reproducible entry point from repository root:
    python benchmarks/supp_experiments/exp3_decomposition_recovery/run_exp3.py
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


def scale_tdg_model(tdg: Dict[str, Any], factor: int) -> Dict[str, Any]:
    out = copy.deepcopy(tdg)
    cfg = out.get("configuration", {})
    for p in cfg.get("periodic", []):
        p["period"] = int(p["period"]) * factor
        if "offset" in p:
            p["offset"] = int(p["offset"]) * factor
        if "jitter" in p:
            p["jitter"] = int(p["jitter"]) * factor
    for s in cfg.get("sporadic", []):
        s["period"] = int(s["period"]) * factor
        if "offset" in s:
            s["offset"] = int(s["offset"]) * factor
    for ch in cfg.get("chains", []):
        if ch.get("deadline", 0) > 0:
            ch["deadline"] = int(ch["deadline"]) * factor
    for n in out.get("nodes", []):
        if n.get("type", "task") == "task":
            if n.get("deadline", 0) > 0:
                n["deadline"] = int(n["deadline"]) * factor
            new_time = []
            for seg in n.get("time", []):
                if isinstance(seg, list):
                    scaled = [int(seg[0]) * factor, int(seg[1]) * factor]
                    if len(seg) >= 3:
                        scaled.append(seg[2])
                    new_time.append(scaled)
                elif isinstance(seg, dict):
                    s2 = copy.deepcopy(seg)
                    s2["min"] = int(s2["min"]) * factor
                    s2["max"] = int(s2["max"]) * factor
                    new_time.append(s2)
            n["time"] = new_time
    for e in out.get("edges", []):
        lbl = str(e.get("label", "")).strip()
        if lbl:
            if "," in lbl:
                parts = [p.strip() for p in lbl.split(",")]
                e["label"] = ",".join(str(int(p) * factor) for p in parts)
            else:
                e["label"] = str(int(lbl) * factor)
    return out


# ---------------------------------------------------------------------------
# Independent Reference Enumerator & Conservative Fixed-Point Upper Bound
# ---------------------------------------------------------------------------


def simulate_single_core_fixed_recovery(
    jobs: List[Tuple[str, float, float, int]], target_id: str, delta: float
) -> float:
    """
    Independent discrete-event reference simulator for a single-core fixed-priority
    workload with preemptible recovery cost `delta`.
    `jobs` entries: (task_id, release_time, service_time, priority).
    Returns worst-case completion minus release for `target_id`.
    """
    remaining = {tid: svc for tid, _, svc, _ in jobs}
    release_of = {tid: rel for tid, rel, _, _ in jobs}
    prio_of = {tid: pr for tid, _, _, pr in jobs}
    preempted_needs_rec = {tid: False for tid, _, _, _ in jobs}
    rec_remaining = {tid: 0.0 for tid, _, _, _ in jobs}
    seen_pos = {tid: False for tid, _, _, _ in jobs}
    finished = {tid: False for tid, _, _, _ in jobs}

    t = 0.0
    active_prev: Optional[str] = None
    active_was_rec: bool = False
    while not finished[target_id]:
        ready = [tid for tid in remaining if not finished[tid] and release_of[tid] <= t + 1e-9]
        winner = max(ready, key=lambda x: (prio_of[x], x)) if ready else None

        # Preemption event if previous active task (which got positive time) is replaced before completion
        if active_prev is not None and not finished[active_prev] and winner != active_prev:
            if active_was_rec:
                # Recovery itself was preempted; rec_remaining already holds leftover rec
                pass
            elif seen_pos[active_prev]:
                if not preempted_needs_rec[active_prev]:
                    preempted_needs_rec[active_prev] = True
                    rec_remaining[active_prev] = delta

        running_rec = False
        if winner is not None and preempted_needs_rec[winner]:
            if rec_remaining[winner] > 1e-9:
                running_rec = True
            else:
                preempted_needs_rec[winner] = False

        future_rels = [release_of[tid] for tid in remaining if release_of[tid] > t + 1e-9]
        dt_rel = min(future_rels) - t if future_rels else float("inf")
        if winner is None:
            dt = dt_rel
        elif running_rec:
            dt = min(dt_rel, rec_remaining[winner])
        else:
            dt = min(dt_rel, remaining[winner])

        if winner is not None and dt > 0:
            if running_rec:
                rec_remaining[winner] -= dt
                if rec_remaining[winner] <= 1e-9:
                    rec_remaining[winner] = 0.0
                    preempted_needs_rec[winner] = False
            else:
                seen_pos[winner] = True
                remaining[winner] -= dt
                if remaining[winner] <= 1e-9:
                    remaining[winner] = 0.0
                    finished[winner] = True
        active_prev = winner
        active_was_rec = running_rec
        t += dt

    return t - release_of[target_id]


def conservative_rta_fixed_recovery(
    target_wcet: float, higher_jobs: List[Tuple[float, float, float]], delta: float
) -> float:
    """
    Conservative fixed-point response-time upper bound under preemptible recovery cost `delta`:
        R^{(k+1)} = C_i + sum_j count_arrivals_j(R^{(k)}) * (C_j + delta)
    `higher_jobs`: list of (offset, period, wcet_j), where period <= 0 denotes one-shot.
    Iterates until R^{(k+1)} == R^{(k)} (stabilized response window).
    """
    r = target_wcet
    for _ in range(100):
        nxt = target_wcet
        for offset, period, wcet_j in higher_jobs:
            if r <= offset + 1e-9:
                arrivals = 0
            elif period <= 0:
                arrivals = 1
            else:
                arrivals = int(math.ceil((r - offset) / period))
            nxt += arrivals * (wcet_j + delta)
        if abs(nxt - r) <= 1e-9:
            return nxt
        if nxt > 1e6:
            return float("inf")
        r = nxt
    return r


# ---------------------------------------------------------------------------
# Part A: Costless Witness Decomposition
# ---------------------------------------------------------------------------


def build_costless_cases(minimal_dir: Path) -> List[Tuple[str, Path, str]]:
    minimal_dir.mkdir(parents=True, exist_ok=True)
    specs = {
        "traj_a_initial_wait": (
            {
                "graph": {"name": "Exp3_TrajA_InitialWaitOnly"},
                "configuration": {
                    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
                    "start": ["H", "L"], "end": ["H", "L"],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
                ],
                "edges": [],
            },
            "L",
        ),
        "traj_b_zero_progress_merge": (
            {
                "graph": {"name": "Exp3_TrajB_ZeroProgressMerge"},
                "configuration": {
                    "num_cpus": 2, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
                    "start": ["L"], "end": ["L", "H2"],
                    "periodic": [{"task": "L", "period": 20, "offset": 0}, {"task": "H1", "period": 20, "offset": 1}],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
                    {"id": "Z", "type": "task", "priority": 2, "core": 1, "time": [[0, 0, True]], "locks": []},
                    {"id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
                ],
                "edges": [{"source": "H1", "target": "Z", "label": "0"}, {"source": "Z", "target": "H2", "label": "0"}],
            },
            "L",
        ),
        "traj_c_back_to_back_high": (
            {
                "graph": {"name": "Exp3_TrajC_BackToBackHighJobs"},
                "configuration": {
                    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
                    "start": ["L"], "end": ["L", "H1", "H2"],
                    "periodic": [
                        {"task": "L", "period": 20, "offset": 0},
                        {"task": "H1", "period": 20, "offset": 1},
                        {"task": "H2", "period": 20, "offset": 2},
                    ],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H1", "type": "task", "priority": 3, "core": 0, "time": [[1, 1, True]], "locks": []},
                    {"id": "H2", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
                ],
                "edges": [],
            },
            "L",
        ),
        "traj_d_true_resumption_then_preempt": (
            {
                "graph": {"name": "Exp3_TrajD_TwoSeparatePreemptions"},
                "configuration": {
                    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
                    "start": ["L"], "end": ["L", "H1", "H2"],
                    "periodic": [
                        {"task": "L", "period": 20, "offset": 0},
                        {"task": "H1", "period": 20, "offset": 1},
                        {"task": "H2", "period": 20, "offset": 4},
                    ],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[1, 1, True]], "locks": []},
                    {"id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[1, 1, True]], "locks": []},
                ],
                "edges": [],
            },
            "L",
        ),
        "starvation_uncompleted": (
            {
                "graph": {"name": "Exp3_Uncompleted"},
                "configuration": {
                    "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
                    "start": ["L"], "end": ["L", "H"],
                    "periodic": [{"task": "L", "period": 20, "offset": 0}, {"task": "H", "period": 4, "offset": 1}],
                },
                "nodes": [
                    {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[4, 4, True]], "locks": []},
                    {"id": "H", "type": "task", "priority": 2, "core": 0, "time": [[4, 4, True]], "locks": []},
                ],
                "edges": [],
            },
            "L",
        ),
    }
    cases: List[Tuple[str, Path, str]] = [
        ("hw_abf", REPO_ROOT / "test" / "fixtures" / "motivating-examples" / "hw.json", "F"),
    ]
    for cid, (payload, focus) in specs.items():
        p = minimal_dir / f"{cid}.json"
        p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        cases.append((cid, p, focus))
    for sb in ("a", "b", "c", "d", "e", "f"):
        cases.append((f"sbench_{sb}", REPO_ROOT / "test" / "fixtures" / "s-bench" / f"{sb}.json", "ALL"))
    return cases


def run_costless_suite(
    ptpn_bin: Path, minimal_dir: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> Tuple[List[Dict[str, Any]], List[Dict[str, Any]]]:
    cases = build_costless_cases(minimal_dir)
    rows: List[Dict[str, Any]] = []
    traces: List[Dict[str, Any]] = []

    for cid, path, focus in cases:
        res = run_ptpn_timed(ptpn_bin, path, ["--max-states", "200000"], repeats=repeats, timeout_sec=timeout_sec)
        assert res["ok"], f"Costless case {cid} failed: {res.get('stderr')}"
        m = res["metrics"]
        for t in m["tasks"]:
            if focus != "ALL" and t["name"] != focus:
                continue
            dec = t.get("wcrt_decomposition", {})
            assert dec.get("available", False), f"{cid}/{t['name']} missing wcrt_decomposition"
            if dec["completed"]:
                assert dec["identity_residual"] < 1e-6, f"{cid}/{t['name']} residual {dec['identity_residual']}"
            if cid == "hw_abf" and t["name"] == "F":
                assert abs(dec["initial_queue"] - 6.0) < 1e-6
                assert abs(dec["service_time"] - 10.0) < 1e-6
                assert abs(dec["interruption_time"] - 3.0) < 1e-6
                assert abs(dec["total_response"] - 19.0) < 1e-6
                assert abs(dec["first_dispatch_to_completion"] - 13.0) < 1e-6
                assert dec["true_resumptions"] == 1
            elif cid == "traj_a_initial_wait":
                assert dec["initial_queue"] == 2 and dec["service_time"] == 4 and dec["interruption_time"] == 0 and dec["true_resumptions"] == 0
            elif cid in ("traj_b_zero_progress_merge", "traj_c_back_to_back_high"):
                assert dec["interruption_time"] == 2 and dec["true_resumptions"] == 1
            elif cid == "traj_d_true_resumption_then_preempt":
                assert dec["interruption_time"] == 2 and dec["true_resumptions"] == 2
            elif cid == "starvation_uncompleted":
                assert dec["completed"] is False

            R = dec["total_response"]
            rows.append(
                {
                    "case_id": cid,
                    "task_id": t["name"],
                    "completed": dec["completed"],
                    "R_total": R if dec["completed"] else "inf",
                    "Q_initial_queue": dec["initial_queue"] if dec["completed"] else "",
                    "C_service": dec["service_time"] if dec["completed"] else "",
                    "S_interruption": dec["interruption_time"] if dec["completed"] else "",
                    "extra_wait": round(
                        dec["spin_wait"] + dec["lock_wait"] + dec["inter_segment_wait"] + dec["other_wait"], 6
                    ) if dec["completed"] else "",
                    "q_pct": round(100.0 * dec["initial_queue"] / R, 2) if (dec["completed"] and R > 0) else "",
                    "c_pct": round(100.0 * dec["service_time"] / R, 2) if (dec["completed"] and R > 0) else "",
                    "s_pct": round(100.0 * dec["interruption_time"] / R, 2) if (dec["completed"] and R > 0) else "",
                    "first_dispatch_time": dec["first_dispatch_time"] if dec["completed"] else "",
                    "first_dispatch_to_completion": dec["first_dispatch_to_completion"] if dec["completed"] else "",
                    "true_resumptions": dec["true_resumptions"] if dec["completed"] else "",
                    "preemption_episodes": dec["preemption_episodes"] if dec["completed"] else "",
                    "identity_residual": dec["identity_residual"] if dec["completed"] else "",
                }
            )
            traces.append(
                {
                    "case_id": cid,
                    "task_id": t["name"],
                    "input_rel": rel_posix(path),
                    "model_sha256": sha256_file(path),
                    "decomposition": dec,
                }
            )

    (results_dir / "exp3_costless_traces.json").write_text(json.dumps(traces, indent=2), encoding="utf-8")
    if rows:
        with (results_dir / "exp3_costless_decomposition.csv").open("w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            w.writeheader()
            w.writerows(rows)
    return rows, traces


# ---------------------------------------------------------------------------
# Part B: Recovery Cost Sensitivity & Rescheduling Comparison
# ---------------------------------------------------------------------------


def build_scaled_recovery_models(scaled_dir: Path) -> List[Tuple[str, Path, List[str]]]:
    scaled_dir.mkdir(parents=True, exist_ok=True)
    # 1. Boundary test: L@0 needs 4, H1@1 needs 1, H2@5.5 needs 1 (scaled x2 -> 8, H1@2 [2,2], H2@11 [2,2])
    boundary_orig = {
        "graph": {"name": "Exp3_Boundary_ScaledX2"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "shared_locks": [], "policy": "fixed",
            "start": ["L"], "end": ["L", "H1", "H2"],
            "periodic": [
                {"task": "L", "period": 100, "offset": 0},
                {"task": "H1", "period": 100, "offset": 2},
                {"task": "H2", "period": 100, "offset": 11},
            ],
        },
        "nodes": [
            {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[8, 8, True]], "locks": []},
            {"id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
            {"id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[2, 2, True]], "locks": []},
        ],
        "edges": [],
    }
    bpath = scaled_dir / "boundary_test_x2.json"
    bpath.write_text(json.dumps(boundary_orig, indent=2) + "\n", encoding="utf-8")

    # 2. ABF hw.json scaled x2
    hw_tdg = json.loads((REPO_ROOT / "test" / "fixtures" / "motivating-examples" / "hw.json").read_text(encoding="utf-8"))
    hw_x2_path = scaled_dir / "hw_abf_x2.json"
    hw_x2_path.write_text(json.dumps(scale_tdg_model(hw_tdg, 2), indent=2) + "\n", encoding="utf-8")

    models: List[Tuple[str, Path, List[str]]] = [
        ("boundary_test", bpath, ["L"]),
        ("hw_abf", hw_x2_path, ["F"]),
    ]

    # 3. S-Bench a..f scaled x2
    for sb in ("a", "b", "c", "d", "e", "f"):
        sb_tdg = json.loads((REPO_ROOT / "test" / "fixtures" / "s-bench" / f"{sb}.json").read_text(encoding="utf-8"))
        sb_x2_path = scaled_dir / f"sbench_{sb}_x2.json"
        sb_x2_path.write_text(json.dumps(scale_tdg_model(sb_tdg, 2), indent=2) + "\n", encoding="utf-8")
        models.append((f"sbench_{sb}", sb_x2_path, ["A", "B", "C", "D", "E", "F"]))

    return models


def run_recovery_sensitivity(
    ptpn_bin: Path, scaled_dir: Path, results_dir: Path, repeats: int, timeout_sec: float
) -> List[Dict[str, Any]]:
    models = build_scaled_recovery_models(scaled_dir)
    # Fixed recovery cost levels delta in original time units: {0.0, 0.5, 1.0}
    # Since all benchmark models are integer-scaled by factor 2, delta_scaled in {0, 1, 2}.
    delta_levels = [(0.0, 0), (0.5, 1), (1.0, 2)]

    # Independent discrete-event reference values (unscaled) for small exact models:
    indep_ref: Dict[Tuple[str, str, float], float] = {}
    for d_orig, _d_sc in delta_levels:
        indep_ref[("boundary_test", "L", d_orig)] = simulate_single_core_fixed_recovery(
            [("L", 0.0, 4.0, 1), ("H1", 1.0, 1.0, 2), ("H2", 5.5, 1.0, 3)], "L", d_orig
        )
        # Note hw.json ABF: at A=4, B=3, A->B delay=1 -> A@[0,4], comm@5 -> B@[5,8]; A_next@20
        indep_ref[("hw_abf", "F", d_orig)] = simulate_single_core_fixed_recovery(
            [("F", 0.0, 10.0, 96), ("A", 0.0, 6.0, 97), ("B", 7.0, 3.0, 98), ("A2", 20.0, 6.0, 97)], "F", d_orig
        )

    # Conservative fixed-point analytic upper bounds (original units):
    rta_ub: Dict[Tuple[str, str, float], float] = {}
    for d_orig, _d_sc in delta_levels:
        rta_ub[("boundary_test", "L", d_orig)] = conservative_rta_fixed_recovery(
            4.0, [(1.0, 50.0, 1.0), (5.5, 50.0, 1.0)], d_orig
        )
        rta_ub[("hw_abf", "F", d_orig)] = conservative_rta_fixed_recovery(
            10.0, [(0.0, 20.0, 6.0), (5.0, 20.0, 3.0)], d_orig
        )

    rows: List[Dict[str, Any]] = []
    zero_cache: Dict[Tuple[str, str], Tuple[float, int]] = {}

    for model_id, path, track_tasks in models:
        mhash = sha256_file(path)
        for d_orig, d_sc in delta_levels:
            res = run_ptpn_timed(
                ptpn_bin,
                path,
                ["--recovery-cost", str(d_sc), "--max-states", "200000"],
                repeats=repeats,
                timeout_sec=timeout_sec,
            )
            assert res["ok"], f"Recovery sweep failed on {model_id} delta={d_sc}: {res.get('stderr')}"
            m = res["metrics"]
            for t in m["tasks"]:
                if t["name"] not in track_tasks:
                    continue
                dec = t.get("wcrt_decomposition", {})
                assert dec.get("available", False)
                assert dec["completed"] and dec["identity_residual"] < 1e-6

                wcrt_orig = t["wcrt"] / 2.0
                q_orig = dec["initial_queue"] / 2.0
                c_orig = dec["service_time"] / 2.0
                s_orig = dec["interruption_time"] / 2.0
                rec_orig = dec["recovery_time"] / 2.0
                resump = dec["true_resumptions"]
                rec_firings = dec["recovery_firings"]

                if d_sc == 0:
                    zero_cache[(model_id, t["name"])] = (wcrt_orig, resump)
                r0, n0 = zero_cache[(model_id, t["name"])]
                post_hoc_diag = round(r0 + n0 * d_orig, 3)

                ref_val = indep_ref.get((model_id, t["name"], d_orig))
                if ref_val is not None:
                    assert abs(ref_val - wcrt_orig) < 1e-6, (
                        f"Independent ref mismatch on {model_id}/{t['name']} d={d_orig}: ref={ref_val}, ptpn={wcrt_orig}"
                    )

                rta_val = rta_ub.get((model_id, t["name"], d_orig))
                if rta_val is not None and not math.isinf(rta_val):
                    assert wcrt_orig <= rta_val + 1e-6

                rows.append(
                    {
                        "model_id": model_id,
                        "task_id": t["name"],
                        "delta_orig": d_orig,
                        "delta_scaled_x2": d_sc,
                        "wcrt_orig": wcrt_orig,
                        "wcrt_scaled_x2": t["wcrt"],
                        "zero_cost_wcrt_orig": r0,
                        "post_hoc_diagnostic_orig": post_hoc_diag,
                        "conservative_rta_ub_orig": "" if rta_val is None else ("inf" if math.isinf(rta_val) else round(rta_val, 3)),
                        "independent_ref_orig": "" if ref_val is None else round(ref_val, 3),
                        "Q_orig": q_orig,
                        "C_orig": c_orig,
                        "S_orig": s_orig,
                        "recovery_time_orig": rec_orig,
                        "true_resumptions": resump,
                        "recovery_firings": rec_firings,
                        "witness_steps": len(t.get("worst_case_path", [])),
                        "scg_states": m["states"],
                        "scg_edges": m["transitions"],
                        "exact": m["exact"],
                        "wall_ms_median": res["wall_ms_median"],
                        "model_sha256": mhash,
                    }
                )

    if rows:
        with (results_dir / "exp3_recovery_sensitivity.csv").open("w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            w.writeheader()
            w.writerows(rows)
    return rows


def write_report(
    results_dir: Path,
    costless_rows: List[Dict[str, Any]],
    rec_rows: List[Dict[str, Any]],
    meta: Dict[str, Any],
) -> None:
    lines = [
        "# Experiment 3 Report: Costless Decomposition & Recovery-Cost Sensitivity",
        "",
        f"- **Git Commit**: `{meta['git_commit']}`",
        "- **Costless Identity**: `R = Q + C + S (+ extra)` verified on every witness (`identity_residual < 1e-6`).",
        "- **Fixed Recovery Cost Model**: preemptible processor service `delta in {0.0, 0.5, 1.0}` (integer-scaled x2 via `--recovery-cost {0, 1, 2}`) charged upon every true continuous post-service resumption (`Response Time under Fixed Recovery Cost`; not hardware CRPD measurement).",
        "",
        "## 1. Costless Witness Decomposition (`R = Q + C + S`)",
        "",
        "| Case | Task | Completed | R | Q (%) | C (%) | S (%) | First Dispatch | Disp->Comp | True Resumptions | Residual |",
        "| :--- | :--- | :--- | ---: | :--- | :--- | :--- | ---: | ---: | ---: | ---: |",
    ]
    for r in costless_rows:
        if r["case_id"] in (
            "hw_abf",
            "traj_a_initial_wait",
            "traj_b_zero_progress_merge",
            "traj_c_back_to_back_high",
            "traj_d_true_resumption_then_preempt",
            "starvation_uncompleted",
        ) or (r["case_id"].startswith("sbench_") and r["task_id"] in ("C", "E", "F")):
            q_s = f"{r['Q_initial_queue']} ({r['q_pct']}%)" if r["completed"] else ""
            c_s = f"{r['C_service']} ({r['c_pct']}%)" if r["completed"] else ""
            s_s = f"{r['S_interruption']} ({r['s_pct']}%)" if r["completed"] else ""
            lines.append(
                f"| `{r['case_id']}` | `{r['task_id']}` | {r['completed']} | {r['R_total']} | {q_s} | {c_s} | {s_s} | "
                f"{r['first_dispatch_time']} | {r['first_dispatch_to_completion']} | {r['true_resumptions']} | {r['identity_residual']} |"
            )

    lines.extend(
        [
            "",
            "## 2. Response Time under Fixed Recovery Cost (`delta in {0.0, 0.5, 1.0}`, Integer-Scaled x2)",
            "",
            "| Model | Task | delta | WCRT | Zero-Cost R(0) | Post-Hoc R(0)+N0*delta | Conservative RTA UB | Indep Ref | K Firings | States | Edges |",
            "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
    )
    for r in rec_rows:
        if r["model_id"] in ("boundary_test", "hw_abf") or r["task_id"] in ("C", "E", "F"):
            lines.append(
                f"| `{r['model_id']}` | `{r['task_id']}` | {r['delta_orig']} | **{r['wcrt_orig']}** | "
                f"{r['zero_cost_wcrt_orig']} | {r['post_hoc_diagnostic_orig']} | {r['conservative_rta_ub_orig']} | "
                f"{r['independent_ref_orig']} | {r['recovery_firings']} | {r['scg_states']} | {r['scg_edges']} |"
            )

    lines.append("")
    (results_dir / "REPORT.md").write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="Run Experiment 3 Decomposition & Recovery Suite")
    parser.add_argument("--ptpn", default=None, help="Path to ptpn CLI binary")
    parser.add_argument("--repeats", type=int, default=5, help="Timing repeats after warmup")
    parser.add_argument("--timeout", type=float, default=30.0, help="Subprocess timeout in seconds")
    args = parser.parse_args()

    ptpn_bin = discover_ptpn_bin(args.ptpn)
    results_dir = SCRIPT_DIR / "results"
    results_dir.mkdir(parents=True, exist_ok=True)
    minimal_dir = SCRIPT_DIR / "cases" / "minimal"
    scaled_dir = SCRIPT_DIR / "cases" / "scaled"

    print(f"[EXP3] Using ptpn binary: {rel_posix(ptpn_bin)}")
    costless_rows, _traces = run_costless_suite(ptpn_bin, minimal_dir, results_dir, args.repeats, args.timeout)
    print(f"[EXP3] Costless decomposition verified ({len(costless_rows)} task witnesses)")

    rec_rows = run_recovery_sensitivity(ptpn_bin, scaled_dir, results_dir, args.repeats, args.timeout)
    print(f"[EXP3] Recovery sensitivity sweep completed ({len(rec_rows)} rows)")

    meta = {
        "experiment": "Exp3_Decomposition_And_Recovery",
        "git_commit": git_commit_hash(),
        "platform": platform.platform(),
        "python_version": platform.python_version(),
        "ptpn_rel": rel_posix(ptpn_bin),
        "cost_semantics": "preemptible fixed recovery service delta executed at target segment priority on target core",
        "parameter_levels_original": [0.0, 0.5, 1.0],
        "parameter_scaling_factor": 2,
        "warmup_runs": 1,
        "measured_repeats": args.repeats,
        "timeout_sec": args.timeout,
    }
    (results_dir / "exp3_run_metadata.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    write_report(results_dir, costless_rows, rec_rows, meta)
    print(f"[EXP3] All outputs written to {rel_posix(results_dir)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
