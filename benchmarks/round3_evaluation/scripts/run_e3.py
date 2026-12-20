#!/usr/bin/env python3
"""Stage 3 (Batch E3) -> E3_huawei6_all_variants.csv"""

import csv
import json
import os
import re
import shutil
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from harness import (
    CSV_DIR,
    JSON_DIR,
    MODELS_DIR,
    PTOPNER_BIN,
    RAW_LOGS_DIR,
    ROMEO_BIN,
    ROOT,
    TINA_BIN,
    TINA_ENV,
    VERIFYTA_BIN,
    run_median,
    run_once,
    run_ptpn,
    tool_available,
    uppaal_arg_path,
)
from model_gen import (
    generate_ptopner_ppn,
    generate_romeo_cts,
    generate_tina_net,
    generate_uppaal_swta,
    parse_tdg,
)
from run_e1 import (
    parse_romeo_graph,
    parse_tina_summary,
    parse_uppaal_output,
    query_ptopner_wcrt,
    query_tina_bounds,
)

E3_VARIANTS = [
    ("P1", "P-Bench", "initial", ROOT / "benchmarks/fixtures/p-bench/initial.json", True),
    ("P2", "P-Bench", "no-period", ROOT / "benchmarks/fixtures/p-bench/no-period.json", True),
    ("P3", "P-Bench", "same-priority", ROOT / "benchmarks/fixtures/p-bench/same-priority.json", True),
    ("P4", "P-Bench", "same-core", ROOT / "benchmarks/fixtures/p-bench/same-core.json", True),
    ("P5", "P-Bench", "single-core-same-priority", ROOT / "benchmarks/fixtures/p-bench/single-core-same-priority.json", True),
    ("P6", "P-Bench", "single-core-diff-priority", ROOT / "benchmarks/fixtures/p-bench/single-core-diff-priority.json", True),
    ("S1", "S-Bench", "a", ROOT / "benchmarks/fixtures/s-bench/a.json", False),
    ("S2", "S-Bench", "b", ROOT / "benchmarks/fixtures/s-bench/b.json", False),
    ("S3", "S-Bench", "c", ROOT / "benchmarks/fixtures/s-bench/c.json", False),
    ("S4", "S-Bench", "d", ROOT / "benchmarks/fixtures/s-bench/d.json", False),
    ("S5", "S-Bench", "e", ROOT / "benchmarks/fixtures/s-bench/e.json", False),
    ("S6", "S-Bench", "f", ROOT / "benchmarks/fixtures/s-bench/f.json", False),
    ("T1", "T-Bench", "d-100", ROOT / "benchmarks/fixtures/t-bench/d-100.json", True),
    ("T2", "T-Bench", "d-500", ROOT / "benchmarks/fixtures/t-bench/d-500.json", True),
    ("T3", "T-Bench", "d-1000", ROOT / "benchmarks/fixtures/t-bench/d-1000.json", True),
    ("T4", "T-Bench", "d-2000", ROOT / "benchmarks/fixtures/t-bench/d-2000.json", True),
    ("T5", "T-Bench", "d-3000", ROOT / "benchmarks/fixtures/t-bench/d-3000.json", True),
    ("T6", "T-Bench", "d-4000", ROOT / "benchmarks/fixtures/t-bench/d-4000.json", True),
    ("T7", "T-Bench", "d-10000", ROOT / "benchmarks/fixtures/t-bench/d-10000.json", True),
    ("T8", "T-Bench", "d-30000", ROOT / "benchmarks/fixtures/t-bench/d-30000.json", True),
    ("T9", "T-Bench", "d-50000", ROOT / "benchmarks/fixtures/t-bench/d-50000.json", True),
    ("T10", "T-Bench", "d-70000", ROOT / "benchmarks/fixtures/t-bench/d-70000.json", True),
]


def fmt_interval(lo: Any, hi: Any) -> str:
    if lo in ("unknown", "", None) and hi in ("unknown", "", None):
        return ""
    lo_s = "inf" if lo in (None, "") else str(lo)
    hi_s = "inf" if hi in (None, "") else str(hi)
    return f"[{lo_s}, {hi_s}]"


def query_romeo_job_observer(tdg: Dict[str, Any], target: str, tmp_cts: Path, hi_cap: int = 2000) -> Tuple[Any, Any, Optional[bool]]:
    """Measure per-job release-to-completion response [rmin, rmax] in Romeo using an observer clock + leads-to check."""
    horizon = 200000
    base_tmp = tmp_cts.with_name(f"base_{target}.cts")
    generate_romeo_cts(tdg, base_tmp, mode="swtpn_resume", query_lines=None, track_done_tasks=[target], emit_graph=True)
    text = base_tmp.read_text(encoding="utf-8")
    if base_tmp.exists():
        base_tmp.unlink()

    # Add {target}_obs variable initialized to 1 if target starts ready else 0
    init_obs = 1 if tdg["starts"].get(target, 0) > 0 else 0
    text = text.replace(
        f"  int {target}_done = 0;",
        f"  int {target}_done = 0;\n  int {target}_obs = {init_obs};",
        1,
    )
    # Whenever target_ready receives a token (via min(1, target_ready + 1)), start observer if idle
    text = text.replace(
        f"  {target}_ready = min(1, {target}_ready + 1);",
        f"  if ({target}_ready == 0) {{ {target}_obs = 1; {target}_done = 0; }}\n  {target}_ready = min(1, {target}_ready + 1);",
    )
    # Insert observer stop & clock transitions before final 'graph'
    obs_trans = (
        f"transition [priority=1000] {target}_obs_stop [0, 0] when ({target}_done >= 1 and {target}_obs >= 1) {{\n"
        f"  {target}_done = 0;\n  {target}_obs = 0;\n}}\n"
        f"transition {target}_obs_clk [{horizon}, {horizon}] when ({target}_obs >= 1) {{\n"
        f"  {target}_obs = 0;\n}}\n"
    )
    obs_cts_graph = text.replace("\ngraph\n", f"\n{obs_trans}graph\n")
    tmp_cts.write_text(obs_cts_graph, encoding="utf-8")
    gres = run_once([str(ROMEO_BIN), "-m", str(tmp_cts)], tmp_cts.with_suffix(".g"), timeout_sec=60, use_prlimit=True)

    rmin: Optional[int] = None
    rmax: Any = None
    if gres["status"] == "ok":
        for m in re.finditer(r'C\d+\[\s*label\s*=\s*"([^"]+)"', gres["stdout"]):
            lbl = m.group(1)
            if f"{target}_done=1" in lbl and f"{target}_obs=1" in lbl:
                cm = re.search(rf"{re.escape(target)}_obs_clk\s+in\s+[\[\]](\d+),\s*(\d+)[\[\]]", lbl)
                eqm = re.search(rf"{re.escape(target)}_obs_clk\s*=\s*(\d+)", lbl)
                if cm:
                    lo = horizon - int(cm.group(2))
                    hi = horizon - int(cm.group(1))
                    rmin = lo if rmin is None or lo < rmin else rmin
                    rmax = hi if rmax is None or hi > rmax else rmax
                elif eqm:
                    val = horizon - int(eqm.group(1))
                    rmin = val if rmin is None or val < rmin else rmin
                    rmax = val if rmax is None or val > rmax else rmax

    # Verify TCTL leads-to property on the same job-resettable model (without obs_stop eating done before AF/leadsto check)
    leadsto_ok: Optional[bool] = None
    check_cap = int(rmax) if isinstance(rmax, int) else hi_cap
    lt_cts = obs_cts_graph.replace(
        "\ngraph\n",
        f"\ncheck ({target}_ready >= 1) --> [0, {check_cap}] ({target}_done >= 1)\n",
    ).replace(obs_trans, f"transition [priority=1000] {target}_clr [0, 0] when ({target}_done >= 1) {{\n  {target}_done = 0;\n}}\n")
    lt_p = tmp_cts.with_name(f"lt_{target}.cts")
    lt_p.write_text(lt_cts, encoding="utf-8")
    lt_res = run_once([str(ROMEO_BIN), "-m", str(lt_p)], lt_p.with_suffix(".q"), timeout_sec=30, use_prlimit=True)
    bools = [l.strip().lower() for l in lt_res["stdout"].splitlines() if l.strip().lower() in ("true", "false")]
    if bools:
        leadsto_ok = (bools[0] == "true")
        if not leadsto_ok:
            rmax = "inf"

    for f in (tmp_cts, lt_p, tmp_cts.with_suffix(".g.stdout.log"), tmp_cts.with_suffix(".g.stderr.log"), lt_p.with_suffix(".q.stdout.log"), lt_p.with_suffix(".q.stderr.log")):
        if f.exists():
            f.unlink()

    if rmin is None:
        if leadsto_ok is False:
            return "inf", "inf", leadsto_ok
        return "unknown", "unknown", leadsto_ok
    return rmin, rmax, leadsto_ok


def main():
    rows: List[Dict[str, Any]] = []

    for vid, family, vname, src_path, run_ptopner in E3_VARIANTS:
        print(f"\n=== Running E3 {vid} ({family}: {vname}) ===", flush=True)
        tdg = parse_tdg(src_path)

        ptpn_m = MODELS_DIR / "ptpn" / f"E3_{vid}_{vname}.json"
        ptpn_m.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, ptpn_m)

        # ------------------------------------------------------------------
        # 1. P-TPN (all 6 tasks A..F recorded; focus F and C)
        # ------------------------------------------------------------------
        tel_p = JSON_DIR / f"E3_{vid}_ptpn.json"
        pres = run_ptpn(ptpn_m, RAW_LOGS_DIR / "E3" / f"E3_{vid}_ptpn", tel_p, extra_args=["--certify-periodic"], timeout_sec=600)
        tel = pres["telemetry"]
        timing = tel.get("timing_ms", {})
        scg_ms = float(timing.get("scg_build_ms", 0.0))
        lp_ms = float(timing.get("path_lp_ms", 0.0))

        for tm in tel["tasks"]:
            dec = tm.get("wcrt_decomposition", {})
            rd_b = tm.get("r_disp_bound", {"min": "", "max": ""})
            q_val = dec.get("initial_queue", tm.get("worst_initial_wait", ""))
            if q_val in (None, ""):
                q_val = tm.get("worst_initial_wait", "")
            rmin_dbm = tm["raw_dbm_bound"]["min"]
            rmax_dbm = tm["raw_dbm_bound"]["max"]
            pmin_lp = tm["path_lp_bound"]["min"]
            pmax_lp = tm["path_lp_bound"]["max"]
            diag_note = ""
            if tm.get("non_completion_certified"):
                diag_note = "non_completion_certified"
            elif rmax_dbm != pmax_lp and pmax_lp is not None and rmax_dbm is not None:
                diag_note = f"lp_tightened_dbm:{rmax_dbm}->{pmax_lp}"
            rows.append({
                "variant_id": vid,
                "family": family,
                "variant_name": vname,
                "tool": "ptpn",
                "mode": "raw_dbm+path_lp",
                "task": tm["name"],
                "Q": q_val,
                "Q_max": tm.get("worst_initial_wait", q_val),
                "C": dec.get("service_time", tm.get("wcet", "")),
                "S": dec.get("interruption_time", ""),
                "R_disp": dec.get("first_dispatch_to_completion", ""),
                "R_disp_min": rd_b.get("min", ""),
                "R_disp_max": rd_b.get("max", ""),
                "R_disp_interval": fmt_interval(rd_b.get("min"), rd_b.get("max")),
                "raw_dbm_min": rmin_dbm,
                "raw_dbm_max": rmax_dbm,
                "raw_dbm_wcrt": fmt_interval(rmin_dbm, rmax_dbm),
                "path_lp_min": pmin_lp,
                "path_lp_max": pmax_lp,
                "path_lp_wcrt": fmt_interval(pmin_lp, pmax_lp),
                "prefix_verified": tm["path_lp_bound"].get("prefix_verified", ""),
                "scg_classes": tel["scg_classes"],
                "scg_edges": tel["scg_edges"],
                "scg_table_bytes": tel["scg_table_bytes"],
                "peak_rss_kb": pres["peak_rss_kb"],
                "scg_build_ms": scg_ms,
                "engine_ms": round(scg_ms + lp_ms, 2),
                "cpu_ms": pres["cpu_ms"],
                "wall_ms": pres["wall_ms"],
                "status": pres["status"],
                "diagnostic_note": diag_note,
            })

        # ------------------------------------------------------------------
        # 2. PToPNer (P1-P6 and T1-T10 only)
        # ------------------------------------------------------------------
        if run_ptopner:
            net_timed_out = False
            shared_ptp_res = None
            for focus_t in ("F", "C"):
                ppn_p = MODELS_DIR / "ptopn" / f"E3_{vid}_{vname}_{focus_t}.ppn"
                generate_ptopner_ppn(tdg, ppn_p, target_task=focus_t, bound_values=[2000], use_upper=True)
                if not tool_available("ptopner"):
                    rows.append({
                        "variant_id": vid, "family": family, "variant_name": vname,
                        "tool": "ptopner", "mode": "upper_point", "task": focus_t,
                        "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                        "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                        "raw_dbm_min": "NA", "raw_dbm_max": "NA", "raw_dbm_wcrt": "",
                        "path_lp_min": "NA", "path_lp_max": "NA", "path_lp_wcrt": "",
                        "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                        "scg_table_bytes": "", "peak_rss_kb": 0,
                        "scg_build_ms": "", "engine_ms": 0.0,
                        "cpu_ms": 0.0, "wall_ms": 0.0,
                        "status": "missing_binary",
                        "diagnostic_note": "missing_binary",
                    })
                    continue
                if net_timed_out:
                    rows.append({
                        "variant_id": vid, "family": family, "variant_name": vname,
                        "tool": "ptopner", "mode": "upper_point", "task": focus_t,
                        "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                        "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                        "raw_dbm_min": "unknown", "raw_dbm_max": "unknown", "raw_dbm_wcrt": "",
                        "path_lp_min": "unknown", "path_lp_max": "unknown", "path_lp_wcrt": "",
                        "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                        "scg_table_bytes": "", "peak_rss_kb": shared_ptp_res["peak_rss_kb"],
                        "scg_build_ms": "", "engine_ms": shared_ptp_res["wall_ms"],
                        "cpu_ms": shared_ptp_res["cpu_ms"], "wall_ms": shared_ptp_res["wall_ms"],
                        "status": shared_ptp_res["status"],
                        "diagnostic_note": "ptopner_state_explosion_timeout_on_same_net",
                    })
                    continue
                ptp_res = run_median(
                    [str(PTOPNER_BIN), "verify", str(ppn_p), "--json"],
                    RAW_LOGS_DIR / "E3" / f"E3_{vid}_ptopner_{focus_t}",
                    timeout_sec=45,
                    use_prlimit=True,
                )
                if ptp_res["status"] != "ok":
                    net_timed_out = True
                    shared_ptp_res = ptp_res
                    rows.append({
                        "variant_id": vid, "family": family, "variant_name": vname,
                        "tool": "ptopner", "mode": "upper_point", "task": focus_t,
                        "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                        "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                        "raw_dbm_min": "unknown", "raw_dbm_max": "unknown", "raw_dbm_wcrt": "",
                        "path_lp_min": "unknown", "path_lp_max": "unknown", "path_lp_wcrt": "",
                        "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                        "scg_table_bytes": "", "peak_rss_kb": ptp_res["peak_rss_kb"],
                        "scg_build_ms": "", "engine_ms": ptp_res["wall_ms"],
                        "cpu_ms": ptp_res["cpu_ms"], "wall_ms": ptp_res["wall_ms"],
                        "status": ptp_res["status"],
                        "diagnostic_note": "ptopner_timeout_45s",
                    })
                    continue
                ptp_json = json.loads(ptp_res["stdout"])
                with tempfile.TemporaryDirectory() as qtmp:
                    wcrt_ptp = query_ptopner_wcrt(tdg, focus_t, Path(qtmp) / f"_q_{vid}_{focus_t}.ppn", hi_cap=2000)
                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "ptopner", "mode": "upper_point", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": wcrt_ptp, "raw_dbm_max": wcrt_ptp, "raw_dbm_wcrt": fmt_interval(wcrt_ptp, wcrt_ptp),
                    "path_lp_min": wcrt_ptp, "path_lp_max": wcrt_ptp, "path_lp_wcrt": fmt_interval(wcrt_ptp, wcrt_ptp),
                    "prefix_verified": "",
                    "scg_classes": ptp_json.get("marking_count", ""), "scg_edges": ptp_json.get("state_count", ""),
                    "scg_table_bytes": "", "peak_rss_kb": ptp_res["peak_rss_kb"],
                    "scg_build_ms": "", "engine_ms": ptp_res["wall_ms"],
                    "cpu_ms": ptp_res["cpu_ms"], "wall_ms": ptp_res["wall_ms"],
                    "status": ptp_res["status"],
                    "diagnostic_note": "upper_point_deterministic_match",
                })

        # ------------------------------------------------------------------
        # 3. Romeo (SwTPN Resume) on all 22 variants
        # ------------------------------------------------------------------
        cts_p = MODELS_DIR / "romeo" / f"E3_{vid}_{vname}.cts"
        generate_romeo_cts(tdg, cts_p, mode="swtpn_resume", query_lines=None, track_done_tasks=["F", "C"], emit_graph=True)
        if not tool_available("romeo"):
            for focus_t in ("F", "C"):
                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "romeo", "mode": "swtpn_resume", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": "NA", "raw_dbm_max": "NA", "raw_dbm_wcrt": "",
                    "path_lp_min": "NA", "path_lp_max": "NA", "path_lp_wcrt": "",
                    "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                    "scg_table_bytes": "", "peak_rss_kb": 0,
                    "scg_build_ms": "", "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                    "status": "missing_binary", "diagnostic_note": "missing_binary",
                })
        else:
            rres = run_median(
                [str(ROMEO_BIN), "-m", str(cts_p)],
                RAW_LOGS_DIR / "E3" / f"E3_{vid}_romeo",
                timeout_sec=60,
                use_prlimit=True,
            )
            r_cls, r_edg = parse_romeo_graph(rres["stdout"]) if rres["status"] == "ok" else (None, None)
            for focus_t in ("F", "C"):
                if rres["status"] == "ok":
                    with tempfile.TemporaryDirectory() as qtmp:
                        rmin, rmax, lt_ok = query_romeo_job_observer(tdg, focus_t, Path(qtmp) / f"_obs_{vid}_{focus_t}.cts", hi_cap=2000)
                else:
                    rmin, rmax, lt_ok = "unknown", "unknown", None

                r_notes = [f"leadsto_verified={lt_ok}" if lt_ok is not None else "leadsto=unknown"]
                if vid in ("P3", "P5"):
                    r_notes.append("swtpn_no_core_place_allows_equal_prio_parallelism")
                r_notes.append("per_job_observer_release_to_done")
                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "romeo", "mode": "swtpn_resume", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": rmin, "raw_dbm_max": rmax, "raw_dbm_wcrt": fmt_interval(rmin, rmax),
                    "path_lp_min": rmin, "path_lp_max": rmax, "path_lp_wcrt": fmt_interval(rmin, rmax),
                    "prefix_verified": "",
                    "scg_classes": r_cls, "scg_edges": r_edg,
                    "scg_table_bytes": "", "peak_rss_kb": rres["peak_rss_kb"],
                    "scg_build_ms": "", "engine_ms": rres["wall_ms"],
                    "cpu_ms": rres["cpu_ms"], "wall_ms": rres["wall_ms"],
                    "status": rres["status"],
                    "diagnostic_note": "; ".join(r_notes),
                })

        # ------------------------------------------------------------------
        # 4. TINA (-S SwTPN) on all 22 variants (with recurrent observer!)
        # ------------------------------------------------------------------
        net_p = MODELS_DIR / "tina" / f"E3_{vid}_{vname}.net"
        generate_tina_net(tdg, net_p, mode="swtpn_S", observer_task=None, use_bounded_periodic_inh=False)
        if not tool_available("tina"):
            for focus_t in ("F", "C"):
                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "tina", "mode": "swtpn_S", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": "NA", "raw_dbm_max": "NA", "raw_dbm_wcrt": "",
                    "path_lp_min": "NA", "path_lp_max": "NA", "path_lp_wcrt": "",
                    "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                    "scg_table_bytes": "", "peak_rss_kb": 0,
                    "scg_build_ms": "", "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                    "status": "missing_binary", "diagnostic_note": "missing_binary",
                })
        else:
            tres = run_median(
                [str(TINA_BIN), "-S", "-b", "3", "-c", "50000", "-q", str(net_p)],
                RAW_LOGS_DIR / "E3" / f"E3_{vid}_tina_S",
                timeout_sec=60,
                env_extra=TINA_ENV,
                use_prlimit=True,
            )
            t_cls, t_edg, t_eng = parse_tina_summary(tres["stdout"])
            t_st = tres["status"]
            ov_m = re.search(r"marking bound overflow for place (\S+)", tres["stdout"], re.IGNORECASE)
            if ov_m:
                t_st = "marking_overflow"
            elif "marking bound overflow" in tres["stdout"].lower():
                t_st = "marking_overflow"
            elif t_cls is not None and t_cls >= 50000:
                t_st = "state_limit_50k"

            for focus_t in ("F", "C"):
                if t_st == "ok":
                    with tempfile.TemporaryDirectory() as qtmp:
                        tmin, tmax, trunc = query_tina_bounds(tdg, focus_t, "-S", "swtpn_S", Path(qtmp) / f"_obs_{vid}_{focus_t}.net")
                else:
                    tmin, tmax, trunc = "unknown", "unknown", False

                t_notes = []
                if t_st == "marking_overflow":
                    t_notes.append(f"tina_marking_overflow:{ov_m.group(1) if ov_m else 'place'}")
                elif vid in ("P3", "P5"):
                    t_notes.append("swtpn_no_core_place_allows_equal_prio_parallelism")
                else:
                    t_notes.append("recurrent_observer_all_jobs")

                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "tina", "mode": "swtpn_S", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": tmin, "raw_dbm_max": tmax, "raw_dbm_wcrt": fmt_interval(tmin, tmax),
                    "path_lp_min": tmin, "path_lp_max": tmax, "path_lp_wcrt": fmt_interval(tmin, tmax),
                    "prefix_verified": "",
                    "scg_classes": t_cls, "scg_edges": t_edg,
                    "scg_table_bytes": "", "peak_rss_kb": tres["peak_rss_kb"],
                    "scg_build_ms": "", "engine_ms": t_eng if t_eng is not None else tres["wall_ms"],
                    "cpu_ms": tres["cpu_ms"], "wall_ms": tres["wall_ms"],
                    "status": t_st,
                    "diagnostic_note": "; ".join(t_notes),
                })

        # ------------------------------------------------------------------
        # 5. UPPAAL (SWTA sup/inf) on all 22 variants
        # ------------------------------------------------------------------
        uxml = MODELS_DIR / "uppaal" / f"E3_{vid}_{vname}.xml"
        uq = MODELS_DIR / "uppaal" / f"E3_{vid}_{vname}.q"
        generate_uppaal_swta(tdg, uxml, uq, query_targets=["F", "C"], include_not_deadlock=False)
        for focus_t in ("F", "C"):
            uq_t = MODELS_DIR / "uppaal" / f"E3_{vid}_{vname}_{focus_t}.q"
            loc_ref = f"{focus_t}.Idle" if focus_t in tdg["periodics"] else f"{focus_t}.Done"
            uq_t.write_text(f"inf{{{loc_ref}}}: {focus_t}.resp_{focus_t}\nsup{{{loc_ref}}}: {focus_t}.resp_{focus_t}\n", encoding="utf-8")
            if not tool_available("uppaal"):
                rows.append({
                    "variant_id": vid, "family": family, "variant_name": vname,
                    "tool": "uppaal", "mode": "swta_ctpn", "task": focus_t,
                    "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                    "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                    "raw_dbm_min": "NA", "raw_dbm_max": "NA", "raw_dbm_wcrt": "",
                    "path_lp_min": "NA", "path_lp_max": "NA", "path_lp_wcrt": "",
                    "prefix_verified": "", "scg_classes": "", "scg_edges": "",
                    "scg_table_bytes": "", "peak_rss_kb": 0,
                    "scg_build_ms": "", "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                    "status": "missing_binary", "diagnostic_note": "missing_binary",
                })
                continue
            ures = run_median(
                [str(VERIFYTA_BIN), "-s", "-u", uppaal_arg_path(uxml), uppaal_arg_path(uq_t)],
                RAW_LOGS_DIR / "E3" / f"E3_{vid}_uppaal_{focus_t}",
                timeout_sec=120,
                use_prlimit=False,
                parse_uppaal_rss=True,
            )
            umin, umax, ustored, uexpl = parse_uppaal_output(ures["stdout"])
            unote = "swta_ctpn_ok"
            if vid == "P5":
                unote = "arbitrary_tie_id_order_F_fixed_behind_equal_prio_peers"
            rows.append({
                "variant_id": vid, "family": family, "variant_name": vname,
                "tool": "uppaal", "mode": "swta_ctpn", "task": focus_t,
                "Q": "", "Q_max": "", "C": "", "S": "", "R_disp": "",
                "R_disp_min": "", "R_disp_max": "", "R_disp_interval": "",
                "raw_dbm_min": umin, "raw_dbm_max": umax, "raw_dbm_wcrt": fmt_interval(umin, umax),
                "path_lp_min": umin, "path_lp_max": umax, "path_lp_wcrt": fmt_interval(umin, umax),
                "prefix_verified": "",
                "scg_classes": ustored, "scg_edges": uexpl,
                "scg_table_bytes": "", "peak_rss_kb": ures["peak_rss_kb"],
                "scg_build_ms": "", "engine_ms": ures["wall_ms"],
                "cpu_ms": ures["cpu_ms"], "wall_ms": ures["wall_ms"],
                "status": ures["status"],
                "diagnostic_note": unote,
            })

    CSV_DIR.mkdir(parents=True, exist_ok=True)
    csv_path = CSV_DIR / "E3_huawei6_all_variants.csv"
    fieldnames = [
        "variant_id", "family", "variant_name", "tool", "mode", "task",
        "Q", "Q_max", "C", "S", "R_disp", "R_disp_min", "R_disp_max", "R_disp_interval",
        "raw_dbm_min", "raw_dbm_max", "raw_dbm_wcrt",
        "path_lp_min", "path_lp_max", "path_lp_wcrt", "prefix_verified",
        "scg_classes", "scg_edges", "scg_table_bytes", "peak_rss_kb",
        "scg_build_ms", "engine_ms", "cpu_ms", "wall_ms", "status", "diagnostic_note",
    ]
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(rows)
    print(f"\nSaved {csv_path} ({len(rows)} rows)", flush=True)


if __name__ == "__main__":
    main()
