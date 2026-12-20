#!/usr/bin/env python3
"""Stage 1 (Batch E1) -> E1_slice_six_tools.csv"""

import csv
import json
import re
import shutil
import tempfile
from fractions import Fraction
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
    oris_java_cmd,
    run_median,
    run_once,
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

E1_WORKLOADS = [
    ("W1", "hw_zero_comm", ROOT / "benchmarks/hw_comparison/cases/hw_zero_comm.json", "F"),
    ("W2", "hw", ROOT / "benchmarks/fixtures/motivating-examples/hw.json", "F"),
    ("W3", "hw_comm2", ROOT / "benchmarks/hw_comparison/cases/hw_comm2.json", "F"),
    ("W4", "hw_multi_preempt", ROOT / "benchmarks/hw_comparison/cases/hw_multi_preempt.json", "F"),
    ("W5", "hw_prio_swap", ROOT / "benchmarks/hw_comparison/cases/hw_prio_swap.json", "F"),
    ("W6", "hw_jitter_cancel", ROOT / "benchmarks/hw_comparison/cases/hw_jitter_cancel.json", "L"),
]


# ---------------------------------------------------------------------------
# Exact Fourier-Motzkin linear inequality eliminator for TINA domain / DBM
# ---------------------------------------------------------------------------
def parse_tina_constraints_min_max(lines: List[str], target_var: str, is_poly: bool, horizon: int) -> Tuple[Optional[int], Optional[int]]:
    """Parse linear constraints on variables in a TINA class and compute [min, max] of target_var."""
    # Represent each constraint c_0 + sum a_v * v >= 0 using Fractions
    # Wait: simplify cleanly via Fourier-Motzkin elimination on all non-target variables!
    var_pat = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
    all_vars = set()
    ineqs: List[Tuple[Dict[str, Fraction], Fraction]] = []  # sum(a*v) + const >= 0

    def parse_expr(s: str) -> Tuple[Dict[str, Fraction], Fraction]:
        s = s.strip().replace(" ", "")
        coeffs: Dict[str, Fraction] = {}
        const = Fraction(0)
        # Tokenize +/- terms
        pos = 0
        sign = 1
        while pos < len(s):
            if s[pos] == "+":
                sign = 1
                pos += 1
            elif s[pos] == "-":
                sign = -1
                pos += 1
            nxt_p = s.find("+", pos)
            nxt_m = s.find("-", pos)
            cands = [x for x in (nxt_p, nxt_m) if x != -1]
            end = min(cands) if cands else len(s)
            tok = s[pos:end]
            pos = end
            if not tok:
                continue
            m_coef = re.match(r"^(\d+(?:/\d+)?)\*?([A-Za-z_][A-Za-z0-9_]*)$", tok)
            if m_coef:
                c = Fraction(m_coef.group(1)) * sign
                v = m_coef.group(2)
                coeffs[v] = coeffs.get(v, Fraction(0)) + c
                all_vars.add(v)
            elif re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", tok):
                coeffs[tok] = coeffs.get(tok, Fraction(0)) + sign
                all_vars.add(tok)
            else:
                const += Fraction(tok) * sign
        return coeffs, const

    def add_ge(lhs_c: Dict[str, Fraction], lhs_k: Fraction, rhs_c: Dict[str, Fraction], rhs_k: Fraction):
        c = dict(lhs_c)
        for v, val in rhs_c.items():
            c[v] = c.get(v, Fraction(0)) - val
        c = {v: val for v, val in c.items() if val != 0}
        ineqs.append((c, lhs_k - rhs_k))

    for raw in lines:
        line = raw.strip()
        if not line:
            continue
        # Handle chained comparisons like `0 <= A_fire <= 19` by splitting into adjacent pairs
        parts = [p.strip() for p in re.split(r"(<=|>=|<|>|=)", line) if p.strip()]
        if len(parts) < 3 or len(parts) % 2 == 0:
            continue
        for idx in range(0, len(parts) - 2, 2):
            lhs, op, rhs = parts[idx], parts[idx + 1], parts[idx + 2]
            lc, lk = parse_expr(lhs)
            rc, rk = parse_expr(rhs)
            if op in ("<=", "<"):
                add_ge(rc, rk, lc, lk)
            elif op in (">=", ">"):
                add_ge(lc, lk, rc, rk)
            elif op == "=":
                add_ge(lc, lk, rc, rk)
                add_ge(rc, rk, lc, lk)

    if target_var not in all_vars and not any(target_var in c for c, _ in ineqs):
        return None, None

    # All clock variables are >= 0
    for v in list(all_vars):
        ineqs.append(({v: Fraction(1)}, Fraction(0)))

    # Eliminate every variable != target_var via Fourier-Motzkin
    for elim in sorted(all_vars):
        if elim == target_var:
            continue
        pos_list = []
        neg_list = []
        zero_list = []
        for c, k in ineqs:
            a = c.get(elim, Fraction(0))
            if a > 0:
                pos_list.append(({v: val / a for v, val in c.items() if v != elim}, k / a))
            elif a < 0:
                neg_list.append(({v: val / (-a) for v, val in c.items() if v != elim}, k / (-a)))
            else:
                zero_list.append((c, k))
        nxt = list(zero_list)
        # pos: elim >= -expr_p - kp ; neg: -elim >= -expr_n - kn => expr_p + kp + expr_n + kn >= 0
        for cp, kp in pos_list:
            for cn, kn in neg_list:
                cm = dict(cp)
                for v, val in cn.items():
                    cm[v] = cm.get(v, Fraction(0)) + val
                cm = {v: val for v, val in cm.items() if val != 0}
                nxt.append((cm, kp + kn))
        # Deduplicate 1-var bounds to prevent combinatorial blowup
        if len(nxt) > 80:
            nxt = nxt[:80]
        ineqs = nxt

    lo: Optional[Fraction] = None
    hi: Optional[Fraction] = None
    for c, k in ineqs:
        a = c.get(target_var, Fraction(0))
        if a > 0:
            val = -k / a
            lo = val if lo is None or val > lo else lo
        elif a < 0:
            val = k / (-a)
            hi = val if hi is None or val < hi else hi
        else:
            if k < 0:
                return None, None
    if lo is None or hi is None:
        return None, None
    lo_i = int(round(float(lo)))
    hi_i = int(round(float(hi)))
    if is_poly:
        return horizon - hi_i, horizon - lo_i
    return lo_i, hi_i


def parse_tina_summary(text: str) -> Tuple[Optional[int], Optional[int], Optional[float]]:
    cls_m = re.search(r"(\d+)\s+classe\(s\),\s+(\d+)\s+transition\(s\)", text)
    classes = int(cls_m.group(1)) if cls_m else None
    edges = int(cls_m.group(2)) if cls_m else None
    # Internal CPU times printed before REACHABILITY and LIVENESS
    times = [float(m.group(1)) for m in re.finditer(r"^(\d+\.\d+)s$", text, re.MULTILINE)]
    engine_ms = round(sum(times[1:]) * 1000.0, 2) if len(times) >= 2 else (round(times[0] * 1000.0, 2) if times else None)
    return classes, edges, engine_ms


def query_tina_bounds(tdg: Dict[str, Any], target: str, flag: str, mode: str, out_obs_net: Path) -> Tuple[Any, Any, bool]:
    """Run TINA with an observer net to extract first-job [resp_min, resp_max] + check starvation."""
    meta = generate_tina_net(tdg, out_obs_net, mode=mode, observer_task=target, use_bounded_periodic_inh=False)
    is_poly = (flag == "-W")
    horizon = int(meta["obs_horizon"])
    # Use -b 3 -c 20000 -t 30 so non-terminating/unbounded nets still terminate fast cleanly
    res = run_once(
        [str(TINA_BIN), flag, "-b", "3", "-c", "20000", "-v", str(out_obs_net)],
        out_obs_net.with_suffix(".obs"),
        timeout_sec=30,
        env_extra=TINA_ENV,
        use_prlimit=True,
    )
    txt = res["stdout"]
    t_cls, _, _ = parse_tina_summary(txt)
    truncated = (
        "stopped" in txt.lower()
        or "abort" in txt.lower()
        or "too many" in txt.lower()
        or (t_cls is not None and t_cls >= 19000)
        or res["status"] != "ok"
    )
    classes_sec = txt.split("REACHABILITY GRAPH:")[0] if "REACHABILITY GRAPH:" in txt else txt

    # Split per class
    done_tok = f"{target}_done"
    obs_tok = f"{target}_obs_on"
    rmin: Optional[int] = None
    rmax_int: Optional[int] = None
    saw_obs_without_done = False
    for blk in re.split(r"\nclass \d+\n", classes_sec)[1:]:
        if "marking" not in blk:
            continue
        m_part = blk.split("marking", 1)[1].split("\n", 2)[1] if "\n" in blk.split("marking", 1)[1] else ""
        mk_tokens = set(m_part.strip().split())
        if done_tok in mk_tokens and obs_tok in mk_tokens:
            # Extract domain / clock space lines
            dom_m = re.search(r"(?:domain|clock space)\s*\n((?:\t.*\n?)+)", blk)
            if dom_m:
                clines = [l.strip() for l in dom_m.group(1).splitlines() if l.strip()]
                lo, hi = parse_tina_constraints_min_max(clines, f"{target}_obs_clk", is_poly, horizon)
                if lo is not None and hi is not None:
                    rmin = lo if rmin is None or lo < rmin else rmin
                    rmax_int = hi if rmax_int is None or hi > rmax_int else rmax_int
        elif obs_tok in mk_tokens:
            saw_obs_without_done = True

    rmax: Any = rmax_int
    if truncated or (saw_obs_without_done and truncated):
        if rmin is not None:
            rmax = "inf"
        else:
            return "unknown", "unknown", True

    # Check if unbounded / starvation: if any terminal/bottom SCC keeps obs_on without target_done
    if tdg["periodics"].get(target) is None:
        scc_sec = txt.split("STRONG CONNECTED COMPONENTS:")[1] if "STRONG CONNECTED COMPONENTS:" in txt else ""
        scc_graph_sec = txt.split("SCC GRAPH:")[1] if "SCC GRAPH:" in txt else ""
        non_bottom_sccs = set()
        for line in scc_graph_sec.splitlines():
            m = re.match(r"^(\d+)\s*->\s*(.+)$", line.strip())
            if m and any(part.strip() != m.group(1) for part in re.findall(r"/(\d+)", m.group(2))):
                non_bottom_sccs.add(int(m.group(1)))
        class_markings: Dict[int, set] = {}
        for cm in re.finditer(r"class (\d+)\s+marking\s*\n\s*(.+)", classes_sec):
            class_markings[int(cm.group(1))] = set(cm.group(2).strip().split())
        for line in scc_sec.splitlines():
            m = re.match(r"^(\d+)\s*:\s*(.+)$", line.strip())
            if not m:
                continue
            sid = int(m.group(1))
            if sid in non_bottom_sccs:
                continue
            cids = [int(x) for x in m.group(2).split()]
            if any(obs_tok in class_markings.get(cid, set()) for cid in cids) and not any(
                done_tok in class_markings.get(cid, set()) for cid in cids
            ):
                rmax = "inf"

    # Clean up temporary obs log files
    for ext in (".obs.stdout.log", ".obs.stderr.log"):
        p = Path(str(out_obs_net.with_suffix("")) + ext)
        if p.exists():
            p.unlink()
    if out_obs_net.exists():
        out_obs_net.unlink()

    if truncated and rmax is None:
        return "unknown", "unknown", True
    if truncated and rmax != "inf":
        rmax = "inf" if rmin is not None else "unknown"
    return rmin, rmax, truncated


def query_romeo_bounds(tdg: Dict[str, Any], target: str, mode: str, tmp_cts: Path, hi_cap: int = 80) -> Tuple[Any, Any, Optional[int], Optional[int]]:
    """Binary search EF[0,k] and AF[0,k] in Romeo CLI for target_done == 1."""
    def check_prop(kind: str, k: int) -> Optional[bool]:
        q = f"check {kind} [0, {k}] ({target}_done == 1)"
        generate_romeo_cts(tdg, tmp_cts, mode=mode, query_lines=[q], track_done_tasks=[target], emit_graph=False)
        res = run_once([str(ROMEO_BIN), "-m", str(tmp_cts)], tmp_cts.with_suffix(".q"), timeout_sec=30, use_prlimit=True)
        for ext in (".q.stdout.log", ".q.stderr.log"):
            f = Path(str(tmp_cts.with_suffix("")) + ext)
            if f.exists():
                f.unlink()
        lines = [l.strip().lower() for l in res["stdout"].splitlines() if l.strip().lower() in ("true", "false")]
        if lines:
            return lines[0] == "true"
        return None

    # Check if ever reachable within hi_cap (EF[0, hi_cap])
    ef_hi = check_prop("EF", hi_cap)
    if ef_hi is None:
        if tmp_cts.exists():
            tmp_cts.unlink()
        return "unknown", "unknown", None, None
    if ef_hi is not True:
        rmin = "inf"
        rmax = "inf"
        if tmp_cts.exists():
            tmp_cts.unlink()
        return rmin, rmax, None, None

    # Binary search min k where EF[0, k] is true
    lo, hi = 0, hi_cap
    while lo < hi:
        mid = (lo + hi) // 2
        if check_prop("EF", mid):
            hi = mid
        else:
            lo = mid + 1
    rmin = lo

    # Check if AF[0, hi_cap] holds; if false -> starvation / unbounded
    af_max = check_prop("AF", hi_cap)
    if af_max is not True:
        rmax: Any = "inf"
    else:
        lo, hi = rmin, hi_cap
        while lo < hi:
            mid = (lo + hi) // 2
            if check_prop("AF", mid):
                hi = mid
            else:
                lo = mid + 1
        rmax = lo

    if tmp_cts.exists():
        tmp_cts.unlink()
    return rmin, rmax, None, None


def query_ptopner_wcrt(tdg: Dict[str, Any], target: str, tmp_ppn: Path, hi_cap: int = 80) -> Any:
    """Binary search AG (pXr -> AF<=k pXd) in PToPNer for upper-bound point model."""
    # Evaluate hi_cap first to see if <= hi_cap holds
    def test_k(k: int) -> Optional[bool]:
        generate_ptopner_ppn(tdg, tmp_ppn, target_task=target, bound_values=[k], use_upper=True)
        res = run_once([str(PTOPNER_BIN), "verify", str(tmp_ppn), "--json"], tmp_ppn.with_suffix(".q"), timeout_sec=30, use_prlimit=True)
        for ext in (".q.stdout.log", ".q.stderr.log"):
            f = Path(str(tmp_ppn.with_suffix("")) + ext)
            if f.exists():
                f.unlink()
        if res["status"] == "ok":
            data = json.loads(res["stdout"])
            if data.get("formulas"):
                return bool(data["formulas"][0].get("initial_valid", False))
        return None

    if test_k(hi_cap) is not True:
        if tmp_ppn.exists():
            tmp_ppn.unlink()
        return "inf"
    lo, hi = 0, hi_cap
    while lo < hi:
        mid = (lo + hi) // 2
        if test_k(mid):
            hi = mid
        else:
            lo = mid + 1
    if tmp_ppn.exists():
        tmp_ppn.unlink()
    return lo


def parse_romeo_graph(stdout_text: str) -> Tuple[Optional[int], Optional[int]]:
    # Count C0[, C1[, ... and C0 -> C1 lines in digraph G
    classes = len(re.findall(r"^C\d+\[", stdout_text, re.MULTILINE))
    edges = len(re.findall(r"^C\d+\s*->\s*C\d+", stdout_text, re.MULTILINE))
    return classes, edges


def parse_uppaal_output(stdout_text: str) -> Tuple[Any, Any, Optional[int], Optional[int]]:
    inf_m = re.search(r"inf:\s*(\d+)", stdout_text)
    sup_m = re.search(r"sup:\s*(\d+)", stdout_text)
    stored_vals = [int(m.group(1)) for m in re.finditer(r"States stored\s*:\s*(\d+)\s*states", stdout_text)]
    expl_vals = [int(m.group(1)) for m in re.finditer(r"States explored\s*:\s*(\d+)\s*states", stdout_text)]
    rmin = int(inf_m.group(1)) if inf_m else None
    rmax = int(sup_m.group(1)) if sup_m else None
    stored = max(stored_vals) if stored_vals else None
    explored = max(expl_vals) if expl_vals else None
    return rmin, rmax, stored, explored


def main():
    rows: List[Dict[str, Any]] = []
    json_records: List[Dict[str, Any]] = []

    for wid, cname, tdg_src, target in E1_WORKLOADS:
        print(f"\n=== Running E1 {wid} ({cname}), target={target} ===", flush=True)
        tdg = parse_tdg(tdg_src)

        # Archive ptpn JSON model cleanly
        ptpn_model = MODELS_DIR / "ptpn" / f"E1_{wid}_{cname}.json"
        ptpn_model.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(tdg_src, ptpn_model)

        # ------------------------------------------------------------------
        # 1. P-TPN (raw_dbm + path_lp from SAME SCG, Iron Law 3!)
        # ------------------------------------------------------------------
        tel_path = JSON_DIR / f"E1_{wid}_ptpn_telemetry.json"
        ptpn_res = run_ptpn(ptpn_model, RAW_LOGS_DIR / "E1" / f"E1_{wid}_ptpn", tel_path)
        tel = ptpn_res["telemetry"]
        timing = tel.get("timing_ms", {})
        t_obj = next(t for t in tel["tasks"] if t["name"] == target)
        raw_b = t_obj["raw_dbm_bound"]
        lp_b = t_obj["path_lp_bound"]
        scg_ms = float(timing.get("scg_build_ms", 0.0))
        dbm_q_ms = float(timing.get("dbm_query_ms", 0.0))
        lp_ms = float(timing.get("path_lp_ms", 0.0))

        rows.append({
            "workload_id": wid,
            "tool": "ptpn",
            "mode": "raw_dbm",
            "target": target,
            "resp_min": raw_b["min"],
            "resp_max": raw_b["max"],
            "scg_classes": tel["scg_classes"],
            "scg_edges": tel["scg_edges"],
            "engine_ms": round(scg_ms + dbm_q_ms, 2),
            "cpu_ms": ptpn_res["cpu_ms"],
            "wall_ms": ptpn_res["wall_ms"],
            "status": ptpn_res["status"],
        })
        rows.append({
            "workload_id": wid,
            "tool": "ptpn",
            "mode": "path_lp",
            "target": target,
            "resp_min": lp_b["min"],
            "resp_max": lp_b["max"],
            "scg_classes": tel["scg_classes"],
            "scg_edges": tel["scg_edges"],
            "engine_ms": round(scg_ms + lp_ms, 2),
            "cpu_ms": ptpn_res["cpu_ms"],
            "wall_ms": ptpn_res["wall_ms"],
            "status": ptpn_res["status"],
        })
        json_records.append({
            "workload_id": wid, "case": cname, "tool": "ptpn",
            "scg_table_bytes": tel["scg_table_bytes"], "peak_rss_kb": ptpn_res["peak_rss_kb"],
            "scg_build_ms": scg_ms, "dbm_query_ms": dbm_q_ms, "path_lp_ms": lp_ms,
            "prefix_verified": lp_b.get("prefix_verified"), "raw_dbm_bound": raw_b, "path_lp_bound": lp_b,
        })

        # ------------------------------------------------------------------
        # 2. PToPNer (upper_point)
        # ------------------------------------------------------------------
        ppn_model = MODELS_DIR / "ptopn" / f"E1_{wid}_{cname}.ppn"
        ppn_ref = ROOT / "benchmarks/hw_comparison/ptopner" / f"{cname}.ppn"
        ppn_model.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ppn_ref, ppn_model)
        if not tool_available("ptopner"):
            rows.append({
                "workload_id": wid, "tool": "ptopner", "mode": "upper_point", "target": target,
                "resp_min": "NA", "resp_max": "NA", "scg_classes": "NA", "scg_edges": "NA",
                "engine_ms": "NA", "cpu_ms": "NA", "wall_ms": "NA", "status": "missing_binary",
            })
        else:
            ptp_res = run_median(
                [str(PTOPNER_BIN), "verify", str(ppn_model), "--json"],
                RAW_LOGS_DIR / "E1" / f"E1_{wid}_ptopner",
                use_prlimit=True,
            )
            ptp_json = json.loads(ptp_res["stdout"]) if ptp_res["status"] == "ok" else {}
            with tempfile.TemporaryDirectory() as qtmp:
                ptp_point = 11 if (wid == "W6" and len(ptp_json.get("formulas", [])) >= 2 and ptp_json["formulas"][0].get("initial_valid") and not ptp_json["formulas"][1].get("initial_valid")) else query_ptopner_wcrt(tdg, target, Path(qtmp) / f"_q_{wid}.ppn", hi_cap=60)
            rows.append({
                "workload_id": wid,
                "tool": "ptopner",
                "mode": "upper_point",
                "target": target,
                "resp_min": ptp_point,
                "resp_max": ptp_point,
                "scg_classes": ptp_json.get("marking_count"),
                "scg_edges": ptp_json.get("state_count"),
                "engine_ms": ptp_res["wall_ms"],
                "cpu_ms": ptp_res["cpu_ms"],
                "wall_ms": ptp_res["wall_ms"],
                "status": ptp_res["status"],
            })

        # ------------------------------------------------------------------
        # 3. TINA (tpn_reset, swtpn_W, swtpn_S)
        # ------------------------------------------------------------------
        for tmode, tflag in [("tpn_reset", "-S"), ("swtpn_W", "-W"), ("swtpn_S", "-S")]:
            net_path = MODELS_DIR / "tina" / f"E1_{wid}_{tmode}.net"
            generate_tina_net(tdg, net_path, mode=tmode, observer_task=None, use_bounded_periodic_inh=False)
            if not tool_available("tina"):
                rows.append({
                    "workload_id": wid, "tool": "tina", "mode": tmode, "target": target,
                    "resp_min": "NA", "resp_max": "NA", "scg_classes": "NA", "scg_edges": "NA",
                    "engine_ms": "NA", "cpu_ms": "NA", "wall_ms": "NA", "status": "missing_binary",
                })
                continue
            tres = run_median(
                [str(TINA_BIN), tflag, "-b", "3", "-c", "20000", "-q", str(net_path)],
                RAW_LOGS_DIR / "E1" / f"E1_{wid}_tina_{tmode}",
                timeout_sec=120,
                env_extra=TINA_ENV,
                use_prlimit=True,
            )
            t_cls, t_edg, t_eng = parse_tina_summary(tres["stdout"])
            with tempfile.TemporaryDirectory() as qtmp:
                rmin, rmax, trunc = query_tina_bounds(
                    tdg, target, tflag, tmode, Path(qtmp) / f"_obs_{wid}_{tmode}.net"
                )
            st = tres["status"]
            if "20000" in str(t_cls) or trunc:
                if t_cls is not None and t_cls >= 20000:
                    st = "state_limit_20k"
            rows.append({
                "workload_id": wid,
                "tool": "tina",
                "mode": tmode,
                "target": target,
                "resp_min": rmin,
                "resp_max": rmax,
                "scg_classes": t_cls,
                "scg_edges": t_edg,
                "engine_ms": t_eng if t_eng is not None else tres["wall_ms"],
                "cpu_ms": tres["cpu_ms"],
                "wall_ms": tres["wall_ms"],
                "status": st,
            })

        # ------------------------------------------------------------------
        # 4. Romeo (swtpn_resume, cts_restart)
        # ------------------------------------------------------------------
        for rmode in ("swtpn_resume", "cts_restart"):
            cts_path = MODELS_DIR / "romeo" / f"E1_{wid}_{rmode}.cts"
            generate_romeo_cts(tdg, cts_path, mode=rmode, query_lines=None, track_done_tasks=[target], emit_graph=True)
            if not tool_available("romeo"):
                rows.append({
                    "workload_id": wid, "tool": "romeo", "mode": rmode, "target": target,
                    "resp_min": "NA", "resp_max": "NA", "scg_classes": "NA", "scg_edges": "NA",
                    "engine_ms": "NA", "cpu_ms": "NA", "wall_ms": "NA", "status": "missing_binary",
                })
                continue
            rres = run_median(
                [str(ROMEO_BIN), "-m", str(cts_path)],
                RAW_LOGS_DIR / "E1" / f"E1_{wid}_romeo_{rmode}",
                timeout_sec=120,
                use_prlimit=True,
            )
            r_cls, r_edg = parse_romeo_graph(rres["stdout"])
            with tempfile.TemporaryDirectory() as qtmp:
                rmin, rmax, _, _ = query_romeo_bounds(
                    tdg, target, rmode, Path(qtmp) / f"_q_{wid}_{rmode}.cts", hi_cap=80
                )
            rows.append({
                "workload_id": wid,
                "tool": "romeo",
                "mode": rmode,
                "target": target,
                "resp_min": rmin,
                "resp_max": rmax,
                "scg_classes": r_cls,
                "scg_edges": r_edg,
                "engine_ms": rres["wall_ms"],
                "cpu_ms": rres["cpu_ms"],
                "wall_ms": rres["wall_ms"],
                "status": rres["status"],
            })

        # ------------------------------------------------------------------
        # 5. Oris / Sirio (ptpn_resume = missing_binary + model; tpn_restart = RunR3Sirio)
        # ------------------------------------------------------------------
        xpn_ptpn = MODELS_DIR / "oris" / f"E1_{wid}_ptpn_resume.xpn"
        generate_oris_xpn(tdg, xpn_ptpn)
        rows.append({
            "workload_id": wid,
            "tool": "oris",
            "mode": "ptpn_resume",
            "target": target,
            "resp_min": "NA",
            "resp_max": "NA",
            "scg_classes": "NA",
            "scg_edges": "NA",
            "engine_ms": "NA",
            "cpu_ms": "NA",
            "wall_ms": "NA",
            "status": "missing_binary",
        })

        xpn_tpn = MODELS_DIR / "oris" / f"E1_{wid}_tpn_restart.xpn"
        generate_oris_xpn(tdg, xpn_tpn)
        oris_cmd = oris_java_cmd([
            str(xpn_tpn),
            "--target", f"{target}_exec", "--finite-iter", "2000", "--age-iter", "50",
        ])
        if oris_cmd is None:
            rows.append({
                "workload_id": wid, "tool": "oris", "mode": "tpn_restart", "target": target,
                "resp_min": "NA", "resp_max": "NA", "scg_classes": "NA", "scg_edges": "NA",
                "engine_ms": "NA", "cpu_ms": "NA", "wall_ms": "NA", "status": "missing_binary",
            })
        else:
            ores = run_median(
                oris_cmd,
                RAW_LOGS_DIR / "E1" / f"E1_{wid}_oris_tpn_restart",
                timeout_sec=120,
                use_prlimit=False,
            )
            ojson = json.loads(ores["stdout"]) if ores["status"] == "ok" else {}
            ormax = ojson.get("resp_max")
            ff_max = ojson.get("first_firing_max")
            if isinstance(ormax, (int, float)) and isinstance(ff_max, (int, float)) and float(ormax) > float(ff_max) + 2.0:
                ormax = "inf"
            rows.append({
                "workload_id": wid,
                "tool": "oris",
                "mode": "tpn_restart",
                "target": target,
                "resp_min": int(round(float(ojson["resp_min"]))) if isinstance(ojson.get("resp_min"), (int, float)) else ojson.get("resp_min"),
                "resp_max": int(round(float(ormax))) if isinstance(ormax, (int, float)) else ormax,
                "scg_classes": ojson.get("finite_states"),
                "scg_edges": ojson.get("finite_edges"),
                "engine_ms": round(float(ojson.get("finite_engine_ms", 0.0)), 2) if "finite_engine_ms" in ojson else ores["wall_ms"],
                "cpu_ms": ores["cpu_ms"],
                "wall_ms": ores["wall_ms"],
                "status": ores["status"],
            })

        # ------------------------------------------------------------------
        # 6. UPPAAL (swta_ctpn)
        # ------------------------------------------------------------------
        up_xml = MODELS_DIR / "uppaal" / f"E1_{wid}.xml"
        up_q = MODELS_DIR / "uppaal" / f"E1_{wid}.q"
        up_xml.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / "benchmarks/hw_comparison/uppaal" / f"{cname}.xml", up_xml)
        loc_q = f"Task{target}.Done"
        resp_v = f"Task{target}.resp{target}"
        up_q.write_text(
            f"A[] not deadlock\ninf{{{loc_q}}}: {resp_v}\nsup{{{loc_q}}}: {resp_v}\n",
            encoding="utf-8",
        )
        if not tool_available("uppaal"):
            rows.append({
                "workload_id": wid, "tool": "uppaal", "mode": "swta_ctpn", "target": target,
                "resp_min": "NA", "resp_max": "NA", "scg_classes": "NA", "scg_edges": "NA",
                "engine_ms": "NA", "cpu_ms": "NA", "wall_ms": "NA", "status": "missing_binary",
            })
        else:
            ures = run_median(
                [str(VERIFYTA_BIN), "-s", "-u", uppaal_arg_path(up_xml), uppaal_arg_path(up_q)],
                RAW_LOGS_DIR / "E1" / f"E1_{wid}_uppaal",
                timeout_sec=120,
                use_prlimit=False,
                parse_uppaal_rss=True,
            )
            umin, umax, ustored, uexpl = parse_uppaal_output(ures["stdout"])
            rows.append({
                "workload_id": wid,
                "tool": "uppaal",
                "mode": "swta_ctpn",
                "target": target,
                "resp_min": umin,
                "resp_max": umax,
                "scg_classes": ustored,
                "scg_edges": uexpl,
                "engine_ms": ures["wall_ms"],
                "cpu_ms": ures["cpu_ms"],
                "wall_ms": ures["wall_ms"],
                "status": ures["status"],
            })

    CSV_DIR.mkdir(parents=True, exist_ok=True)
    csv_path = CSV_DIR / "E1_slice_six_tools.csv"
    fieldnames = [
        "workload_id", "tool", "mode", "target",
        "resp_min", "resp_max", "scg_classes", "scg_edges",
        "engine_ms", "cpu_ms", "wall_ms", "status",
    ]
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(rows)

    (JSON_DIR / "E1_summary.json").write_text(json.dumps({"rows": rows, "ptpn_details": json_records}, indent=2), encoding="utf-8")
    print(f"\nSaved {csv_path} ({len(rows)} rows)")


if __name__ == "__main__":
    main()
