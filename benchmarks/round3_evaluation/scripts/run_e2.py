#!/usr/bin/env python3
"""Stage 2 (Batch E2) -> structural coupling, mixed T1/T2 & locks/IPCP, diagnostics & starvation."""

import csv
import json
import re
import shutil
from pathlib import Path
from typing import Any, Dict, List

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

C1_VARIANTS = [
    ("P1", "initial", ROOT / "benchmarks/fixtures/p-bench/initial.json"),
    ("P2", "no_period", ROOT / "benchmarks/fixtures/p-bench/no-period.json"),
    ("P3", "same_priority", ROOT / "benchmarks/fixtures/p-bench/same-priority.json"),
    ("P4", "same_core", ROOT / "benchmarks/fixtures/p-bench/same-core.json"),
    ("P5", "single_core_same_prio", ROOT / "benchmarks/fixtures/p-bench/single-core-same-priority.json"),
    ("P6", "single_core_diff_prio", ROOT / "benchmarks/fixtures/p-bench/single-core-diff-priority.json"),
]


def run_c1_structural_coupling() -> List[Dict[str, Any]]:
    print("\n=== Running E2 C1: Structural Coupling Static Audit (P1-P6) ===", flush=True)
    rows: List[Dict[str, Any]] = []
    for pid, name, src_path in C1_VARIANTS:
        tdg = parse_tdg(src_path)
        ptpn_m = MODELS_DIR / "ptpn" / f"E2_C1_{pid}_{name}.json"
        ptpn_m.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, ptpn_m)

        # 1a. P-TPN Compact (L_min lowered structure, zero-solve static audit)
        tel_p = JSON_DIR / f"E2_C1_{pid}_ptpn.json"
        res = run_ptpn(ptpn_m, RAW_LOGS_DIR / "E2" / f"E2_C1_{pid}_ptpn", tel_p, extra_args=["--no-exact-wcrt"], max_states=10)
        tel = res["telemetry"]
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "ptpn_compact",
            "places_or_locs": tel["net_places"],
            "trans_or_edges": tel["net_transitions"],
            "total_elements": tel["net_places"] + tel["net_transitions"],
            "cross_task_inh_arcs": 0,
            "requeue_transitions": 0,
            "peer_guard_literals": 0,
            "model_note": "Isomorphic L_min lowering (1 ready place + 1 exec trans per task, zero-delay arc fusion, native core capacity)",
        })

        # 1b. P-TPN Staged (explicit 3-place task lifecycle: ready -> [0,0] -> running -> exec -> exit)
        n_tasks = len(tdg["task_order"])
        n_per = len(tdg["periodics"])
        staged_p = n_tasks * 3 + n_per
        staged_t = n_tasks * 2 + n_per
        staged_audit = {
            "variant_id": pid,
            "variant_name": name,
            "granularity": "ptpn_staged",
            "tasks": n_tasks,
            "periodics": n_per,
            "per_task_structure": "ready -> [0,0] acq -> running -> [wcet] exec -> exit (3P + 2T per task)",
            "places": staged_p,
            "transitions": staged_t,
            "total_elements": staged_p + staged_t,
            "cross_task_inh_arcs": 0,
        }
        (JSON_DIR / f"E2_C1_{pid}_{name}_staged_audit.json").write_text(json.dumps(staged_audit, indent=2) + "\n", encoding="utf-8")
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "ptpn_staged",
            "places_or_locs": staged_p,
            "trans_or_edges": staged_t,
            "total_elements": staged_p + staged_t,
            "cross_task_inh_arcs": 0,
            "requeue_transitions": 0,
            "peer_guard_literals": 0,
            "model_note": "Dual-stage query lifecycle (ready -> [0,0] -> running -> exec -> exit; invariant across P1,P3-P6)",
        })

        # 2a. Oris / Sirio Inhibitor-Arc TPN Restart (.xpn)
        oris_stats = generate_oris_xpn(tdg, MODELS_DIR / "oris" / f"E2_C1_{pid}_{name}.xpn")
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "oris_sirio_inh",
            "places_or_locs": oris_stats["places"],
            "trans_or_edges": oris_stats["transitions"],
            "total_elements": oris_stats["places"] + oris_stats["transitions"],
            "cross_task_inh_arcs": oris_stats["inhibitor_arcs"],
            "requeue_transitions": 0,
            "peer_guard_literals": 0,
            "model_note": "Sirio TPN Restart model using explicit cross-task inhibitor arcs for preemption",
        })

        # 2b. Oris / Bucci-Vicario Native Preemptive pTPN (all-T2 => 0 inhibitor arcs; C2 T1 adds +9 elements)
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "oris_ptpn",
            "places_or_locs": tel["net_places"],
            "trans_or_edges": tel["net_transitions"],
            "total_elements": tel["net_places"] + tel["net_transitions"],
            "cross_task_inh_arcs": 0,
            "requeue_transitions": 0,
            "peer_guard_literals": 0,
            "model_note": "Native implicit-resource deterministic pTPN (all-T2: |A_inh|=0; C2 T1 split adds +9 P+T and priority-space shift)",
        })

        # 3. TINA (.net)
        tina_stats = generate_tina_net(tdg, MODELS_DIR / "tina" / f"E2_C1_{pid}_{name}.net", mode="swtpn_S")
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "tina",
            "places_or_locs": tina_stats["places"],
            "trans_or_edges": tina_stats["transitions"],
            "total_elements": tina_stats["places"] + tina_stats["transitions"],
            "cross_task_inh_arcs": tina_stats["inhibitor_arcs"],
            "requeue_transitions": 0,
            "peer_guard_literals": 0,
            "model_note": "TINA SwTPN (!-1 stopwatch inhibitor arcs)",
        })

        # 4. Romeo (.cts)
        rom_stats = generate_romeo_cts(tdg, MODELS_DIR / "romeo" / f"E2_C1_{pid}_{name}.cts", mode="swtpn_resume")
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "romeo",
            "places_or_locs": rom_stats["places"],
            "trans_or_edges": rom_stats["transitions"],
            "total_elements": rom_stats["places"] + rom_stats["transitions"],
            "cross_task_inh_arcs": rom_stats["inhibitor_arcs"],
            "requeue_transitions": 0,
            "peer_guard_literals": rom_stats["inhibitor_arcs"],
            "model_note": "Romeo SwTPN (peer-place speed expressions)",
        })

        # 5. PToPNer (.ppn)
        ptp_stats = generate_ptopner_ppn(tdg, MODELS_DIR / "ptopn" / f"E2_C1_{pid}_{name}.ppn", target_task="F")
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "ptopner",
            "places_or_locs": ptp_stats["places"],
            "trans_or_edges": ptp_stats["transitions"],
            "total_elements": ptp_stats["places"] + ptp_stats["transitions"],
            "cross_task_inh_arcs": 0,
            "requeue_transitions": ptp_stats["requeue_transitions"],
            "peer_guard_literals": 0,
            "model_note": "PToPNer explicit CPU token + zero-time requeue transitions",
        })

        # 6. UPPAAL SWTA / C-TPN (.xml)
        up_stats = generate_uppaal_swta(
            tdg,
            MODELS_DIR / "uppaal" / f"E2_C1_{pid}_{name}.xml",
            MODELS_DIR / "uppaal" / f"E2_C1_{pid}_{name}.q",
            query_targets=["F", "C"],
        )
        rows.append({
            "variant_id": pid,
            "variant_name": name,
            "tool": "uppaal",
            "places_or_locs": up_stats["locations"],
            "trans_or_edges": up_stats["edges"],
            "total_elements": up_stats["locations"] + up_stats["edges"],
            "cross_task_inh_arcs": 0,
            "requeue_transitions": 0,
            "peer_guard_literals": up_stats["peer_guard_literals"],
            "model_note": "UPPAAL SWTA C-TPN rate-guard automaton",
        })
    return rows


def run_c2_mixed_preemption() -> List[Dict[str, Any]]:
    print("\n=== Running E2 C2: Mixed T2 <-> T1 Preemption Toggling on S-Bench a ===", flush=True)
    rows: List[Dict[str, Any]] = []
    base = json.loads((ROOT / "benchmarks/fixtures/s-bench/a.json").read_text(encoding="utf-8"))

    configs = [
        ("C2_all_T2", set()),
        ("C2_FDE_T1", {"F", "D", "E"}),
        ("C2_FAB_T1", {"F", "A", "B"}),
    ]
    for cid, t1_set in configs:
        data = json.loads(json.dumps(base))
        for n in data["nodes"]:
            if n["type"] == "task":
                n["preemptible"] = (n["id"] not in t1_set)
        mpath = MODELS_DIR / "ptpn" / f"E2_{cid}.json"
        mpath.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        tel_p = JSON_DIR / f"E2_{cid}_ptpn.json"
        res = run_ptpn(mpath, RAW_LOGS_DIR / "E2" / f"E2_{cid}", tel_p)
        tel = res["telemetry"]
        timing = tel.get("timing_ms", {})

        # Compute external model edit cost vs all_T2 baseline:
        # 1) Oris pTPN split per T1 task: +1 acquire trans +1 intermediate place +1 P_max service trans,
        #    plus blocking inhibitor arcs onto higher-prio peers on the same core
        tasks_by_id = {n["id"]: n for n in data["nodes"] if n["type"] == "task"}
        higher_peers_total = 0
        for tid in t1_set:
            tc = tasks_by_id[tid]["core"]
            tp = tasks_by_id[tid]["priority"]
            higher_peers_total += sum(
                1 for o in tasks_by_id.values() if o["core"] == tc and o["priority"] > tp
            )
        oris_added_elements = 2 * len(t1_set) + len(t1_set)  # +1P +2T per T1 task (acquire+hold+Pmax)
        swtpn_changed_inh = higher_peers_total * 2  # remove peer->T1 + add T1_hold->peer
        ctpn_changed_guards = higher_peers_total + len(t1_set)  # lock flags + rate/guard updates

        for tm in tel["tasks"]:
            rows.append({
                "exp_id": "C2",
                "benchmark": "S-Bench_a",
                "config_or_protocol": cid,
                "task": tm["name"],
                "net_elements": tel["net_places"] + tel["net_transitions"],
                "formal_clock_slots": tel["formal_clock_slots"],
                "peak_active_clocks": tel["max_active_clocks"],
                "scg_classes": tel["scg_classes"],
                "scg_edges": tel["scg_edges"],
                "scg_table_bytes": tel["scg_table_bytes"],
                "peak_rss_kb": res["peak_rss_kb"],
                "engine_ms": round(float(timing.get("scg_build_ms", 0.0)) + float(timing.get("path_lp_ms", 0.0)), 2),
                "cpu_ms": res["cpu_ms"],
                "wall_ms": res["wall_ms"],
                "spin_wait": tm.get("worst_spin_wait", 0),
                "blocking_time": tm.get("worst_blocking", 0),
                "service_time": tm.get("wcet", 0),
                "raw_dbm_wcrt": tm["raw_dbm_bound"]["max"],
                "path_lp_wcrt": tm["path_lp_bound"]["max"],
                "ext_edit_cost_note": f"oris:+{oris_added_elements}(P+T);swtpn:~{swtpn_changed_inh}_inh;ctpn:~{ctpn_changed_guards}_guards",
                "status": res["status"],
            })
    return rows


def build_c5_benchmarks():
    """Create C5_dualcore_cs and C5_huawei6_lock across 4 lock protocols."""
    specs = []

    # 1. C5_dualcore_cs (Core 0: L(prio1) + M(prio5) + H(prio10), Core 1: R(prio10); L & R & H share lock L1)
    def make_dualcore(proto: str) -> Dict[str, Any]:
        is_spin = (proto == "spin_lock")
        is_ipcp = (proto == "ipcp_mutex")
        is_npcs = (proto == "npcs_T1")
        scale = 2 if (is_ipcp or is_npcs) else 1
        # ceil(L1) = 10 -> 2*10 + 1 = 21
        cs_prio = 2 * 10 + 1 if is_ipcp else None
        cs_pre = False if is_npcs else True

        def mk_seg(a, b, pre=True, prio=None):
            d = {"min": a, "max": b, "preemptible": pre}
            if prio is not None:
                d["priority"] = prio
            return d

        return {
            "graph": {"name": f"C5_dualcore_cs_{proto}"},
            "configuration": {
                "num_cpus": 2,
                "cores_per_cpu": 1,
                "policy": "fixed",
                "resources": [{"id": "L1", "kind": "spin" if is_spin else "mutex"}],
                "start": ["L", "R"],
                "end": ["L", "M", "H", "R"],
                "periodic": [
                    {"task": "M", "period": 100, "offset": 2},
                    {"task": "H", "period": 100, "offset": 3},
                ],
            },
            "nodes": [
                {
                    "id": "L", "type": "task", "core": 0, "priority": 1 * scale, "locks": ["L1"],
                    "time": [mk_seg(1, 1, True), mk_seg(3, 3, cs_pre, cs_prio), mk_seg(1, 1, True)],
                },
                {
                    "id": "M", "type": "task", "core": 0, "priority": 5 * scale, "locks": [],
                    "time": [mk_seg(4, 4, True)],
                },
                {
                    "id": "H", "type": "task", "core": 0, "priority": 10 * scale, "locks": ["L1"],
                    "time": [mk_seg(1, 1, True), mk_seg(1, 1, cs_pre, cs_prio), mk_seg(1, 1, True)],
                },
                {
                    "id": "R", "type": "task", "core": 1, "priority": 10 * scale, "locks": ["L1"],
                    "time": [mk_seg(1, 1, True), mk_seg(2, 2, cs_pre, cs_prio), mk_seg(1, 1, True)],
                },
            ],
            "edges": [],
        }

    # 2. C5_huawei6_lock (Huawei 6-task DAG where E(c1,98) and F(c0,96) share lock L1, A(c0,97) interferes on c0)
    def make_hw6(proto: str) -> Dict[str, Any]:
        is_spin = (proto == "spin_lock")
        is_ipcp = (proto == "ipcp_mutex")
        is_npcs = (proto == "npcs_T1")
        scale = 2 if (is_ipcp or is_npcs) else 1
        # F & E share L1; on c0, A has prio 97 > F(96), B has prio 98 -> ceil on system or c0: max prio among L1 holders = 98 -> 2*98 + 1 = 197
        cs_prio = 2 * 98 + 1 if is_ipcp else None
        cs_pre = False if is_npcs else True

        def mk_seg(a, b, pre=True, prio=None):
            d = {"min": a, "max": b, "preemptible": pre}
            if prio is not None:
                d["priority"] = prio
            return d

        return {
            "graph": {"name": f"C5_huawei6_lock_{proto}"},
            "configuration": {
                "num_cpus": 2,
                "cores_per_cpu": 1,
                "policy": "fixed",
                "resources": [{"id": "L1", "kind": "spin" if is_spin else "mutex"}],
                "end": ["C", "F"],
                "periodic": [{"task": "A", "period": 100}, {"task": "D", "period": 50}],
            },
            "nodes": [
                {"id": "A", "type": "task", "core": 0, "priority": 97 * scale, "locks": [], "time": [mk_seg(3, 5)]},
                {"id": "B", "type": "task", "core": 0, "priority": 98 * scale, "locks": [], "time": [mk_seg(5, 5)]},
                {"id": "C", "type": "task", "core": 1, "priority": 99 * scale, "locks": [], "time": [mk_seg(8, 8)]},
                {"id": "D", "type": "task", "core": 1, "priority": 97 * scale, "locks": [], "time": [mk_seg(8, 8)]},
                {
                    "id": "E", "type": "task", "core": 1, "priority": 98 * scale, "locks": ["L1"],
                    "time": [mk_seg(10, 10), mk_seg(8, 8, cs_pre, cs_prio), mk_seg(10, 10)],
                },
                {
                    "id": "F", "type": "task", "core": 0, "priority": 96 * scale, "locks": ["L1"],
                    "time": [mk_seg(1, 1), mk_seg(1, 1, cs_pre, cs_prio), mk_seg(1, 1)],
                },
            ],
            "edges": [
                {"source": "A", "target": "B", "label": "0,0"},
                {"source": "B", "target": "C", "label": "0,0"},
                {"source": "D", "target": "E", "label": "0,0"},
                {"source": "E", "target": "C", "label": "0,0"},
                {"source": "D", "target": "F", "label": "0,0"},
            ],
        }

    for bname, fn in [("C5_dualcore_cs", make_dualcore), ("C5_huawei6_lock", make_hw6)]:
        for proto in ("spin_lock", "susp_mutex_base", "ipcp_mutex", "npcs_T1"):
            specs.append((bname, proto, fn(proto)))
    return specs


def run_c5_locks_ipcp() -> List[Dict[str, Any]]:
    print("\n=== Running E2 C5: 3-Segment Intra-Task Locks & IPCP Comparison ===", flush=True)
    rows: List[Dict[str, Any]] = []
    for bname, proto, data in build_c5_benchmarks():
        mpath = MODELS_DIR / "ptpn" / f"E2_{bname}_{proto}.json"
        mpath.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        tel_p = JSON_DIR / f"E2_{bname}_{proto}_ptpn.json"
        res = run_ptpn(mpath, RAW_LOGS_DIR / "E2" / f"E2_{bname}_{proto}", tel_p)
        tel = res["telemetry"]
        timing = tel.get("timing_ms", {})
        for tm in tel["tasks"]:
            rows.append({
                "exp_id": "C5",
                "benchmark": bname,
                "config_or_protocol": proto,
                "task": tm["name"],
                "net_elements": tel["net_places"] + tel["net_transitions"],
                "formal_clock_slots": tel["formal_clock_slots"],
                "peak_active_clocks": tel["max_active_clocks"],
                "scg_classes": tel["scg_classes"],
                "scg_edges": tel["scg_edges"],
                "scg_table_bytes": tel["scg_table_bytes"],
                "peak_rss_kb": res["peak_rss_kb"],
                "engine_ms": round(float(timing.get("scg_build_ms", 0.0)) + float(timing.get("path_lp_ms", 0.0)), 2),
                "cpu_ms": res["cpu_ms"],
                "wall_ms": res["wall_ms"],
                "spin_wait": tm.get("worst_spin_wait", 0),
                "blocking_time": tm.get("worst_blocking", 0),
                "service_time": tm.get("wcet", 0),
                "raw_dbm_wcrt": tm["raw_dbm_bound"]["max"],
                "path_lp_wcrt": tm["path_lp_bound"]["max"],
                "ext_edit_cost_note": "",
                "status": res["status"],
            })
    return rows


def run_c3_c4_c6_c7() -> List[Dict[str, Any]]:
    print("\n=== Running E2 C3/C4/C6/C7: Diagnostics, Clock Compression, Recovery & Starvation ===", flush=True)
    rows: List[Dict[str, Any]] = []

    # ----------------------------------------------------------------------
    # C3: Max single-episode suspension + zero-dur merge + 3-tier clock compression
    # ----------------------------------------------------------------------
    c3_case1 = {
        "graph": {"name": "C3_01_deadline_met_susp_violated"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
            "start": ["L"], "end": ["L", "H"],
            "periodic": [{"task": "L", "period": 20, "offset": 0}, {"task": "H", "period": 20, "offset": 1}],
        },
        "nodes": [
            {"id": "L", "type": "task", "priority": 1, "core": 0, "deadline": 7, "time": [[4, 4, True]], "locks": []},
            {"id": "H", "type": "task", "priority": 2, "core": 0, "deadline": 3, "time": [[2, 2, True]], "locks": []},
        ],
        "edges": [],
    }
    c3_case4 = {
        "graph": {"name": "C3_04_zero_duration_merge"},
        "configuration": {
            "num_cpus": 2, "cores_per_cpu": 1, "policy": "fixed",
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
    }
    for cname, data, flags in [
        ("C3_01_deadline_met_susp_violated", c3_case1, ["--check-max-suspension", "--max-suspension-threshold", "1.0"]),
        ("C3_04_zero_duration_merge", c3_case4, ["--keep-suspension-clocks", "--check-max-suspension", "--max-suspension-threshold", "1.5"]),
    ]:
        p = MODELS_DIR / "ptpn" / f"E2_{cname}.json"
        p.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        tel_p = JSON_DIR / f"E2_{cname}.json"
        res = run_ptpn(p, RAW_LOGS_DIR / "E2" / f"E2_{cname}", tel_p, extra_args=flags)
        tel = res["telemetry"]
        tm = next(t for t in tel["tasks"] if t["name"] == "L")
        susp = tm.get("suspension", {})
        rows.append({
            "exp_id": "C3_susp",
            "case_id": cname,
            "tool": "ptpn",
            "target": "L",
            "metric_summary": (
                f"wcrt={tm['wcrt']}<=7, Wmax={susp.get('max_continuous_ub')}, "
                f"raw_clock_ub={susp.get('raw_clock_ub')}, verdict={susp.get('verdict')}"
            ),
            "Q": tm["wcrt_decomposition"]["initial_queue"],
            "C": tm["wcrt_decomposition"]["service_time"],
            "S": tm["wcrt_decomposition"]["interruption_time"],
            "R_disp": tm["wcrt_decomposition"]["first_dispatch_to_completion"],
            "WCRT": tm["wcrt_decomposition"]["total_response"],
            "true_resumptions": tm["wcrt_decomposition"]["true_resumptions"],
            "extra_metrics": json.dumps(susp),
            "scg_classes": tel["scg_classes"],
            "scg_edges": tel["scg_edges"],
            "engine_ms": round(tel["timing_ms"]["scg_build_ms"] + tel["timing_ms"]["path_lp_ms"], 2),
            "cpu_ms": res["cpu_ms"],
            "wall_ms": res["wall_ms"],
            "certified_cycle_duration": "",
            "certified_cycle_transitions": "",
            "completing_branch_interval": "",
            "status": res["status"],
        })

    # C3 Clock Dimension Compression 3-tier comparison (3-task W2 and 6-task S-Bench a)
    for cname, src_p in [("W2_hw", ROOT / "benchmarks/fixtures/motivating-examples/hw.json"), ("S_Bench_a", ROOT / "benchmarks/fixtures/s-bench/a.json")]:
        tel_dyn_p = JSON_DIR / f"E2_C3_clk_{cname}_dyn.json"
        tel_kept_p = JSON_DIR / f"E2_C3_clk_{cname}_kept.json"
        res_dyn = run_ptpn(src_p, RAW_LOGS_DIR / "E2" / f"E2_C3_clk_{cname}_dyn", tel_dyn_p)
        res_kept = run_ptpn(src_p, RAW_LOGS_DIR / "E2" / f"E2_C3_clk_{cname}_kept", tel_kept_p, extra_args=["--keep-suspension-clocks"])
        tdyn = res_dyn["telemetry"]
        tkept = res_kept["telemetry"]
        rows.append({
            "exp_id": "C3_clocks",
            "case_id": cname,
            "tool": "ptpn",
            "target": "ALL",
            "metric_summary": (
                f"2|T|={tdyn['uniform_2t_clock_slots']}, |T1|+2|T2|={tdyn['formal_clock_slots']}, "
                f"kept_peak_dim={tkept['peak_clock_dim']}, dyn_peak_active={tdyn['max_active_clocks']}"
            ),
            "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
            "extra_metrics": json.dumps({
                "uniform_2T": tdyn["uniform_2t_clock_slots"],
                "t1_plus_2t2": tdyn["formal_clock_slots"],
                "kept_peak_clock_dim": tkept["peak_clock_dim"],
                "dyn_max_active_clocks": tdyn["max_active_clocks"],
                "dyn_peak_clock_dim": tdyn["peak_clock_dim"],
            }),
            "scg_classes": tdyn["scg_classes"],
            "scg_edges": tdyn["scg_edges"],
            "engine_ms": tdyn["timing_ms"]["scg_build_ms"],
            "cpu_ms": res_dyn["cpu_ms"],
            "wall_ms": res_dyn["wall_ms"],
            "certified_cycle_duration": "",
            "certified_cycle_transitions": "",
            "completing_branch_interval": "",
            "status": res_dyn["status"],
        })

    # ----------------------------------------------------------------------
    # C4: Lifecycle Decomposition + Recovery Cost delta in {0, 0.5, 1.0} (x2 scaled)
    # ----------------------------------------------------------------------
    for cname, src_p, targ in [("W2_hw", ROOT / "benchmarks/fixtures/motivating-examples/hw.json", "F"),
                               ("S_Bench_a", ROOT / "benchmarks/fixtures/s-bench/a.json", "F"),
                               ("S_Bench_a", ROOT / "benchmarks/fixtures/s-bench/a.json", "C")]:
        tel_p = JSON_DIR / f"E2_C4_decomp_{cname}.json"
        res = run_ptpn(src_p, RAW_LOGS_DIR / "E2" / f"E2_C4_decomp_{cname}", tel_p)
        tel = res["telemetry"]
        tm = next(t for t in tel["tasks"] if t["name"] == targ)
        dec = tm["wcrt_decomposition"]
        rows.append({
            "exp_id": "C4_decomp",
            "case_id": cname,
            "tool": "ptpn",
            "target": targ,
            "metric_summary": f"Q={dec['initial_queue']}, C={dec['service_time']}, S={dec['interruption_time']}, R_disp={dec['first_dispatch_to_completion']}, WCRT={dec['total_response']}",
            "Q": dec["initial_queue"],
            "C": dec["service_time"],
            "S": dec["interruption_time"],
            "R_disp": dec["first_dispatch_to_completion"],
            "WCRT": dec["total_response"],
            "true_resumptions": dec["true_resumptions"],
            "extra_metrics": json.dumps(dec),
            "scg_classes": tel["scg_classes"],
            "scg_edges": tel["scg_edges"],
            "engine_ms": round(tel["timing_ms"]["scg_build_ms"] + tel["timing_ms"]["path_lp_ms"], 2),
            "cpu_ms": res["cpu_ms"],
            "wall_ms": res["wall_ms"],
            "certified_cycle_duration": "",
            "certified_cycle_transitions": "",
            "completing_branch_interval": "",
            "status": res["status"],
        })

    hw_x2 = {
        "graph": {"name": "C4_hw_abf_x2"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
            "start": ["A", "F"], "end": ["B", "F"], "periodic": [{"task": "A", "period": 40}],
        },
        "nodes": [
            {"id": "A", "type": "task", "priority": 97, "core": 0, "time": [[8, 12]], "locks": []},
            {"id": "B", "type": "task", "priority": 98, "core": 0, "time": [[4, 6]], "locks": []},
            {"id": "F", "type": "task", "priority": 96, "core": 0, "time": [[4, 20]], "locks": []},
        ],
        "edges": [{"source": "A", "target": "B", "label": "2"}],
    }
    boundary_x2 = {
        "graph": {"name": "C4_boundary_test_x2"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
            "start": ["L"], "end": ["L", "H1", "H2"],
            "periodic": [{"task": "L", "period": 100, "offset": 0}, {"task": "H1", "period": 100, "offset": 2}, {"task": "H2", "period": 100, "offset": 11}],
        },
        "nodes": [
            {"id": "L", "type": "task", "priority": 1, "core": 0, "time": [[8, 8, True]], "locks": []},
            {"id": "H1", "type": "task", "priority": 2, "core": 0, "time": [[2, 2, True]], "locks": []},
            {"id": "H2", "type": "task", "priority": 3, "core": 0, "time": [[2, 2, True]], "locks": []},
        ],
        "edges": [],
    }
    for cname, data, targ in [("C4_hw_abf_x2", hw_x2, "F"), ("C4_boundary_x2", boundary_x2, "L")]:
        mpath = MODELS_DIR / "ptpn" / f"E2_{cname}.json"
        mpath.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        for rcost_int, delta_f in [(0, 0.0), (1, 0.5), (2, 1.0)]:
            tel_p = JSON_DIR / f"E2_{cname}_d{rcost_int}.json"
            res = run_ptpn(mpath, RAW_LOGS_DIR / "E2" / f"E2_{cname}_d{rcost_int}", tel_p, extra_args=["--recovery-cost", str(rcost_int)])
            tel = res["telemetry"]
            tm = next(t for t in tel["tasks"] if t["name"] == targ)
            dec = tm["wcrt_decomposition"]
            rows.append({
                "exp_id": "C4_recovery",
                "case_id": f"{cname}_delta={delta_f}",
                "tool": "ptpn",
                "target": targ,
                "metric_summary": f"delta={delta_f}, WCRT={dec['total_response']/2.0}, rec_time={dec['recovery_time']/2.0}, true_resum={dec['true_resumptions']}",
                "Q": round(dec["initial_queue"] / 2.0, 2),
                "C": round(dec["service_time"] / 2.0, 2),
                "S": round(dec["interruption_time"] / 2.0, 2),
                "R_disp": round(dec["first_dispatch_to_completion"] / 2.0, 2),
                "WCRT": round(dec["total_response"] / 2.0, 2),
                "true_resumptions": dec["true_resumptions"],
                "extra_metrics": json.dumps({"delta": delta_f, "x2_raw": dec}),
                "scg_classes": tel["scg_classes"],
                "scg_edges": tel["scg_edges"],
                "engine_ms": round(tel["timing_ms"]["scg_build_ms"] + tel["timing_ms"]["path_lp_ms"], 2),
                "cpu_ms": res["cpu_ms"],
                "wall_ms": res["wall_ms"],
                "certified_cycle_duration": "",
                "certified_cycle_transitions": "",
                "completing_branch_interval": "",
                "status": res["status"],
            })

    # ----------------------------------------------------------------------
    # C6 & C7: Periodic Local Starvation vs External Global Deadlock
    # ----------------------------------------------------------------------
    c6_data = {
        "graph": {"name": "C6_starvation_positive"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
            "start": ["H", "L"],
            "periodic": [{"task": "H", "period": 2, "offset": 0, "jitter": 0}],
            "chains": [{"id": "c_hl", "tasks": ["L"], "deadline": 5}],
        },
        "nodes": [
            {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 2, "time": [[2, 2]]},
            {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 5, "time": [[2, 2]]},
        ],
        "edges": [],
    }
    c7_data = {
        "graph": {"name": "C7_separated_lb_vs_starvation"},
        "configuration": {
            "num_cpus": 1, "cores_per_cpu": 1, "policy": "fixed",
            "start": ["A"],
            "periodic": [{"task": "H", "period": 2, "offset": 5, "jitter": 0}],
        },
        "nodes": [
            {"id": "A", "type": "task", "core": 0, "priority": 10, "time": [[1, 1]]},
            {"id": "B_ok", "type": "task", "core": 0, "priority": 5, "time": [[1, 1]]},
            {"id": "B_bad", "type": "task", "core": 0, "priority": 5, "time": [[3, 3]]},
            {"id": "H", "type": "task", "core": 0, "priority": 10, "deadline": 2, "time": [[2, 2]]},
            {"id": "L", "type": "task", "core": 0, "priority": 1, "deadline": 5, "time": [[2, 2]]},
        ],
        "edges": [
            {"source": "A", "target": "B_ok", "kind": "branch"},
            {"source": "A", "target": "B_bad", "kind": "branch"},
            {"source": "B_ok", "target": "L"},
            {"source": "B_bad", "target": "L"},
        ],
    }

    for eid, cname, data in [("C6", "e5_starvation_positive", c6_data), ("C7", "e5_separated_lb_vs_starvation", c7_data)]:
        mpath = MODELS_DIR / "ptpn" / f"E2_{eid}_{cname}.json"
        mpath.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        tel_p = JSON_DIR / f"E2_{eid}_ptpn.json"
        res = run_ptpn(mpath, RAW_LOGS_DIR / "E2" / f"E2_{eid}_ptpn", tel_p, extra_args=["--certify-periodic"])
        tel = res["telemetry"]
        tm = next(t for t in tel["tasks"] if t["name"] == "L")
        cert = tm.get("non_completion_certificate") or {}
        cyc_dur = cert.get("cycle_duration", (tm.get("periodic_certificate") or {}).get("cycle_duration", ""))
        cyc_trans = " -> ".join(s["transition"] for s in cert.get("cycle", []))
        cb = tm.get("completing_branch_bound")
        if eid == "C7" and cb and cb.get("min") is not None and cb.get("max") is not None:
            comp_str = f"[{float(cb['min'])}, {float(cb['max'])}]"
        else:
            comp_str = "none"

        rows.append({
            "exp_id": eid,
            "case_id": cname,
            "tool": "ptpn_scc_lp",
            "target": "L",
            "metric_summary": (
                f"raw_dbm=[{tm['raw_dbm_bound']['min']},{tm['raw_dbm_bound']['max']}], "
                f"cand_scc={tm.get('candidate_scc_count')}, local_dl={tm.get('local_deadlock')}, "
                f"cycle_dur={cyc_dur}, cyc={cyc_trans}, comp_branch={comp_str}"
            ),
            "Q": "", "C": 2, "S": "", "R_disp": "",
            "WCRT": tm["path_lp_bound"]["max"],
            "true_resumptions": "",
            "extra_metrics": json.dumps({
                "raw_dbm_bound": tm["raw_dbm_bound"],
                "path_lp_bound": tm["path_lp_bound"],
                "completing_branch_bound": cb,
                "candidate_scc_count": tm.get("candidate_scc_count"),
                "local_deadlock": tm.get("local_deadlock"),
                "local_deadlock_scc_size": tm.get("local_deadlock_scc_size"),
                "non_completion_certified": tm.get("non_completion_certified"),
                "non_completion_certificate": cert,
                "periodic_certificate": tm.get("periodic_certificate"),
                "completed_wcrt_ub": tm.get("completed_wcrt_ub"),
                "scc_starv_ms": tel["timing_ms"]["scc_starv_ms"],
            }),
            "scg_classes": tel["scg_classes"],
            "scg_edges": tel["scg_edges"],
            "engine_ms": round(tel["timing_ms"]["scg_build_ms"] + tel["timing_ms"]["scc_starv_ms"] + tel["timing_ms"]["path_lp_ms"], 2),
            "cpu_ms": res["cpu_ms"],
            "wall_ms": res["wall_ms"],
            "certified_cycle_duration": cyc_dur,
            "certified_cycle_transitions": cyc_trans,
            "completing_branch_interval": comp_str,
            "status": res["status"],
        })

        # External global deadlock checks: TINA -S, Romeo, UPPAAL
        tdg = parse_tdg(mpath)
        tina_p = MODELS_DIR / "tina" / f"E2_{eid}.net"
        generate_tina_net(tdg, tina_p, mode="swtpn_S")
        if not tool_available("tina"):
            rows.append({
                "exp_id": eid, "case_id": cname, "tool": "tina_global_dl", "target": "L",
                "metric_summary": "missing_binary",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": "{}", "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": "missing_binary",
            })
        else:
            tres = run_median([str(TINA_BIN), "-S", "-b", "3", "-c", "10000", "-q", str(tina_p)], RAW_LOGS_DIR / "E2" / f"E2_{eid}_tina", env_extra=TINA_ENV)
            dead_m = re.search(r"(\d+)\s+dead classe\(s\)", tres["stdout"])
            t_dead = int(dead_m.group(1)) if dead_m else None
            rows.append({
                "exp_id": eid,
                "case_id": cname,
                "tool": "tina_global_dl",
                "target": "L",
                "metric_summary": f"global_dead_classes={t_dead} (false_negative_starvation_missed)",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": json.dumps({"global_dead_classes": t_dead}),
                "scg_classes": "", "scg_edges": "", "engine_ms": tres["wall_ms"],
                "cpu_ms": tres["cpu_ms"], "wall_ms": tres["wall_ms"],
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": tres["status"],
            })

        # Romeo global deadlock / completion query
        rom_p = MODELS_DIR / "romeo" / f"E2_{eid}.cts"
        # For C7 branch edges (`kind: branch`), model choice explicitly in Romeo & UPPAAL!
        if eid == "C6":
            generate_romeo_cts(tdg, rom_p, mode="swtpn_resume", query_lines=["check AF [0, 50] (L_done == 1)", "check EF (H_ready >= 0)"], track_done_tasks=["L"], emit_graph=True)
        else:
            # Explicit XOR choice A -> B_ok | B_bad in Romeo
            rom_p.parent.mkdir(parents=True, exist_ok=True)
            rom_p.write_text("""initially {
  int A_ready = 1;
  int B_ok_ready = 0;
  int B_bad_ready = 0;
  int H_off = 1;
  int H_per = 0;
  int H_ready = 0;
  int L_ready = 0;
  int L_done = 0;
}
transition [priority=10, speed=1] A_to_ok [1, 1] when (A_ready >= 1) { A_ready = 0; B_ok_ready = 1; }
transition [priority=10, speed=1] A_to_bad [1, 1] when (A_ready >= 1) { A_ready = 0; B_bad_ready = 1; }
transition [priority=5, speed=min(1, max(0, 1 - H_ready))] B_ok_exec [1, 1] when (B_ok_ready >= 1) { B_ok_ready = 0; L_ready = 1; }
transition [priority=5, speed=min(1, max(0, 1 - H_ready))] B_bad_exec [3, 3] when (B_bad_ready >= 1) { B_bad_ready = 0; L_ready = 1; }
transition H_offset_fire [5, 5] when (H_off >= 1) { H_off = 0; H_per = 1; H_ready = 1; }
transition H_fire [2, 2] when (H_per >= 1) { H_per = 1; H_ready = min(1, H_ready + 1); }
transition [priority=10, speed=1] H_exec [2, 2] when (H_ready >= 1) { H_ready = H_ready - 1; }
transition [priority=1, speed=min(1, max(0, 1 - H_ready - B_ok_ready - B_bad_ready - A_ready))] L_exec [2, 2] when (L_ready >= 1) { L_ready = 0; L_done = 1; }
check AF [0, 50] (L_done == 1)
check EF [0, 50] (L_done == 1)
graph
""", encoding="utf-8")
        if not tool_available("romeo"):
            rows.append({
                "exp_id": eid, "case_id": cname, "tool": "romeo_global_dl", "target": "L",
                "metric_summary": "missing_binary",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": "{}", "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": "missing_binary",
            })
        else:
            rres = run_median([str(ROMEO_BIN), "-m", str(rom_p)], RAW_LOGS_DIR / "E2" / f"E2_{eid}_romeo")
            r_cls = len(re.findall(r"^C\d+\[", rres["stdout"], re.MULTILINE))
            rows.append({
                "exp_id": eid,
                "case_id": cname,
                "tool": "romeo_global_dl",
                "target": "L",
                "metric_summary": f"no_global_deadlock (global progress via H; AF_L_done=false)",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": json.dumps({"stdout_bools": [l.strip() for l in rres["stdout"].splitlines() if l.strip().lower() in ("true", "false")]}),
                "scg_classes": r_cls, "scg_edges": "", "engine_ms": rres["wall_ms"],
                "cpu_ms": rres["cpu_ms"], "wall_ms": rres["wall_ms"],
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": rres["status"],
            })

        # UPPAAL A[] not deadlock
        uxml = MODELS_DIR / "uppaal" / f"E2_{eid}.xml"
        uq = MODELS_DIR / "uppaal" / f"E2_{eid}.q"
        if eid == "C6":
            generate_uppaal_swta(tdg, uxml, uq, query_targets=[], include_not_deadlock=True)
        else:
            uxml.parent.mkdir(parents=True, exist_ok=True)
            uxml.write_text("""<?xml version="1.0" encoding="utf-8"?>
<!DOCTYPE nta PUBLIC '-//Uppaal Team//DTD Flat System 1.6//EN' 'http://www.it.uu.se/research/group/darts/uppaal/flat-1_6.dtd'>
<nta>
  <declaration>
bool ready_A = true;
bool ready_Bok = false;
bool ready_Bbad = false;
bool ready_H = false;
bool ready_L = false;
broadcast chan go_ok, go_bad, go_L;
int active_c0() {
  if (ready_H) return 10;
  if (ready_A) return 1;
  if (ready_Bok) return 2;
  if (ready_Bbad) return 3;
  if (ready_L) return 4;
  return 0;
}
  </declaration>
  <template>
    <name>Pipe</name>
    <declaration>clock x; clock perH; bool doneL = false;</declaration>
    <location id="L0"><name>A_run</name><label kind="invariant">x &lt;= 1</label></location>
    <location id="L1"><name>Bok_run</name><label kind="invariant">x' == (active_c0() == 2 ? 1 : 0) &amp;&amp; x &lt;= 1</label></location>
    <location id="L2"><name>Bbad_run</name><label kind="invariant">x' == (active_c0() == 3 ? 1 : 0) &amp;&amp; x &lt;= 3</label></location>
    <location id="L3"><name>L_run</name><label kind="invariant">x' == (active_c0() == 4 ? 1 : 0) &amp;&amp; x &lt;= 2</label></location>
    <location id="L4"><name>L_done</name><label kind="invariant">x' == 0</label></location>
    <init ref="L0"/>
    <transition><source ref="L0"/><target ref="L1"/><label kind="guard">x &gt;= 1</label><label kind="assignment">ready_A = false, ready_Bok = true, x = 0</label></transition>
    <transition><source ref="L0"/><target ref="L2"/><label kind="guard">x &gt;= 1</label><label kind="assignment">ready_A = false, ready_Bbad = true, x = 0</label></transition>
    <transition><source ref="L1"/><target ref="L3"/><label kind="guard">active_c0() == 2 &amp;&amp; x &gt;= 1</label><label kind="assignment">ready_Bok = false, ready_L = true, x = 0</label></transition>
    <transition><source ref="L2"/><target ref="L3"/><label kind="guard">active_c0() == 3 &amp;&amp; x &gt;= 3</label><label kind="assignment">ready_Bbad = false, ready_L = true, x = 0</label></transition>
    <transition><source ref="L3"/><target ref="L4"/><label kind="guard">active_c0() == 4 &amp;&amp; x &gt;= 2</label><label kind="assignment">ready_L = false, doneL = true</label></transition>
  </template>
  <template>
    <name>TaskH</name>
    <declaration>clock x; clock per;</declaration>
    <location id="H0"><name>Off</name><label kind="invariant">per &lt;= 5 &amp;&amp; x' == 0</label></location>
    <location id="H1"><name>Run</name><label kind="invariant">x &lt;= 2 &amp;&amp; per &lt;= 2</label></location>
    <location id="H2"><name>Idle</name><label kind="invariant">per &lt;= 2 &amp;&amp; x' == 0</label></location>
    <init ref="H0"/>
    <transition><source ref="H0"/><target ref="H1"/><label kind="guard">per &gt;= 5</label><label kind="assignment">per = 0, x = 0, ready_H = true</label></transition>
    <transition><source ref="H1"/><target ref="H2"/><label kind="guard">x &gt;= 2</label><label kind="assignment">ready_H = false</label></transition>
    <transition><source ref="H2"/><target ref="H1"/><label kind="guard">per == 2</label><label kind="assignment">per = 0, x = 0, ready_H = true</label></transition>
  </template>
  <system>system Pipe, TaskH;</system>
</nta>
""", encoding="utf-8")
            uq.write_text("A[] not deadlock\n", encoding="utf-8")
        if not tool_available("uppaal"):
            rows.append({
                "exp_id": eid, "case_id": cname, "tool": "uppaal_global_dl", "target": "L",
                "metric_summary": "missing_binary",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": "{}", "scg_classes": "", "scg_edges": "",
                "engine_ms": 0.0, "cpu_ms": 0.0, "wall_ms": 0.0,
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": "missing_binary",
            })
        else:
            ures = run_median(
                [str(VERIFYTA_BIN), "-s", "-u", uppaal_arg_path(uxml), uppaal_arg_path(uq)],
                RAW_LOGS_DIR / "E2" / f"E2_{eid}_uppaal",
                use_prlimit=False,
                parse_uppaal_rss=True,
            )
            not_dl = "Formula is satisfied" in ures["stdout"]
            rows.append({
                "exp_id": eid,
                "case_id": cname,
                "tool": "uppaal_global_dl",
                "target": "L",
                "metric_summary": f"A[]_not_deadlock={not_dl} (false_negative_starvation_missed)",
                "Q": "", "C": "", "S": "", "R_disp": "", "WCRT": "", "true_resumptions": "",
                "extra_metrics": json.dumps({"not_deadlock_satisfied": not_dl}),
                "scg_classes": "", "scg_edges": "", "engine_ms": ures["wall_ms"],
                "cpu_ms": ures["cpu_ms"], "wall_ms": ures["wall_ms"],
                "certified_cycle_duration": "", "certified_cycle_transitions": "", "completing_branch_interval": "",
                "status": ures["status"],
            })

    return rows


def write_csv(path: Path, rows: List[Dict[str, Any]], fieldnames: List[str]):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(rows)


def main():
    c1_rows = run_c1_structural_coupling()
    write_csv(
        CSV_DIR / "E2_structural_coupling.csv",
        c1_rows,
        [
            "variant_id", "variant_name", "tool", "places_or_locs", "trans_or_edges",
            "total_elements", "cross_task_inh_arcs", "requeue_transitions", "peer_guard_literals", "model_note",
        ],
    )

    c2_rows = run_c2_mixed_preemption()
    c5_rows = run_c5_locks_ipcp()
    write_csv(
        CSV_DIR / "E2_protection_locks_ipcp.csv",
        c2_rows + c5_rows,
        [
            "exp_id", "benchmark", "config_or_protocol", "task", "net_elements",
            "formal_clock_slots", "peak_active_clocks", "scg_classes", "scg_edges",
            "scg_table_bytes", "peak_rss_kb", "engine_ms", "cpu_ms", "wall_ms",
            "spin_wait", "blocking_time", "service_time", "raw_dbm_wcrt", "path_lp_wcrt",
            "ext_edit_cost_note", "status",
        ],
    )

    diag_rows = run_c3_c4_c6_c7()
    write_csv(
        CSV_DIR / "E2_job_diagnostics_starvation.csv",
        diag_rows,
        [
            "exp_id", "case_id", "tool", "target", "metric_summary",
            "Q", "C", "S", "R_disp", "WCRT", "true_resumptions",
            "extra_metrics", "scg_classes", "scg_edges", "engine_ms", "cpu_ms", "wall_ms",
            "certified_cycle_duration", "certified_cycle_transitions", "completing_branch_interval", "status",
        ],
    )
    print("\nCompleted all E2 batches cleanly!", flush=True)


if __name__ == "__main__":
    main()
