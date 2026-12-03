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

> **Architectural Invariant**: `LoweringTrace` (`src/lower/trace.h`) decouples structural lowering choices from downstream analysis. Passes and verifiers query semantic sets (`entry_place`, `entry_places`, `admitted_places`, `exec_transitions`, `completion_transitions`, `lock_spans`, `periodic_transition`, `chains`) instead of positional chain indices or naming conventions, so `TDG`, `PTPN`, and `lower_tdg` can be redesigned independently.

---

## 2. Formal Model & Minimal Isomorphic `TDG -> PTPN` Semantics

Scheduling behavior in `ptpn` is **not** bolted on outside the net: **preemptive scheduling, bipolar $T_S \uplus T_{NS}$ execution, RTOS spinlock busy-occupancy, and stopwatch clock resets/freezing are directly encoded in the P-TPN transition firing semantics.**

### 2.1 Extended Task Dependency Graph (TDG)

A Task Dependency Graph is a 6-tuple:

$$\mathcal{G} = (V_T \cup V_S,\, E,\, \mathcal{R}_{\text{lock}},\, \Pi,\, \mathcal{B},\, \pi_{\text{core}})$$

- $V_T$: task nodes. Each task $\tau_i \in V_T$ carries $(\text{core}_i, \text{dom}_i, \text{prio}_i, D_i, \text{pre}_i, \text{join}_i, \vec{L}_i, \vec{I}_i)$, where $\text{core}_i \in \text{dom}_i \subseteq \{0, \dots, m-1\}$, static priority $\text{prio}_i \in \mathbb{Z}$, relative deadline $D_i \ge 0$, task-level preemptibility flag $\text{pre}_i \in \{\text{true}, \text{false}\}$, join policy $\text{join}_i \in \{\text{or}, \text{and}\}$ (for multi-incoming edges), ordered lock acquisition sequence $\vec{L}_i = (\ell_{i,1}, \dots, \ell_{i,k_i}) \in \mathcal{R}_{\text{lock}}^{k_i}$, and $2k_i + 1$ execution segments $([a_{i,s}, b_{i,s}], \text{pre}_{i,s})$ (optional per-segment preemptibility).
- $V_S = V_{\text{fork}} \cup V_{\text{join}} \cup V_{\text{empty}}$: control synchronization vertices (`fork`, `join`, `empty`), where pure $[0,0]$ `fork`/`join` relays collapse directly into multi-arc P-TPN wiring under minimal lowering.
- $E \subseteq (V_T \cup V_S)^2$: directed dependency edges $(u \to v, \lambda, \text{kind})$, with optional delay $\lambda = [\alpha_e, \beta_e]$ (default $[0,0]$) and `kind` $\in \{\text{precedence}, \text{and}, \text{branch}, \text{xor}\}$. Multiple plain outgoing edges default to **AND-broadcast** (simultaneously releasing all targets), whereas `"kind": "branch"` marks mutually exclusive **XOR** choice.
- $\mathcal{R}_{\text{lock}}$: structured `resources` (`{"id", "kind": "mutex" | "spinlock"}`) and legacy `shared_locks` (`mutex*` suspendable contention vs `spin*` non-preemptible RTOS spinlocks).
- $\Pi = (m, c, \kappa)$: platform config (`num_cpus = m`, `cores_per_cpu = c`, `task_place_capacity = \kappa`).
- $\mathcal{B} = (\mathcal{B}_{\text{start}}, \mathcal{B}_{\text{end}}, \mathcal{B}_{\text{per}}, \mathcal{C})$: initial token markings, explicit sinks, periodic/sporadic release bindings $(\tau_i, T_i, \text{offset}_i, \text{jitter}_i, \text{sporadic}_i)$, and end-to-end chains $\mathcal{C}$ (`{"id", "tasks": [...], "deadline"}`).
- $\pi_{\text{core}}$: global `policy` plus optional per-core `core_policies` mapping core index $\to$ policy (`fixed`, `fixed_prior_with_resume`, `fixed_prior_with_restart`/`fixed-restart`, `rm`, `dm`, `pip`, `pcp`, `srp`, `fifo`, `edf`, `llf`).

### 2.2 Priority Time Petri Net (P-TPN)

A Priority Time Petri Net is an 11-tuple:

$$\mathcal{N} = (P,\, T,\, \text{Pre},\, \text{Post},\, M_0,\, \text{Cap},\, \text{SI},\, \text{prio},\, \text{core},\, \text{susp},\, \vartheta)$$

- $P, T$: finite disjoint sets of places and transitions; $\text{Pre}, \text{Post}: P \times T \to \mathbb{N}_0$. Transitions partition into $T = T_S \uplus T_{NS}$ via $\text{susp}: T \to \{\text{true}, \text{false}\}$.
- $M_0: P \to \mathbb{N}_0$: initial marking; $\text{Cap}: P \to \mathbb{N}_0 \cup \{\infty\}$ with saturation capacity $\kappa$ on task-chain places.
- $\text{SI}: T \to \mathbb{N}_0 \times (\mathbb{N}_0 \cup \{\infty\})$: static firing interval $\text{SI}(t) = [\alpha_t, \beta_t]$ ($\alpha_t \le \beta_t$).
- $\text{prio}: T \to \mathbb{Z}$: transition priority (larger value = higher priority).
- $\text{core}: T \to \{-1, 0, \dots, m-1\}$: processor core binding (`-1` denotes non-competing control transitions).
- $\vartheta \in \{\text{FIFO}, \text{Arbitrary}\}$: tie-breaking rule on equal effective priority.

### 2.3 Bipolar Operational Semantics & SpinLock Busy-Occupancy

Given marking $M: P \to \mathbb{N}_0$ and symbolic clock zone $Z$:

1. **Structural Enabledness**:
   $$\text{En}_s(M) = \{\, t \in T \mid \forall p \in P:\; M(p) \ge \text{Pre}(p, t) \,\}$$

2. **Bipolar Priority Filtering ($T_S \uplus T_{NS}$ Core-Lock Law & RTOS SpinLock Occupancy)**:
   Control transitions ($\text{core}(t) = -1$) never contend for a CPU core. On each processor core $k \ge 0$ with capacity $c$:
   - **Non-Suspendable Core-Lock Law ($T_{NS}$)**: Any continuing running transition $t \in \text{Run}(M_{\text{prev}}) \cap \text{En}_s(M)$ with $\text{susp}(t) = \text{false}$ retains its core slot unconditionally until completion, blocking preemption even by higher-priority arrivals.
   - **SpinLock Busy-Occupancy**: Each occupied local `spin_wait_place` (waiting on a held `spinlock`) consumes $1$ local core slot, blocking lower-priority work on core $k$ without $[0,0]$ Zeno spin loops until the remote lock frees and `spin_acquire` acquires it.
   - Free core slots are assigned to remaining enabled transitions maximizing $\text{prio}_{\text{eff}}(t, M, Z)$ (subject to $\vartheta$). Preempted suspendable transitions form $\text{Susp}(M, Z) = \{\, u \in \text{En}_s(M) \setminus \text{En}_p(M, Z) \mid \text{susp}(u) = \text{true} \,\}$.

3. **Transition Lifecycle, Native Restart & Stopwatch DBM Dynamics**:
   ```mermaid
   stateDiagram-v2
     [*] --> Disabled
     Disabled --> PriorityEnabled : "M >= Pre(*,t), h_t := 0\n(wins core slot)"
     Disabled --> Suspended : "M >= Pre(*,t), h_t := 0\n(preempted & susp(t))"
     PriorityEnabled --> Suspended : "Preempted & susp(t)\nResume: freeze h_t (rate=0) | Restart: reset h_t := 0"
     Suspended --> PriorityEnabled : "Core slot freed\nresume h_t (rate=1)"
     PriorityEnabled --> Fired : "Urgency satisfied: h_t >= alpha_t\n(h_t <= beta_t for all active t)"
     Fired --> Disabled : "M' = min(Cap, M - Pre(*,t) + Post(*,t))"
   ```
   Every $t \in \text{En}_s(M)$ carries execution clock $h_t$ with $\dot{h}_t = 1$ when $t \in \text{En}_p(M, Z)$ and $\dot{h}_t = 0$ when $t \in \text{Susp}(M, Z)$. Under `PreemptionMode::Restart`, preempting $u \in T_S$ natively resets $h_u := 0$ in the successor DBM without synthetic `_restart_preempt_` transitions.

### 2.4 Minimal Isomorphic Lowering $\mathcal{L}_{\min}$ & Exact SCG-LP Verification

*For the complete lowering specification and standalone Mermaid (`.mmd`) diagrams, see [`doc/tdg-to-ptpn-lowering.md`](doc/tdg-to-ptpn-lowering.md).*

After resolving per-core `rm`/`dm` effective priorities, minimal lowering $\mathcal{L}_{\min}: \mathcal{G} \to (\mathcal{N}, \Theta)$ constructs a structural isomorphism:

```mermaid
flowchart LR
  subgraph Periodic["Periodic / Offset Release Loop (task A)"]
    P_PER(("A_period\nM0=1")) -->|1| T_FIRE["A_fire\nSI=[T,T], core=-1"]
    T_FIRE -->|1| P_PER
  end

  subgraph TaskA["Minimal Task A (1 segment = 1 place + 1 transition)"]
    A_RD(("A_ready\nM0=start")) -->|1| A_EX["A_exec\n[a0,b0], susp"]
  end

  T_FIRE -->|1| A_RD
  A_EX -->|"direct post-arc [0,0] broadcast"| B_RD(("B_ready"))
  A_EX -->|"sink task"| SINK(["empty post-set"])
```

1. **Zero-Overhead Tasks**: An uncontended 1-segment task lowers to exactly **1 place** (`A_ready`) and **1 transition** (`A_exec`). Sink transitions simply have an empty post-set (no `entry`/`get_core`/`exit`/`_consume` places or synthetic CPU resource places).
2. **Direct Broadcast, XOR Choice & Conjunctive Joins**: Outgoing $[0,0]$ dependencies become direct `Post` arcs on the producer transition (AND-broadcast); delayed $[a,b]$ edges use direct delay bridge transitions; `"kind": "branch"` targets share a mutually exclusive choice place; `"join_policy": "and"` tasks consume from conjunctive `entry_places` across all incoming branches.
3. **Lock Spans**: `mutex` resources insert suspendable pre-CS $\to$ request/acquire $\to$ CS $\to$ release segments; `spinlock` resources populate `spin_wait_places` and `spin_acquire_transitions` for multicore busy-occupancy.
4. **Observation-Free SCG & Exact SCG-LP (`MetricsAnalyzer` + HiGHS)**: Normal, cone, screening, and `--stop-on-miss` exploration run **without** DBM `completion_observation` responder clocks (preserving minimal clock dimensions and exact zone deduplication; observation clocks remain opt-in for `--response-dominance`). Exact per-task `wcrt`, `wcrt_lb`, `bcrt`, `worst_interference`, `worst_blocking`, `worst_case_path`, and multi-task `EndToEndChain` latencies are certified directly over symbolic SCG windows using `solve_scg_window_lp` (HiGHS LP + Branch-and-Bound with cycle unroll certification).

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
