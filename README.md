# PrioritizedTPN (`ptpn`)

**PTPN** (Priority Timed Petri Net) is a C++20 design-stage real-time scheduling and timing verifier. It reads **TDG JSON** task dependency graphs, lowers them into **Priority Time Petri Nets (P-TPN)** alongside a semantic traceability map (`LoweringTrace`), and explores symbolic **state-class reachability graphs** over Difference Bound Matrices (DBM) to certify worst-case response times (WCRT), schedulability, lock blocking/contention, and deadlocks before implementation.

---

## 1. Modular C++20 Architecture

The codebase is organized into cleanly layered, decoupled libraries so that future changes to **TDG**, **P-TPN**, or the **lowering transformation** remain isolated and do not ripple into the symbolic reachability engine or verification solvers:

```mermaid
flowchart LR
  IO_IN["io/\n(tdg_json_reader)"] --> TDG["model/tdg/\n(Graph, TaskSpec, validate)"]
  TDG --> LOWER["lower/\n(lower_tdg -> LoweredSystem)"]
  LOWER --> PTPN["model/ptpn/\n(pure petri::Net CSR)"]
  LOWER --> TRACE["lower/trace.h\n(LoweringTrace)"]
  PTPN --> ENGINE["engine/\n(DBM, ZoneGraph, Explorer)"]
  PTPN --> PASSES["passes/\n(probes, cone, symmetry, ext_schedulers)"]
  TRACE --> PASSES
  ENGINE --> VERIFY["verify/\n(HiGHS LP, Metrics, Allocation)"]
  PASSES --> VERIFY
  VERIFY --> IO_OUT["io/\n(json, mermaid, dot writers)"]
  TDG --> IO_OUT
  PTPN --> IO_OUT
  CLI["cli/\n(main, commands)"] --> IO_IN
  CLI --> VERIFY
  CLI --> IO_OUT
  COMMON["common/\n(IDs, Result, Diagnostics, Platform)"] -.-> TDG
  COMMON -.-> PTPN
  COMMON -.-> ENGINE
```

| Module | Responsibility | Key Architectural Boundary |
| :--- | :--- | :--- |
| [`src/common/`](src/common/) | Strong IDs (`PlaceId`, `TransitionId`, `NetNodeRef`), `Result<T>`, structured `Diagnostics` (`E-SYN-*`, `E-VAL-*`, `E-UNS-*`, `R-ANA-*`, `E-PERF-*`), platform RSS/timing | Shared value types only |
| [`src/model/tdg/`](src/model/tdg/) | Task Dependency Graph IR (`Graph`, `TaskSpec`, `SyncNodeSpec`, `SchedulePolicy`) and `validate_graph` | Zero Petri-net or JSON details |
| [`src/model/ptpn/`](src/model/ptpn/) | Pure mathematical Priority Time Petri Net (`petri::Net` with CSR `Pre`/`Post` incidence, `TimeInterval`) | **Zero `model/tdg/` or `lower/` includes** |
| [`src/lower/`](src/lower/) | Baseline lowering `lower_tdg` producing `LoweredSystem = {petri::Net, LoweringTrace}` | Only place encoding `TDG -> PTPN` topology |
| [`src/engine/`](src/engine/) | Pure symbolic DBM engine (`DBM` with AVX2/NEON row relaxation, `ZoneArena`, `DiscreteLayoutTable`, `ZoneGraph`, `ISchedulerRule`, `StateClassExplorer`) | **Zero `model/tdg/` or `lower/` includes**; scheduler extensions plug in via `ISchedulerRule` + `JobClockProbe` |
| [`src/passes/`](src/passes/) | `build_job_probes`, `project_task_cone`, `project_priority_wcrt`, `TaskSymmetry`, and isolated [`ext_schedulers/`](src/passes/ext_schedulers/) (`EDF`, `FIFO`, `LLF`, `PIP`, `PCP`, `SRP`) | Reads semantic sets from `LoweringTrace`, never hard-coded place names |
| [`src/verify/`](src/verify/) | Bundled HiGHS LP/MILP wrapper, stopwatch path-witness LP, `MetricsAnalyzer`, core `allocation`, orchestration `workflows` | Depends on `engine` + `passes` + `LoweringTrace` |
| [`src/io/`](src/io/) | Unified I/O boundary: strict TDG JSON reader (`tdg_json_reader`) and JSON / Mermaid (`.mmd`) / Graphviz (`.dot`) writers | **`<nlohmann/json.hpp>` appears only in `src/io/*.cpp`** |
| [`src/cli/`](src/cli/) | Single thin executable `ptpn` (`check`, `inspect`/`describe`, `analyze`/`tdg`, `allocate`, `explain`) | Parses CLI flags and delegates to `io/` + `verify/` |

> **Architectural Invariant**: `LoweringTrace` (`src/lower/trace.h`) decouples structural lowering choices from downstream analysis. Passes and verifiers query semantic sets (`entry_place`, `exit_place`, `in_flight_places`, `admitted_places`, `exec_transitions`, `lock_spans`, `periodic_transition`) instead of positional chain indices or naming conventions, so `TDG`, `PTPN`, and `lower_tdg` can be redesigned independently.

---

## 2. Formal Model & `TDG -> PTPN` Semantics

Scheduling behavior in `ptpn` is **not** bolted on outside the net: **preemptive scheduling, priority arbitration, and stopwatch clock freezing are directly encoded in the P-TPN transition firing semantics.**

### 2.1 Task Dependency Graph (TDG)

A Task Dependency Graph is a 6-tuple:

$$\mathcal{G} = (V_T \cup V_S,\, E,\, \mathcal{R}_{\text{lock}},\, \Pi,\, \mathcal{B},\, \pi)$$

- $V_T$: task nodes. Each task $\tau_i \in V_T$ carries $(\text{core}_i, \text{dom}_i, \text{prio}_i, D_i, \vec{L}_i, \vec{I}_i)$, where $\text{core}_i \in \text{dom}_i \subseteq \{0, \dots, m-1\}$, static priority $\text{prio}_i \in \mathbb{Z}$, relative deadline $D_i \ge 0$, ordered lock acquisition sequence $\vec{L}_i = (\ell_{i,1}, \dots, \ell_{i,k_i}) \in \mathcal{R}_{\text{lock}}^{k_i}$, and $2k_i + 1$ execution intervals $\vec{I}_i = ([a_{i,0}, b_{i,0}], \dots, [a_{i,2k_i}, b_{i,2k_i}])$ (pre-CS, per-lock CS, between/post-CS segments).
- $V_S = V_{\text{fork}} \cup V_{\text{join}} \cup V_{\text{empty}}$: control synchronization vertices (`fork`, `join`, `empty`).
- $E \subseteq (V_T \cup V_S)^2$: directed dependency edges $(u \to v, \lambda)$, where normal non-self edges carry an optional firing delay interval $\lambda = [\alpha_e, \beta_e]$ (default $[0, 0]$), self-loops $(u \to u)$ are metadata annotations, and `dashed` edges represent periodic annotations.
- $\mathcal{R}_{\text{lock}}$: shared locks prefixed with `mutex*` (suspendable lock contention) or `spin*` (non-preemptible critical sections).
- $\Pi = (m, c, \kappa)$: platform config (`num_cpus = m`, `cores_per_cpu = c`, `task_place_capacity = \kappa`).
- $\mathcal{B} = (\mathcal{B}_{\text{start}}, \mathcal{B}_{\text{end}}, \mathcal{B}_{\text{per}})$: initial token markings $(v, n_0)$, explicit sink tasks, and periodic release bindings $(\tau_i, T_i)$ with $T_i > 0$.
- $\pi$: scheduling policy (`fixed`, `fixed_prior_with_resume`, `fixed_prior_with_restart`, `rm`, `dm`, `pip`, `pcp`, `srp`, `fifo`, `edf`, `llf`).

### 2.2 Priority Time Petri Net (P-TPN)

A Priority Time Petri Net is an 11-tuple:

$$\mathcal{N} = (P,\, T,\, \text{Pre},\, \text{Post},\, M_0,\, \text{Cap},\, \text{SI},\, \text{prio},\, \text{core},\, \text{susp},\, \vartheta)$$

- $P, T$: finite disjoint sets of places and transitions; $\text{Pre}, \text{Post}: P \times T \to \mathbb{N}_0$.
- $M_0: P \to \mathbb{N}_0$: initial marking; $\text{Cap}: P \to \mathbb{N}_0 \cup \{\infty\}$ with saturation capacity $\kappa$ on task-chain places.
- $\text{SI}: T \to \mathbb{N}_0 \times (\mathbb{N}_0 \cup \{\infty\})$: static firing interval $\text{SI}(t) = [\alpha_t, \beta_t]$ ($\alpha_t \le \beta_t$).
- $\text{prio}: T \to \mathbb{Z}$: transition priority (larger value = higher priority).
- $\text{core}: T \to \{-1, 0, \dots, m-1\}$: processor core binding (`-1` denotes non-competing control transitions).
- $\text{susp}: T \to \{\text{true}, \text{false}\}$: whether $t$'s execution clock freezes when preempted.
- $\vartheta \in \{\text{FIFO}, \text{Arbitrary}\}$: tie-breaking rule on equal effective priority.

### 2.3 Operational Transition Firing & Implicit Scheduling Semantics

Given marking $M: P \to \mathbb{N}_0$ and symbolic clock zone $Z$ over active execution/suspension/job clocks:

1. **Structural Enabledness**:
   $$\text{En}_s(M) = \{\, t \in T \mid \forall p \in P:\; M(p) \ge \text{Pre}(p, t) \,\}$$

2. **Priority Filtering & Preemption** (Scheduling implicit in $\text{En}_p(M, Z) \subseteq \text{En}_s(M)$):
   Control transitions ($\text{core}(t) = -1$) never contend for a CPU core. On each processor core $k \ge 0$, only enabled transitions maximizing the effective priority under policy $\pi$ (and tie mode $\vartheta$) run:
   $$t \in \text{En}_p(M, Z) \iff t \in \text{En}_s(M) \;\land\; \Big(\text{core}(t) = -1 \;\lor\; \forall u \in \text{En}_s(M):\; \text{core}(u) = \text{core}(t) \implies \text{prio}_{\text{eff}}(t, M, Z) \ge \text{prio}_{\text{eff}}(u, M, Z)\Big)$$
   Preempted suspendable transitions form the suspended set:
   $$\text{Susp}(M, Z) = \{\, u \in \text{En}_s(M) \setminus \text{En}_p(M, Z) \mid \text{susp}(u) = \text{true} \,\}$$

3. **Transition Lifecycle & Stopwatch DBM Dynamics**:
   ```mermaid
   stateDiagram-v2
     [*] --> Disabled
     Disabled --> PriorityEnabled : "M >= Pre(*,t), h_t := 0\n(wins core priority)"
     Disabled --> Suspended : "M >= Pre(*,t), h_t := 0\n(preempted & susp(t))"
     PriorityEnabled --> Suspended : "Higher-priority t' enabled on same core\nfreeze h_t (rate = 0)"
     Suspended --> PriorityEnabled : "Preemptor completes / releases core\nresume h_t (rate = 1)"
     PriorityEnabled --> Fired : "Urgency satisfied: h_t >= alpha_t\n(h_t <= beta_t for all active t)"
     Fired --> Disabled : "M' = min(Cap, M - Pre(*,t) + Post(*,t))"
   ```
   Every $t \in \text{En}_s(M)$ carries an execution stopwatch $h_t$ evolving at continuous rate $\dot{h}_t$:
   $$\dot{h}_t = \begin{cases} 1, & t \in \text{En}_p(M, Z) \quad\text{(scheduled on its core or control transition)} \\ 0, & t \in \text{Susp}(M, Z) \quad\text{(preempted; accumulated work preserved)} \end{cases}$$

4. **Time Elapse & Discrete Firing**:
   Time delay $\delta \ge 0$ is admissible iff every priority-enabled transition respects its upper urgency bound:
   $$\forall t \in \text{En}_p(M, Z):\quad h_t + \delta \le \beta_t$$
   A transition $t \in \text{En}_p(M, Z)$ can fire after delay $\delta$ iff $h_t + \delta \ge \alpha_t$, yielding:
   $$M'(p) = \min\!\big(\text{Cap}(p),\; M(p) - \text{Pre}(p, t) + \text{Post}(p, t)\big), \qquad h'_u = \begin{cases} h_u + \delta, & u \in \text{En}_s(M) \cap \text{En}_s(M') \setminus \{t\} \\ 0, & u \in \text{En}_s(M') \setminus \text{En}_s(M) \end{cases}$$
   *(Notice: saturation at $\text{Cap}(p)$ bounds single-server queues while preserving exact WCRT/overflow detection via `overflowed_places`.)*

### 2.4 Baseline Lowering $\mathcal{L}: \mathcal{G} \to (\mathcal{N}, \Theta)$

After resolving effective priorities for `rm` / `dm`, baseline lowering maps every TDG construct into a P-TPN fragment and records semantic anchors in $\Theta = \text{LoweringTrace}$:

```mermaid
flowchart LR
  subgraph Periodic["Periodic Release Loop (task A, period T)"]
    P_PER(("A_period\nM0=1")) -->|1| T_FIRE["A_fire\nSI=[T,T], core=-1"]
    T_FIRE -->|1| P_PER
  end

  subgraph TaskA["Task A Chain (1 lock: mutex1, 3 segments)"]
    A_EN(("Aentry\nM0=start")) -->|1| A_GC["Aget_core\n[0,0], prio"]
    A_GC -->|1| A_RD(("Aready"))
    A_RD -->|1| A_E1["A_exec_1\n[a0,b0], susp"]
    A_E1 -->|1| A_S1(("A_seg_1_done"))
    A_S1 -->|1| A_LK["A_lock_1\n[0,0]"]
    A_LK -->|1| A_H1(("A_hold_1"))
    A_H1 -->|1| A_E2["A_exec_2 (CS)\n[a1,b1], susp?"]
    A_E2 -->|1| A_S2(("A_seg_2_done"))
    A_S2 -->|1| A_E3["A_exec_3\n[a2,b2], susp"]
    A_E3 -->|1| A_EX(("Aexit"))
  end

  subgraph Res["Shared Resources"]
    L_M(("mutex1\nM0=1")) -.->|"pre(1)"| A_LK
    A_E2 -.->|"post(1) LIFO release"| L_M
  end

  T_FIRE -->|1| A_EN
  A_EX -->|"edge [alpha_e, beta_e]"| BRIDGE["A_to_B\ncore=-1"]
  BRIDGE --> B_EN(("Bentry"))
  A_EX -->|"end sink"| CONS["A_consume\n[0,0], core=-1"]
```

Mathematically, baseline lowering $\mathcal{L}(\mathcal{G}) = (\mathcal{N}, \Theta)$ constructs:

1. **Priority assignment**:
   $$\text{prio}_{\text{eff}}(\tau_i) = \begin{cases} \text{rank}\big(-T_i\big), & \pi = \text{RM} \\ \text{rank}\big(-(D_i > 0 ? D_i : T_i)\big), & \pi = \text{DM} \\ \text{prio}_i, & \text{otherwise} \end{cases}$$

2. **Task execution chain** for $\tau_i$ with $k_i = |\vec{L}_i|$ locks and segments $([a_{i,0}, b_{i,0}], \dots, [a_{i,2k_i}, b_{i,2k_i}])$:
   $$p_{i,\text{entry}} \xrightarrow{t_{i,\text{gc}}[0,0]} p_{i,\text{ready}} \xrightarrow{t_{i,\text{exec},1}[a_{i,0},b_{i,0}]} \cdots \xrightarrow{\text{acquire/exec/release}} p_{i,\text{exit}}$$
   For each lock index $j \in \{0, \dots, k_i - 1\}$ (LIFO nesting):
   - Acquire transition $t_{i,\text{lock},j+1}$ consumes $p_{\ell_{i,j+1}}$ ($M_0(p_{\ell}) = 1$).
   - The matching post-CS boundary transition $t_{i,\text{exec}, 2k_i - j}$ returns token to $p_{\ell_{i,j+1}}$.
   - Critical-section execution transitions under `spin*` locks set $\text{susp}(t) := \text{false}$ (non-preemptible); under resume policies other execution segments set $\text{susp}(t) := \text{true}$.
   - Under non-resume policies (`fifo`, `fixed_prior_with_restart`), explicit CPU places $p_{\text{cpu}_k}$ ($M_0 = c$) bracket $t_{i,\text{gc}}$ and the final segment, and `fixed_prior_with_restart` adds immediate preemption transitions recycling lower-priority ready tokens back to `entry` and releasing held locks.

3. **Dependency edges & control nodes**:
   - Normal edge $(u \to v, \lambda)$ between non-control nodes inserts bridge transition $t_{u \to v}$ with $\text{SI}(t_{u \to v}) = \lambda$ and $\text{core} = -1$ (multiple outgoing/incoming normal edges act as token-consuming alternatives/OR-merges).
   - Explicit `fork` / `join` vertices compile to single transitions ($\text{core} = -1$) wired directly by $\text{Post}/\text{Pre}$ arcs for true AND-parallel split and synchronization.

4. **Release & sink bindings**:
   - Each $(v, n_0) \in \mathcal{B}_{\text{start}}$ sets $M_0(p_{v,\text{entry}}) := n_0$.
   - Each $(\tau_i, T_i) \in \mathcal{B}_{\text{per}}$ adds $p_{\tau_i,\text{per}}$ ($M_0 = 1$) $\rightleftarrows t_{\tau_i,\text{fire}}$ with $\text{SI} = [T_i, T_i]$ and $\text{Post}(p_{\tau_i,\text{entry}}, t_{\tau_i,\text{fire}}) = 1$.
   - Sink tasks (no non-self outgoing edge or in $\mathcal{B}_{\text{end}}$) attach immediate consumer $t_{\tau_i,\text{consume}}[0,0]$ draining $p_{\tau_i,\text{exit}}$.

---

## 3. Build, Test & Unified CLI Usage

### Build & Test (Offline Submodules)

Requirements: **C++20** compiler (MSVC v143+ / GCC 12+ / Clang 15+), **CMake >= 3.27**, **Ninja**. All dependencies (`nlohmann/json`, `CLI11`, `spdlog`, `fmt`, `unordered_dense`, `HiGHS`, `GoogleTest`) are vendored under `third_party/` for completely offline builds.

```bash
git clone --recurse-submodules <repo-url>
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 8
ctest --test-dir build --output-on-failure
```

*(Windows Visual Studio presets are configured in [`CMakePresets.json`](CMakePresets.json). Extended policy tests for dynamic/lock-protocol policies are isolated under [`test/ext_schedulers/`](test/ext_schedulers/) while `TDG -> PTPN` and scheduling structures continue to evolve.)*

### Unified CLI Commands

Input is strictly **TDG JSON**; outputs support structured **JSON**, **Mermaid (`.mmd`)**, and **Graphviz (`.dot`)**:

```bash
# 1. Validate TDG JSON (allows pending WCET intervals)
./build/ptpn check -f test/fixtures/introduction/demo-pending.json --diagnostics json

# 2. Inspect resolved priorities, cores, lock segments, and fork/join vs OR semantics
./build/ptpn inspect -f test/fixtures/introduction/demo.json

# 3. Lower & analyze TDG JSON, exporting Mermaid, DOT, and metrics JSON
./build/ptpn analyze -f test/fixtures/motivating-examples/hw.json \
  --export-tdg hw.mmd \
  --export-ptpn hw.ptpn.dot \
  --export-scg hw.scg.dot \
  --export-metrics hw.metrics.json \
  --diagnostics json

# 4. Search core allocations with HiGHS MILP seeding + exact PTPN verification
./build/ptpn allocate -f test/fixtures/introduction/demo.json -o allocation.json --objective max-wcrt

# 5. Query diagnostic catalog (E-SYN-*, E-VAL-*, E-UNS-*, R-ANA-*, E-PERF-*)
./build/ptpn explain E-VAL-015
```

Common analysis flags on `ptpn analyze` (alias `ptpn tdg`):
- `--reduction {none,upper-bound,cone,symmetry,screen}` — DBM zone merging, per-task cone decomposition, symmetry quotient, or two-stage screening.
- `--canonicalization {equality,max-lower,intersection}` / `--extrapolation` / `--horizon H` / `--stop-on-miss`.
- `--priority-wcrt TASK` / `--response-dominance TASK` — single-task focused WCRT verification.
- `--policy POLICY` / `--tie {fifo,arbitrary}` / `--certify-periodic`.

---

## License

See [LICENSE](LICENSE).
