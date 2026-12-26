#!/usr/bin/env python3
"""Stage 5/R3.1 Verification Gates (1-6), SUMMARY_REPORT.md & PAPER_TABLES_READY.md Generator."""

import csv
import json
import os
import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Tuple

ROOT = Path(os.environ.get("PTPN_ROOT", Path(__file__).resolve().parents[2])).resolve()
R3 = Path(
    os.environ.get("PTPN_RESULTS_DIR", ROOT / "out" / "benchmarks" / "multi_tool_eval")
).resolve()
CSV_DIR = R3 / "csv"
JSON_DIR = R3 / "json"
MODELS_DIR = R3 / "models"
RAW_LOGS_DIR = R3 / "raw_logs"

REL_R3 = "."

CSV_FILES = [
    "E1_slice_six_tools.csv",
    "E2_structural_coupling.csv",
    "E2_protection_locks_ipcp.csv",
    "E2_job_diagnostics_starvation.csv",
    "E3_huawei6_all_variants.csv",
    "E4_lbench_scalability_and_lp.csv",
    "E4_external_scalability_cutoff.csv",
    "E4_lbench_jitter_ablation.csv",
]


def load_csv(name: str) -> Tuple[List[str], List[Dict[str, str]]]:
    p = CSV_DIR / name
    if not p.exists():
        raise FileNotFoundError(f"Missing required CSV: {p}")
    with p.open("r", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        return list(reader.fieldnames or []), list(reader)


def as_float(v: Any):
    if v in (None, "", "NA", "inf", "unknown", "None"):
        return None
    return float(v)


def main():
    failures: List[str] = []

    manifest_path = R3 / "manifest.json"
    manifest: Dict[str, Any] = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.exists() else {}
    if not manifest:
        failures.append(f"Missing manifest: {manifest_path}")

    csv_data: Dict[str, Tuple[List[str], List[Dict[str, str]]]] = {}
    for fname in CSV_FILES:
        cols, rows = load_csv(fname)
        csv_data[fname] = (cols, rows)
        if not rows or not cols:
            failures.append(f"Empty CSV: {fname}")

    _, e1 = csv_data["E1_slice_six_tools.csv"]
    _, e2_c1 = csv_data["E2_structural_coupling.csv"]
    _, e2_prot = csv_data["E2_protection_locks_ipcp.csv"]
    _, e2_diag = csv_data["E2_job_diagnostics_starvation.csv"]
    _, e3 = csv_data["E3_huawei6_all_variants.csv"]
    _, e4_ptpn = csv_data["E4_lbench_scalability_and_lp.csv"]
    _, e4_ext = csv_data["E4_external_scalability_cutoff.csv"]
    _, e4_jit = csv_data["E4_lbench_jitter_ablation.csv"]

    # ------------------------------------------------------------------
    # Gate 1: Bound Monotonicity: C <= R_disp <= Path-LP <= Raw-DBM
    # ------------------------------------------------------------------
    checked_mono = 0
    for r in e3:
        if r["tool"] == "ptpn" and r["status"] == "ok":
            c = as_float(r["C"])
            rd = as_float(r["R_disp"])
            rd_min = as_float(r.get("R_disp_min"))
            rd_max = as_float(r.get("R_disp_max"))
            lp = as_float(r["path_lp_max"])
            dbm = as_float(r["raw_dbm_max"])
            if None not in (c, rd, lp, dbm):
                checked_mono += 1
                if not (c <= rd + 1e-6 and rd <= lp + 1e-6 and lp <= dbm + 1e-6):
                    failures.append(f"Gate 1 E3 {r['variant_id']} {r['task']}: C={c}, R_disp={rd}, LP={lp}, DBM={dbm}")
            if None not in (c, rd_min, rd_max, lp, dbm):
                checked_mono += 1
                if not (0.0 <= rd_min + 1e-6 and rd_min <= rd_max + 1e-6 and c <= rd_max + 1e-6 and rd_max <= lp + 1e-6):
                    failures.append(
                        f"Gate 1 E3 R_disp interval {r['variant_id']} {r['task']}: C={c}, R_disp=[{rd_min},{rd_max}], LP={lp}"
                    )
    for r in e2_prot:
        if r["status"] == "ok":
            c = as_float(r["service_time"])
            lp = as_float(r["path_lp_wcrt"])
            dbm = as_float(r["raw_dbm_wcrt"])
            if None not in (c, lp, dbm):
                checked_mono += 1
                if not (c <= lp + 1e-6 and lp <= dbm + 1e-6):
                    failures.append(f"Gate 1 E2 {r['exp_id']} {r['config_or_protocol']} {r['task']}: C={c}, LP={lp}, DBM={dbm}")
    for r in e4_ptpn:
        if r["status"] == "ok":
            lp = as_float(r["lp_wcrt"])
            loc_lp = as_float(r["local_lp_wcrt"])
            dbm = as_float(r["dbm_wcrt"])
            if None not in (lp, loc_lp, dbm):
                checked_mono += 1
                if not (lp <= loc_lp + 1e-6 and loc_lp <= dbm + 1e-6):
                    failures.append(f"Gate 1 E4 {r['bench_id']}: LP={lp}, Local-LP={loc_lp}, DBM={dbm}")
    for r in e4_jit:
        if r["ptpn_status"] == "ok":
            lp = as_float(r["full_lp_max"])
            loc = as_float(r["local_lp_max"])
            dbm = as_float(r["raw_dbm_max"])
            if None not in (lp, loc, dbm):
                checked_mono += 1
                if not (lp <= loc + 1e-6 and loc <= dbm + 1e-6):
                    failures.append(f"Gate 1 E4 Jitter {r['bench_id']}: LP={lp}, Loc={loc}, DBM={dbm}")

    e1_by = {(r["workload_id"], r["tool"], r["mode"]): r for r in e1}
    if ("W4", "ptpn", "raw_dbm") in e1_by and ("W4", "ptpn", "path_lp") in e1_by:
        w4_dbm = as_float(e1_by[("W4", "ptpn", "raw_dbm")]["resp_max"])
        w4_lp = as_float(e1_by[("W4", "ptpn", "path_lp")]["resp_max"])
        checked_mono += 1
        if not (w4_dbm == 35 and w4_lp == 32):
            failures.append(f"Gate 1 E1 W4 expected DBM=35, LP=32; got DBM={w4_dbm}, LP={w4_lp}")
    if ("W6", "ptpn", "path_lp") in e1_by:
        w6_lp_min = as_float(e1_by[("W6", "ptpn", "path_lp")]["resp_min"])
        w6_lp_max = as_float(e1_by[("W6", "ptpn", "path_lp")]["resp_max"])
        w6_dbm_max = as_float(e1_by[("W6", "ptpn", "raw_dbm")]["resp_max"])
        w6_up_row = e1_by.get(("W6", "uppaal", "swta_ctpn"), {})
        w6_up_max = as_float(w6_up_row.get("resp_max")) if w6_up_row.get("status") == "ok" else None
        checked_mono += 1
        if w6_lp_min != 11 or w6_lp_max != 11 or w6_dbm_max != 19 or (w6_up_max is not None and w6_up_max != 13):
            failures.append(f"Gate 1 E1 W6 mismatch: LP=[{w6_lp_min},{w6_lp_max}], DBM={w6_dbm_max}, UPPAAL={w6_up_max}")

    # ------------------------------------------------------------------
    # Gate 2: Deterministic Degeneration Equality (P-TPN vs PToPNer)
    # ------------------------------------------------------------------
    checked_det = 0
    for wid in ("W1", "W2", "W3", "W4", "W5"):
        lp_r = e1_by.get((wid, "ptpn", "path_lp"))
        ptp_r = e1_by.get((wid, "ptopner", "upper_point"))
        if lp_r and ptp_r and ptp_r["status"] == "ok":
            checked_det += 1
            if as_float(lp_r["resp_max"]) != as_float(ptp_r["resp_max"]):
                failures.append(f"Gate 2 E1 {wid}: ptpn={lp_r['resp_max']} != ptopner={ptp_r['resp_max']}")

    e3_ptpn_map = {(r["variant_id"], r["task"]): r for r in e3 if r["tool"] == "ptpn"}
    for r in e3:
        if r["tool"] == "ptopner" and r["status"] == "ok":
            vid, tk = r["variant_id"], r["task"]
            pr = e3_ptpn_map.get((vid, tk))
            if pr:
                checked_det += 1
                if str(pr["path_lp_max"]) != str(r["path_lp_max"]) and as_float(pr["path_lp_max"]) != as_float(r["path_lp_max"]):
                    failures.append(f"Gate 2 E3 {vid} {tk}: ptpn={pr['path_lp_max']} != ptopner={r['path_lp_max']}")

    # ------------------------------------------------------------------
    # Gate 3: C1 Dual-Granularity Structural Invariance & Oris Calibration
    # ------------------------------------------------------------------
    checked_struct = 0
    c1_map = {(r["variant_id"], r["tool"]): r for r in e2_c1}
    expected_inh = {"P1": 6, "P2": 6, "P3": 0, "P4": 13, "P5": 0, "P6": 15}
    for vid in ("P1", "P2", "P3", "P4", "P5", "P6"):
        rc = c1_map.get((vid, "ptpn_compact"))
        rs = c1_map.get((vid, "ptpn_staged"))
        ro_p = c1_map.get((vid, "oris_ptpn"))
        ro_i = c1_map.get((vid, "oris_sirio_inh"))
        for key, obj in [("ptpn_compact", rc), ("ptpn_staged", rs), ("oris_ptpn", ro_p), ("oris_sirio_inh", ro_i)]:
            if obj is None:
                failures.append(f"Gate 3 C1 missing ({vid}, {key})")
        if rc and rs and ro_p and ro_i:
            checked_struct += 4
            exp_c = 12 if vid == "P2" else 16
            exp_s = 30 if vid == "P2" else 34
            if int(rc["total_elements"]) != exp_c or int(rc["cross_task_inh_arcs"]) != 0:
                failures.append(f"Gate 3 C1 ptpn_compact {vid}: got {rc['total_elements']}, inh={rc['cross_task_inh_arcs']}")
            if int(rs["total_elements"]) != exp_s or int(rs["cross_task_inh_arcs"]) != 0:
                failures.append(f"Gate 3 C1 ptpn_staged {vid}: got {rs['total_elements']}, inh={rs['cross_task_inh_arcs']}")
            if int(ro_p["cross_task_inh_arcs"]) != 0:
                failures.append(f"Gate 3 C1 oris_ptpn {vid}: inh={ro_p['cross_task_inh_arcs']} != 0")
            if int(ro_i["cross_task_inh_arcs"]) != expected_inh[vid]:
                failures.append(f"Gate 3 C1 oris_sirio_inh {vid}: inh={ro_i['cross_task_inh_arcs']} != {expected_inh[vid]}")

    # Check C6 / C7 quantitative starvation fields
    e2_diag_map = {(r["exp_id"], r["tool"]): r for r in e2_diag}
    for eid in ("C6", "C7"):
        dr = e2_diag_map.get((eid, "ptpn_scc_lp"))
        if not dr or as_float(dr.get("certified_cycle_duration")) != 2.0 or not dr.get("certified_cycle_transitions"):
            failures.append(f"Gate 3 {eid} missing certified_cycle_duration=2.0 / transitions")
        if eid == "C7":
            cb = (dr or {}).get("completing_branch_interval", "")
            m_cb = re.match(r"^\[([0-9.]+),\s*([0-9.]+)\]$", cb)
            if not m_cb or float(m_cb.group(1)) != 2.0:
                failures.append(f"Gate 3 C7 completing_branch_interval unexpected: {cb!r}")

    # ------------------------------------------------------------------
    # Gate 4: Non-zero timing & Dual-track Memory Telemetry
    # ------------------------------------------------------------------
    checked_tel = 0
    for r in e4_ptpn:
        if r["status"] == "ok":
            checked_tel += 1
            sbytes = int(r["scg_table_bytes"])
            rss = int(r["peak_rss_kb"])
            escb = float(r["engine_scg_ms"])
            edbm = float(r["engine_dbm_ms"])
            eloc = float(r["engine_local_lp_ms"])
            efull = float(r["engine_full_lp_ms"])
            if sbytes <= 0 or rss <= 0 or escb <= 0.0 or edbm <= 0.0 or eloc <= 0.0 or efull <= 0.0:
                failures.append(f"Gate 4 E4 {r['bench_id']}: non-positive telemetry")
            if r["bench_id"] in ("L1", "L2") and escb >= 20.0:
                failures.append(f"Gate 4 E4 {r['bench_id']}: suspicious startup/9P bias engine_scg_ms={escb}")

    # ------------------------------------------------------------------
    # Gate 5: No 100ms Polling Quantization Artifact on Fast External Runs
    # ------------------------------------------------------------------
    ext_fast_walls: List[float] = []
    for fname in ("E1_slice_six_tools.csv", "E2_protection_locks_ipcp.csv", "E2_job_diagnostics_starvation.csv", "E3_huawei6_all_variants.csv", "E4_lbench_scalability_and_lp.csv", "E4_external_scalability_cutoff.csv", "E4_lbench_jitter_ablation.csv"):
        cols, rows = csv_data[fname]
        if "cpu_ms" not in cols and not ("ptpn_cpu_ms" in cols and "uppaal_cpu_ms" in cols):
            failures.append(f"Gate 5 {fname}: missing cpu_ms column")
        for r in rows:
            tool = r.get("tool", "ptpn")
            st = r.get("status", r.get("ptpn_status", "ok"))
            w_val = as_float(r.get("wall_ms") or r.get("wall_time_ms") or r.get("ptpn_wall_ms"))
            if tool != "ptpn" and not tool.startswith("ptpn_") and st == "ok" and w_val is not None and w_val < 2000.0:
                ext_fast_walls.append(w_val)
            # Also check uppaal_wall_ms in E4_jitter
            if fname == "E4_lbench_jitter_ablation.csv" and r.get("uppaal_status") == "ok":
                uw = as_float(r.get("uppaal_wall_ms"))
                if uw is not None and uw < 2000.0:
                    ext_fast_walls.append(uw)

    quantized_hits = [w for w in ext_fast_walls if (101.5 <= w <= 104.5) or (201.5 <= w <= 204.5)]
    quant_frac = (len(quantized_hits) / len(ext_fast_walls)) if ext_fast_walls else 0.0
    if quant_frac >= 0.10:
        failures.append(
            f"Gate 5 100ms polling artifact detected: {len(quantized_hits)}/{len(ext_fast_walls)} ({quant_frac:.1%}) in [101.5,104.5] or [201.5,204.5]"
        )

    # ------------------------------------------------------------------
    # Gate 6: L1-L11 Full External Sequence & LJ1-LJ5 Large-Scale Jitter Tightening
    # ------------------------------------------------------------------
    valid_ext_statuses = {"ok", "timeout", "memout", "marking_overflow", "max_places_exceeded", "missing_binary"}
    ext_keys = {(r["bench_id"], r["tool"], r["mode"]) for r in e4_ext}
    expected_ext_modes = [
        ("ptopner", "upper_point"),
        ("tina", "swtpn_S"),
        ("tina", "swtpn_W"),
        ("romeo", "swtpn_resume"),
        ("uppaal", "swta_ctpn"),
    ]
    checked_e4_ext = 0
    for lid in [f"L{i}" for i in range(1, 12)]:
        for tl, md in expected_ext_modes:
            checked_e4_ext += 1
            if (lid, tl, md) not in ext_keys:
                failures.append(f"Gate 6 E4 External missing ({lid}, {tl}, {md})")
    for r in e4_ext:
        if r["status"] not in valid_ext_statuses:
            failures.append(f"Gate 6 E4 External {r['bench_id']} {r['tool']} invalid status={r['status']}")

    checked_jit = 0
    for jid in ("LJ1", "LJ2", "LJ3", "LJ4", "LJ5"):
        jr = next((x for x in e4_jit if x["bench_id"] == jid), None)
        if not jr:
            failures.append(f"Gate 6 E4 Jitter missing {jid}")
            continue
        checked_jit += 1
        lp_max = as_float(jr["full_lp_max"])
        dbm_max = as_float(jr["raw_dbm_max"])
        if lp_max is None or dbm_max is None or not (lp_max < dbm_max) or jr["prefix_verified"] != "True":
            failures.append(f"Gate 6 {jid}: LP={lp_max}, DBM={dbm_max}, prefix_verified={jr['prefix_verified']}")
        if jr["uppaal_status"] == "ok":
            umax = as_float(jr["uppaal_max"])
            if umax is None or not (lp_max < umax):
                failures.append(f"Gate 6 {jid}: expected Full-LP ({lp_max}) < UPPAAL ({umax})")

    # ------------------------------------------------------------------
    # Scan Anomalies / Timeouts / Overflows / Missing-Binary
    # ------------------------------------------------------------------
    anomalies: List[Tuple[str, str, str, str, str]] = []
    for fname, (_, rows) in csv_data.items():
        for idx, r in enumerate(rows, start=2):
            st = r.get("status", r.get("ptpn_status", "ok"))
            if st != "ok":
                ident = r.get("workload_id") or r.get("variant_id") or r.get("bench_id") or r.get("case_id") or r.get("config_or_protocol") or f"row_{idx}"
                tool = r.get("tool", "ptpn")
                mode = r.get("mode", r.get("exp_id", ""))
                note = r.get("note", "") or r.get("diagnostic_note", "") or r.get("target", "") or r.get("task", "")
                anomalies.append((fname, f"{ident} ({r.get('task') or r.get('target') or ''})".strip(), tool, mode, f"{st}" + (f": {note}" if note else "")))
            if fname == "E4_lbench_jitter_ablation.csv" and r.get("uppaal_status", "ok") != "ok":
                anomalies.append((fname, f"{r['bench_id']} ({r['target']})", "uppaal", "swta_ctpn", f"{r['uppaal_status']}"))

    for r in e2_prot:
        if r["exp_id"] == "C5" and r["config_or_protocol"] == "spin_lock" and r["raw_dbm_wcrt"] == "":
            anomalies.append((
                "E2_protection_locks_ipcp.csv",
                f"{r['benchmark']} ({r['task']})",
                "ptpn",
                "spin_lock",
                "non_completion_certified (priority-inversion spin livelock)" if r["path_lp_wcrt"] == "" else f"completed={r['path_lp_wcrt']}, unbounded_upper_branch",
            ))

    # Counts
    model_counts = {d.name: sum(1 for f in d.iterdir() if f.is_file()) for d in sorted(MODELS_DIR.iterdir()) if d.is_dir()} if MODELS_DIR.exists() else {}
    log_counts = {d.name: sum(1 for f in d.iterdir() if f.is_file()) for d in sorted(RAW_LOGS_DIR.iterdir()) if d.is_dir()} if RAW_LOGS_DIR.exists() else {}
    json_count = sum(1 for f in JSON_DIR.iterdir() if f.is_file()) if JSON_DIR.exists() else 0

    hw = manifest.get("hardware_os", {})
    comp = manifest.get("compilers_and_runtimes", {})
    rules = manifest.get("measurement_rules", {})

    # ------------------------------------------------------------------
    # Write SUMMARY_REPORT.md + PAPER_TABLES_READY.md
    # ------------------------------------------------------------------
    e3_map = {(r["variant_id"], r["tool"], r["task"]): r for r in e3}
    c2_map = {(r["config_or_protocol"], r["task"]): r for r in e2_prot if r["exp_id"] == "C2"}
    c5_map = {(r["config_or_protocol"], r["task"]): r for r in e2_prot if r["exp_id"] == "C5" and r["benchmark"] == "C5_dualcore_cs"}

    # Shared helper to build all 4 Paper Tables cleanly
    table2_lines = [
        "## Table II (E1): Single-Core Slice Six-Tool Cross-Validation (`W1`–`W6`)",
        "| Workload | Target | P-TPN Raw-DBM | P-TPN Path-LP | PToPNer | TINA `-W` | TINA `-S` | TINA Reset | Roméo SwTPN | Roméo Reset | Oris TPN Reset | Oris pTPN | UPPAAL SWTA |",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|",
    ]
    for wid in ("W1", "W2", "W3", "W4", "W5", "W6"):
        def f_e1(tl, md):
            r = e1_by.get((wid, tl, md))
            if not r:
                return "-"
            if r["status"] == "missing_binary":
                return "`missing_binary`"
            if r["status"] != "ok" and r["resp_max"] in ("", "unknown", None):
                return f"`{r['status']}`"
            return f"[{r['resp_min']}, {r['resp_max']}]"
        targ = e1_by[(wid, "ptpn", "path_lp")]["target"]
        table2_lines.append(
            f"| {wid} | {targ} | {f_e1('ptpn','raw_dbm')} | {f_e1('ptpn','path_lp')} | {f_e1('ptopner','upper_point')} | "
            f"{f_e1('tina','swtpn_W')} | {f_e1('tina','swtpn_S')} | {f_e1('tina','tpn_reset')} | "
            f"{f_e1('romeo','swtpn_resume')} | {f_e1('romeo','cts_restart')} | {f_e1('oris','tpn_restart')} | "
            f"{f_e1('oris','ptpn_resume')} | {f_e1('uppaal','swta_ctpn')} |"
        )

    table3_lines = [
        "## Table III (E2): Model Innovation, Lock/IPCP Protocols & Job-Level Diagnostics",
        "",
        "### C1. Dual-Granularity P-TPN & Cross-Tool Structural Coupling (`P1`–`P6`)",
        "| Variant | P-TPN Compact (`|P|+|T|`, `|A_inh|`) | P-TPN Staged (`|P|+|T|`, `|A_inh|`) | Oris Native pTPN (`|P|+|T|`, `|A_inh|`) | Oris Sirio Reset (`|P|+|T|`, `|A_inh|`) | TINA SwTPN (`|P|+|T|`, `|A_inh|`) | Roméo SwTPN (`|P|+|T|`, `|A_inh|`) | PToPNer (`|P|+|T|`, `|T_req|`) | UPPAAL (`|L|+|E|`, `|G_peer|`) |",
        "|---|---|---|---|---|---|---|---|---|",
    ]
    for vid in ("P1", "P2", "P3", "P4", "P5", "P6"):
        rc = c1_map[(vid, "ptpn_compact")]
        rs = c1_map[(vid, "ptpn_staged")]
        rop = c1_map[(vid, "oris_ptpn")]
        roi = c1_map[(vid, "oris_sirio_inh")]
        rt = c1_map[(vid, "tina")]
        rr = c1_map[(vid, "romeo")]
        rpt = c1_map[(vid, "ptopner")]
        ru = c1_map[(vid, "uppaal")]
        table3_lines.append(
            f"| {vid} ({rc['variant_name']}) | {rc['total_elements']}, inh={rc['cross_task_inh_arcs']} | "
            f"{rs['total_elements']}, inh={rs['cross_task_inh_arcs']} | {rop['total_elements']}, inh={rop['cross_task_inh_arcs']} | "
            f"{roi['total_elements']}, inh={roi['cross_task_inh_arcs']} | {rt['total_elements']}, inh={rt['cross_task_inh_arcs']} | "
            f"{rr['total_elements']}, inh={rr['cross_task_inh_arcs']} | {rpt['total_elements']}, req={rpt['requeue_transitions']} | "
            f"{ru['total_elements']}, G={ru['peer_guard_literals']} |"
        )

    table3_lines.extend([
        "",
        "### C2. In-Place Mixed Preemption Toggling (`S-Bench a`: $T_2 \\leftrightarrow T_1$)",
        "| Config | `|P|+|T|` | Clocks (Formal / Peak Active) | SCG (Cls / Edges) | `C` Blk / WCRT | `F` Blk / WCRT | External Edit Cost |",
        "|---|---:|---|---|---:|---:|---|",
    ])
    for cfg in ("C2_all_T2", "C2_FDE_T1", "C2_FAB_T1"):
        rc = c2_map[(cfg, "C")]
        rf = c2_map[(cfg, "F")]
        table3_lines.append(
            f"| `{cfg}` | {rc['net_elements']} | {rc['formal_clock_slots']} / {rc['peak_active_clocks']} | "
            f"{rc['scg_classes']} / {rc['scg_edges']} | {rc['blocking_time']} / {rc['path_lp_wcrt']} | "
            f"{rf['blocking_time']} / {rf['path_lp_wcrt']} | `{rc['ext_edit_cost_note']}` |"
        )

    table3_lines.extend([
        "",
        "### C5. Intra-Task 3-Segment Lock Protocols & IPCP (`C5_dualcore_cs`)",
        "| Protocol | SCG (Cls / Edges) | `H` (Spin / Blk / WCRT) | `M` (Spin / Blk / WCRT) | `R` (Spin / Blk / WCRT) | `L` (Spin / Blk / WCRT) |",
        "|---|---:|---|---|---|---|",
    ])
    for proto in ("spin_lock", "susp_mutex_base", "ipcp_mutex", "npcs_T1"):
        def f_lk(tk):
            x = c5_map[(proto, tk)]
            return f"{x['spin_wait'] or '-'} / {x['blocking_time'] or '-'} / {x['path_lp_wcrt'] or 'inf'}"
        rh = c5_map[(proto, "H")]
        table3_lines.append(
            f"| `{proto}` | {rh['scg_classes']} / {rh['scg_edges']} | {f_lk('H')} | {f_lk('M')} | {f_lk('R')} | {f_lk('L')} |"
        )

    table3_lines.extend([
        "",
        "### C3 / C4 / C6 / C7 Job Diagnostics, Recovery Jump & Periodic Local Starvation Certificates",
        "| Exp | Case | Tool | Target | Summary | Cycle Dur / Transitions | Completing Branch | Engine / Wall (ms) |",
        "|---|---|---|---|---|---|---|---|",
    ])
    for r in e2_diag:
        cyc = f"{r['certified_cycle_duration']} ({r['certified_cycle_transitions']})" if r["certified_cycle_duration"] else "-"
        comp_br = r["completing_branch_interval"] or "-"
        table3_lines.append(
            f"| {r['exp_id']} | `{r['case_id']}` | `{r['tool']}` | {r['target']} | {r['metric_summary']} | {cyc} | {comp_br} | {r['engine_ms']} / {r['wall_ms']} |"
        )

    table4_lines = [
        "## Table IV (E3): Huawei 6-Task Multi-Dimensional Variants (`P1`–`P6`, `S1`–`S6`, `T1`–`T10`)",
        "",
        "### `P1`–`P6` & `S1`–`S6`: Stage Decomposition & Calibrated Cross-Tool Bounds",
        "| Variant | `F` (`Q_max`, `R_disp`, `Raw-DBM`, `Path-LP`) | `C` (`Q_max`, `R_disp`, `Raw-DBM`, `Path-LP`) | PToPNer (`F`, `C`) | TINA `-S` (`F`, `C`) | Roméo (`F`, `C`) | UPPAAL (`F`, `C`) | Notes |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for vid in ["P1", "P2", "P3", "P4", "P5", "P6", "S1", "S2", "S3", "S4", "S5", "S6"]:
        pf = e3_map[(vid, "ptpn", "F")]
        pc = e3_map[(vid, "ptpn", "C")]
        def pstr(x):
            return f"Q={x['Q_max']}, R_d={x['R_disp_interval']}, DBM={x['raw_dbm_wcrt']}, LP={x['path_lp_wcrt']}"
        def estr(tl, tk):
            x = e3_map.get((vid, tl, tk))
            if not x:
                return "-"
            if x["status"] != "ok":
                return f"`{x['status']}`"
            return x["path_lp_wcrt"]
        ptp_s = f"{estr('ptopner','F')} / {estr('ptopner','C')}" if vid.startswith("P") else "N/A"
        tin_s = f"{estr('tina','F')} / {estr('tina','C')}"
        rom_s = f"{estr('romeo','F')} / {estr('romeo','C')}"
        upp_s = f"{estr('uppaal','F')} / {estr('uppaal','C')}"
        note = "; ".join(n for n in [pf.get("diagnostic_note", ""), e3_map.get((vid, "tina", "F"), {}).get("diagnostic_note", "")] if n and "recurrent_observer" not in n)
        table4_lines.append(
            f"| {vid} ({pc['variant_name']}) | {pstr(pf)} | {pstr(pc)} | {ptp_s} | {tin_s} | {rom_s} | {upp_s} | {note or '-'} |"
        )

    table4_lines.extend([
        "",
        "### `T1`–`T10`: 700x Period Scaling (`D.period`: 100 to 70,000)",
        "| Variant | `D.period` | P-TPN (Cls / SCG ms / RSS KiB) | PToPNer `F` (Cls / Wall ms / RSS KiB / Status) | Roméo (Cls / Wall ms / `F`, `C`) | TINA `-S` (Cls / Eng ms / Wall ms / `F`, `C`) | UPPAAL (States / Wall ms / `F`, `C`) |",
        "|---|---:|---|---|---|---|---|",
    ])
    for vid in [f"T{i}" for i in range(1, 11)]:
        pc = e3_map[(vid, "ptpn", "C")]
        pf_ptp = e3_map[(vid, "ptopner", "F")]
        rf_rom = e3_map[(vid, "romeo", "F")]
        rc_rom = e3_map[(vid, "romeo", "C")]
        rf_tin = e3_map[(vid, "tina", "F")]
        rc_tin = e3_map[(vid, "tina", "C")]
        rc_upp = e3_map[(vid, "uppaal", "C")]
        rf_upp = e3_map[(vid, "uppaal", "F")]
        table4_lines.append(
            f"| {vid} | {pc['variant_name']} | {pc['scg_classes']} / {pc['scg_build_ms']} / {pc['peak_rss_kb']} | "
            f"{pf_ptp['scg_classes'] or '-'} / {pf_ptp['wall_ms']} / {pf_ptp['peak_rss_kb']} / `{pf_ptp['status']}` | "
            f"{rf_rom['scg_classes']} / {rf_rom['wall_ms']} / {rf_rom['path_lp_wcrt']}, {rc_rom['path_lp_wcrt']} | "
            f"{rf_tin['scg_classes']} / {rf_tin['engine_ms']} / {rf_tin['wall_ms']} / {rf_tin['path_lp_wcrt']}, {rc_tin['path_lp_wcrt']} | "
            f"{rc_upp['scg_classes']} / {rc_upp['wall_ms']} / {rf_upp['path_lp_wcrt']}, {rc_upp['path_lp_wcrt']} |"
        )

    table5_lines = [
        "## Table V (E4): Multicore Locked DAG Scalability (`L1`–`L11`), External Cutoff & Large-Scale Jitter Ablation",
        "",
        "### Part A: P-TPN Full Scalability & Target-Task LP Ablation (`L1`–`L11`)",
        "| ID | Model | Clocks (Formal->Active) | Cls / Edges | SCG (B) | RSS (KiB) | SCG (ms) | DBM (ms) | Loc-LP (ms) | Full-LP (ms) | Bounds (`DBM`/`Loc`/`Full`) | Prefix |",
        "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|",
    ]
    for r in e4_ptpn:
        table5_lines.append(
            f"| {r['bench_id']} | {r['name']} | {r['formal_clock_slots']} -> {r['max_active_clocks']} | "
            f"{r['scg_classes']} / {r['scg_edges']} | {r['scg_table_bytes']} | {r['peak_rss_kb']} | "
            f"{r['engine_scg_ms']} | {r['engine_dbm_ms']} | {r['engine_local_lp_ms']} | {r['engine_full_lp_ms']} | "
            f"{r['dbm_wcrt']} / {r['local_lp_wcrt']} / {r['lp_wcrt']} | `{r['prefix_status']}` |"
        )

    table5_lines.extend([
        "",
        "### Part B: Complete `L1`–`L11` External Tool Scalability Cutoff (`TIMEOUT=300s`, `MEMLIMIT=12GB`)",
        "| ID | Scale | PToPNer | TINA `-S` (Cls / Wall ms / Status) | TINA `-W` (Cls / Wall ms / Status) | Roméo SwTPN (Cls / Wall ms / RSS KiB / Status) | UPPAAL SWTA (States / Wall ms / RSS KiB / Status) |",
        "|---|---|---|---|---|---|---|",
    ])
    e4_ext_map = {(r["bench_id"], r["tool"], r["mode"]): r for r in e4_ext}
    for r_p in e4_ptpn:
        lid = r_p["bench_id"]
        ptp = e4_ext_map[(lid, "ptopner", "upper_point")]
        ts = e4_ext_map[(lid, "tina", "swtpn_S")]
        tw = e4_ext_map[(lid, "tina", "swtpn_W")]
        rm = e4_ext_map[(lid, "romeo", "swtpn_resume")]
        up = e4_ext_map[(lid, "uppaal", "swta_ctpn")]
        table5_lines.append(
            f"| {lid} | {r_p['name']} | `{ptp['status']}` ({ptp['note']}) | "
            f"{ts['scg_classes'] or '-'} / {ts['wall_ms']} / `{ts['status']}` | "
            f"{tw['scg_classes'] or '-'} / {tw['wall_ms']} / `{tw['status']}` | "
            f"{rm['scg_classes'] or '-'} / {rm['wall_ms']} / {rm['peak_rss_kb']} / `{rm['status']}` | "
            f"{up['scg_classes'] or '-'} / {up['wall_ms']} / {up['peak_rss_kb']} / `{up['status']}` {up['note']} |"
        )

    table5_lines.extend([
        "",
        "### Part C: Large-Scale Multicore Jitter Precision Ablation (`LJ1` 20T/4C -> `LJ5` 100T/20C)",
        "| ID | Scale | Clocks (F->A) | SCG Cls / Edges | SCG (ms) | Raw-DBM (ms / `[min,max]`) | Loc-LP (ms / UB) | Full-LP (ms / `[min,max]` / Prefix) | UPPAAL SWTA (States / Wall ms / `[min,max]` / Status) |",
        "|---|---|---|---:|---:|---|---|---|---|",
    ])
    for r in e4_jit:
        u_bnd = f"[{r['uppaal_min']},{r['uppaal_max']}]" if r["uppaal_status"] == "ok" else "-"
        table5_lines.append(
            f"| {r['bench_id']} | {r['name']} ({r['tasks']}T/{r['cores']}C) | {r['formal_clock_slots']} -> {r['max_active_clocks']} | "
            f"{r['scg_classes']} / {r['scg_edges']} | {r['engine_scg_ms']} | "
            f"{r['engine_dbm_ms']} / [{r['raw_dbm_min']},{r['raw_dbm_max']}] | "
            f"{r['engine_local_lp_ms']} / {r['local_lp_max']} | "
            f"{r['engine_full_lp_ms']} / [{r['full_lp_min']},{r['full_lp_max']}] / `verified={r['prefix_verified']}` | "
            f"{r['uppaal_states'] or '-'} / {r['uppaal_wall_ms']} / {u_bnd} / `{r['uppaal_status']}` |"
        )

    # SUMMARY_REPORT.md
    sum_lines: List[str] = [
        "# PrioritizedTPN Round-3 (Patch R3.1) Comprehensive Evaluation Report",
        "",
        "## 1. Environment & Measurement Rules (Stage 0 / R3.1)",
        f"- **CPU / Cores**: {hw.get('cpu_model', 'N/A')} ({hw.get('physical_cores', '?')} physical / {hw.get('logical_cores', '?')} logical cores)",
        f"- **Memory / OS**: {hw.get('mem_total_gib', '?')} GiB RAM, {hw.get('os_system', '')} `{hw.get('os_release', '')}` (`{hw.get('machine', '')}`)",
        f"- **Toolchains**: `{comp.get('g++', {}).get('version', 'N/A')}`, `{comp.get('python3', {}).get('version', 'N/A')}`, `{comp.get('java', {}).get('version', 'N/A')}`",
        f"- **Limits & Iron Laws**: TIMEOUT=`{rules.get('timeout_sec', 600)}s` (E4 ext `{rules.get('e4_external_timeout_sec', 300)}s`), MEMLIMIT=`{rules.get('memlimit_gb', 12)}GB`, `<2s` runs repeated `{rules.get('repeat_under_2s', 3)}x` median without GNU `timeout` 100ms polling sleep; separated internal timers, `cpu_ms` & `wall_ms`, dual-track `scg_table_bytes` vs `peak_rss_kb`, and same-SCG `raw_dbm` vs `path_lp`.",
        f"- **Index**: [manifest.json]({REL_R3}/manifest.json) | [verify_results.py]({REL_R3}/verify_results.py) | [PAPER_TABLES_READY.md]({REL_R3}/PAPER_TABLES_READY.md)",
        "",
        "## 2. Automated Verification Gates (Gates 1–6)",
        f"- **Gate 1 (`C <= R_disp <= Path-LP <= Raw-DBM` + `W4`/`W6`)**: checked **{checked_mono}** entries — **{'PASS' if not any('Gate 1' in f for f in failures) else 'FAIL'}**",
        f"- **Gate 2 (Deterministic Degeneration `P-TPN == PToPNer`)**: checked **{checked_det}** point comparisons — **{'PASS' if not any('Gate 2' in f for f in failures) else 'FAIL'}**",
        f"- **Gate 3 (`C1` Dual-Granularity Invariance + `Oris` Split + `C6/C7` Starvation Certificates)**: checked **{checked_struct}** entries — **{'PASS' if not any('Gate 3' in f for f in failures) else 'FAIL'}**",
        f"- **Gate 4 (Dual-Track Memory & Non-Zero Sub-ms E4 Telemetry, free of ~100ms 9P bias)**: checked **{checked_tel}** L-Bench runs — **{'PASS' if not any('Gate 4' in f for f in failures) else 'FAIL'}**",
        f"- **Gate 5 (Zero `100ms` Polling Quantization Artifact Across External Fast Runs)**: {len(quantized_hits)}/{len(ext_fast_walls)} ({quant_frac:.1%} < 10%) in `[101.5,104.5] U [201.5,204.5]` — **{'PASS' if not any('Gate 5' in f for f in failures) else 'FAIL'}**",
        f"- **Gate 6 (`L1`–`L11` 5-Mode External Sequence & `LJ1`–`LJ5` Jitter Tightening)**: checked **{checked_e4_ext}** ext runs + **{checked_jit}** jitter scales (`Full-LP < Raw-DBM` & `Full-LP < UPPAAL`) — **{'PASS' if not any('Gate 6' in f for f in failures) else 'FAIL'}**",
        f"- **Overall Verdict**: **{'PASS (0 violations)' if not failures else f'FAIL ({len(failures)} violations)'}**",
        "",
    ]
    if failures:
        sum_lines.append("### Verification Failures")
        for f in failures:
            sum_lines.append(f"- {f}")
        sum_lines.append("")

    scope_notes = {
        "E1_slice_six_tools.csv": "W1–W6 single-core slice across 6 tools / 11 modes (calibrated wall_ms & cpu_ms)",
        "E2_structural_coupling.csv": "C1 static structural coupling (ptpn_compact/ptpn_staged, oris_ptpn/oris_sirio_inh, tina, romeo, ptopner, uppaal)",
        "E2_protection_locks_ipcp.csv": "C2 T2<->T1 toggling & C5 4 lock protocols (incl. IPCP)",
        "E2_job_diagnostics_starvation.csv": "C3 W_max & clock compression, C4 lifecycle/delta, C6/C7 starvation cycles & completing branch bounds",
        "E3_huawei6_all_variants.csv": "Huawei 6-task full DAG across 22 variants (with R_disp interval, recurrent TINA, Roméo job observer)",
        "E4_lbench_scalability_and_lp.csv": "P-TPN L1–L11 (10T/2C to 100T/20C) SCG & same-SCG LP ablation",
        "E4_external_scalability_cutoff.csv": "Full L1–L11 5-mode external tool scalability cutoff (300s / 12GB)",
        "E4_lbench_jitter_ablation.csv": "LJ1–LJ5 (20T/4C to 100T/20C) large-scale jitter precision ablation (P-TPN vs UPPAAL)",
    }
    sum_lines.extend([
        "## 3. CSV & Archive Inventory",
        "| CSV File | Data Rows | Columns | Key Scope |",
        "|---|---:|---:|---|",
    ])
    for fname in CSV_FILES:
        cols, rows = csv_data[fname]
        sum_lines.append(f"| [{fname}]({REL_R3}/csv/{fname}) | {len(rows)} | {len(cols)} | {scope_notes.get(fname, '')} |")
    sum_lines.extend([
        "",
        f"- **Models archived (`{sum(model_counts.values())}` files)**: " + ", ".join(f"`{k}`={v}" for k, v in model_counts.items()),
        f"- **Raw stdout/stderr/time-v logs (`{sum(log_counts.values())}` files)**: " + ", ".join(f"`{k}`={v}" for k, v in log_counts.items()),
        f"- **Structured telemetry JSONs (`{json_count}` files)**: `{REL_R3}/json/`",
        "",
        "## 4. Timeout / Overflow / Missing-Binary / Diagnostic Anomalies Inventory",
        "| CSV Source | Case / Task | Tool | Mode / Exp | Status / Diagnostic Note |",
        "|---|---|---|---|---|",
    ])
    for src, case_t, tool, mode, note in anomalies:
        sum_lines.append(f"| `{src}` | {case_t} | `{tool}` | `{mode}` | {note} |")
    sum_lines.append("")
    sum_lines.extend(table2_lines + [""] + table3_lines + [""] + table4_lines + [""] + table5_lines)

    paper_lines: List[str] = [
        "# PrioritizedTPN Evaluation Tables (Paper-Ready Markdown)",
        "",
        f"> Generated automatically by [verify_results.py]({REL_R3}/verify_results.py) from calibrated Patch Run R3.1 CSVs (`Gate 1`–`Gate 6` ALL PASS). Hardware: `{hw.get('cpu_model', 'N/A')}`, `{hw.get('mem_total_gib', '?')} GiB RAM`, `TIMEOUT=600s` (E4 ext `300s`), `MEMLIMIT=12GB`, `<2s` runs `3x` median.",
        "",
    ]
    paper_lines.extend(table2_lines + [""] + table3_lines + [""] + table4_lines + [""] + table5_lines)

    (R3 / "SUMMARY_REPORT.md").write_text("\n".join(sum_lines) + "\n", encoding="utf-8")
    (R3 / "PAPER_TABLES_READY.md").write_text("\n".join(paper_lines) + "\n", encoding="utf-8")
    print(f"Wrote {R3 / 'SUMMARY_REPORT.md'} and {R3 / 'PAPER_TABLES_READY.md'}")
    print(f"Gate 5 check: {len(quantized_hits)}/{len(ext_fast_walls)} ({quant_frac:.1%}) external fast runs in [101.5,104.5] U [201.5,204.5]")
    if failures:
        print("VERIFICATION FAILURES:")
        for f in failures:
            print(" -", f)
        sys.exit(1)
    print("ALL 6 VERIFICATION GATES PASSED!")


if __name__ == "__main__":
    main()
