#!/usr/bin/env python3
"""Multi-tool formal model generators and static structural auditors for Round-3."""

import json
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from harness import MODELS_DIR, ROOT


def parse_edge_delay(label: str) -> Tuple[int, int]:
    if not label or not label.strip():
        return 0, 0
    s = label.strip().strip("[]")
    if "," in s:
        a, b = s.split(",", 1)
        return int(a.strip()), int(b.strip())
    v = int(s)
    return v, v


def parse_tdg(tdg_path: Path) -> Dict[str, Any]:
    data = json.loads(tdg_path.read_text(encoding="utf-8"))
    cfg = data.get("configuration", {})
    num_cpus = int(cfg.get("num_cpus", 1))
    policy = cfg.get("policy", "fixed")

    # Starts: {task: tokens}
    starts: Dict[str, int] = {}
    for st in cfg.get("start", []):
        if isinstance(st, str):
            starts[st] = 1
        elif isinstance(st, dict):
            starts[st["task"]] = int(st.get("tokens", 1))

    # Periodic: {task: {period, offset, jitter, sporadic}}
    periodics: Dict[str, Dict[str, Any]] = {}
    for pb in cfg.get("periodic", []):
        periodics[pb["task"]] = {
            "period": int(pb["period"]),
            "offset": int(pb.get("offset", 0)),
            "jitter": int(pb.get("jitter", 0)),
            "sporadic": bool(pb.get("sporadic", False)),
        }

    # Resources / locks
    lock_kinds: Dict[str, str] = {}
    for lk in cfg.get("shared_locks", []):
        lock_kinds[lk] = "spin" if lk.startswith("spin") else "mutex"
    for res in cfg.get("resources", []):
        lock_kinds[res["id"]] = res.get("kind", "mutex")

    tasks: Dict[str, Dict[str, Any]] = {}
    task_order: List[str] = []
    syncs: Dict[str, Dict[str, Any]] = {}
    for node in data.get("nodes", []):
        ntype = node.get("type", "task")
        if ntype == "task":
            segs = []
            for seg in node.get("time", []):
                if isinstance(seg, list):
                    segs.append({"min": int(seg[0]), "max": int(seg[1]), "preemptible": node.get("preemptible", True), "priority": None})
                elif isinstance(seg, dict):
                    segs.append({
                        "min": int(seg["min"]),
                        "max": int(seg["max"]),
                        "preemptible": seg.get("preemptible", node.get("preemptible", True)),
                        "priority": seg.get("priority", None),
                    })
            t = {
                "id": node["id"],
                "core": int(node.get("core", 0)),
                "priority": int(node.get("priority", 100)),
                "deadline": int(node.get("deadline", 0)),
                "preemptible": bool(node.get("preemptible", True)),
                "join_policy": node.get("join_policy", "or").lower(),
                "segments": segs,
                "locks": list(node.get("locks", [])),
            }
            tasks[t["id"]] = t
            task_order.append(t["id"])
        else:
            syncs[node["id"]] = {
                "id": node["id"],
                "type": ntype,
                "core": int(node.get("core", -1)),
            }

    # Collapse zero-delay fork/join sync nodes into direct precedence edges + conjunction info
    raw_edges = []
    for e in data.get("edges", []):
        if e.get("style") == "dashed" or e["source"] == e["target"]:
            continue
        dmin, dmax = parse_edge_delay(e.get("label", ""))
        raw_edges.append({
            "source": e["source"],
            "target": e["target"],
            "min": dmin,
            "max": dmax,
            "kind": e.get("kind", "precedence"),
        })

    # Track AND-joins induced by sync join nodes
    and_join_tasks: Dict[str, List[str]] = {}
    collapsed_edges: List[Dict[str, Any]] = []
    sync_in: Dict[str, List[Dict[str, Any]]] = {sid: [] for sid in syncs}
    sync_out: Dict[str, List[Dict[str, Any]]] = {sid: [] for sid in syncs}
    for e in raw_edges:
        if e["target"] in syncs:
            sync_in[e["target"]].append(e)
        if e["source"] in syncs:
            sync_out[e["source"]].append(e)

    # Resolve transitive paths through sync nodes
    def resolve_sources(nid: str) -> List[Tuple[str, int, int]]:
        if nid in tasks:
            return [(nid, 0, 0)]
        res = []
        for ie in sync_in.get(nid, []):
            for src_t, d0, d1 in resolve_sources(ie["source"]):
                res.append((src_t, d0 + ie["min"], d1 + ie["max"]))
        return res

    # Preserve sync join nodes that have >1 outgoing edge (multi-fanout joins like J_GLOBAL)
    multi_out_joins: Dict[str, Dict[str, Any]] = {}
    for e in raw_edges:
        if e["source"] in tasks and e["target"] in tasks:
            collapsed_edges.append(e)
        elif e["source"] in syncs and e["target"] in tasks:
            sid = e["source"]
            srcs = resolve_sources(sid)
            outs_of_sync = sync_out.get(sid, [])
            if syncs[sid]["type"] == "join" and len(outs_of_sync) > 1:
                if sid not in multi_out_joins:
                    multi_out_joins[sid] = {
                        "inputs": [s[0] for s in srcs],
                        "outputs": [],
                    }
                multi_out_joins[sid]["outputs"].append({
                    "target": e["target"],
                    "min": e["min"],
                    "max": e["max"],
                    "kind": e["kind"],
                })
                continue
            if syncs[sid]["type"] == "join" and len(srcs) > 1:
                and_join_tasks[e["target"]] = [s[0] for s in srcs]
            for src_t, d0, d1 in srcs:
                collapsed_edges.append({
                    "source": src_t,
                    "target": e["target"],
                    "min": d0 + e["min"],
                    "max": d1 + e["max"],
                    "kind": e["kind"],
                })

    return {
        "name": data.get("graph", {}).get("name", tdg_path.stem),
        "num_cpus": num_cpus,
        "policy": policy,
        "starts": starts,
        "periodics": periodics,
        "lock_kinds": lock_kinds,
        "tasks": tasks,
        "task_order": task_order,
        "and_join_tasks": and_join_tasks,
        "multi_out_joins": multi_out_joins,
        "edges": collapsed_edges,
        "raw": data,
    }


def hyperperiod_estimate(tdg: Dict[str, Any]) -> int:
    import math
    periods = [p["period"] for p in tdg["periodics"].values() if p["period"] > 0]
    if not periods:
        return max(sum(s["max"] for s in t["segments"]) for t in tdg["tasks"].values()) * 4
    h = 1
    for p in periods:
        h = math.lcm(h, p)
    return min(max(h * 2, 100), 200000)


# ---------------------------------------------------------------------------
# 1. TINA (.net) generator (for tpn_reset, swtpn_W, swtpn_S)
# ---------------------------------------------------------------------------
def generate_tina_net(
    tdg: Dict[str, Any],
    out_path: Path,
    mode: str = "swtpn_S",  # "tpn_reset", "swtpn_W", "swtpn_S"
    observer_task: Optional[str] = None,
    use_bounded_periodic_inh: bool = False,
) -> Dict[str, Any]:
    """Generate TINA .net file with LF endings and return static structural stats."""
    is_reset = (mode == "tpn_reset")
    inh_op = "?-1" if is_reset else "!-1"
    places: List[Tuple[str, int]] = []
    transitions: List[Tuple[str, int, int, List[str], List[str]]] = []
    priorities: List[str] = []
    cross_task_inh = 0

    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        ready_p = f"{tid}_ready"
        places.append((ready_p, tdg["starts"].get(tid, 0)))
        if tid in tdg["and_join_tasks"]:
            in_ps = [f"{tid}_in_{i}" for i in range(len(tdg["and_join_tasks"][tid]))]
            for ip in in_ps:
                places.append((ip, 0))
            transitions.append((f"{tid}_join", 0, 0, in_ps, [ready_p]))
        entry_ps = [ready_p]

        # Execution segment places & transitions
        if len(segs) == 1:
            t_name = f"{tid}_exec"
            pre = list(entry_ps)
            post: List[str] = []
            transitions.append((t_name, segs[0]["min"], segs[0]["max"], pre, post))
        else:
            cur = entry_ps[0]
            k = len(t["locks"])
            for s_idx, seg in enumerate(segs):
                exec_name = f"{tid}_exec_{s_idx+1}"
                pre = list(entry_ps) if s_idx == 0 else [cur]
                post = []
                if s_idx < k:
                    req_p = f"{tid}_req_{s_idx+1}"
                    hold_p = f"{tid}_hold_{s_idx+1}"
                    places.append((req_p, 0))
                    places.append((hold_p, 0))
                    post.append(req_p)
                    transitions.append((exec_name, seg["min"], seg["max"], pre, post))
                    acq_name = f"{tid}_acq_{s_idx+1}"
                    lk = t["locks"][s_idx]
                    transitions.append((acq_name, 0, 0, [req_p, lk], [hold_p]))
                    cur = hold_p
                elif s_idx + 1 < len(segs):
                    done_p = f"{tid}_seg_{s_idx+1}_done"
                    places.append((done_p, 0))
                    rel_lk = t["locks"][2 * k - 1 - s_idx]
                    post.extend([done_p, rel_lk])
                    transitions.append((exec_name, seg["min"], seg["max"], pre, post))
                    cur = done_p
                else:
                    transitions.append((exec_name, seg["min"], seg["max"], pre, []))

    # Locks
    for lk in sorted(tdg["lock_kinds"].keys()):
        places.append((lk, 1))

    # Periodic / offset / jitter bindings
    for tid, pb in tdg["periodics"].items():
        per_p = f"{tid}_per"
        per_init = 0 if pb["offset"] > 0 else 1
        places.append((per_p, per_init))
        target_p = f"{tid}_ready"
        if pb["jitter"] > 0:
            jit_p = f"{tid}_jit"
            places.append((jit_p, 0))
            jit_tr = f"{tid}_jitter"
            transitions.append((jit_tr, 0, pb["jitter"], [jit_p], [target_p]))
            fire_post = [per_p, jit_p]
        else:
            fire_post = [per_p, target_p]
        fire_pre = [per_p]
        if use_bounded_periodic_inh:
            fire_pre.append(f"{target_p}?-1")
        transitions.append((f"{tid}_fire", pb["period"], pb["period"], fire_pre, fire_post))
        if pb["offset"] > 0:
            off_p = f"{tid}_off"
            places.append((off_p, 1))
            off_post = [per_p, jit_p] if pb["jitter"] > 0 else [per_p, target_p]
            transitions.append((f"{tid}_offset_fire", pb["offset"], pb["offset"] + pb["jitter"], [off_p], off_post))

    # Fast lookup for mutable transitions postsets
    tr_map = {t[0]: t for t in transitions}

    def last_exec(tid: str) -> str:
        t = tdg["tasks"][tid]
        return f"{tid}_exec" if len(t["segments"]) == 1 else f"{tid}_exec_{len(t['segments'])}"

    def entry_place_for(src: str, dst: str) -> str:
        if dst in tdg["and_join_tasks"]:
            idx = tdg["and_join_tasks"][dst].index(src)
            return f"{dst}_in_{idx}"
        return f"{dst}_ready"

    # Precedence edges
    for idx, e in enumerate(tdg["edges"]):
        src, dst = e["source"], e["target"]
        dmin, dmax = e["min"], e["max"]
        dst_p = entry_place_for(src, dst)
        src_t = last_exec(src)
        if dmin == 0 and dmax == 0:
            tr_map[src_t][4].append(dst_p)
        else:
            buf_p = f"{src}_to_{dst}_buf"
            places.append((buf_p, 0))
            tr_map[src_t][4].append(buf_p)
            comm_t = f"{src}_to_{dst}"
            transitions.append((comm_t, dmin, dmax, [buf_p], [dst_p]))
            tr_map[comm_t] = transitions[-1]

    # Cross-task preemption inhibitors & priorities on same core
    # Map each execution transition -> (core, eff_priority, suspendable)
    exec_info: List[Tuple[str, str, int, int, bool]] = []  # (tr_name, tid, core, eff_prio, suspendable)
    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        for s_idx, seg in enumerate(segs):
            tr_n = f"{tid}_exec" if len(segs) == 1 else f"{tid}_exec_{s_idx+1}"
            eff_p = seg["priority"] if seg["priority"] is not None else t["priority"]
            exec_info.append((tr_n, tid, t["core"], eff_p, bool(seg["preemptible"])))

    # Inhibitor arcs: if trans_L runs on core c and trans_H runs on core c with prio_H > prio_L
    for tr_l, tid_l, core_l, prio_l, susp_l in exec_info:
        in_pre_set = set()
        for tid_h in tdg["task_order"]:
            if tid_h == tid_l:
                continue
            th = tdg["tasks"][tid_h]
            if th["core"] != core_l:
                continue
            # Check if any segment of th has higher priority than prio_l
            for s_idx, seg in enumerate(th["segments"]):
                prio_h = seg["priority"] if seg["priority"] is not None else th["priority"]
                if prio_h > prio_l:
                    h_place = f"{tid_h}_ready" if s_idx == 0 else (f"{tid_h}_hold_{s_idx}" if s_idx <= len(th["locks"]) else f"{tid_h}_seg_{s_idx}_done")
                    arc = f"{h_place}{inh_op}"
                    if arc not in in_pre_set:
                        in_pre_set.add(arc)
                        tr_map[tr_l][3].append(arc)
                        cross_task_inh += 1
                    tr_h = f"{tid_h}_exec" if len(th["segments"]) == 1 else f"{tid_h}_exec_{s_idx+1}"
                    priorities.append(f"pr {tr_l} < {tr_h}")

    obs_horizon = max(hyperperiod_estimate(tdg) * 2, 100000)
    if observer_task is not None:
        done_p = f"{observer_task}_done"
        obs_on = f"{observer_task}_obs_on"
        obs_arm = f"{observer_task}_obs_armed"
        places.append((done_p, 0))
        tr_map[last_exec(observer_task)][4].append(done_p)
        obs_stop = f"{observer_task}_obs_stop"
        if tdg["starts"].get(observer_task, 0) > 0:
            places.append((obs_on, 1))
            transitions.append((obs_stop, 0, 0, [done_p, obs_on], []))
        else:
            places.append((obs_on, 0))
            places.append((obs_arm, 1))
            # Recurrent release observer: armed -> obs_on on entry place?1, re-armed by obs_stop
            obs_trig = f"{observer_task}_obs_trig"
            obs_ready_p = entry_place_for(tdg["edges"][0]["source"], observer_task) if False else (
                f"{observer_task}_ready"
            )
            transitions.append((obs_trig, 0, 0, [obs_arm, f"{obs_ready_p}?1", f"{obs_on}?-1", f"{done_p}?-1"], [obs_on]))
            transitions.append((obs_stop, 0, 0, [done_p, obs_on], [obs_arm]))
            for tname_reg, _, _, _, _ in list(transitions):
                if tname_reg not in (obs_trig, obs_stop):
                    priorities.append(f"pr {tname_reg} < {obs_trig}")
                    priorities.append(f"pr {tname_reg} < {obs_stop}")
        transitions.append((f"{observer_task}_obs_clk", obs_horizon, obs_horizon, [obs_on], []))

    lines = [f"net {tdg['name']}_{mode}"]
    for pname, init_m in places:
        lines.append(f"pl {pname} ({init_m})")
    for tname, eft, lft, pre, post in transitions:
        pre_s = " ".join(pre)
        post_s = " ".join(post)
        lines.append(f"tr {tname} [{eft},{lft}] {pre_s} -> {post_s}".rstrip())
    for pr in sorted(set(priorities)):
        lines.append(pr)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    return {
        "places": len(places),
        "transitions": len(transitions),
        "inhibitor_arcs": cross_task_inh,
        "obs_horizon": obs_horizon,
    }


# ---------------------------------------------------------------------------
# 2. Oris / Sirio (.xpn) generator
# ---------------------------------------------------------------------------
def generate_oris_xpn(tdg: Dict[str, Any], out_path: Path) -> Dict[str, Any]:
    """Generate Sirio .xpn file for TPN Restart (ordinary inhibitor + priority)."""
    places: List[Tuple[str, int]] = []
    transitions: List[Tuple[str, int, int, Optional[int]]] = []
    pres: List[Tuple[str, str]] = []
    posts: List[Tuple[str, str]] = []
    inhibs: List[Tuple[str, str]] = []

    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        ready_p = f"{tid}_ready"
        places.append((ready_p, tdg["starts"].get(tid, 0)))
        if tid in tdg["and_join_tasks"]:
            in_ps = [f"{tid}_in_{i}" for i in range(len(tdg["and_join_tasks"][tid]))]
            for ip in in_ps:
                places.append((ip, 0))
            j_name = f"{tid}_join"
            transitions.append((j_name, 0, 0, 1000))
            for ip in in_ps:
                pres.append((ip, j_name))
            posts.append((j_name, ready_p))
        entry_ps = [ready_p]

        if len(segs) == 1:
            t_name = f"{tid}_exec"
            transitions.append((t_name, segs[0]["min"], segs[0]["max"], t["priority"]))
            for ep in entry_ps:
                pres.append((ep, t_name))
        else:
            cur = entry_ps[0]
            k = len(t["locks"])
            for s_idx, seg in enumerate(segs):
                exec_name = f"{tid}_exec_{s_idx+1}"
                eff_p = seg["priority"] if seg["priority"] is not None else t["priority"]
                transitions.append((exec_name, seg["min"], seg["max"], eff_p))
                if s_idx == 0:
                    for ep in entry_ps:
                        pres.append((ep, exec_name))
                else:
                    pres.append((cur, exec_name))
                if s_idx < k:
                    req_p = f"{tid}_req_{s_idx+1}"
                    hold_p = f"{tid}_hold_{s_idx+1}"
                    places.append((req_p, 0))
                    places.append((hold_p, 0))
                    posts.append((exec_name, req_p))
                    acq_name = f"{tid}_acq_{s_idx+1}"
                    transitions.append((acq_name, 0, 0, t["priority"]))
                    pres.append((req_p, acq_name))
                    pres.append((t["locks"][s_idx], acq_name))
                    posts.append((acq_name, hold_p))
                    cur = hold_p
                elif s_idx + 1 < len(segs):
                    done_p = f"{tid}_seg_{s_idx+1}_done"
                    places.append((done_p, 0))
                    posts.append((exec_name, done_p))
                    posts.append((exec_name, t["locks"][2 * k - 1 - s_idx]))
                    cur = done_p

    for lk in sorted(tdg["lock_kinds"].keys()):
        places.append((lk, 1))

    for tid, pb in tdg["periodics"].items():
        per_p = f"{tid}_per"
        places.append((per_p, 0 if pb["offset"] > 0 else 1))
        target_p = f"{tid}_ready"
        if pb["jitter"] > 0:
            jit_p = f"{tid}_jit"
            places.append((jit_p, 0))
            transitions.append((f"{tid}_jitter", 0, pb["jitter"], None))
            pres.append((jit_p, f"{tid}_jitter"))
            posts.append((f"{tid}_jitter", target_p))
            fire_post = jit_p
        else:
            fire_post = target_p
        transitions.append((f"{tid}_fire", pb["period"], pb["period"], None))
        pres.append((per_p, f"{tid}_fire"))
        posts.append((f"{tid}_fire", per_p))
        posts.append((f"{tid}_fire", fire_post))
        if pb["offset"] > 0:
            off_p = f"{tid}_off"
            places.append((off_p, 1))
            transitions.append((f"{tid}_offset_fire", pb["offset"], pb["offset"] + pb["jitter"], None))
            pres.append((off_p, f"{tid}_offset_fire"))
            posts.append((f"{tid}_offset_fire", per_p))
            posts.append((f"{tid}_offset_fire", fire_post))

    def last_exec(tid: str) -> str:
        t = tdg["tasks"][tid]
        return f"{tid}_exec" if len(t["segments"]) == 1 else f"{tid}_exec_{len(t['segments'])}"

    for e in tdg["edges"]:
        src, dst = e["source"], e["target"]
        dmin, dmax = e["min"], e["max"]
        dst_p = f"{dst}_in_{tdg['and_join_tasks'][dst].index(src)}" if dst in tdg["and_join_tasks"] else f"{dst}_ready"
        src_t = last_exec(src)
        if dmin == 0 and dmax == 0:
            posts.append((src_t, dst_p))
        else:
            buf_p = f"{src}_to_{dst}_buf"
            places.append((buf_p, 0))
            posts.append((src_t, buf_p))
            comm_t = f"{src}_to_{dst}"
            transitions.append((comm_t, dmin, dmax, None))
            pres.append((buf_p, comm_t))
            posts.append((comm_t, dst_p))

    seen_inh = set()
    for tid_l in tdg["task_order"]:
        tl = tdg["tasks"][tid_l]
        for s_l, seg_l in enumerate(tl["segments"]):
            tr_l = f"{tid_l}_exec" if len(tl["segments"]) == 1 else f"{tid_l}_exec_{s_l+1}"
            prio_l = seg_l["priority"] if seg_l["priority"] is not None else tl["priority"]
            for tid_h in tdg["task_order"]:
                if tid_h == tid_l:
                    continue
                th = tdg["tasks"][tid_h]
                if th["core"] != tl["core"]:
                    continue
                for s_h, seg_h in enumerate(th["segments"]):
                    prio_h = seg_h["priority"] if seg_h["priority"] is not None else th["priority"]
                    if prio_h > prio_l:
                        h_place = f"{tid_h}_ready" if s_h == 0 else (f"{tid_h}_hold_{s_h}" if s_h <= len(th["locks"]) else f"{tid_h}_seg_{s_h}_done")
                        if (h_place, tr_l) not in seen_inh:
                            seen_inh.add((h_place, tr_l))
                            inhibs.append((h_place, tr_l))

    lines = ["<xpn>"]
    for pname, mk in places:
        lines.append(f'  <place name="{pname}" marking="{mk}"/>')
    for tname, eft, lft, prio in transitions:
        p_attr = f' priority="{prio}"' if prio is not None else ""
        lines.append(f'  <transition name="{tname}" eft="{eft}" lft="{lft}"{p_attr}/>')
    for p, t in pres:
        lines.append(f'  <pre place="{p}" transition="{t}"/>')
    for t, p in posts:
        lines.append(f'  <post transition="{t}" place="{p}"/>')
    for p, t in inhibs:
        lines.append(f'  <inhibitor place="{p}" transition="{t}"/>')
    lines.append("</xpn>")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return {"places": len(places), "transitions": len(transitions), "inhibitor_arcs": len(inhibs)}


# ---------------------------------------------------------------------------
# 3. Romeo (.cts) generator (for swtpn_resume and cts_restart)
# ---------------------------------------------------------------------------
def generate_romeo_cts(
    tdg: Dict[str, Any],
    out_path: Path,
    mode: str = "swtpn_resume",  # "swtpn_resume" or "cts_restart"
    query_lines: Optional[List[str]] = None,
    track_done_tasks: Optional[List[str]] = None,
    emit_graph: bool = True,
) -> Dict[str, Any]:
    """Generate Romeo .cts model and return structural counts."""
    is_swtpn = (mode == "swtpn_resume")
    vars_init: List[Tuple[str, int]] = []
    trans_blocks: List[str] = []
    cross_task_inh = 0
    num_places = 0
    num_trans = 0

    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        vars_init.append((f"{tid}_ready", tdg["starts"].get(tid, 0)))
        num_places += 1
        if tid in tdg["and_join_tasks"]:
            in_vs = [f"{tid}_in_{i}" for i in range(len(tdg["and_join_tasks"][tid]))]
            for iv in in_vs:
                vars_init.append((iv, 0))
                num_places += 1
            cond = " and ".join(f"{iv} >= 1" for iv in in_vs)
            body = "\n".join(f"  {iv} = {iv} - 1;" for iv in in_vs) + f"\n  {tid}_ready = min(1, {tid}_ready + 1);"
            trans_blocks.append(f"transition [priority=1000] {tid}_join [0, 0] when ({cond}) {{\n{body}\n}}")
            num_trans += 1
        if len(segs) > 1:
            k = len(t["locks"])
            for s_idx in range(len(segs) - 1):
                if s_idx < k:
                    vars_init.extend([(f"{tid}_req_{s_idx+1}", 0), (f"{tid}_hold_{s_idx+1}", 0)])
                    num_places += 2
                else:
                    vars_init.append((f"{tid}_seg_{s_idx+1}_done", 0))
                    num_places += 1

    for lk in sorted(tdg["lock_kinds"].keys()):
        vars_init.append((lk, 1))
        num_places += 1

    for tid, pb in tdg["periodics"].items():
        vars_init.append((f"{tid}_per", 0 if pb["offset"] > 0 else 1))
        num_places += 1
        if pb["jitter"] > 0:
            vars_init.append((f"{tid}_jit", 0))
            num_places += 1
        if pb["offset"] > 0:
            vars_init.append((f"{tid}_off", 1))
            num_places += 1

    # Buffer places
    buf_edges: List[Tuple[str, str, int, int, str]] = []
    for e in tdg["edges"]:
        if e["min"] > 0 or e["max"] > 0:
            buf_v = f"{e['source']}_to_{e['target']}_buf"
            vars_init.append((buf_v, 0))
            num_places += 1
            buf_edges.append((e["source"], e["target"], e["min"], e["max"], buf_v))

    if track_done_tasks:
        for dt in track_done_tasks:
            vars_init.append((f"{dt}_done", 0))
            num_places += 1

    init_block = ["initially {"] + [f"  int {v} = {val};" for v, val in vars_init] + ["}"]

    def post_assignments_for(src: str) -> List[str]:
        assigns = []
        for e in tdg["edges"]:
            if e["source"] != src:
                continue
            dst = e["target"]
            if e["min"] == 0 and e["max"] == 0:
                if dst in tdg["and_join_tasks"]:
                    v = f"{dst}_in_{tdg['and_join_tasks'][dst].index(src)}"
                else:
                    v = f"{dst}_ready"
                assigns.append(f"  {v} = min(1, {v} + 1);")
            else:
                buf_v = f"{src}_to_{dst}_buf"
                assigns.append(f"  {buf_v} = min(1, {buf_v} + 1);")
        if track_done_tasks and src in track_done_tasks:
            assigns.append(f"  {src}_done = 1;")
        return assigns

    # Transitions for tasks
    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        entry_vs = [f"{tid}_ready"]

        k = len(t["locks"])
        for s_idx, seg in enumerate(segs):
            tr_name = f"{tid}_exec" if len(segs) == 1 else f"{tid}_exec_{s_idx+1}"
            eff_p = seg["priority"] if seg["priority"] is not None else t["priority"]
            pre_vs = entry_vs if s_idx == 0 else ([f"{tid}_hold_{s_idx}"] if s_idx <= k else [f"{tid}_seg_{s_idx}_done"])

            # Higher priority peer vars on same core
            peer_vars = []
            for tid_h in tdg["task_order"]:
                if tid_h == tid:
                    continue
                th = tdg["tasks"][tid_h]
                if th["core"] != t["core"]:
                    continue
                for s_h, seg_h in enumerate(th["segments"]):
                    prio_h = seg_h["priority"] if seg_h["priority"] is not None else th["priority"]
                    if prio_h > eff_p:
                        hv = f"{tid_h}_ready" if s_h == 0 else (f"{tid_h}_hold_{s_h}" if s_h <= len(th["locks"]) else f"{tid_h}_seg_{s_h}_done")
                        if hv not in peer_vars:
                            peer_vars.append(hv)
            cross_task_inh += len(peer_vars)

            when_parts = [f"{v} >= 1" for v in pre_vs]
            if not is_swtpn and peer_vars:
                when_parts.extend([f"{hv} == 0" for hv in peer_vars])

            attr = ""
            if is_swtpn:
                if peer_vars:
                    sub = " - ".join(peer_vars)
                    speed = f"min(1, max(0, 1 - {sub}))"
                else:
                    speed = "1"
                attr = f"[priority={eff_p}, speed={speed}] "
            else:
                attr = f"[priority={eff_p}] "

            body = [f"  {v} = {v} - 1;" for v in pre_vs]
            is_last = (s_idx + 1 == len(segs))
            if s_idx < k:
                req_v = f"{tid}_req_{s_idx+1}"
                hold_v = f"{tid}_hold_{s_idx+1}"
                body.append(f"  {req_v} = {req_v} + 1;")
                trans_blocks.append(
                    f"transition {attr}{tr_name} [{seg['min']}, {seg['max']}] when ({' and '.join(when_parts)}) {{\n"
                    + "\n".join(body) + "\n}"
                )
                num_trans += 1
                lk = t["locks"][s_idx]
                acq_body = f"  {req_v} = {req_v} - 1;\n  {lk} = {lk} - 1;\n  {hold_v} = {hold_v} + 1;"
                trans_blocks.append(
                    f"transition [priority={eff_p}] {tid}_acq_{s_idx+1} [0, 0] when ({req_v} >= 1 and {lk} >= 1) {{\n{acq_body}\n}}"
                )
                num_trans += 1
            elif not is_last:
                done_v = f"{tid}_seg_{s_idx+1}_done"
                rel_lk = t["locks"][2 * k - 1 - s_idx]
                body.append(f"  {done_v} = {done_v} + 1;")
                body.append(f"  {rel_lk} = {rel_lk} + 1;")
                trans_blocks.append(
                    f"transition {attr}{tr_name} [{seg['min']}, {seg['max']}] when ({' and '.join(when_parts)}) {{\n"
                    + "\n".join(body) + "\n}"
                )
                num_trans += 1
            else:
                body.extend(post_assignments_for(tid))
                trans_blocks.append(
                    f"transition {attr}{tr_name} [{seg['min']}, {seg['max']}] when ({' and '.join(when_parts)}) {{\n"
                    + "\n".join(body) + "\n}"
                )
                num_trans += 1

    # Buffer comm transitions
    for src, dst, dmin, dmax, buf_v in buf_edges:
        dst_v = f"{dst}_in_{tdg['and_join_tasks'][dst].index(src)}" if dst in tdg["and_join_tasks"] else f"{dst}_ready"
        trans_blocks.append(
            f"transition {src}_to_{dst} [{dmin}, {dmax}] when ({buf_v} >= 1) {{\n"
            f"  {buf_v} = {buf_v} - 1;\n  {dst_v} = min(1, {dst_v} + 1);\n}}"
        )
        num_trans += 1

    # Periodic / offset / jitter
    for tid, pb in tdg["periodics"].items():
        per_v = f"{tid}_per"
        target_v = f"{tid}_jit" if pb["jitter"] > 0 else f"{tid}_ready"
        trans_blocks.append(
            f"transition {tid}_fire [{pb['period']}, {pb['period']}] when ({per_v} >= 1) {{\n"
            f"  {per_v} = 1;\n  {target_v} = min(1, {target_v} + 1);\n}}"
        )
        num_trans += 1
        if pb["jitter"] > 0:
            trans_blocks.append(
                f"transition {tid}_jitter [0, {pb['jitter']}] when ({tid}_jit >= 1) {{\n"
                f"  {tid}_jit = {tid}_jit - 1;\n  {tid}_ready = min(1, {tid}_ready + 1);\n}}"
            )
            num_trans += 1
        if pb["offset"] > 0:
            off_v = f"{tid}_off"
            trans_blocks.append(
                f"transition {tid}_offset_fire [{pb['offset']}, {pb['offset'] + pb['jitter']}] when ({off_v} >= 1) {{\n"
                f"  {off_v} = 0;\n  {per_v} = 1;\n  {target_v} = min(1, {target_v} + 1);\n}}"
            )
            num_trans += 1

    lines = list(init_block) + [""] + trans_blocks
    if query_lines:
        lines.append("")
        lines.extend(query_lines)
    if emit_graph:
        lines.append("graph")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return {"places": num_places, "transitions": num_trans, "inhibitor_arcs": cross_task_inh}


# ---------------------------------------------------------------------------
# 4. PToPNer (.ppn) generator (deterministic upper-point, CRLF, <=4 char places)
# ---------------------------------------------------------------------------
def generate_ptopner_ppn(
    tdg: Dict[str, Any],
    out_path: Path,
    target_task: str,
    bound_values: Optional[List[int]] = None,
    use_upper: bool = True,
) -> Dict[str, Any]:
    """Generate PToPNer .ppn file (CRLF, <=4 char place names)."""
    # Place naming table (<= 4 chars)
    use_short_id = len(tdg["task_order"]) > 10
    alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    tcode = {}
    for idx, tid in enumerate(tdg["task_order"]):
        if not use_short_id and len(tid) == 1:
            tcode[tid] = tid
        elif idx < len(alphabet):
            tcode[tid] = alphabet[idx]
        else:
            tcode[tid] = f"{idx:02x}"

    places: List[Tuple[int, str, int]] = []
    place_idx: Dict[str, int] = {}

    def add_place(name: str, tokens: int = 0) -> int:
        assert len(name) <= 4, f"PToPNer place name > 4 chars: {name}"
        if name in place_idx:
            return place_idx[name]
        pid = len(places)
        places.append((pid, name, tokens))
        place_idx[name] = pid
        return pid

    # Core places
    for c in range(tdg["num_cpus"]):
        add_place(f"c{c}", 1)
    # Locks
    lock_names = sorted(tdg["lock_kinds"].keys())
    for idx, lk in enumerate(lock_names):
        add_place(f"l{idx}", 1)
    lock_to_pname = {lk: f"l{idx}" for idx, lk in enumerate(lock_names)}

    # Task places
    for tid in tdg["task_order"]:
        tc = tcode[tid]
        init_r = tdg["starts"].get(tid, 0)
        add_place(f"p{tc}r", init_r)
        add_place(f"p{tc}x", 0)
        add_place(f"p{tc}d", 0)
        if tid in tdg["periodics"]:
            pb = tdg["periodics"][tid]
            if pb["offset"] > 0:
                add_place(f"p{tc}o", 1)
                add_place(f"p{tc}p", 0)
            else:
                add_place(f"p{tc}p", 1)
            if pb["jitter"] > 0:
                add_place(f"p{tc}j", 0)

    # Edge buffer places
    buf_idx = 0
    edge_bufs: Dict[Tuple[str, str], str] = {}
    for e in tdg["edges"]:
        if e["min"] > 0 or e["max"] > 0:
            bname = f"b{buf_idx}"
            buf_idx += 1
            add_place(bname, 0)
            edge_bufs[(e["source"], e["target"])] = bname

    # Compute priority ranking on each core (higher rank = higher priority)
    trans_rows: List[Tuple[str, List[int], List[int], int, str, int]] = []
    req_transitions = 0

    def p_val(idx_prio: float) -> str:
        return f"{idx_prio:.1f}".rstrip("0").rstrip(".") if "." in f"{idx_prio:.1f}" else str(idx_prio)

    # Rank priorities within each core: base integer rank 1, 2, ...
    core_prio_ranks: Dict[Tuple[int, int], int] = {}
    for c in range(tdg["num_cpus"]):
        prios = sorted({tdg["tasks"][tid]["priority"] for tid in tdg["task_order"] if tdg["tasks"][tid]["core"] == c})
        for rk, pr in enumerate(prios, start=1):
            core_prio_ranks[(c, pr)] = rk

    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        tc = tcode[tid]
        c = t["core"]
        cp_id = place_idx[f"c{c}"]
        pr_id = place_idx[f"p{tc}r"]
        px_id = place_idx[f"p{tc}x"]
        pd_id = place_idx[f"p{tc}d"]
        rk = core_prio_ranks[(c, t["priority"])]

        # Periodic
        if tid in tdg["periodics"]:
            pb = tdg["periodics"][tid]
            pp_id = place_idx[f"p{tc}p"]
            if pb["jitter"] > 0:
                pj_id = place_idx[f"p{tc}j"]
                trans_rows.append((f"{tid}_fire", [pp_id], [pp_id, pj_id], pb["period"], "0", 0))
                j_t = pb["jitter"] if use_upper else 0
                trans_rows.append((f"{tid}_jit", [pj_id], [pr_id], j_t, "0", 0))
            else:
                trans_rows.append((f"{tid}_fire", [pp_id], [pp_id, pr_id], pb["period"], "0", 0))
            if pb["offset"] > 0:
                po_id = place_idx[f"p{tc}o"]
                off_post = [pp_id, place_idx[f"p{tc}j"]] if pb["jitter"] > 0 else [pp_id, pr_id]
                trans_rows.append((f"{tid}_off", [po_id], off_post, pb["offset"] + (pb["jitter"] if use_upper else 0), "0", 0))

        # Acquire core
        trans_rows.append((f"{tid}_acq", [cp_id, pr_id], [px_id], 0, f"{rk}.1", 0))

        # Explicit preemption requeue transitions for strictly lower-priority tasks on same core
        for tid_l in tdg["task_order"]:
            tl = tdg["tasks"][tid_l]
            if tl["core"] == c and tl["priority"] < t["priority"]:
                tcl = tcode[tid_l]
                trans_rows.append((
                    f"{tid}_p{tid_l}",
                    [place_idx[f"p{tcl}x"], pr_id],
                    [place_idx[f"p{tcl}r"], px_id],
                    0,
                    f"{rk}.0",
                    0,
                ))
                req_transitions += 1

        # Exec transition (point time = sum of segment max if use_upper else min)
        dur = sum(s["max"] if use_upper else s["min"] for s in t["segments"])
        exec_post = [cp_id, pd_id]
        for e in tdg["edges"]:
            if e["source"] == tid:
                if (e["source"], e["target"]) in edge_bufs:
                    exec_post.append(place_idx[edge_bufs[(e["source"], e["target"])]])
                else:
                    exec_post.append(place_idx[f"p{tcode[e['target']]}r"])
        # Can be preempted if strictly higher priority exists on same core
        can_preempt = 1 if any(tdg["tasks"][o]["core"] == c and tdg["tasks"][o]["priority"] > t["priority"] for o in tdg["task_order"]) and t["preemptible"] else 0
        trans_rows.append((f"{tid}_exec", [px_id], exec_post, dur, "0", can_preempt))
        # Clear done token immediately so periodic repeats don't accumulate, lower prio than next trigger
        trans_rows.append((f"{tid}_clr", [pd_id], [], 0, "4.0" if len(tdg["task_order"]) <= 3 else "99.0", 0))

    for (src, dst), bname in edge_bufs.items():
        e = next(x for x in tdg["edges"] if x["source"] == src and x["target"] == dst)
        trans_rows.append((f"{src}_2_{dst}", [place_idx[bname]], [place_idx[f"p{tcode[dst]}r"]], e["max"] if use_upper else e["min"], "0", 0))

    if bound_values is None:
        bound_values = [sum(s["max"] for s in tdg["tasks"][target_task]["segments"])]

    lines = ["transition  preset  postset  time  prior  is_suspend"]
    for idx, (tname, pre, post, dur, pr, susp) in enumerate(trans_rows):
        pre_s = ",".join(str(x) for x in pre) + "."
        post_s = ",".join(str(x) for x in post) + "." if post else "."
        suffix = "  @" if idx == len(trans_rows) - 1 else ""
        lines.append(f"{tname:<12} {pre_s:<8} {post_s:<10} {dur:<5} {pr:<6} {susp}{suffix}")

    lines.append("place    name    tokens")
    for pid, pname, tok in places:
        suffix = "  @" if pid == len(places) - 1 else ""
        lines.append(f"{pid:<8} {pname:<8} {tok}{suffix}")

    t_done_p = f"p{tcode[target_task]}d"
    t_ready_p = f"p{tcode[target_task]}r"
    for fidx, bval in enumerate(bound_values):
        lines.append("formula  relation_op  value  operator  former_formula  latter_formula")
        lines.append(f"1        0            0      {t_done_p:<8} 0               0")
        lines.append(f"2        <=           {bval:<8} AF        0               1")
        lines.append(f"3        0            0      {t_ready_p:<8} 0               0")
        lines.append("4        0            0      Rarrow    3               2")
        end_mk = "@" if fidx == len(bound_values) - 1 else "#"
        lines.append(f"5        0            0      AG        0               4  {end_mk}")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(("\r\n".join(lines) + "\r\n").encode("utf-8"))
    return {"places": len(places), "transitions": len(trans_rows), "requeue_transitions": req_transitions}


# ---------------------------------------------------------------------------
# 5. UPPAAL SWTA / C-TPN (.xml + .q) generator (with AND-joins, mutex locks, jitter, multi-out joins)
# ---------------------------------------------------------------------------
def generate_uppaal_swta(
    tdg: Dict[str, Any],
    xml_path: Path,
    q_path: Path,
    query_targets: List[str],
    include_not_deadlock: bool = True,
) -> Dict[str, Any]:
    """Generate UPPAAL SWTA (C-TPN rate-guard encoding) .xml and .q files."""
    multi_out_joins = tdg.get("multi_out_joins", {})
    and_joins = tdg.get("and_join_tasks", {})

    # Map multi_out_joins outputs as incoming edges from Sync_{jid}
    syn_edges_by_target: Dict[str, List[Dict[str, Any]]] = {}
    for jid, jinfo in multi_out_joins.items():
        for oe in jinfo["outputs"]:
            syn_edges_by_target.setdefault(oe["target"], []).append({
                "source": jid,
                "target": oe["target"],
                "min": oe["min"],
                "max": oe["max"],
                "kind": oe.get("kind", "precedence"),
            })

    decl_lines = ["const int PRIO_NONE = 0;"]
    for tid in tdg["task_order"]:
        decl_lines.append(f"bool ready_{tid} = {'true' if tdg['starts'].get(tid, 0) > 0 else 'false'};")
    for tid in tdg["task_order"]:
        needs_chan = any(e["source"] == tid for e in tdg["edges"]) or any(
            tid in jinfo["inputs"] for jinfo in multi_out_joins.values()
        )
        if needs_chan:
            decl_lines.append(f"broadcast chan done_{tid};")
    for jid in multi_out_joins:
        decl_lines.append(f"broadcast chan done_{jid};")
    if tdg["lock_kinds"]:
        decl_lines.append("urgent broadcast chan urg_go;")
    for lk in sorted(tdg["lock_kinds"].keys()):
        decl_lines.append(f"bool lock_{lk} = true;")

    # Peer guard literals and mutual-exclusion scheduler function per core
    peer_guard_literals = 0
    for c in range(tdg["num_cpus"]):
        ctasks = [tdg["tasks"][tid] for tid in tdg["task_order"] if tdg["tasks"][tid]["core"] == c]
        for tidx, t in enumerate(ctasks, start=1):
            decl_lines.append(f"const int TID_{t['id']} = {tidx};")
        ctasks_sorted = sorted(ctasks, key=lambda x: (-x["priority"], x["id"]))
        decl_lines.append(f"int active_task_c{c}() {{")
        for t in ctasks_sorted:
            decl_lines.append(f"  if (ready_{t['id']}) return TID_{t['id']};")
        decl_lines.append("  return PRIO_NONE;")
        decl_lines.append("}")
        for tl in ctasks:
            peer_guard_literals += sum(1 for th in ctasks if th["id"] != tl["id"] and th["priority"] > tl["priority"])

    templates_xml = []
    locations_count = 0
    edges_count = 0

    def esc(s: str) -> str:
        return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

    # Sync coordinator templates for multi-output joins (e.g. J_GLOBAL)
    sys_names: List[str] = []
    for jid, jinfo in multi_out_joins.items():
        inputs = jinfo["inputs"]
        tdecl = [f"bool join_{jid}_{idx} = false;" for idx in range(len(inputs))]
        lid = f"{jid}_Idle"
        locs = [
            f'    <location id="{lid}"><name>Idle</name></location>',
            f'    <location id="{jid}_Emit"><name>Emit</name><committed/></location>',
        ]
        locations_count += 2
        trans = []
        for idx, src in enumerate(inputs):
            others = [j for j in range(len(inputs)) if j != idx]
            if not others:
                edges_count += 1
                trans.append(
                    f'    <transition><source ref="{lid}"/><target ref="{jid}_Emit"/>'
                    f'<label kind="synchronisation">{esc(f"done_{src}?")}</label></transition>'
                )
            else:
                all_others_true = " && ".join(f"join_{jid}_{j}" for j in others)
                not_all_others = f"!({all_others_true})"
                reset_all = ", ".join(f"join_{jid}_{j} = false" for j in range(len(inputs)))
                edges_count += 2
                trans.append(
                    f'    <transition><source ref="{lid}"/><target ref="{lid}"/>'
                    f'<label kind="guard">{esc(not_all_others)}</label>'
                    f'<label kind="synchronisation">{esc(f"done_{src}?")}</label>'
                    f'<label kind="assignment">{esc(f"join_{jid}_{idx} = true")}</label></transition>'
                )
                trans.append(
                    f'    <transition><source ref="{lid}"/><target ref="{jid}_Emit"/>'
                    f'<label kind="guard">{esc(all_others_true)}</label>'
                    f'<label kind="synchronisation">{esc(f"done_{src}?")}</label>'
                    f'<label kind="assignment">{esc(reset_all)}</label></transition>'
                )
        edges_count += 1
        trans.append(
            f'    <transition><source ref="{jid}_Emit"/><target ref="{lid}"/>'
            f'<label kind="synchronisation">{esc(f"done_{jid}!")}</label></transition>'
        )
        tname = f"Sync_{jid}"
        sys_names.append(tname)
        templates_xml.append(
            f'  <template>\n    <name>{tname}</name>\n    <declaration>{esc(chr(10).join(tdecl))}</declaration>\n'
            + "\n".join(locs) + f'\n    <init ref="{lid}"/>\n' + "\n".join(trans) + "\n  </template>"
        )

    for tid in tdg["task_order"]:
        t = tdg["tasks"][tid]
        segs = t["segments"]
        bcet = sum(s["min"] for s in segs)
        wcet = sum(s["max"] for s in segs)
        pb = tdg["periodics"].get(tid)
        in_edges = [e for e in tdg["edges"] if e["target"] == tid] + syn_edges_by_target.get(tid, [])
        has_out_edge = any(e["source"] == tid for e in tdg["edges"]) or any(
            tid in jinfo["inputs"] for jinfo in multi_out_joins.values()
        )
        out_chan = f"done_{tid}" if has_out_edge else None
        starts_ready = tdg["starts"].get(tid, 0) > 0
        c = t["core"]
        join_srcs = and_joins.get(tid, [])

        need_resp = (tid in query_targets)
        tdecl = [f"clock exec_{tid};"]
        if need_resp:
            tdecl.append(f"clock resp_{tid};")
        if pb:
            tdecl.append(f"clock per_{tid};")
        if any(e["max"] > 0 for e in in_edges):
            tdecl.append(f"clock comm_{tid};")
        if len(join_srcs) > 1:
            for idx in range(len(join_srcs)):
                tdecl.append(f"bool j_{tid}_{idx} = false;")

        resp_zero_inv = f" && resp_{tid}' == 0" if need_resp else ""
        resp_reset_asg = f", resp_{tid} = 0" if need_resp else ""

        locs = []
        trans = []
        lid = 0

        def new_loc(name: str, inv: str, urgent: bool = False) -> str:
            nonlocal lid, locations_count
            i = f"{tid}_L{lid}"
            lid += 1
            locations_count += 1
            urg = "<urgent/>" if urgent else ""
            inv_tag = f'<label kind="invariant">{esc(inv)}</label>' if inv else ""
            locs.append(f'    <location id="{i}"><name>{esc(name)}</name>{inv_tag}{urg}</location>')
            return i

        def add_tr(src: str, dst: str, guard: str = "", sync: str = "", assign: str = ""):
            nonlocal edges_count
            edges_count += 1
            parts = [f'<transition><source ref="{src}"/><target ref="{dst}"/>']
            if guard:
                parts.append(f'<label kind="guard">{esc(guard)}</label>')
            if sync:
                parts.append(f'<label kind="synchronisation">{esc(sync)}</label>')
            if assign:
                parts.append(f'<label kind="assignment">{esc(assign)}</label>')
            parts.append("</transition>")
            trans.append("    " + "".join(parts))

        def build_exec_chain(entry_ref: str, done_ref: str, done_assign_extra: str = "", extra_inv: str = "") -> str:
            """Wire Active/Lock states from entry_ref (Wait/Run start) to done_ref."""
            nonlocal locations_count
            lk_list = t["locks"]
            if len(lk_list) == 1 and len(segs) == 3:
                lk = lk_list[0]
                s0, s1, s2 = segs[0], segs[1], segs[2]
                a1 = entry_ref
                # Rename/update invariant isn't needed if entry_ref is newly created; return first Active loc id
                # Here caller passes target_end_assign/extra_inv, we create chain nodes starting at first loc!
            return ""

        extra_per_inv = f" && per_{tid} <= {pb['period']}" if pb else ""

        def make_exec_subgraph(done_ref: str, done_extra_assign: str = "") -> str:
            lk_list = t["locks"]
            if len(lk_list) == 1 and len(segs) == 3:
                lk = lk_list[0]
                s0, s1, s2 = segs[0], segs[1], segs[2]
                a1 = new_loc("Active1", f"exec_{tid}' == (active_task_c{c}() == TID_{tid} ? 1 : 0) && exec_{tid} <= {s0['max']}{extra_per_inv}")
                wl = new_loc("WaitLock", f"exec_{tid}' == 0{extra_per_inv}")
                a2 = new_loc("Active2", f"exec_{tid}' == (active_task_c{c}() == TID_{tid} ? 1 : 0) && exec_{tid} <= {s1['max']}{extra_per_inv}")
                a3 = new_loc("Active3", f"exec_{tid}' == (active_task_c{c}() == TID_{tid} ? 1 : 0) && exec_{tid} <= {s2['max']}{extra_per_inv}")
                add_tr(a1, wl, guard=f"active_task_c{c}() == TID_{tid} && exec_{tid} >= {s0['min']}", assign=f"exec_{tid} = 0, ready_{tid} = false")
                add_tr(wl, a2, guard=f"lock_{lk}", sync="urg_go!", assign=f"lock_{lk} = false, ready_{tid} = true, exec_{tid} = 0")
                add_tr(a2, a3, guard=f"active_task_c{c}() == TID_{tid} && exec_{tid} >= {s1['min']}", assign=f"lock_{lk} = true, exec_{tid} = 0")
                asg_done = f"ready_{tid} = false{done_extra_assign}"
                add_tr(a3, done_ref, guard=f"active_task_c{c}() == TID_{tid} && exec_{tid} >= {s2['min']}", sync=f"{out_chan}!" if out_chan else "", assign=asg_done)
                return a1
            run_l = new_loc("Active", f"exec_{tid}' == (active_task_c{c}() == TID_{tid} ? 1 : 0) && exec_{tid} <= {wcet}{extra_per_inv}")
            asg_done = f"ready_{tid} = false{done_extra_assign}"
            add_tr(run_l, done_ref, guard=f"active_task_c{c}() == TID_{tid} && exec_{tid} >= {bcet}", sync=f"{out_chan}!" if out_chan else "", assign=asg_done)
            return run_l

        if pb is not None:
            per = pb["period"]
            off = pb["offset"]
            jit = pb["jitter"]
            idle_l = new_loc("Idle", f"exec_{tid}' == 0{resp_zero_inv} && per_{tid} <= {per}")
            run_l = make_exec_subgraph(idle_l)
            if off > 0:
                init_ref = new_loc("OffsetWait", f"exec_{tid}' == 0{resp_zero_inv} && per_{tid} <= {off + jit}")
                add_tr(init_ref, run_l, guard=f"per_{tid} >= {off}", assign=f"per_{tid} = 0, exec_{tid} = 0{resp_reset_asg}, ready_{tid} = true")
            else:
                init_ref = run_l if starts_ready else idle_l
            if jit > 0:
                jit_l = new_loc("JitterWait", f"exec_{tid}' == 0{resp_zero_inv} && per_{tid} <= {jit}")
                add_tr(idle_l, jit_l, guard=f"per_{tid} == {per}", assign=f"per_{tid} = 0")
                add_tr(jit_l, run_l, assign=f"exec_{tid} = 0{resp_reset_asg}, ready_{tid} = true")
            else:
                add_tr(idle_l, run_l, guard=f"per_{tid} == {per}", assign=f"per_{tid} = 0, exec_{tid} = 0{resp_reset_asg}, ready_{tid} = true")
        elif in_edges:
            comm_zero = f" && comm_{tid}' == 0" if any(e["max"] > 0 for e in in_edges) else ""
            idle_l = new_loc("Idle", f"exec_{tid}' == 0{resp_zero_inv}{comm_zero}")
            done_l = new_loc("Done", f"exec_{tid}' == 0{resp_zero_inv}{comm_zero}")
            run_l = make_exec_subgraph(done_l)
            init_ref = run_l if starts_ready else idle_l
            if len(join_srcs) > 1 and all(e["min"] == 0 and e["max"] == 0 for e in in_edges):
                for idx, src in enumerate(join_srcs):
                    others = [j for j in range(len(join_srcs)) if j != idx]
                    all_others = " && ".join(f"j_{tid}_{j}" for j in others)
                    not_others = f"!({all_others})"
                    reset_all = ", ".join(f"j_{tid}_{j} = false" for j in range(len(join_srcs)))
                    for src_state in (idle_l, done_l):
                        add_tr(src_state, src_state, guard=not_others, sync=f"done_{src}?", assign=f"j_{tid}_{idx} = true")
                        add_tr(src_state, run_l, guard=all_others, sync=f"done_{src}?", assign=f"{reset_all}, ready_{tid} = true, exec_{tid} = 0{resp_reset_asg}")
            else:
                for e in in_edges:
                    if e["min"] == 0 and e["max"] == 0:
                        add_tr(idle_l, run_l, sync=f"done_{e['source']}?", assign=f"ready_{tid} = true, exec_{tid} = 0{resp_reset_asg}")
                        add_tr(done_l, run_l, sync=f"done_{e['source']}?", assign=f"ready_{tid} = true, exec_{tid} = 0{resp_reset_asg}")
                    else:
                        comm_l = new_loc(f"Comm_{e['source']}", f"comm_{tid} <= {e['max']} && exec_{tid}' == 0{resp_zero_inv}")
                        add_tr(idle_l, comm_l, sync=f"done_{e['source']}?", assign=f"comm_{tid} = 0")
                        add_tr(done_l, comm_l, sync=f"done_{e['source']}?", assign=f"comm_{tid} = 0")
                        add_tr(comm_l, run_l, guard=f"comm_{tid} >= {e['min']}", assign=f"ready_{tid} = true, exec_{tid} = 0{resp_reset_asg}")
        else:
            done_l = new_loc("Done", f"exec_{tid}' == 0{resp_zero_inv}")
            run_l = make_exec_subgraph(done_l)
            init_ref = run_l

        sys_names.append(tid)
        templates_xml.append(
            f'  <template>\n    <name>{tid}</name>\n    <declaration>{esc(chr(10).join(tdecl))}</declaration>\n'
            + "\n".join(locs) + f'\n    <init ref="{init_ref}"/>\n' + "\n".join(trans) + "\n  </template>"
        )

    sys_list = ", ".join(sys_names)
    queries = []
    if include_not_deadlock:
        queries.append(("A[] not deadlock", "Deadlock check"))
    for qt in query_targets:
        has_idle_or_done = tdg["periodics"].get(qt) is not None
        loc_ref = f"{qt}.Idle" if has_idle_or_done else f"{qt}.Done"
        queries.append((f"inf{{{loc_ref}}}: {qt}.resp_{qt}", f"BCRT of {qt}"))
        queries.append((f"sup{{{loc_ref}}}: {qt}.resp_{qt}", f"WCRT of {qt}"))

    q_xml = "\n".join(
        f'    <query><formula>{esc(f)}</formula><comment>{esc(c)}</comment></query>'
        for f, c in queries
    )
    xml_content = (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        "<!DOCTYPE nta PUBLIC '-//Uppaal Team//DTD Flat System 1.6//EN' 'http://www.it.uu.se/research/group/darts/uppaal/flat-1_6.dtd'>\n"
        f'<nta>\n  <declaration>\n{esc(chr(10).join(decl_lines))}\n  </declaration>\n'
        + "\n".join(templates_xml)
        + f'\n  <system>system {sys_list};</system>\n  <queries>\n{q_xml}\n  </queries>\n</nta>\n'
    )
    xml_path.parent.mkdir(parents=True, exist_ok=True)
    xml_path.write_text(xml_content, encoding="utf-8")
    q_path.write_text("\n".join(f for f, _ in queries) + "\n", encoding="utf-8")

    return {
        "locations": locations_count,
        "edges": edges_count,
        "peer_guard_literals": peer_guard_literals,
    }
