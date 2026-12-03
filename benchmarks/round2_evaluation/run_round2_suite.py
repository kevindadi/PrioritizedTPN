#!/usr/bin/env python3
"""
Reproducible Round-2 Evaluation Runner (E1-E5) for PrioritizedTPN.

Executes E1-E5 benchmark workloads in both default Exact Path-LP mode and
--no-exact-wcrt raw-DBM mode, optionally runs UPPAAL C-TPN encodings if
verifyta is installed, and generates structured JSON, CSV, and Markdown outputs.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import statistics
import subprocess
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


@dataclass(frozen=True)
class BenchmarkCase:
    experiment: str
    case_id: str
    rel_path: str
    description: str
    policy_label: str
    include_in_ablation: bool = True


CASES: List[BenchmarkCase] = [
    # E1: Motivating & stopwatch counterexamples (cross-tool comparison baseline)
    BenchmarkCase("E1", "hw", "test/fixtures/motivating-examples/hw.json",
                  "Motivating example F, A, B with A->B delay [1,1]", "fixed"),
    BenchmarkCase("E1", "hw_zero_comm", "benchmarks/hw_comparison/cases/hw_zero_comm.json",
                  "Baseline with zero A->B delay (0 preemptions)", "fixed"),
    BenchmarkCase("E1", "hw_comm2", "benchmarks/hw_comparison/cases/hw_comm2.json",
                  "Communication gap delay [2,2] yielding BCRT(F)=6", "fixed"),
    BenchmarkCase("E1", "hw_multi_preempt", "benchmarks/hw_comparison/cases/hw_multi_preempt.json",
                  "Long F=[12,14] crossing period t=20 (3 preemptions)", "fixed"),
    BenchmarkCase("E1", "hw_prio_swap", "benchmarks/hw_comparison/cases/hw_prio_swap.json",
                  "Priority inversion check prio(F)=97 > prio(A)=96", "fixed"),
    BenchmarkCase("E1", "hw_jitter_cancel", "benchmarks/hw_comparison/cases/hw_jitter_cancel.json",
                  "Non-DBM jitter cancellation L=[11,11] vs DBM [6,19]", "fixed"),

    # E2: Multicore spinlock busy-occupancy vs blocking mutex
    BenchmarkCase("E2", "e2_spin_lock", "benchmarks/round2_evaluation/cases/e2_spin_lock.json",
                  "2-core contention with kind='spin' lock s1", "fixed"),
    BenchmarkCase("E2", "e2_mutex_lock", "benchmarks/round2_evaluation/cases/e2_mutex_lock.json",
                  "2-core contention with kind='mutex' lock s1", "fixed"),

    # E3: Priority inversion & crossed lock deadlock (Fixed vs PIP vs PCP)
    BenchmarkCase("E3", "e3_prio_inv_fixed", "benchmarks/round2_evaluation/cases/e3_prio_inv_fixed.json",
                  "H/M/L priority inversion under Fixed priority", "fixed"),
    BenchmarkCase("E3", "e3_prio_inv_pip", "benchmarks/round2_evaluation/cases/e3_prio_inv_pip.json",
                  "H/M/L priority inversion under PIP", "pip"),
    BenchmarkCase("E3", "e3_prio_inv_pcp", "benchmarks/round2_evaluation/cases/e3_prio_inv_pcp.json",
                  "H/M/L priority inversion under Original PCP", "pcp"),
    BenchmarkCase("E3", "e3_crossed_fixed", "benchmarks/round2_evaluation/cases/e3_crossed_fixed.json",
                  "Crossed nested locks (m1,m2 vs m2,m1) under Fixed", "fixed"),
    BenchmarkCase("E3", "e3_crossed_pip", "benchmarks/round2_evaluation/cases/e3_crossed_pip.json",
                  "Crossed nested locks (m1,m2 vs m2,m1) under PIP", "pip"),
    BenchmarkCase("E3", "e3_crossed_pcp", "benchmarks/round2_evaluation/cases/e3_crossed_pcp.json",
                  "Crossed nested locks (m1,m2 vs m2,m1) under Original PCP", "pcp"),

    # E4: Same-workload FP (RM) vs EDF vs FIFO + Multicore EDF DAG with AND-join
    BenchmarkCase("E4", "e4_workload_fixed", "benchmarks/round2_evaluation/cases/e4_workload_fixed.json",
                  "Same U=0.71 workload (offset+jitter) under Fixed (RM)", "fixed"),
    BenchmarkCase("E4", "e4_workload_edf", "benchmarks/round2_evaluation/cases/e4_workload_edf.json",
                  "Same U=0.71 workload (offset+jitter) under EDF", "edf"),
    BenchmarkCase("E4", "e4_workload_fifo", "benchmarks/round2_evaluation/cases/e4_workload_fifo.json",
                  "Same U=0.71 workload (offset+jitter) under non-preemptive FIFO", "fifo"),
    BenchmarkCase("E4", "e4_edf_dag_and_join", "benchmarks/round2_evaluation/cases/e4_edf_dag_and_join.json",
                  "2-core lock-free EDF DAG with Fork + AND-Join", "edf"),

    # E5: Exactness, starvation certification, separated bounds, and S/L-bench ablation
    BenchmarkCase("E5", "e5_starvation_positive", "benchmarks/round2_evaluation/cases/e5_starvation_positive.json",
                  "Periodic starvation certified by fixed-point LP + 3-unroll replay", "fixed"),
    BenchmarkCase("E5", "e5_separated_lb_vs_starvation",
                  "benchmarks/round2_evaluation/cases/e5_separated_lb_vs_starvation.json",
                  "Mixed branch separating completed_wcrt_lb from starvation certificate", "fixed"),
    BenchmarkCase("E5", "s_bench_a", "test/fixtures/s-bench/a.json", "S-Bench model a", "fixed"),
    BenchmarkCase("E5", "s_bench_b", "test/fixtures/s-bench/b.json", "S-Bench model b", "fixed"),
    BenchmarkCase("E5", "s_bench_c", "test/fixtures/s-bench/c.json", "S-Bench model c", "fixed"),
    BenchmarkCase("E5", "s_bench_d", "test/fixtures/s-bench/d.json", "S-Bench model d", "fixed"),
    BenchmarkCase("E5", "s_bench_e", "test/fixtures/s-bench/e.json", "S-Bench model e", "fixed"),
    BenchmarkCase("E5", "s_bench_f", "test/fixtures/s-bench/f.json", "S-Bench model f", "fixed"),
    BenchmarkCase("E5", "l_bench_10t_2c", "test/fixtures/l-bench/pipeline-10t-2c.json",
                  "L-Bench 10-task 2-core DAG pipeline", "fixed"),
    BenchmarkCase("E5", "l_bench_20t_4c", "test/fixtures/l-bench/pipeline-20t-4c.json",
                  "L-Bench 20-task 4-core DAG pipeline", "fixed"),
    BenchmarkCase("E5", "l_bench_30t_6c", "test/fixtures/l-bench/pipeline-30t-6c.json",
                  "L-Bench 30-task 6-core DAG pipeline", "fixed"),
]


HISTORICAL_HW_6TOOL_REF: Dict[str, Dict[str, str]] = {
    "hw_zero_comm": {
        "UPPAAL 5.0.0": "F:[8,19] (MAY, 6/7)",
        "Oris / Sirio 2.0.5": "F:[8,19] (exact, 7/7)",
        "Romeo 3.10.13 CLI": "F:[8,19] (7/7)",
        "PToPNer": "WCRT(F)=19 (WCET-only, 14/13)",
        "TINA 4.0.0 (-W/-S)": "-W:7/7 (no pr) / -S:7/7",
    },
    "hw": {
        "UPPAAL 5.0.0": "F:[8,19] (MAY, 8/9)",
        "Oris / Sirio 2.0.5": "Spurious F:[9,20] (Reset, 9/10)",
        "Romeo 3.10.13 CLI": "Wrong BCRT=9, AF[0,20]=F (Reset)",
        "PToPNer": "WCRT(F)=19 (WCET-only, 17/16)",
        "TINA 4.0.0 (-W/-S)": "-W:9/9 (no pr) / -S:9/9",
    },
    "hw_comm2": {
        "UPPAAL 5.0.0": "F:[6,19] (MAY)",
        "Oris / Sirio 2.0.5": "Spurious [10,20] (Reset)",
        "Romeo 3.10.13 CLI": "AF[0,21]=F (Reset)",
        "PToPNer": "WCRT=19 (misses BCRT=6)",
        "TINA 4.0.0 (-W/-S)": "-W:10/11 (no pr) / -S:10/11",
    },
    "hw_multi_preempt": {
        "UPPAAL 5.0.0": "F:[18,32] (MAY)",
        "Oris / Sirio 2.0.5": "False starvation (Reset)",
        "Romeo 3.10.13 CLI": "False starvation AF[0,100]=F (Reset)",
        "PToPNer": "WCRT(F)=32 (WCET-only, 26/25)",
        "TINA 4.0.0 (-W/-S)": "-W:9/9 / -S:9/9",
    },
    "hw_prio_swap": {
        "UPPAAL 5.0.0": "F:[2,10], A:[4,16] (MAY)",
        "Oris / Sirio 2.0.5": "F:[2,10], A:[4,6]/[6,16]",
        "Romeo 3.10.13 CLI": "AF[0,10](F)=T, AF[0,16](A)=T",
        "PToPNer": "WCRT(A)=16, F=10",
        "TINA 4.0.0 (-W/-S)": "-W:9/11 (wrong prio) / -S:5/5",
    },
    "hw_jitter_cancel": {
        "UPPAAL 5.0.0": "L:[6,13] false miss <=11 (DBM)",
        "Oris / Sirio 2.0.5": "Spurious L:[15,15] (Reset)",
        "Romeo 3.10.13 CLI": "False miss AF[0,11]=F (Reset)",
        "PToPNer": "Single offset H1=3 only (90/89)",
        "TINA 4.0.0 (-W/-S)": "Hits -c 100 limit (100/117)",
    },
}


def resolve_ptpn_binary(repo_root: Path, explicit: Optional[str]) -> Path:
    candidates: List[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    if env_bin := os.environ.get("PTPN_BIN"):
        candidates.append(Path(env_bin))
    candidates.extend([
        repo_root / "build-vs" / "Release" / "ptpn.exe",
        repo_root / "build" / "Release" / "ptpn.exe",
        repo_root / "build" / "ptpn.exe",
        repo_root / "build" / "ptpn",
    ])
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    raise FileNotFoundError(
        "Could not locate ptpn binary. Build PrioritizedTPN or pass --ptpn / set PTPN_BIN."
    )


def resolve_verifyta_binary(repo_root: Path, explicit: Optional[str]) -> Optional[Path]:
    candidates: List[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    if env_bin := os.environ.get("UPPAAL_VERIFYTA"):
        candidates.append(Path(env_bin))
    uppaal_dir = repo_root / "benchmarks" / "tools" / "uppaal"
    if uppaal_dir.is_dir():
        for pattern in ("verifyta.exe", "verifyta"):
            candidates.extend(uppaal_dir.rglob(pattern))
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    return None


def run_ptpn_once(ptpn_bin: Path, input_path: Path, no_exact_wcrt: bool) -> Tuple[Dict[str, Any], Dict[str, Any], float]:
    with tempfile.NamedTemporaryFile(prefix="ptpn_metrics_", suffix=".json", delete=False) as tf:
        metrics_path = Path(tf.name)
    try:
        cmd = [
            str(ptpn_bin),
            "analyze",
            "-f",
            str(input_path),
            "--diagnostics",
            "json",
            "--export-metrics",
            str(metrics_path),
        ]
        if no_exact_wcrt:
            cmd.append("--no-exact-wcrt")

        t0 = time.perf_counter()
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        if proc.returncode not in (0, 5, 6) or not metrics_path.is_file():
            raise RuntimeError(
                f"ptpn failed (exit={proc.returncode}) on {input_path} (no_exact={no_exact_wcrt}):\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )
        diag_env = json.loads(proc.stdout)
        metrics_json = json.loads(metrics_path.read_text(encoding="utf-8"))
        return diag_env, metrics_json, elapsed_ms
    finally:
        if metrics_path.exists():
            metrics_path.unlink()


def measure_ptpn_case(ptpn_bin: Path, input_path: Path, no_exact_wcrt: bool, repeats: int) -> Dict[str, Any]:
    diag_env, metrics_json, first_ms = run_ptpn_once(ptpn_bin, input_path, no_exact_wcrt)
    timings = [first_ms]
    states = int(metrics_json.get("states", 0))
    extra_runs = (repeats - 1) if (states <= 100 and repeats > 1) else 0
    for _ in range(extra_runs):
        _, _, dt = run_ptpn_once(ptpn_bin, input_path, no_exact_wcrt)
        timings.append(dt)
    return {
        "mode": "raw_dbm" if no_exact_wcrt else "exact_lp",
        "elapsed_ms_median": round(statistics.median(timings), 2),
        "elapsed_ms_samples": [round(x, 2) for x in timings],
        "diagnostics_analysis": diag_env.get("result", {}).get("analysis", {}),
        "metrics": metrics_json,
    }


def run_uppaal_models(verifyta_bin: Optional[Path], uppaal_dir: Path) -> Dict[str, Any]:
    models = [
        ("ctpn_hw", uppaal_dir / "ctpn_hw.xml", uppaal_dir / "ctpn_hw.q"),
        ("ctpn_hw_jitter_cancel", uppaal_dir / "ctpn_hw_jitter_cancel.xml",
         uppaal_dir / "ctpn_hw_jitter_cancel.q"),
    ]
    if verifyta_bin is None:
        return {
            "status": "skipped",
            "reason": "verifyta binary not found under benchmarks/tools/uppaal or UPPAAL_VERIFYTA",
            "models": {name: {"xml": str(xml.name), "q": str(q.name)} for name, xml, q in models},
        }
    out: Dict[str, Any] = {"status": "executed", "verifyta": verifyta_bin.name, "models": {}}
    for name, xml, q in models:
        t0 = time.perf_counter()
        proc = subprocess.run(
            [str(verifyta_bin), "-s", "-u", str(xml), str(q)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        elapsed_ms = round((time.perf_counter() - t0) * 1000.0, 2)
        out["models"][name] = {
            "exit_code": proc.returncode,
            "elapsed_ms": elapsed_ms,
            "stdout": proc.stdout,
            "stderr": proc.stderr,
        }
    return out


def fmt_val(v: Any) -> str:
    return "inf" if v is None else str(v)


def fmt_interval(task: Dict[str, Any]) -> str:
    return f"[{fmt_val(task.get('bcrt'))}, {fmt_val(task.get('wcrt'))}]"


def task_map(metrics: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    return {t["name"]: t for t in metrics.get("tasks", [])}


def chain_map(metrics: Dict[str, Any]) -> Dict[str, Dict[str, Any]]:
    return {c["id"]: c for c in metrics.get("chains", [])}


def build_ablation_rows(results: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    rows: List[Dict[str, Any]] = []
    for entry in results:
        exp = entry["experiment"]
        cid = entry["case_id"]
        for mode_key in ("exact_lp", "raw_dbm"):
            run = entry[mode_key]
            m = run["metrics"]
            for t in m.get("tasks", []):
                rows.append({
                    "experiment": exp,
                    "case_id": cid,
                    "policy": entry["policy"],
                    "mode": mode_key,
                    "states": m.get("states", 0),
                    "transitions": m.get("transitions", 0),
                    "elapsed_ms": run["elapsed_ms_median"],
                    "schedulability": m.get("schedulability", ""),
                    "deadlocks": len(m.get("deadlock_states", [])),
                    "task": t["name"],
                    "bcrt": fmt_val(t.get("bcrt")),
                    "wcrt": fmt_val(t.get("wcrt")),
                    "wcrt_lb": fmt_val(t.get("wcrt_lb")),
                    "completed_wcrt_lb": fmt_val(t.get("completed_wcrt_lb")),
                    "completed_wcrt_ub": fmt_val(t.get("completed_wcrt_ub")),
                    "wcrt_exact": t.get("wcrt_exact", False),
                    "wcrt_evidence": t.get("wcrt_evidence", ""),
                    "undecided_reason": t.get("undecided_reason", ""),
                    "non_completion_certified": t.get("non_completion_certified", False),
                    "worst_interference": fmt_val(t.get("worst_interference")),
                    "worst_blocking": fmt_val(t.get("worst_blocking")),
                    "worst_spin_wait": fmt_val(t.get("worst_spin_wait")),
                    "verdict": t.get("verdict", "n/a"),
                })
    return rows


def generate_markdown_report(
    results: List[Dict[str, Any]],
    ablation_rows: List[Dict[str, Any]],
    uppaal_info: Dict[str, Any],
) -> str:
    by_id = {entry["case_id"]: entry for entry in results}
    lines: List[str] = []
    lines.append("# Round-2 Evaluation Report (E1-E5)")
    lines.append("")
    lines.append(
        "Generated automatically by `benchmarks/round2_evaluation/run_round2_suite.py`."
    )
    lines.append(
        f"External UPPAAL C-TPN status: `{uppaal_info['status']}`"
        + (f" ({uppaal_info.get('reason', '')})" if uppaal_info.get("reason") else "")
        + "."
    )
    lines.append("")

    # E1
    lines.append("## E1. Unified Observation Points, C-TPN Comparison, and 6-Case Matrix")
    lines.append("")
    lines.append(
        "PrioritizedTPN measures task response relative to release (`[BCRT, WCRT]` over `t_comp - t_rel`). "
        "On the motivating example `hw`, `TaskF` satisfies `t_disp - t_rel in [4, 6]` (initial wait before A completes) "
        "and `t_comp - t_disp in [4, 13]` (dispatch-to-completion), yielding release-to-completion `F:[8, 19]`. "
        "Notice how `benchmarks/round2_evaluation/uppaal/ctpn_hw.xml` explicitly tracks both `TaskF.respF` (`[8, 19]`) "
        "and `TaskF.dispRespF` (`[4, 13]`) using Nigro & Cicirelli (2024) C-TPN suspension predicates `susp_F() = readyA || readyB`."
    )
    lines.append("")
    lines.append(
        "| Case | PrioritizedTPN Exact-LP | PrioritizedTPN `--no-exact-wcrt` | Time Exact / Raw (ms) | "
        "UPPAAL 5.0.0* | Oris/Sirio 2.0.5* | Romeo 3.10.13 CLI* | PToPNer* | TINA 4.0.0* |"
    )
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    for cid in ("hw_zero_comm", "hw", "hw_comm2", "hw_multi_preempt", "hw_prio_swap", "hw_jitter_cancel"):
        e = by_id[cid]
        ex = e["exact_lp"]
        rw = e["raw_dbm"]
        ex_m = ex["metrics"]
        rw_m = rw["metrics"]
        ex_t = task_map(ex_m)
        rw_t = task_map(rw_m)
        target_name = "L" if cid == "hw_jitter_cancel" else ("F" if cid != "hw_prio_swap" else "A")
        ex_summary = (
            f"{ex_m['states']}/{ex_m['transitions']}, `{target_name}:{fmt_interval(ex_t[target_name])}`"
            + (f", `F:{fmt_interval(ex_t['F'])}`" if cid == "hw_prio_swap" else "")
            + f", `{ex_t[target_name].get('wcrt_evidence', '')}`"
        )
        rw_summary = (
            f"`{target_name}:{fmt_interval(rw_t[target_name])}`, "
            f"`exact={rw_t[target_name]['wcrt_exact']}`, `{rw_t[target_name].get('undecided_reason', '')}`"
        )
        t_ms = f"{ex['elapsed_ms_median']} / {rw['elapsed_ms_median']}"
        ref = HISTORICAL_HW_6TOOL_REF[cid]
        lines.append(
            f"| `{cid}` | {ex_summary} | {rw_summary} | {t_ms} | "
            f"{ref['UPPAAL 5.0.0']} | {ref['Oris / Sirio 2.0.5']} | {ref['Romeo 3.10.13 CLI']} | "
            f"{ref['PToPNer']} | {ref['TINA 4.0.0 (-W/-S)']} |"
        )
    lines.append("")
    lines.append(
        "*Columns marked with `*` cross-reference the 6-tool measurements already recorded in "
        "`benchmarks/hw_comparison/COMPARISON.md` using the aligned models under `benchmarks/hw_comparison/`.*"
    )
    lines.append("")

    # E2
    lines.append("## E2. Multicore Lock Modes: Busy Spin-Wait vs. Suspending Mutex")
    lines.append("")
    lines.append(
        "| Case | Lock Kind | States / Trans | `SpinH` WCRT | `SpinH` `worst_spin_wait` | "
        "`LocalL` WCRT | `LocalL` `worst_interference` | `OtherH` WCRT | exact |"
    )
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    for cid, kind in (("e2_spin_lock", "spin"), ("e2_mutex_lock", "mutex")):
        m = by_id[cid]["exact_lp"]["metrics"]
        tm = task_map(m)
        lines.append(
            f"| `{cid}` | `{kind}` | {m['states']} / {m['transitions']} | "
            f"{fmt_val(tm['SpinH']['wcrt'])} | **{fmt_val(tm['SpinH']['worst_spin_wait'])}** | "
            f"**{fmt_val(tm['LocalL']['wcrt'])}** | {fmt_val(tm['LocalL']['worst_interference'])} | "
            f"{fmt_val(tm['OtherH']['wcrt'])} | `{m['wcrt_exact']}` |"
        )
    lines.append("")

    # E3
    lines.append("## E3. Resource Sharing Protocols: Fixed vs. PIP vs. Original PCP")
    lines.append("")
    lines.append("### E3a. Classic 3-Task Priority Inversion (`L`, `M`, `H` on 1 Core)")
    lines.append("")
    lines.append("| Case | Policy | States / Trans | Deadlocks | `H` WCRT | `L` WCRT | `M` WCRT | `H` `worst_blocking` |")
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    for cid in ("e3_prio_inv_fixed", "e3_prio_inv_pip", "e3_prio_inv_pcp"):
        e = by_id[cid]
        m = e["exact_lp"]["metrics"]
        tm = task_map(m)
        lines.append(
            f"| `{cid}` | `{e['policy']}` | {m['states']} / {m['transitions']} | "
            f"{len(m['deadlock_states'])} | **{fmt_val(tm['H']['wcrt'])}** | "
            f"{fmt_val(tm['L']['wcrt'])} | {fmt_val(tm['M']['wcrt'])} | "
            f"{fmt_val(tm['H']['worst_blocking'])} |"
        )
    lines.append("")

    lines.append("### E3b. Crossed Nested Locks (`T1: mutex1->mutex2`, `T2: mutex2->mutex1`)")
    lines.append("")
    lines.append("| Case | Policy | States / Trans | Global Deadlocks | `T1` `[BCRT, WCRT]` | `T2` `[BCRT, WCRT]` | Schedulability |")
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    for cid in ("e3_crossed_fixed", "e3_crossed_pip", "e3_crossed_pcp"):
        e = by_id[cid]
        m = e["exact_lp"]["metrics"]
        tm = task_map(m)
        lines.append(
            f"| `{cid}` | `{e['policy']}` | {m['states']} / {m['transitions']} | "
            f"**{len(m['deadlock_states'])}** | {fmt_interval(tm['T1'])} | "
            f"{fmt_interval(tm['T2'])} | `{m['schedulability']}` |"
        )
    lines.append("")

    # E4
    lines.append("## E4. Same-Workload Scheduling Policies (RM vs. EDF vs. FIFO) & EDF DAG with AND-Join")
    lines.append("")
    lines.append(
        "Same single-core periodic workload with offset+jitter (`T_mid`: P=12,D=8,C=4; "
        "`T_urgent`: P=12,off=1,jit=1,D=4,C=2; `T_long`: P=24,D=16,C=5; utilization U = 0.71):"
    )
    lines.append("")
    lines.append("| Case | Policy | States / Trans | `T_urgent` (D=4) | `T_mid` (D=8) | `T_long` (D=16) | Schedulability |")
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    for cid in ("e4_workload_fixed", "e4_workload_edf", "e4_workload_fifo"):
        e = by_id[cid]
        m = e["exact_lp"]["metrics"]
        tm = task_map(m)
        lines.append(
            f"| `{cid}` | `{e['policy']}` | {m['states']} / {m['transitions']} | "
            f"{fmt_interval(tm['T_urgent'])} ({tm['T_urgent'].get('verdict', 'n/a')}) | "
            f"{fmt_interval(tm['T_mid'])} ({tm['T_mid'].get('verdict', 'n/a')}) | "
            f"{fmt_interval(tm['T_long'])} ({tm['T_long'].get('verdict', 'n/a')}) | "
            f"**`{m['schedulability']}`** |"
        )
    lines.append("")
    dag_m = by_id["e4_edf_dag_and_join"]["exact_lp"]["metrics"]
    dag_t = task_map(dag_m)
    dag_c = chain_map(dag_m)
    lines.append(
        f"**2-Core Lock-Free EDF DAG + AND-Join (`e4_edf_dag_and_join`)**: "
        f"{dag_m['states']} states / {dag_m['transitions']} transitions, `schedulability={dag_m['schedulability']}`, "
        f"`D={fmt_interval(dag_t['D'])}`, `E={fmt_interval(dag_t['E'])}` (interference={fmt_val(dag_t['E'].get('worst_interference'))}), "
        f"end-to-end chain `e2e={fmt_interval(dag_c['e2e'])}` (`verdict={dag_c['e2e'].get('verdict')}`, `exact={dag_c['e2e']['wcrt_exact']}`)."
    )
    lines.append("")

    # E5
    lines.append("## E5. Exactness & Soundness Ablation (`Default Exact-LP` vs. `--no-exact-wcrt` Raw-DBM)")
    lines.append("")
    lines.append(
        "| Case | Task | Mode | States / Trans | WCRT | `wcrt_lb` | `completed_wcrt_lb` | `non_completion_certified` | `wcrt_exact` | Evidence / Reason | Verdict | ms |"
    )
    lines.append("| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |")
    highlight_specs = [
        ("hw_jitter_cancel", "L"),
        ("e5_starvation_positive", "L"),
        ("e5_separated_lb_vs_starvation", "L"),
        ("s_bench_c", "F"),
        ("l_bench_10t_2c", "T09"),
        ("l_bench_20t_4c", "T19"),
        ("l_bench_30t_6c", "T29"),
    ]
    for cid, tname in highlight_specs:
        entry = by_id[cid]
        for mode_key in ("exact_lp", "raw_dbm"):
            run = entry[mode_key]
            m = run["metrics"]
            tm = task_map(m)
            t = tm.get(tname) or m["tasks"][-1]
            ev = t.get("wcrt_evidence", "")
            reason = t.get("undecided_reason", "")
            ev_str = f"`{ev}`" + (f" (`{reason}`)" if reason else "")
            lines.append(
                f"| `{cid}` | `{t['name']}` | `{mode_key}` | {m['states']} / {m['transitions']} | "
                f"{fmt_val(t.get('wcrt'))} | {fmt_val(t.get('wcrt_lb'))} | {fmt_val(t.get('completed_wcrt_lb'))} | "
                f"`{t.get('non_completion_certified', False)}` | `{t.get('wcrt_exact', False)}` | "
                f"{ev_str} | `{t.get('verdict', 'n/a')}` | {run['elapsed_ms_median']} |"
            )
    lines.append("")
    lines.append(
        "All per-task and per-chain raw metrics are saved in `round2_results.json` and flattened in `round2_ablation.csv` "
        f"({len(ablation_rows)} task-mode rows total across {len(results)} models)."
    )
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Run Round-2 E1-E5 evaluation suite for PrioritizedTPN.")
    parser.add_argument("--ptpn", default=None, help="Path to ptpn CLI executable.")
    parser.add_argument("--verifyta", default=None, help="Optional path to UPPAAL verifyta executable.")
    parser.add_argument("--skip-uppaal", action="store_true", help="Skip external UPPAAL execution even if verifyta is present.")
    parser.add_argument("--out-dir", default=None, help="Output directory (default: benchmarks/round2_evaluation/results).")
    parser.add_argument("--repeats", type=int, default=3, help="Timing repeats for <=600-state models (default: 3).")
    args = parser.parse_args()

    eval_dir = Path(__file__).resolve().parent
    repo_root = eval_dir.parents[1]
    out_dir = Path(args.out_dir).resolve() if args.out_dir else (eval_dir / "results")
    out_dir.mkdir(parents=True, exist_ok=True)

    ptpn_bin = resolve_ptpn_binary(repo_root, args.ptpn)
    verifyta_bin = None if args.skip_uppaal else resolve_verifyta_binary(repo_root, args.verifyta)

    print(f"[ROUND2] ptpn={ptpn_bin.name} ({ptpn_bin})")
    print(f"[ROUND2] running {len(CASES)} cases x 2 modes (exact_lp & raw_dbm)...")

    results: List[Dict[str, Any]] = []
    for case in CASES:
        case_path = repo_root / case.rel_path
        if not case_path.is_file():
            raise FileNotFoundError(f"Benchmark input not found: {case.rel_path}")
        exact_run = measure_ptpn_case(ptpn_bin, case_path, no_exact_wcrt=False, repeats=args.repeats)
        raw_run = measure_ptpn_case(ptpn_bin, case_path, no_exact_wcrt=True, repeats=args.repeats)
        results.append({
            "experiment": case.experiment,
            "case_id": case.case_id,
            "rel_path": case.rel_path,
            "description": case.description,
            "policy": case.policy_label,
            "exact_lp": exact_run,
            "raw_dbm": raw_run,
        })
        m = exact_run["metrics"]
        print(
            f"  [{case.experiment}] {case.case_id:30s} states={m['states']:5d} trans={m['transitions']:5d} "
            f"sched={m['schedulability']:11s} exact_ms={exact_run['elapsed_ms_median']:7.2f} "
            f"raw_ms={raw_run['elapsed_ms_median']:7.2f}"
        )

    uppaal_info = run_uppaal_models(verifyta_bin, eval_dir / "uppaal")
    ablation_rows = build_ablation_rows(results)

    results_json_path = out_dir / "round2_results.json"
    results_json_path.write_text(
        json.dumps({"cases": results, "uppaal_ctpn": uppaal_info}, indent=2),
        encoding="utf-8",
    )

    csv_path = out_dir / "round2_ablation.csv"
    if ablation_rows:
        fieldnames = list(ablation_rows[0].keys())
        with csv_path.open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=fieldnames)
            writer.writeheader()
            writer.writerows(ablation_rows)

    report_path = out_dir / "REPORT.md"
    report_path.write_text(
        generate_markdown_report(results, ablation_rows, uppaal_info),
        encoding="utf-8",
    )

    print(f"[ROUND2] wrote {results_json_path.relative_to(repo_root)}")
    print(f"[ROUND2] wrote {csv_path.relative_to(repo_root)}")
    print(f"[ROUND2] wrote {report_path.relative_to(repo_root)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
