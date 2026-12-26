# Formal Model & Experimental Comparison: PrioritizedTPN vs. External Verification Tools

This document evaluates **PrioritizedTPN** against five mainstream timed formal verification and Petri-net analyzers—**UPPAAL 5.0.0**, **Oris / Sirio 2.0.5**, **Roméo 3.10.13 (CLI)**, **PToPNer**, and **TINA 4.0.0** (Linux polyhedral/DBM builds running in Docker container `ubuntu-test`; GUI-only CPN Tools is excluded)—across `hw.json` and five targeted perturbation cases.

In accordance with benchmark design goals, Sections 1–4 focus primarily on **formal model semantics, exactness guarantees, and mathematical tradeoffs**, while Section 5 concisely summarizes **tooling and engineering ergonomics**.

---

## 1. Preemption Clock Taxonomy: Reset vs. Stopwatch Freeze-and-Resume

A common misconception is that all competing Petri-net / timed-automata tools reset task clocks on preemption. In fact, the five external formalisms split cleanly into **Reset** models and **Stopwatch Freeze-and-Resume** models, each with distinct expressive limitations:

| Formalism | Representative Tool | Behavior of Lower-Priority Clocks When Preempted | Semantic Tradeoff / Limitation |
| :--- | :--- | :--- | :--- |
| **Standard Time Petri Net (TPN) with Inhibitor Arcs & Priority** | **Oris / Sirio 2.0.5** | **Reset (Newly-Enabled)**: Disabling a transition via inhibitor arcs discards its elapsed clock; re-enabling restarts firing interval `[eft, lft]` from zero. | Cannot preserve pre-preemption progress; causes spurious WCRT inflation and false starvation whenever an off-CPU gap lets a lower-priority task start early. |
| **Guarded CTS Time Petri Net** | **Roméo 3.10.13 CLI (`.cts`)** | **Reset**: Falsifying a `when (...)` guard resets the transition clock. *(Note: Roméo's GUI `.xml` Scheduling TPN extension supports polyhedral stopwatches, whereas its scriptable CLI `.cts` frontend uses Reset guards.)* | Same spurious WCRT drift and false starvation as Oris on preemptive gaps. |
| **Stopwatch Timed Automata (SWTA)** | **UPPAAL 5.0.0** | **Freeze & Resume**: Clock rate invariants `x' == 0 / 1` explicitly pause and resume accumulated execution time. | Underlying reachability uses **DBM zone over-approximation** (`MAY be satisfied`), discarding non-DBM linear couplings across multiple preemptions (`hw_jitter_cancel`). |
| **Stopwatch Time Petri Net (SwTPN)** | **TINA 4.0.0** (`-W` / `-S`) | **Freeze & Resume**: Stopwatch-inhibitor arcs `!-1` freeze clocks while `?-1` resets them. | Exact polyhedral mode (`-W`) **forgets static priorities** (`WARNING: priorities forgotten`); priority-preserving mode (`-S`) falls back to coarse DBM stopwatch over-approximation. |
| **Deterministic Prioritized Time-of-Preemption Net (PToPN)** | **PToPNer** | **Freeze & Resume**: `is_suspend = 1` records remaining/accumulated progress `H[t]` across preemptions. | Restricts transition durations to **single-point deterministic integers** (no `[BCET, WCET]` intervals); misses best-case branches and interval timing anomalies. |
| **PrioritizedTPN** *(This Work)* | **PrioritizedTPN** | **Freeze & Resume + Optional Non-Preemptible Intervals**: Unifies `[BCET, WCET]` intervals, priorities/policies, and off-CPU transitions. | **Two-stage exactness**: fast DBM State-Class Graph (SCG) exploration paired with exact continuous Path-Timing Linear Programming (Path-LP) certification (`wcrt_exact = true`). |

---

## 2. Deep Dive: Does PrioritizedTPN Solve the DBM vs. Convex Polyhedron Stopwatch Problem?

### 2.1 Why Stopwatch Preemption Leaves the DBM Domain

Difference Bound Matrices (DBMs) represent zones as conjunctions of constraints $c_i - c_j \le d_{ij}$ (axis-aligned boxes and $45^\circ$ diagonals). Whenever a lower-priority clock `execL` freezes (`rate = 0`) while another clock advances (`rate = 1`), projecting or advancing time produces **general convex polyhedra** containing coupled linear hyperplanes such as $d_0 + d_2 = C$ that DBMs cannot represent exactly without over-approximating $c_i - c_j \le \infty$.

### 2.2 Honest Architectural Answer: Two-Stage Hybrid Exactness (`DBM SCG` + `Continuous Path-LP`)

Does `PrioritizedTPN` avoid DBMs during state exploration? **No**—and understanding the split between its two stages explains both what it **solves** and what it **does not**:

1. **Stage 1 — DBM State-Class Graph (`src/engine/explorer.cpp`)**:
   - During SCG exploration, `PrioritizedTPN` intentionally uses DBMs rather than high-dimensional polyhedra. When a running clock advances against a suspended clock, `out.zone.set_constraint(i, j, INF_TIME)` relaxes the diagonal constraint just like UPPAAL SWTA.
   - As a direct consequence, if you disable Path-LP certification with `--no-exact-wcrt` (falling back to raw DBM dwell-time DP), `PrioritizedTPN` suffers the same DBM over-approximation as UPPAAL!
2. **Stage 2 — Continuous Path-Timing LP Certification (`src/verify/metrics_timing.cpp`, `src/verify/path_witness_lp.cpp`)**:
   - Instead of computing `sup`/`inf` directly from over-approximated DBM zones (as UPPAAL does), `PrioritizedTPN` invokes `solve_scg_window_lp` (via HiGHS) on each candidate job release-to-completion sequence in step-duration space $(d_0, d_1, \dots, d_{m-1})$.
   - The LP encodes the **exact continuous convex polyhedron** of firing instants, accumulated execution progress across suspend/resume boundaries, and priority constraints. Any path created solely by Stage 1 DBM relaxation is proven **LP-infeasible and pruned**; every feasible path yields **exact polyhedral `[BCRT, WCRT]` and concrete witness durations (`wcrt_exact = true`)**—while keeping state exploration in fast SIMD-accelerated DBMs instead of exponential polyhedra!

**Boundary of This Solution**:
- **Solved**: Per-task `BCRT`, `WCRT`, interference/deadline verdicts, and concrete witnesses over bounded paths (within LP query budget `kMaxLpQueriesPerObjective = 4096`) are **polyhedrally exact**—completely eliminating DBM stopwatch widening on response times.
- **Not Solved at Raw Graph Level**: Raw SCG state/transition counts, untimed reachability/deadlock checks along unpruned DBM-spurious branches, and uncertified symbolic cycles (which are conservatively reported as undecided rather than claiming proven non-completion; periodic non-completion is certified only via periodic fixed-point LP plus 3-unroll continuous concrete replay) remain subject to Stage 1 DBM over-approximation.

### 2.3 Concrete Counterexample: `hw_jitter_cancel` (Exact `[11, 11]` vs. UPPAAL `[6, 13]`)

Consider [cases/hw_jitter_cancel.json](./cases/hw_jitter_cancel.json) on a single core (Fixed Priority Preemptive):
- `H1`: priority `99`, WCET/BCET `[2, 2]`, periodic `20`, `offset = 1`, `jitter = 2` (first job arrives at $t_1 \in [1, 3]$).
- `H2`: priority `98`, WCET/BCET `[3, 3]`, periodic `20`, `offset = 6` (first job arrives at exact $t = 6$).
- `L`: priority `96`, WCET/BCET `[6, 6]`, released at $t = 0$, **`deadline = 11`**.

**Exact Polyhedral Analysis**: In $[0, 6]$, `L` executes during $[0, t_1]$ ($d_0 = t_1$ ticks), freezes during `H1` ($2$ ticks), and resumes during $[t_1 + 2, 6]$ ($d_2 = 4 - t_1$ ticks). Because $d_0 + d_2 = t_1 + (4 - t_1) = 4$ is a **non-DBM linear invariant**, at $t = 6$ `L` has **always** completed exact `4` ticks regardless of `H1`'s jitter! `H2` then preempts for `[6, 9]`, and `L` finishes its remaining `2` ticks at **exact $t = 11$ (`BCRT = 11, WCRT = 11`, meets `deadline = 11`)**.

**Observed Tool Outputs on `hw_jitter_cancel`**:
- **UPPAAL 5.0.0 (SWTA DBM)**: Freezing `execL` during `H1` destroys the coupling between `execL` and `TaskH2`'s clock `cH2`, widening `execL` at $t = 6$ to $[2, 6]$. UPPAAL reports **`inf: 6`**, **`sup: 13`**, and **falsely rejects the deadline (`A[] (TaskL.Done imply TaskL.respL <= 11)` $\to$ `Formula MAY NOT be satisfied`)**!
- **PrioritizedTPN (`--no-exact-wcrt`, raw DBM only)**: Mirrors UPPAAL's DBM failure—reports `L:[6, 19]`, `verdict = "unknown"`, `wcrt_exact = false`.
- **PrioritizedTPN (Default Stage 1 DBM + Stage 2 Path-LP)**: Prunes the DBM-spurious early/late completions via HiGHS and certifies **`L: [bcrt=11, wcrt=11], verdict = "meets", slack = 0, wcrt_exact = true`** in `37.95 ms`.

### 2.4 UPPAAL's Additional Model-Level Disadvantages Beyond DBM Over-Approximation

Even ignoring DBM stopwatch widening, UPPAAL SWTA has three structural modeling disadvantages relative to PrioritizedTPN:
1. **No Scheduling-Aware Abstractions or Projections**: Global scheduling state (`highest_prio()`) couples all task templates in a single product automaton, preventing automated Cone Projection, Priority Projection (`--priority-wcrt`), Task Symmetry Quotient (`--reduction symmetry`), or Age-Dominance Pruning (`--response-dominance`) needed to scale to 40–100 task multi-core DAGs (e.g., [benchmarks/fixtures/l-bench/pipeline-40t-8c-5l.json](../fixtures/l-bench/pipeline-40t-8c-5l.json): 40 tasks / 8 cores / 5 locks solved in `998` states and `44 ms`).
2. **No Native Resource-Locking Protocols or Dynamic Scheduling Semantics**: Fixed-priority, EDF, LLF, FIFO, Spinlocks, PIP, PCP, and SRP are first-class lowered semantics in PrioritizedTPN (`src/passes/ext_schedulers/`), whereas in UPPAAL every protocol and cross-core DAG buffer must be hand-encoded using error-prone global integer arrays and channels.
3. **Lack of Integrated Design-Space Exploration (`allocate`)**: UPPAAL checks one fixed deployment per XML file; PrioritizedTPN's capacity-pruned MILP + exact SCG engine searches Pareto-optimal core assignments automatically (`ptpn allocate`).

---

## 3. Formal Model Comparison Matrix

| Modeling Dimension | **PrioritizedTPN** | **UPPAAL SWTA** | **Oris / Sirio TPN** | **Roméo CLI `.cts`** | **PToPNer PToPN** | **TINA SwTPN** |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Execution Time Domain** | **Continuous intervals `[BCET, WCET]` (multi-segment)** | Continuous intervals | Continuous intervals | Continuous intervals | **Single-point integers only** | Continuous intervals |
| **Preemption Clock Semantics** | **Freeze & Resume** (+ explicit `suspendable=no`) | Freeze & Resume (`x'=0/1`) | **Reset** on inhibitor | **Reset** on `when` guard *(GUI `.xml` supports polyhedra)* | Freeze & Resume (`is_suspend`) | Freeze & Resume (`!-1`) |
| **Scheduling Policies** | **Native FP, EDF, FIFO, LLF, heterogeneous per-core** | Hand-coded global functions | Static integer `Priority` + FIFO | Hand-coded `when` guards | Static float `prior` | `-W` **drops `pr`**; `-S` static partial order `pr` |
| **Inter-Task Comm. & Fork/Join** | **Automatic lowering (`core=-1` bridges + buffers)** | Manual locations & `chan` | Manual buffer places & transitions | Manual buffer variables | Manual split places/transitions | Manual buffer places/transitions |
| **Shared Lock Protocols** | **Native Spin / PIP / PCP / SRP** | Manual state machines | Manual resource places | None native | Basic mutex place (`c1`) | Basic semaphore places |
| **Exactness vs. Speed Mechanism** | **DBM SCG + Continuous Path-LP (`wcrt_exact=true`)** | DBM SWTA over-approx (`MAY`) | Exact DBM (no stopwatches) | Exact DBM (`.cts`, no stopwatches) | Discrete deterministic trace | `-W` polyhedra (drops `pr`); `-S` DBM over-approx |
| **Scheduling-Specific Reductions** | **Cone, Priority, Symmetry, Age Dominance** | General symmetry only | None | None | None | Structural PN reductions only |

---

## 4. Six-Case Experimental Benchmark Across All 6 Tools

All cases below run natively on Windows via [run_benchmarks.ps1](./run_benchmarks.ps1), except TINA 4.0.0 Linux (`-W` and `-S`) executing inside Docker container `ubuntu-test` (to avoid the Windows `tina.exe -W` polyhedral crash):

1. `hw_zero_comm`: `A->B` delay = `0` (0 preemptions baseline).
2. `hw`: Canonical [benchmarks/fixtures/motivating-examples/hw.json](../fixtures/motivating-examples/hw.json), `A->B` delay = `1` (1 preemption of `F`).
3. `hw_comm2`: `A->B` delay = `2` (`F` with `BCET=2` can finish inside the communication gap, `BCRT(F)=6`).
4. `hw_multi_preempt`: `F=[12,14]`, `A->B` delay = `1` (`F` spans across period boundary `t=20`, 3 preemptions).
5. `hw_prio_swap`: `A.priority=96`, `F.priority=97` (`F` blocks `A`, exposing `-W` priority loss).
6. `hw_jitter_cancel`: `H1` offset `[1,3]` (`[2,2]`), `H2` offset `6` (`[3,3]`), `L` `[6,6]` deadline `11` (non-DBM jitter cancellation).

| Case | **PrioritizedTPN** | **UPPAAL 5.0.0** | **Oris / Sirio 2.0.5** (Reset) | **Roméo 3.10.13 CLI** (Reset) | **PToPNer** (Single-Point WCET) | **TINA 4.0.0** (Docker `-W` / `-S`) |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`hw_zero_comm`** | `7 / 7`, **`F:[8, 19]`**, `0` preemptions (`36.29 ms`) | `6 stored / 7 explored`, `F:[8, 19]` (`MAY`) (`59.66 ms`) | `Finite: 7 / 7`, `F:[8, 19]` exact (`144.82 ms`) | `7 / 7`, `AF[0,19]=T`, `EF[0,8]=T` (`F:[8, 19]`, `41.41 ms`) | `14 / 13` markings, `WCRT(F)=19` (`583.00 ms`) | `-W`: `7 / 7` (drops `pr`); `-S`: `7 / 7` (`326.40 ms`) |
| **`hw`** | `9 / 9`, **`F:[8, 19]`**, `1` preemption (`37.00 ms`) | `8 stored / 9 explored`, `F:[8, 19]` (`MAY`) (`65.83 ms`) | `Finite: 9 / 10`, **spurious `F:[9, 20]`** (`148.07 ms`) | `9 / 10`, **wrong `BCRT=9`, `AF[0,20]=F`** (`31.53 ms`) | `17 / 16` markings, `WCRT(F)=19` (`B_preemptF`, `580.80 ms`) | `-W`: `9 / 9` (drops `pr`); `-S`: `9 / 9` (`311.69 ms`) |
| **`hw_comm2`** | `10 / 11`, **`F:[6, 19]`**, `1` preemption (`34.19 ms`) | `10~14 / 10~15`, `F:[6, 19]` (`MAY`) (`56.13 ms`) | `Finite: 10 / 12`, early `[6,8]` + **spurious `[10,20]`** (`155.76 ms`) | `10 / 12`, `EF[0,6]=T`, **`AF[0,21]=F`** (`30.96 ms`) | `17 / 16` markings, `WCRT=19`, **misses `BCRT=6`** (`579.88 ms`) | `-W`: `10 / 11` (drops `pr`); `-S`: `10 / 11` (`341.63 ms`) |
| **`hw_multi_preempt`** | `15 / 17`, **`F:[18, 32]`**, `3` preemptions (`34.71 ms`) | `12~20 / 13~24`, `F:[18, 32]` (`MAY`) (`64.47 ms`) | `Finite: 9 / 10`, lucky `[19,20]` else **starvation $\infty$** (`162.60 ms`) | `9 / 10`, `EF[0,18]=F`, **`AF[0,100]=F` (starvation)** (`30.18 ms`) | `26 / 25` markings, `WCRT(F)=32` (`567.13 ms`) | `-W`: `9 / 9` (drops `pr`); `-S`: `9 / 9` (`316.72 ms`) |
| **`hw_prio_swap`** | `10 / 11`, **`F:[2,10], A:[4,16]`** (`33.80 ms`) | `9~10 / 10`, `F:[2,10], A:[4,16]` (`MAY`) (`55.17 ms`) | `Finite: 10 / 11`, `F:[2,10]`, `A:[6,16]`/`[4,6]` (`155.19 ms`) | `10 / 11`, `AF[0,10](F)=T`, `AF[0,16](A)=T` (`29.14 ms`) | `20 / 19` markings, `WCRT(A)=16, F=10` (`582.91 ms`) | `-W`: `9 / 11` (**drops `pr`, wrong interleaving**); `-S`: `5 / 5` (`333.96 ms`) |
| **`hw_jitter_cancel`** | **`25 / 29`**, **`L:[11, 11]` (`meets`)** (`37.95 ms`) *(Raw DBM `--no-exact-wcrt`: `[6, 19]` `unknown`)* | `20~38 / 79~158`, **`L:[6, 13]`**, **false miss on `<=11`** (`56.58 ms`) | `Finite: 19 / 21`, **spurious `L:[15, 15]`** (`162.64 ms`) | `14 / 15`, `AF[0,11]=F`, **`AF[0,15]=T`** (`29.63 ms`) | `90 / 89` markings, single-offset `H1=3` only (`551.36 ms`) | `-W` & `-S`: hit `-c 100` class limit (`100 / 117`, `349.14 ms`) |

---

## 5. Brief Tool & Engineering Comparison

1. **Automated TDG Lowering vs. Manual Net Construction**: `PrioritizedTPN` compiles compact 40-line TDG JSON specifications into prioritized timed Petri nets with DOT/Mermaid diagnostics, whereas UPPAAL (XML), Roméo (`.cts`/`.xml`), Oris (Java), TINA (`.net`), and PToPNer (`.ppn` with strict CRLF and `<=4`-char place-name limits) require manually encoding every synchronization place, buffer, and mutual-exclusion rule.
2. **All-in-One Metrics & Allocation Synthesis vs. Per-Query Invocation**: One `ptpn analyze` run outputs all tasks' `BCRT`, `WCRT`, interference, preemptions, deadlock checks, and witness paths (`~34–38 ms`), and `ptpn allocate` directly optimizes core assignments; external tools require separate per-property TCTL/observer queries or custom Java drivers.
3. **Runtime Portability**: `PrioritizedTPN`, `UPPAAL`, and `Roméo CLI` run as lightweight native C++ CLIs (`~30–65 ms`), whereas `Oris / Sirio 2.0.5` requires JDK 24+, `UPPAAL` requires license lease activation, and `TINA 4.0.0`'s Windows polyhedral engine crashes (`0xC0000005`), requiring the Linux Docker setup under [tina/Dockerfile](./tina/Dockerfile).
