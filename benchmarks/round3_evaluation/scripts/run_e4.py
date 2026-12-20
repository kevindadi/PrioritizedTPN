#!/usr/bin/env python3
"""Stage 4 (Batch E4 R3.1) -> L1-L11 scalability, full L1-L11 external cutoff, and 20T-100T jitter ablation."""

import csv
import json
import re
import shutil
from pathlib import Path
from typing import Any, Dict, List

from harness import (
    CSV_DIR,
    E4_EXT_TIMEOUT_SEC,
    JSON_DIR,
    MODELS_DIR,
    PTOPNER_BIN,
    RAW_LOGS_DIR,
    ROMEO_BIN,
    ROOT,
    TINA_BIN,
    TINA_ENV,
    VERIFYTA_BIN,
    parse_time_v,
    run_median,
    run_ptpn,
    tool_available,
    uppaal_arg_path,
)
from model_gen import (
    generate_oris_xpn,
    generate_ptopner_ppn,
    generate_romeo_cts,
    generate_tina_net,
    generate_uppaal_swta,
    parse_tdg,
)
from run_e1 import parse_romeo_graph, parse_tina_summary, parse_uppaal_output

L_BENCH_CASES = [
    ("L1", "pipeline-10t-2c", ROOT / "benchmarks/fixtures/l-bench/pipeline-10t-2c.json", "T09"),
    ("L2", "pipeline-20t-4c", ROOT / "benchmarks/fixtures/l-bench/pipeline-20t-4c.json", "T19"),
    ("L3", "pipeline-30t-6c", ROOT / "benchmarks/fixtures/l-bench/pipeline-30t-6c.json", "T29"),
    ("L4", "pipeline-40t-8c", ROOT / "benchmarks/fixtures/l-bench/pipeline-40t-8c.json", "T39"),
    ("L5", "pipeline-40t-8c-5l", ROOT / "benchmarks/fixtures/l-bench/pipeline-40t-8c-5l.json", "T39"),
    ("L6", "pipeline-50t-10c", ROOT / "benchmarks/fixtures/l-bench/pipeline-50t-10c.json", "T49"),
    ("L7", "pipeline-60t-12c", ROOT / "benchmarks/fixtures/l-bench/pipeline-60t-12c.json", "T59"),
    ("L8", "pipeline-70t-14c", ROOT / "benchmarks/fixtures/l-bench/pipeline-70t-14c.json", "T69"),
    ("L9", "pipeline-80t-16c", ROOT / "benchmarks/fixtures/l-bench/pipeline-80t-16c.json", "T79"),
    ("L10", "pipeline-90t-18c", ROOT / "benchmarks/fixtures/l-bench/pipeline-90t-18c.json", "T89"),
    ("L11", "pipeline-100t-20c", ROOT / "benchmarks/fixtures/l-bench/pipeline-100t-20c.json", "T99"),
]

JITTER_BENCH_CASES = [
    ("LJ1", "pipeline-20t-4c-jitter", ROOT / "benchmarks/fixtures/l-bench/pipeline-20t-4c.json", "T19"),
    ("LJ2", "pipeline-40t-8c-jitter", ROOT / "benchmarks/fixtures/l-bench/pipeline-40t-8c.json", "T39"),
    ("LJ3", "pipeline-60t-12c-jitter", ROOT / "benchmarks/fixtures/l-bench/pipeline-60t-12c.json", "T59"),
    ("LJ4", "pipeline-80t-16c-jitter", ROOT / "benchmarks/fixtures/l-bench/pipeline-80t-16c.json", "T79"),
    ("LJ5", "pipeline-100t-20c-jitter", ROOT / "benchmarks/fixtures/l-bench/pipeline-100t-20c.json", "T99"),
]


def run_ptpn_lbench() -> List[Dict[str, Any]]:
    print("\n=== Running E4 Part A: P-TPN L-Bench L1-L11 Scalability (refresh L1-L3 fast telemetry; reuse verified L4-L11) ===", flush=True)
    existing_csv = CSV_DIR / "E4_lbench_scalability_and_lp.csv"
    prev_rows: Dict[str, Dict[str, str]] = {}
    if existing_csv.exists():
        for r in csv.DictReader(existing_csv.open("r", encoding="utf-8")):
            prev_rows[r["bench_id"]] = r

    rows: List[Dict[str, Any]] = []
    for lid, name, src_path, target in L_BENCH_CASES:
        mpath = MODELS_DIR / "ptpn" / f"E4_{lid}_{name}.json"
        mpath.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, mpath)
        tel_p = JSON_DIR / f"E4_{lid}_ptpn.json"
        stderr_p = RAW_LOGS_DIR / "E4" / f"E4_{lid}_ptpn.stderr.log"

        # Re-run fast L1-L3 (< 2s) to clear ~100ms timeout polling bias; reuse verified L4-L11 heavy runs (>11s)
        if lid in ("L1", "L2", "L3") or not tel_p.exists() or lid not in prev_rows:
            print(f"--- E4 P-TPN {lid} ({name}), target={target} (live R3.1 calibration) ---", flush=True)
            res = run_ptpn(
                mpath,
                RAW_LOGS_DIR / "E4" / f"E4_{lid}_ptpn",
                tel_p,
                extra_args=["--timeout", "600", "--max-memory", "12288", "--ablate-target-task", target],
                timeout_sec=620,
                max_states=5000000,
            )
            tel = res.get("telemetry", {})
            timing = tel.get("timing_ms", {})
            ab = tel.get("target_ablation", {})
            rows.append({
                "bench_id": lid,
                "name": name,
                "target": target,
                "mode": "full_exact",
                "net_places": tel.get("net_places", ""),
                "net_transitions": tel.get("net_transitions", ""),
                "net_elements": (tel.get("net_places", 0) + tel.get("net_transitions", 0)) if tel else "",
                "formal_clock_slots": tel.get("formal_clock_slots", ""),
                "max_active_clocks": tel.get("max_active_clocks", ""),
                "scg_classes": tel.get("scg_classes", ""),
                "scg_edges": tel.get("scg_edges", ""),
                "scg_table_bytes": tel.get("scg_table_bytes", ""),
                "peak_rss_kb": res["peak_rss_kb"],
                "engine_scg_ms": round(float(timing.get("scg_build_ms", 0.0)), 2) if timing else "",
                "window_states": ab.get("window_states", ""),
                "window_edges": ab.get("window_edges", ""),
                "engine_dbm_ms": round(float(ab.get("engine_dbm_ms", 0.0)), 4) if ab else "",
                "engine_local_lp_ms": round(float(ab.get("engine_local_lp_ms", 0.0)), 4) if ab else "",
                "engine_full_lp_ms": round(float(ab.get("engine_full_lp_ms", 0.0)), 4) if ab else "",
                "dbm_wcrt": ab.get("dbm_wcrt", ""),
                "local_lp_wcrt": ab.get("local_lp_wcrt", ""),
                "lp_wcrt": ab.get("lp_wcrt", ""),
                "prefix_status": ab.get("prefix_status", ""),
                "prefix_verified": ab.get("prefix_verified", ""),
                "cpu_ms": res["cpu_ms"],
                "wall_time_ms": res["wall_ms"],
                "status": res["status"],
            })
        else:
            pr = dict(prev_rows[lid])
            tv = parse_time_v(stderr_p.read_text(encoding="utf-8")) if stderr_p.exists() else {}
            pr["cpu_ms"] = str(tv.get("cpu_ms", pr.get("wall_time_ms", "")))
            rows.append(pr)
    return rows


def run_external_cutoff() -> List[Dict[str, Any]]:
    print("\n=== Running E4 Part B: External Scalability Cutoff (ALL L1-L11, 300s / 12GB) ===", flush=True)
    rows: List[Dict[str, Any]] = []
    ext_timeout = E4_EXT_TIMEOUT_SEC

    for lid, name, src_path, target in L_BENCH_CASES:
        print(f"--- E4 External {lid} ({name}), target={target} ---", flush=True)
        tdg = parse_tdg(src_path)

        generate_oris_xpn(tdg, MODELS_DIR / "oris" / f"E4_{lid}_{name}.xpn")

        # 1. PToPNer
        ppn_p = MODELS_DIR / "ptopn" / f"E4_{lid}_{name}.ppn"
        ppn_meta = generate_ptopner_ppn(tdg, ppn_p, target_task=target, bound_values=[1000], use_upper=True)
        if not tool_available("ptopner"):
            rows.append({
                "bench_id": lid, "name": name, "tool": "ptopner", "mode": "upper_point",
                "target": target, "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "peak_rss_kb": 0, "status": "missing_binary",
                "note": f"places={ppn_meta['places']} (missing_binary)",
            })
        elif ppn_meta["places"] > 30:
            ptp_res = run_median([str(PTOPNER_BIN), "verify", str(ppn_p), "--json"], RAW_LOGS_DIR / "E4" / f"E4_{lid}_ptopner", timeout_sec=30, use_prlimit=True)
            rows.append({
                "bench_id": lid, "name": name, "tool": "ptopner", "mode": "upper_point",
                "target": target, "scg_classes": "", "scg_edges": "",
                "engine_ms": ptp_res["wall_ms"], "cpu_ms": ptp_res["cpu_ms"], "wall_ms": ptp_res["wall_ms"],
                "peak_rss_kb": ptp_res["peak_rss_kb"], "status": "max_places_exceeded",
                "note": f"places={ppn_meta['places']} > max_places=30",
            })
        else:
            ptp_res = run_median([str(PTOPNER_BIN), "verify", str(ppn_p), "--json"], RAW_LOGS_DIR / "E4" / f"E4_{lid}_ptopner", timeout_sec=ext_timeout, use_prlimit=True)
            rows.append({
                "bench_id": lid, "name": name, "tool": "ptopner", "mode": "upper_point",
                "target": target, "scg_classes": "", "scg_edges": "",
                "engine_ms": ptp_res["wall_ms"], "cpu_ms": ptp_res["cpu_ms"], "wall_ms": ptp_res["wall_ms"],
                "peak_rss_kb": ptp_res["peak_rss_kb"], "status": ptp_res["status"],
                "note": "",
            })

        # 2 & 3. TINA (-S and -W SwTPN)
        for tmode, tflag in [("swtpn_S", "-S"), ("swtpn_W", "-W")]:
            net_p = MODELS_DIR / "tina" / f"E4_{lid}_{name}_{tmode}.net"
            generate_tina_net(tdg, net_p, mode=tmode, observer_task=None, use_bounded_periodic_inh=False)
            if not tool_available("tina"):
                rows.append({
                    "bench_id": lid, "name": name, "tool": "tina", "mode": tmode,
                    "target": target, "scg_classes": "", "scg_edges": "",
                    "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                    "peak_rss_kb": 0, "status": "missing_binary", "note": "missing_binary",
                })
                continue
            tres = run_median(
                [str(TINA_BIN), tflag, "-b", "3", "-t", str(ext_timeout), "-q", str(net_p)],
                RAW_LOGS_DIR / "E4" / f"E4_{lid}_tina_{tmode}",
                timeout_sec=ext_timeout + 5,
                env_extra=TINA_ENV,
                use_prlimit=True,
            )
            t_cls, t_edg, t_eng = parse_tina_summary(tres["stdout"])
            t_st = tres["status"]
            ov_m = re.search(r"marking bound overflow for place (\S+)", tres["stdout"], re.IGNORECASE)
            note = ""
            if ov_m or "marking bound overflow" in tres["stdout"].lower():
                t_st = "marking_overflow"
                note = f"place={ov_m.group(1)}" if ov_m else "marking bound overflow"
            elif "timeout" in tres["stdout"].lower() or tres["status"] == "timeout":
                t_st = "timeout"
            rows.append({
                "bench_id": lid, "name": name, "tool": "tina", "mode": tmode,
                "target": target, "scg_classes": t_cls if t_cls is not None else "", "scg_edges": t_edg if t_edg is not None else "",
                "engine_ms": t_eng if t_eng is not None else tres["wall_ms"],
                "cpu_ms": tres["cpu_ms"], "wall_ms": tres["wall_ms"],
                "peak_rss_kb": tres["peak_rss_kb"], "status": t_st,
                "note": note,
            })

        # 4. Romeo (SwTPN Resume)
        cts_p = MODELS_DIR / "romeo" / f"E4_{lid}_{name}.cts"
        generate_romeo_cts(tdg, cts_p, mode="swtpn_resume", query_lines=None, track_done_tasks=[target], emit_graph=True)
        if not tool_available("romeo"):
            rows.append({
                "bench_id": lid, "name": name, "tool": "romeo", "mode": "swtpn_resume",
                "target": target, "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "peak_rss_kb": 0, "status": "missing_binary", "note": "missing_binary",
            })
        else:
            rres = run_median(
                [str(ROMEO_BIN), "-m", str(cts_p)],
                RAW_LOGS_DIR / "E4" / f"E4_{lid}_romeo",
                timeout_sec=ext_timeout,
                use_prlimit=True,
            )
            r_cls, r_edg = parse_romeo_graph(rres["stdout"]) if rres["status"] == "ok" else (None, None)
            r_st = rres["status"]
            if r_st not in ("ok", "timeout", "memout") and any(k in (rres["stdout"] + rres["stderr"]).lower() for k in ("out of memory", "bad_alloc", "memory")):
                r_st = "memout"
            rows.append({
                "bench_id": lid, "name": name, "tool": "romeo", "mode": "swtpn_resume",
                "target": target, "scg_classes": r_cls if r_cls is not None else "", "scg_edges": r_edg if r_edg is not None else "",
                "engine_ms": rres["wall_ms"], "cpu_ms": rres["cpu_ms"], "wall_ms": rres["wall_ms"],
                "peak_rss_kb": rres["peak_rss_kb"], "status": r_st,
                "note": "state_graph_only" if r_st == "ok" else r_st,
            })

        # 5. UPPAAL (SWTA sup/inf with repaired AND-join + locks)
        uxml = MODELS_DIR / "uppaal" / f"E4_{lid}_{name}.xml"
        uq = MODELS_DIR / "uppaal" / f"E4_{lid}_{name}.q"
        generate_uppaal_swta(tdg, uxml, uq, query_targets=[target], include_not_deadlock=False)
        if not tool_available("uppaal"):
            rows.append({
                "bench_id": lid, "name": name, "tool": "uppaal", "mode": "swta_ctpn",
                "target": target, "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "peak_rss_kb": 0, "status": "missing_binary", "note": "missing_binary",
            })
        else:
            ures = run_median(
                [str(VERIFYTA_BIN), "-s", "-u", uppaal_arg_path(uxml), uppaal_arg_path(uq)],
                RAW_LOGS_DIR / "E4" / f"E4_{lid}_uppaal",
                timeout_sec=ext_timeout,
                use_prlimit=False,
                parse_uppaal_rss=True,
            )
            umin, umax, ustored, uexpl = parse_uppaal_output(ures["stdout"])
            u_st = ures["status"]
            if u_st not in ("ok", "timeout", "memout") and any(k in (ures["stdout"] + ures["stderr"]).lower() for k in ("out of memory", "bad_alloc", "memory")):
                u_st = "memout"
            rows.append({
                "bench_id": lid, "name": name, "tool": "uppaal", "mode": "swta_ctpn",
                "target": target, "scg_classes": ustored if ustored is not None else "", "scg_edges": uexpl if uexpl is not None else "",
                "engine_ms": ures["wall_ms"], "cpu_ms": ures["cpu_ms"], "wall_ms": ures["wall_ms"],
                "peak_rss_kb": ures["peak_rss_kb"], "status": u_st,
                "note": f"bound=[{umin},{umax}]" if umax is not None else u_st,
            })

    return rows


def build_jitter_variant(src_path: Path, out_json: Path, target_sink: str):
    """Embed W6-isomorphic jitter-cancellation preemption triad before sink on final core while preserving N tasks and C cores."""
    d = json.loads(src_path.read_text(encoding="utf-8"))
    d["graph"]["name"] = out_json.stem
    c_last = int(d["configuration"]["num_cpus"]) - 1
    n_tasks = len([n for n in d["nodes"] if n["type"] == "task"])
    t_prev = f"T{n_tasks - 4:02d}"
    t_hj1 = f"T{n_tasks - 3:02d}"
    t_hj2 = f"T{n_tasks - 2:02d}"

    new_edges = []
    for e in d["edges"]:
        if e["source"] in (t_prev, t_hj1, t_hj2) and e["target"] in (t_hj1, t_hj2, "J_GLOBAL"):
            continue
        new_edges.append(e)
    new_edges.append({"source": t_prev, "target": "J_GLOBAL", "label": "0,0"})
    new_edges.append({"source": "J_GLOBAL", "target": t_hj1, "label": "1,3"})
    new_edges.append({"source": "J_GLOBAL", "target": t_hj2, "label": "6,6"})
    d["edges"] = new_edges

    for n in d["nodes"]:
        if n["id"] == t_hj1:
            n["core"] = c_last
            n["priority"] = 99
            n["time"] = [[2, 2]]
            n["locks"] = []
        elif n["id"] == t_hj2:
            n["core"] = c_last
            n["priority"] = 98
            n["time"] = [[3, 3]]
            n["locks"] = []
        elif n["id"] == target_sink:
            n["core"] = c_last
            n["priority"] = 5
            n["time"] = [[6, 6]]
            n["locks"] = []

    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(d, indent=2) + "\n", encoding="utf-8")


def run_jitter_ablation() -> List[Dict[str, Any]]:
    print("\n=== Running E4 Part C: Large-Scale Multicore Jitter Ablation (LJ1 20T/4C -> LJ5 100T/20C) ===", flush=True)
    rows: List[Dict[str, Any]] = []
    ext_timeout = 300

    for jid, name, src_path, target in JITTER_BENCH_CASES:
        print(f"--- E4 Jitter {jid} ({name}), target={target} ---", flush=True)
        mpath = MODELS_DIR / "ptpn" / f"E4_{jid}_{name}.json"
        build_jitter_variant(src_path, mpath, target)

        # P-TPN Same-SCG DBM vs Local-LP vs Full-LP ablation
        tel_p = JSON_DIR / f"E4_{jid}_ptpn.json"
        pres = run_ptpn(
            mpath,
            RAW_LOGS_DIR / "E4" / f"E4_{jid}_ptpn",
            tel_p,
            extra_args=["--no-exact-wcrt", "--timeout", "300", "--max-memory", "12288", "--ablate-target-task", target],
            timeout_sec=320,
            max_states=5000000,
        )
        tel = pres.get("telemetry", {})
        timing = tel.get("timing_ms", {})
        ab = tel.get("target_ablation", {})

        # UPPAAL SWTA comparison
        tdg = parse_tdg(mpath)
        uxml = MODELS_DIR / "uppaal" / f"E4_{jid}_{name}.xml"
        uq = MODELS_DIR / "uppaal" / f"E4_{jid}_{name}.q"
        generate_uppaal_swta(tdg, uxml, uq, query_targets=[target], include_not_deadlock=False)
        if not tool_available("uppaal"):
            umin, umax, ustored, uexpl = None, None, None, None
            ures = {"peak_rss_kb": 0, "cpu_ms": 0.0, "wall_ms": 0.0, "status": "missing_binary"}
        else:
            ures = run_median(
                [str(VERIFYTA_BIN), "-s", "-u", uppaal_arg_path(uxml), uppaal_arg_path(uq)],
                RAW_LOGS_DIR / "E4" / f"E4_{jid}_uppaal",
                timeout_sec=E4_EXT_TIMEOUT_SEC,
                use_prlimit=False,
                parse_uppaal_rss=True,
            )
            umin, umax, ustored, uexpl = parse_uppaal_output(ures["stdout"])

        rows.append({
            "bench_id": jid,
            "name": name,
            "tasks": len(tdg["task_order"]),
            "cores": tdg["num_cpus"],
            "target": target,
            "formal_clock_slots": tel.get("formal_clock_slots", ""),
            "max_active_clocks": tel.get("max_active_clocks", ""),
            "scg_classes": tel.get("scg_classes", ""),
            "scg_edges": tel.get("scg_edges", ""),
            "scg_table_bytes": tel.get("scg_table_bytes", ""),
            "ptpn_rss_kb": pres["peak_rss_kb"],
            "engine_scg_ms": round(float(timing.get("scg_build_ms", 0.0)), 2) if timing else "",
            "engine_dbm_ms": round(float(ab.get("engine_dbm_ms", 0.0)), 4) if ab else "",
            "engine_local_lp_ms": round(float(ab.get("engine_local_lp_ms", 0.0)), 4) if ab else "",
            "engine_full_lp_ms": round(float(ab.get("engine_full_lp_ms", 0.0)), 4) if ab else "",
            "raw_dbm_min": ab.get("dbm_bcrt", ""),
            "raw_dbm_max": ab.get("dbm_wcrt", ""),
            "local_lp_max": ab.get("local_lp_wcrt", ""),
            "full_lp_min": ab.get("lp_bcrt", ""),
            "full_lp_max": ab.get("lp_wcrt", ""),
            "prefix_verified": ab.get("prefix_verified", ""),
            "ptpn_cpu_ms": pres["cpu_ms"],
            "ptpn_wall_ms": pres["wall_ms"],
            "ptpn_status": pres["status"],
            "uppaal_min": umin if umin is not None else "",
            "uppaal_max": umax if umax is not None else "",
            "uppaal_states": ustored if ustored is not None else "",
            "uppaal_rss_kb": ures["peak_rss_kb"],
            "uppaal_cpu_ms": ures["cpu_ms"],
            "uppaal_wall_ms": ures["wall_ms"],
            "uppaal_status": ures["status"],
        })

    return rows


def main():
    CSV_DIR.mkdir(parents=True, exist_ok=True)
    part_a = run_ptpn_lbench()
    with (CSV_DIR / "E4_lbench_scalability_and_lp.csv").open("w", newline="", encoding="utf-8") as f:
        fn = [
            "bench_id", "name", "target", "mode",
            "net_places", "net_transitions", "net_elements",
            "formal_clock_slots", "max_active_clocks",
            "scg_classes", "scg_edges", "scg_table_bytes", "peak_rss_kb",
            "engine_scg_ms", "window_states", "window_edges",
            "engine_dbm_ms", "engine_local_lp_ms", "engine_full_lp_ms",
            "dbm_wcrt", "local_lp_wcrt", "lp_wcrt",
            "prefix_status", "prefix_verified", "cpu_ms", "wall_time_ms", "status",
        ]
        w = csv.DictWriter(f, fieldnames=fn)
        w.writeheader()
        w.writerows(part_a)

    part_b = run_external_cutoff()
    with (CSV_DIR / "E4_external_scalability_cutoff.csv").open("w", newline="", encoding="utf-8") as f:
        fn = [
            "bench_id", "name", "tool", "mode", "target",
            "scg_classes", "scg_edges", "engine_ms", "cpu_ms", "wall_ms", "peak_rss_kb", "status", "note",
        ]
        w = csv.DictWriter(f, fieldnames=fn)
        w.writeheader()
        w.writerows(part_b)

    part_c = run_jitter_ablation()
    with (CSV_DIR / "E4_lbench_jitter_ablation.csv").open("w", newline="", encoding="utf-8") as f:
        fn = [
            "bench_id", "name", "tasks", "cores", "target",
            "formal_clock_slots", "max_active_clocks", "scg_classes", "scg_edges", "scg_table_bytes",
            "ptpn_rss_kb", "engine_scg_ms", "engine_dbm_ms", "engine_local_lp_ms", "engine_full_lp_ms",
            "raw_dbm_min", "raw_dbm_max", "local_lp_max", "full_lp_min", "full_lp_max", "prefix_verified",
            "ptpn_cpu_ms", "ptpn_wall_ms", "ptpn_status",
            "uppaal_min", "uppaal_max", "uppaal_states", "uppaal_rss_kb", "uppaal_cpu_ms", "uppaal_wall_ms", "uppaal_status",
        ]
        w = csv.DictWriter(f, fieldnames=fn)
        w.writeheader()
        w.writerows(part_c)

    print("\nCompleted E4 Part A, B & C cleanly!", flush=True)


if __name__ == "__main__":
    main()
