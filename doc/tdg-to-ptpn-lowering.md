# TDG to Priority Time Petri Net (P-TPN) Lowering Specification

This document specifies the **Minimal Isomorphic Lowering** ($\mathcal{L}_{\min}$) implemented by [`lower_tdg`](../src/lower/lower.cpp) in `PrioritizedTPN`. It translates a validated Task Dependency Graph ([`tdg::Graph`](../src/model/tdg/graph.h)) into a pure mathematical Priority Time Petri Net ([`petri::Net`](../src/model/ptpn/net.h)) paired with a semantic source map ([`LoweringTrace`](../src/lower/trace.h)).

---

## 1. End-to-End Lowering Pipeline

Standalone diagram: [lowering_pipeline.mmd](diagrams/lowering_pipeline.mmd)

```mermaid
flowchart TD
  IN["Input tdg::Graph"] --> OVR["Apply options.policy_override\n(clear per-core core_policies if set)"]
  OVR --> PRIO["resolve_policy_priorities\n(compute positive RM/DM rank priorities)"]
  PRIO --> VAL["validate_supported_class\n(EDF / FIFO / LLF / PIP / PCP / SRP constraints)"]
  VAL --> COLLAPSE["Analyze pure [0, 0] Sync Collapse\n(collapsed_forks, collapsed_joins)"]

  COLLAPSE --> S1["Stage 1: Lower Tasks & Non-Collapsed Sync Nodes\n(1 ready place + 2k+1 segments + req/hold/seg_done)"]
  S1 --> S2["Stage 2: Lower Active Directed Edges\n(collapsed forks -> normal edges -> collapsed joins)"]
  S2 --> S3["Stage 3: Apply Release & Start Bindings\n(start tokens, periodic/sporadic, jitter, offset)"]
  S3 --> S4["Stage 4: Core Parallelism & Lock Places\n(set_core_parallelism, M0=1 lock places, pre/post lock arcs)"]
  S4 --> TRACE["Finalize LoweringTrace\n(sort tasks by name, rebuild_index)"]
  TRACE --> VER["Optional Net::verify_structure()"]
  VER --> OUT["Output LoweredSystem { petri::Net, LoweringTrace }"]
```

### Pre-Lowering Preparation

1. **Policy Override**: If `LowerOptions::policy_override` is set, `configured.policy` is replaced and `configured.core_policies` is cleared.
2. **RM/DM Priority Derivation** ([`policy_priorities.cpp`](../src/lower/policy_priorities.cpp)): For any core running Rate Monotonic (`rm`) or Deadline Monotonic (`dm`), `resolve_policy_priorities` sorts distinct positive keys (`period` for `rm`; `deadline > 0 ? deadline : period` for `dm`) and assigns positive rank priorities where the smallest key receives the highest integer rank (larger integer = higher priority in `petri::Net`).
3. **Supported-Class Validation** ([`lower.cpp`](../src/lower/lower.cpp)): `validate_supported_class` checks policy-specific structural invariants (`num_cpus >= 1`, `cores_per_cpu == 1`, `task_place_capacity == 1`, positive deadlines/periods for EDF/LLF, deterministic segments for LLF, and no cross-task dependencies for FIFO) before lowering begins, throwing `UnsupportedClassError` (mapped to `E-UNS-001` by `try_lower_tdg`) on violations.

---

## 2. Minimal Task & Edge Lowering

Standalone diagram: [minimal_task_and_edges.mmd](diagrams/minimal_task_and_edges.mmd)

```mermaid
flowchart LR
  subgraph Minimal["1. Minimal 1-Segment Task (No Locks, Sink)"]
    direction LR
    T_RD(("T_ready\ncap=kappa, sat=true")) -->|1| T_EX["T_exec\nSI=[a0, b0], prio, core, susp"]
    T_EX -.->|"empty post-set if sink"| SINK(["Token consumed"])
  end

  subgraph ZeroEdge["2. Zero-Delay [0, 0] Precedence (AND-Broadcast)"]
    direction LR
    A_EX["A_exec\n[a, b]"] -->|1| B_RD(("B_ready"))
    A_EX -->|1| C_RD(("C_ready"))
  end

  subgraph DelayedEdge["3. Delayed [alpha, beta] Precedence Bridge"]
    direction LR
    S_EX["src_exec"] -->|1| BUF(("src_to_dst_buf\ncap=kappa"))
    BUF -->|1| BR["src_to_dst\nSI=[alpha, beta], core=-1"]
    BR -->|1| D_RD(("dst_ready"))
  end

  subgraph XorBranch["4. Mutually Exclusive XOR Branch (EdgeKind::Branch)"]
    direction LR
    P_EX["src_exec"] -->|1| BR_P(("src_branch\ncap=kappa"))
    BR_P -->|1| BR1["src_branch_X_idx\nSI=edge_interval, core=-1"]
    BR_P -->|1| BR2["src_branch_Y_idx\nSI=edge_interval, core=-1"]
    BR1 -->|1| X_RD(("X_ready"))
    BR2 -->|1| Y_RD(("Y_ready"))
  end

  subgraph AndJoin["5. Conjunctive AND-Join (JoinPolicy::And, 2+ inputs)"]
    direction LR
    U1_EX["U1_exec"] -->|1| J_IN1(("J_in_1"))
    U2_EX["U2_exec"] -->|1| J_IN2(("J_in_2"))
    J_IN1 -->|1| J_EX["J_exec\n[a0, b0]"]
    J_IN2 -->|1| J_EX
  end
```

### Key Structural Rules

- **Zero CPU Resource Places**: Core concurrency is enforced directly by the symbolic engine via `Net::set_core_parallelism(cpu, cores_per_cpu)` and `Transition::core`. No synthetic CPU pool places or `get_core`/`exit` transitions are created.
- **Minimal 1-Segment Task**: When a task holds $k = 0$ locks and has 1 entry slot, it lowers to **1 place** (`<id>_ready`, capacity $\kappa$, `saturate = true`) and **1 transition** (`<id>_exec`, static interval `[min, max]`, task priority, core, suspendability).
- **Sink Tasks**: When a task has no outgoing active edges, its final execution transition simply has an empty `Post` arc list (`exit_place = kInvalidPlace`, `completion_transitions = {exec}`). Firing consumes the token directly without a synthetic `_consume` place.
- **Zero-Delay Arc Fusion**: A `[0, 0]` `Precedence` edge from a transition (task completion or non-collapsed sync transition) to a place (task entry or `Empty` sync place) is fused directly as a `Post` arc on the source transition. Multiple outgoing `Precedence` edges therefore implement **AND-broadcast** atomically.
- **Delayed Edge Bridge**: Non-zero edge intervals `[alpha, beta]` (parsed from `EdgeSpec::label`) allocate `<src>_to_<dst>_buf` $\to$ control transition `<src>_to_<dst>` (`SI = [alpha, beta]`, `core = -1`) $\to$ target entry place.
- **XOR Choice (`EdgeKind::Branch`)**: All `Branch` edges leaving a task share a single `<src>_branch` buffer place connected to competing `<src>_branch_<dst>_<idx>` control transitions (`core = -1`).
- **Conjunctive Join (`JoinPolicy::And`)**: A task with `join_policy == JoinPolicy::And`, $\ge 2$ incoming active edges, and no start/periodic binding (or fed by a collapsed `Join`) allocates `N` entry places (`<id>_in_1 .. <id>_in_N`) that all feed its first execution transition. Each incoming edge is allocated a distinct slot in `TaskLoweringRecord::entry_places`.
- **Ignored Edges**: Self-loops (`edge.is_self_loop()`) and dashed edges (`edge.is_dashed()`) are skipped during lowering.

---

## 3. Nested Lock Spans ($2k + 1$ Segments)

A task declaring $k$ locks $\vec{L} = (\ell_0, \dots, \ell_{k-1})$ must provide $2k + 1$ execution segments representing pre-critical, nested critical, and post-critical execution:

- **Segments $s \in [0, k-1]$ (Acquisition Prefix)**: After `T_exec_<s+1>` completes, it deposits a token into `T_req_<s+1>`, enabling the immediate non-suspendable transition `T_acq_<s+1>` (`[0, 0]`, `suspendable = false`), which consumes both `T_req_<s+1>` and the shared lock place $\ell_s$ (`M0 = 1`) and outputs to `T_hold_<s+1>`.
- **Segments $s \in [k, 2k-1]$ (LIFO Release)**: Lock $j = 2k - 1 - s$ is released upon firing `T_exec_<s+1>`, which adds a post-arc back to shared lock place $\ell_j$ and advances to `T_seg_<s+1>_done`.
- **Segment $s = 2k$ (Completion Suffix)**: `T_exec_<2k+1>` executes outside all locks and serves as the task's completion transition.
- **Outer-Lock Propagation in `LockSpanTrace`**: Lock $j$ is held across `T_hold_<j+1>`, all inner `T_req_*`/`T_hold_*` places, and inner `T_seg_*_done` places up to segment $2k - 1 - j$. `LoweringTrace` records this full set in `LockSpanTrace::hold_places`, enabling PIP/PCP/SRP and lock metrics to inspect ownership independently of chain indices.
- **Mutex vs. Spinlock**:
  - `LockKind::Mutex`: Execution segments remain suspendable according to task/segment/core settings.
  - `LockKind::Spin`: `is_spin_segment` marks every segment $s \in [j + 1,\, 2k - 1 - j]$ as **non-suspendable** (`T_NS`, `suspendable = false`). In addition, `probes.cpp` registers `req_place` in `JobClockProbe::spin_wait_places` so the symbolic engine accounts for 1 busy-waiting core slot whenever a spinlock request waits on a remote holder.

Standalone diagram: [lock_span_lowering.mmd](diagrams/lock_span_lowering.mmd)

```mermaid
flowchart LR
  L1(("L1\nM0=1"))
  L2(("L2\nM0=1"))

  RD(("T_ready")) -->|1| E1["T_exec_1\nseg 0"]
  E1 -->|1| R1(("T_req_1\nreq(L1)"))
  R1 -->|1| A1["T_acq_1\n[0, 0], susp=false"]
  L1 -->|1| A1

  A1 -->|1| H1(("T_hold_1\nhold(L1)"))
  H1 -->|1| E2["T_exec_2\nseg 1"]
  E2 -->|1| R2(("T_req_2\nhold(L1), req(L2)"))
  R2 -->|1| A2["T_acq_2\n[0, 0], susp=false"]
  L2 -->|1| A2

  A2 -->|1| H2(("T_hold_2\nhold(L1, L2)"))
  H2 -->|1| E3["T_exec_3\nseg 2 (releases L2)"]
  E3 -->|1| L2
  E3 -->|1| SD3(("T_seg_3_done\nhold(L1)"))

  SD3 -->|1| E4["T_exec_4\nseg 3 (releases L1)"]
  E4 -->|1| L1
  E4 -->|1| SD4(("T_seg_4_done"))
  SD4 -->|1| E5["T_exec_5\nseg 4 (completion)"]
```

---

## 4. Sync Node Collapse vs. Explicit Sync Nodes

Standalone diagram: [sync_collapse.mmd](diagrams/sync_collapse.mmd)

```mermaid
flowchart TB
  subgraph ForkCollapse["Pure [0, 0] Fork Collapse (core=-1, time=[0,0], task->fork->tasks)"]
    direction LR
    F_BEFORE["TDG: A --> F(fork) --> B, C"] -.->|"collapses to"| A_EX["A_exec"]
    A_EX -->|1| B_RD(("B_ready"))
    A_EX -->|1| C_RD(("C_ready"))
  end

  subgraph JoinCollapse["Pure [0, 0] Join Collapse (core=-1, time=[0,0], tasks->join->D)"]
    direction LR
    J_BEFORE["TDG: A, B --> J(join) --> D"] -.->|"collapses to"| D_IN1(("D_in_1"))
    J_BEFORE -.-> D_IN2(("D_in_2"))
    D_IN1 -->|1| D_EX["D_exec"]
    D_IN2 -->|1| D_EX
  end

  subgraph NonCollapsed["Non-Collapsed Sync Nodes (timed, core-bound, or non-task neighbor)"]
    direction LR
    SRC_EX["src_exec"] -->|1| BUF1(("src_to_sync_buf"))
    BUF1 -->|"if [alpha,beta] != [0,0]"| DLY["src_to_sync\n[alpha, beta], core=-1"]
    DLY -->|1| RDY(("src_to_sync_ready"))
    RDY -->|1| SYNC_T["ForkN / JoinN\n[min, max], prio, core"]
    BUF1 -->|"if [0,0]"| SYNC_T
    EMP(("EmptyN\ncap=1")) -->|1| EMP_BR["EmptyN_to_dst\n[alpha, beta], core=-1"]
    EMP_BR -->|1| DST_RD(("dst_ready"))
  end
```

A `SyncNodeSpec` collapses losslessly during pre-analysis only when **all** of the following hold:
- Its internal timing is `[0, 0]` and it is not bound to a real CPU core (`!has_core || core == kControlCore`).
- For **Fork**: exactly 1 incoming `[0, 0]` `Precedence` edge from a `TaskSpec` and $\ge 1$ outgoing `[0, 0]` `Precedence` edges to `TaskSpec` nodes.
- For **Join**: $\ge 1$ incoming `[0, 0]` `Precedence` edges from `TaskSpec` nodes and exactly 1 outgoing `[0, 0]` `Precedence` edge to a clean `TaskSpec` (single incoming edge, no start/periodic binding).

Otherwise, `Fork` and `Join` lower to explicit `Fork<idx>` / `Join<idx>` transitions (receiving `_buf` / `_ready` bridges on incoming edges), and `Empty` lowers to an `Empty<idx>` place (`capacity = 1`).

---

## 5. Start, Periodic, Jitter, Offset, and Sporadic Bindings

Standalone diagram: [release_bindings.mmd](diagrams/release_bindings.mmd)

```mermaid
flowchart LR
  subgraph StartBinding["1. Start Binding (tokens > 0)"]
    direction LR
    S_EP(("T_ready / T_in_i\nM0 = start.tokens"))
  end

  subgraph PeriodicDirect["2. Periodic / Sporadic (offset == 0, jitter == 0)"]
    direction LR
    P1(("T_period\nM0=1, cap=1, sat=true")) -->|1| F1["T_fire\nPeriodic: [P, P]\nSporadic: [P, inf)\ncore=-1"]
    F1 -->|1| P1
    F1 -->|1| EP1(("T_ready"))
  end

  subgraph PeriodicJitter["3. Periodic with Jitter (offset == 0, jitter > 0, !sporadic)"]
    direction LR
    P2(("T_period\nM0=1")) -->|1| F2["T_fire\n[P, P], core=-1"]
    F2 -->|1| P2
    F2 -->|1| JP2(("T_jitter_p\ncap=kappa, sat=true"))
    JP2 -->|1| JT2["T_jitter\n[0, J], core=-1"]
    JT2 -->|1| EP2(("T_ready"))
  end

  subgraph PhaseOffset["4. Phase-Shifted Offset (offset > 0)"]
    direction LR
    OP(("T_offset_p\nM0=1, cap=1, sat=true")) -->|1| OT["T_offset_fire\nPeriodic: [O, O+J]\nSporadic: [O, inf)\ncore=-1"]
    OT -->|1| P3(("T_period\nM0=0"))
    P3 -->|1| F3["T_fire\n[P, P] or [P, inf)"]
    F3 -->|1| P3
    OT -->|"if jitter > 0 & !sporadic"| JP3(("T_jitter_p"))
    F3 -->|"if jitter > 0 & !sporadic"| JP3
    JP3 -->|1| JT3["T_jitter [0, J]"]
    JT3 -->|1| EP3(("T_ready"))
    OT -->|"else direct"| EP3
    F3 -->|"else direct"| EP3
  end
```

---

## 6. Construct-to-P-TPN Mapping Summary

| TDG Construct | Lowered P-TPN Structure | `LoweringTrace` Fields | Source Location |
| :--- | :--- | :--- | :--- |
| `TaskSpec` ($k=0$ locks) | `<id>_ready` $\to$ `<id>_exec [a0, b0]` | `entry_place`, `exec_transitions`, `completion_transitions` | [`lower_minimal_task`](../src/lower/lower.cpp) |
| `TaskSpec` ($k \ge 1$ locks) | `2k+1` `<id>_exec_*` + `k` (`<id>_req_*` $\to$ `<id>_acq_* [0,0]` $\to$ `<id>_hold_*`) + `k-1` `<id>_seg_*_done` | `lock_spans` (`request_places`, `acquire_transitions`, `hold_places`, `release_transitions`) | [`lower_minimal_task`](../src/lower/lower.cpp) |
| `EdgeSpec` (`Precedence`, `[0,0]`) | Direct `Post` arc on source transition | Reflected in `Net::post_arcs` | [`lower_tdg`](../src/lower/lower.cpp) |
| `EdgeSpec` (`Precedence`, `[a,b]`) | `<src>_to_<dst>_buf` $\to$ `<src>_to_<dst> [a,b]` (`core=-1`) $\to$ target entry | Bridge control transition | [`lower_tdg`](../src/lower/lower.cpp) |
| `EdgeSpec` (`Branch`) | `<src>_branch` $\to$ competing `<src>_branch_<dst>_<idx>` (`core=-1`) | Mutually exclusive choice | [`lower_tdg`](../src/lower/lower.cpp) |
| `JoinPolicy::And` / collapsed `Join` | `<id>_in_1 .. <id>_in_N` all pre-arced to `<id>_exec[_1]` | `entry_places` | [`lower_minimal_task`](../src/lower/lower.cpp) |
| `StartBinding` | Initial marking `M0 = tokens` on `entry_places` | `Net::initial_marking()` | [`lower_tdg`](../src/lower/lower.cpp) |
| `PeriodicBinding` | `<id>_period` $\leftrightarrow$ `<id>_fire` (+ optional `_jitter_p`/`_jitter`, `_offset_p`/`_offset_fire`) | `period_place`, `periodic_transition`, `release_places`, `release_transitions` | [`lower_tdg`](../src/lower/lower.cpp) |
| `ResourceSpec` / `shared_locks` | Shared place `<lock>` (`M0 = 1`, `cap = 1`) | `lock_places`, `LockSpanTrace::lock_place` | [`lower_tdg`](../src/lower/lower.cpp) |
| `PlatformConfig` (`num_cpus`, `cores_per_cpu`) | `Net::set_core_parallelism(cpu, cores_per_cpu)` | Native engine core slots (zero CPU places) | [`lower_tdg`](../src/lower/lower.cpp) |

---

## 7. Worked Example: `hw.json`

In [`test/fixtures/motivating-examples/hw.json`](../test/fixtures/motivating-examples/hw.json):
- Platform: `num_cpus = 1`, `cores_per_cpu = 1`, `policy = "fixed"`.
- Tasks (all on `core = 0`, 0 locks): `A` (`prio = 97`, `[4, 6]`), `B` (`prio = 98`, `[2, 3]`), `F` (`prio = 96`, `[2, 10]`).
- Bindings: `start = ["A", "F"]`, `periodic = [{"task": "A", "period": 20}]`, `end = ["B", "F"]`.
- Edge: `A -> B` with delay label `"1"` (`[1, 1]`).

Under $\mathcal{L}_{\min}$, `lower_tdg` produces **5 places** (`A_ready` with `M0=1`, `B_ready`, `F_ready` with `M0=1`, `A_to_B_buf`, `A_period` with `M0=1`) and **5 transitions** (`A_exec [4,6]`, `B_exec [2,3]`, `F_exec [2,10]`, `A_to_B [1,1] (core=-1)`, `A_fire [20,20] (core=-1)`), with `B_exec` and `F_exec` having empty post-sets.

---

## 8. Operational Semantics Coupling in the Engine

Lowering encodes preemption, non-preemptible execution, and locking into transition metadata consumed by [`StateClassExplorer`](../src/engine/explorer.h) and [`priority_branches`](../src/engine/semantics.cpp):

1. **Bipolar Core-Lock Law ($T_S \uplus T_{NS}$)**: Any running transition with `suspendable == false` retains its core slot unconditionally until completion.
2. **Stopwatch Freezing & Native Restart**: When a suspendable transition (`T_S`) is preempted, its execution clock $h_t$ freezes ($\dot{h}_t = 0$) under `PreemptionMode::Resume`, or resets ($h_t := 0$) natively in the successor DBM under `PreemptionMode::Restart`.
3. **SpinLock Busy-Occupancy**: Occupied `spin_wait_places` deduct 1 slot from local core capacity until the remote spinlock frees, preventing lower-priority work on that core from advancing without introducing zero-time Zeno loops.
