# TDG JSON to Priority Time Petri Net (P-TPN) Correspondence

[`lower_tdg`](../src/lower/lower.cpp) converts a TDG JSON graph ([`tdg::Graph`](../src/model/tdg/graph.h)) into a [`petri::Net`](../src/model/ptpn/net.h) and [`LoweringTrace`](../src/lower/trace.h) in three structural steps: **node conversion**, **edge conversion**, and **binding/lock/core attachment**.

---

## 1. Node Conversion (TDG Node -> P-T Chain)

Standalone diagram: [node_lowering.mmd](diagrams/node_lowering.mmd)

```mermaid
flowchart LR
  subgraph Task0["Task (k = 0 locks)"]
    direction LR
    T_RD(("T_ready\ncap=kappa, sat=true")) -->|1| T_EX["T_exec\nSI=[a0, b0], prio, core, susp"]
    T_EX -.->|"empty post-set if sink"| SINK(["consumed"])
  end

  subgraph TaskK["Task (k = 2 nested locks: L1, L2 -> 2k+1 = 5 segments)"]
    direction LR
    RD(("T_ready")) -->|1| E1["T_exec_1\nseg 0"]
    E1 -->|1| R1(("T_req_1"))
    R1 -->|1| A1["T_acq_1\n[0, 0], susp=false"]
    A1 -->|1| H1(("T_hold_1"))
    H1 -->|1| E2["T_exec_2\nseg 1"]
    E2 -->|1| R2(("T_req_2"))
    R2 -->|1| A2["T_acq_2\n[0, 0], susp=false"]
    A2 -->|1| H2(("T_hold_2"))
    H2 -->|1| E3["T_exec_3\nseg 2 (rel L2)"]
    E3 -->|1| SD3(("T_seg_3_done"))
    SD3 -->|1| E4["T_exec_4\nseg 3 (rel L1)"]
    E4 -->|1| SD4(("T_seg_4_done"))
    SD4 -->|1| E5["T_exec_5\nseg 4 (complete)"]
  end

  subgraph SyncNodes["Sync Nodes (Fork / Join / Empty)"]
    direction LR
    S_FORK["Non-collapsed Fork\nForkN [min, max], prio, core"]
    S_JOIN["Non-collapsed Join\nJoinN [min, max], prio, core"]
    S_EMPTY(("EmptyN\ncap=1"))
    S_COL["Pure [0, 0] Fork/Join\ncollapses into direct arcs or conjunctive entry_places"]
  end
```

- **1-segment task (`locks = []`)**: Lowers to one ready place (`<id>_ready`, `cap = task_place_capacity`, `saturate = true`) and one timed transition (`<id>_exec`). If the task has no outgoing edges, its post-arc set is empty.
- **$k$-lock task (`2k + 1` segments)**:
  - Segments `0 .. k - 1` advance through `<id>_exec_<s+1>` $\to$ `<id>_req_<s+1>` $\to$ immediate `<id>_acq_<s+1>` (`[0,0]`, `susp = false`) $\to$ `<id>_hold_<s+1>`.
  - Segments `k .. 2k - 1` release locks in LIFO order (`j = 2k - 1 - s`) and output to `<id>_seg_<s+1>_done`.
  - Final segment `2k` (`<id>_exec_<2k+1>`) completes the task.
  - **Suspendability (`T_S` vs `T_NS`)**: Forced `false` inside any `spin` lock span `[j + 1, 2k - 1 - j]`; otherwise resolved from segment override $\to$ task override $\to$ core policy (`false` for `fifo`/`unknown`, `true` otherwise).
- **Sync nodes (`fork` / `join` / `empty`)**:
  - A `[0,0]` control-only (`core = -1`) `fork` (`Task -> fork -> Tasks` with `[0,0]` precedence edges) or `join` (`Tasks -> join -> clean Task` with `[0,0]` precedence edges) collapses directly into edge wiring and creates no sync transition.
  - Otherwise, `fork`/`join` lower to `Fork<idx>`/`Join<idx>` transitions and `empty` lowers to place `Empty<idx>` (`cap = 1`).

---

## 2. Edge Conversion (TDG Edge -> P-T Wiring)

Standalone diagram: [edge_lowering.mmd](diagrams/edge_lowering.mmd)

```mermaid
flowchart LR
  subgraph ZeroDelay["1. Zero-Delay [0, 0] Precedence (Direct Post-Arc Fusion & AND-Broadcast)"]
    direction LR
    A_EX["src_exec"] -->|1| B_RD(("dst1_ready"))
    A_EX -->|1| C_RD(("dst2_ready"))
  end

  subgraph Delayed["2. Delayed [a, b] Precedence Bridge"]
    direction LR
    S_EX["src_exec"] -->|1| BUF(("src_to_dst_buf"))
    BUF -->|1| BR["src_to_dst\nSI=[a, b], core=-1"]
    BR -->|1| D_RD(("dst_ready"))
  end

  subgraph BranchXor["3. Mutually Exclusive XOR Branch (kind: branch)"]
    direction LR
    P_EX["src_exec"] -->|1| BP(("src_branch"))
    BP -->|1| B1["src_branch_X_idx\nSI=interval, core=-1"]
    BP -->|1| B2["src_branch_Y_idx\nSI=interval, core=-1"]
    B1 -->|1| X_RD(("X_ready"))
    B2 -->|1| Y_RD(("Y_ready"))
  end

  subgraph AndJoin["4. Conjunctive AND-Join (join_policy: and / Collapsed Join)"]
    direction LR
    U1_EX["U1_exec"] -->|1| IN1(("dst_in_1"))
    U2_EX["U2_exec"] -->|1| IN2(("dst_in_2"))
    IN1 -->|1| J_EX["dst_exec"]
    IN2 -->|1| J_EX
  end

  subgraph SyncWiring["5. Non-Collapsed Sync / Empty Wiring"]
    direction LR
    T_SRC["src_exec"] -->|1| SBUF(("src_to_sync_buf"))
    SBUF -->|"[0, 0]"| ST["ForkN / JoinN"]
    SBUF -->|"[a, b]"| SDLY["src_to_sync [a, b]"]
    SDLY -->|1| SRDY(("src_to_sync_ready"))
    SRDY -->|1| ST
    EMP(("EmptyN")) -->|1| EBR["EmptyN_to_dst [a, b]"]
    EBR -->|1| EDST(("dst_ready"))
  end
```

- **Ignored edges**: Self-loops (`source == target`) and visualization-only dashed edges (`"dashed"` in `style`) are skipped.
- **Zero-delay `[0,0]` precedence**: Fused directly as a post-arc from the producer's completion transition (or non-collapsed sync transition) to the target's entry place. Multiple outgoing edges broadcast tokens to all targets simultaneously.
- **Delayed `[a,b]` precedence**: Inserts `<src>_to_<dst>_buf` $\to$ control bridge `<src>_to_<dst>` (`SI = [a,b]`, `core = -1`) $\to$ target entry place.
- **XOR branch (`kind: "branch"`)**: Routes producer completion into a shared `<src>_branch` place consumed by competing `<src>_branch_<dst>_<idx>` transitions (`core = -1`).
- **Conjunctive AND-join (`join_policy: "and"` or collapsed `join`)**: Target task allocates `N` entry places (`<id>_in_1 .. <id>_in_N`) all pre-arced to its first execution transition; each incoming edge binds to the next input slot.
- **Sync-transition / `Empty` edges**: `Transition -> ForkN/JoinN` inserts a `_buf` place (plus `_ready` and delay transition if interval is non-zero); `EmptyN -> Task` uses a control bridge transition; `EmptyN -> ForkN/JoinN` adds a direct pre-arc.

---

## 3. Bindings, Locks & Core Attachment

Standalone diagram: [binding_lowering.mmd](diagrams/binding_lowering.mmd)

```mermaid
flowchart LR
  subgraph Start["1. Start Binding"]
    direction LR
    S_EP(("T_ready / T_in_i\nM0 = start.tokens"))
  end

  subgraph Periodic["2. Periodic / Sporadic / Jitter / Offset Release"]
    direction LR
    OP(("T_offset_p\nM0=1 (if offset>0)")) -->|1| OT["T_offset_fire\n[O, O+J] or [O, inf), core=-1"]
    OT -->|1| PP(("T_period\nM0=0 if offset>0 else 1"))
    PP -->|1| FT["T_fire\n[P, P] or [P, inf), core=-1"]
    FT -->|1| PP
    OT -->|"jitter>0 & !sporadic"| JP(("T_jitter_p"))
    FT -->|"jitter>0 & !sporadic"| JP
    JP -->|1| JT["T_jitter\n[0, J], core=-1"]
    JT -->|1| EP(("T_ready"))
    OT -->|"else direct"| EP
    FT -->|"else direct"| EP
  end

  subgraph Locks["3. Shared Lock Place (mutex / spinlock)"]
    direction LR
    LP(("lock_name\nM0=1, cap=1")) -->|1| ACQ["T_acq_j\n[0, 0], core=task.core"]
    REL["T_exec_{2k-j}\n(LIFO release)"] -->|1| LP
  end

  subgraph CoreBind["4. Native Core Attachment (Zero CPU Places)"]
    direction LR
    TASK_T["All T_exec_* & T_acq_*\ncore = task.core\nprio = task.priority (or RM/DM rank)"]
    CTRL_T["All _fire / _jitter / _offset_fire / _to_ / _branch_\ncore = kControlCore (-1)"]
    PAR["Net::set_core_parallelism(cpu, cores_per_cpu)"]
    TASK_T --- PAR
  end
```

- **Start bindings**: Sets `initial_marking = start.tokens` on each entry place of the task (or on an `Empty` sync place).
- **Periodic / sporadic bindings**: Creates `<id>_period` (`cap = 1`, `sat = true`) and `<id>_fire` (`[P, P]` for periodic, `[P, inf)` for sporadic, `core = -1`). Non-zero `jitter` adds `<id>_jitter_p` $\to$ `<id>_jitter [0, J]`; non-zero `offset` adds `<id>_offset_p (M0=1)` $\to$ `<id>_offset_fire [O, O+J]` (or `[O, inf)`), shifting `<id>_period` `M0` to `0`.
- **Shared lock places**: Every lock in `shared_locks` / `resources` / `task.locks` gets one place (`M0 = 1`, `cap = 1`), wired as a pre-arc to every acquiring `<id>_acq_*` and a post-arc from every releasing `<id>_exec_*`.
- **Core & priority attachment**: Each task's execution and acquire transitions carry `core = task.core` and `priority` (pre-resolved to positive RM/DM ranks when a core uses `rm`/`dm`). All helper transitions (`_fire`, `_jitter`, `_offset_fire`, `_to_`, `_branch_`) run on `kControlCore` (`-1`). Core concurrency is enforced natively via `Net::set_core_parallelism(cpu, cores_per_cpu)` without synthetic CPU places.

---

## 4. Quick Reference

| TDG JSON Construct | P-TPN Places & Transitions | Key Attributes | `LoweringTrace` Field |
| :--- | :--- | :--- | :--- |
| `task` ($k=0$ locks) | `<id>_ready` $\to$ `<id>_exec` | `core = task.core`, `prio`, `susp` | `entry_place`, `exec_transitions`, `completion_transitions` |
| `task` ($k \ge 1$ locks) | `2k+1` `_exec_*` + `k` (`_req_*` $\to$ `_acq_*` $\to$ `_hold_*`) + `k-1` `_seg_*_done` | `spin` spans force `susp = false` | `lock_spans` (`request_places`, `acquire_transitions`, `hold_places`, `release_transitions`) |
| `sync` (`fork`/`join`/`empty`) | Collapsed into arcs/entries if `[0,0]`, else `ForkN`/`JoinN`/`EmptyN` | `ForkN`/`JoinN` transitions, `EmptyN` place | `node_spans` |
| `edge` (`precedence`, `[0,0]`) | Direct post-arc on source transition | Multi-edge = AND-broadcast | `Net::post_arcs` |
| `edge` (`precedence`, `[a,b]`) | `<src>_to_<dst>_buf` $\to$ `<src>_to_<dst>` | `SI = [a,b]`, `core = -1` | Control bridge |
| `edge` (`branch`) | `<src>_branch` $\to$ `<src>_branch_<dst>_<idx>` | Competing transitions, `core = -1` | Mutually exclusive choice |
| `join_policy: "and"` | `<id>_in_1 .. <id>_in_N` $\to$ `<id>_exec[_1]` | All `N` places pre-arc to entry | `entry_places` |
| `start` | Initial tokens on `entry_places` | `M0 = start.tokens` | `Net::initial_marking()` |
| `periodic` | `_period` $\leftrightarrow$ `_fire` (+ `_jitter_p`/`_jitter`, `_offset_p`/`_offset_fire`) | `core = -1`, `sat = true` | `period_place`, `periodic_transition`, `release_places`, `release_transitions` |
| `resources` / `shared_locks` | `<lock_name>` | `M0 = 1`, `cap = 1` | `lock_places`, `LockSpanTrace::lock_place` |
| `configuration` (`num_cpus`, `cores_per_cpu`) | `Net::set_core_parallelism(cpu, cores_per_cpu)` | No CPU places | `LoweringTrace::policy`, `core_policies` |
