# RFC-003: Real-Time Scheduling & Resource Expressiveness Extensions (EDF+SRP, MSRP/MPCP, $D_i > P_i$, $J \ge P$, Pipelined Channels, MLLF)

- **Status**: Proposed
- **Areas**: `area:schedulers-locks`, `area:tdg-lowering`, `area:engine-dbm`, `formal-semantics`
- **Related Issues**: `#84`, `#85`; MLLF depends on RFC-001

---

## 1. Problem & Motivation

Industrial real-time systems (automotive AUTOSAR, avionics ARINC-653, multicore RTOS firmware) routinely combine dynamic scheduling with resource locking, multicore shared resources, large jitter bursts, and arbitrary deadlines that currently fall outside PrioritizedTPN's supported class:

1. **EDF + Lock Protocols**: `EdfRule` currently rejects all shared mutexes and semaphores, even though Baker's Stack Resource Policy (SRP) was explicitly designed to compose with EDF without modifying the EDF priority rule.
2. **Multicore Resource Sharing (MSRP / MPCP)**: `SrpRule` rejects multi-core shared resources and `cores_per_cpu > 1`, whereas partitioned multicore RTOSes standardize on **MSRP** (Multiprocessor SRP) and **MPCP** (Multiprocessor PCP).
3. **Arbitrary Deadlines ($D_i > P_i$)**: `ClockVar` tracks at most one `Release`/`Laxity` clock per task ordinal, forcing overlap errors under EDF/FIFO/LLF and disabling completion observation whenever a new job arrives before the prior job finishes.
4. **Large Release Jitter ($J \ge P$) & Pipelined Delayed Channels**: Single-server `_jitter_p` (`lower.cpp:2134`, `validate.cpp:1220`) requires $0 \le J < P$, and delayed FIFO channels serialize wire delay through a single capacity-1 `tx_place`.
5. **Continuous Laxity-Crossing LLF**: Current `LlfRule` enforces local-event discrete LLF; Oh-Yang's Modified LLF (MLLF) captures mid-interval laxity crossings while preventing Zeno thrashing.

---

## 2. Proposed Architecture

### 2.1 EDF + Baker SRP Composition
- **Preemption Levels**: In `LockTopology::build()`, assign each EDF task $\tau_i$ a static preemption level $\pi_i$ inversely ordered by relative deadline $D_i$ (smaller $D_i \implies$ higher $\pi_i$; consistent tie-breaking). Compute resource ceilings $\lceil R \rceil = \max\{\pi_i \mid \tau_i \text{ accesses } R\}$.
- **Rule Composition (`passes/ext_schedulers/`)**: Add an `EdfSrpRule` (or allow `policy: "edf"` with `lock_protocol: "srp"` / `policy: "edf_srp"`) that enforces SRP admission (`pi_task > system_ceiling`) on job entry / post-suspend wakeup while scheduling admitted jobs via `EdfRule`'s DBM deadline-difference branching.
- **Path-LP**: Mirror SRP system-ceiling admission alongside EDF constraints in `path_witness_lp.cpp`.

### 2.2 Multicore Resource Protocols: MSRP & MPCP
- Partition resources in `LockTopology` into **core-local** vs **global (cross-core)**:
  - **MSRP (`SchedulePolicy::Msrp`)**: Local resources follow single-core SRP; global resources execute non-preemptively on the holding core with FIFO busy-waiting on remote cores (reusing `SpinLockProbeSpan` non-preemptive slot accounting and FIFO wait ordering).
  - **MPCP (`SchedulePolicy::Mpcp`)**: Local resources follow PCP; global critical sections execute with boosted global priority ceilings strictly above normal task priorities (`max_task_prio + local_global_ceiling`), while blocked global requests suspend on their local core (allowing lower-priority local work to run).

### 2.3 Arbitrary-Deadline ($D_i > P_i$) Bounded Job-Clock Queues
- Extend `engine::ClockVar` (`src/engine/state_class.h`) with `std::uint16_t job_slot = 0` (bounded by the task's effective `queue_depth` / `task_place_capacity`).
- Maintain a FIFO queue of active job clocks per task in `StateClass`:
  - Job release allocates the next free slot (`r_{i,k} = 0` or `l_{i,k} = WCET_i - D_i`).
  - Job completion observes the head slot (`slot 0`), shifts remaining slots down (`slot k -> k - 1`), and projects out the finished clock.
- Enables exact EDF/FIFO/LLF and completion observation for $D_i > P_i$ without overlapping-clock aliasing.

### 2.4 Multi-Server Release Jitter ($J \ge P$) & Pipelined Delayed Channels
- **Multi-Server Jitter (`src/lower/lower.cpp`, `src/model/tdg/validate.cpp`)**:
  - When $J \ge P$, lower $K = \lceil J / P \rceil + 1$ cyclic (or anonymous pool) jitter lanes `_jitter_p_0 .. _jitter_p_{K-1}` each gated by `[0, J]` into task entry, realizing the exact burst arrival curve $\alpha(\Delta) = \lceil (\Delta + J) / P \rceil$ while guaranteeing zero token overlap inside any lane.
- **Pipelined Delayed Channels (`src/lower/lower.cpp`)**:
  - Add an opt-in channel attribute (e.g., `"pipelined": true` or multi-slot wire model) lowering $B$ parallel/token-counted in-transit slots sharing a single $B$-token free-capacity semaphore place so combined `in_transit + buffered <= B` holds strictly while permitting concurrent in-flight frames.

### 2.5 Oh-Yang Modified LLF (`SchedulePolicy::Mllf`, builds on RFC-001)
- Track active-vs-ready laxity-difference invariants $\chi_{\text{other}} - \chi_{\text{curr}} \le 0$ (or strict `< 0` via RFC-001) inside `time_elapse()` and trigger explicit crossing preemption transitions when a waiting task's laxity reaches the running task's laxity without thrashing on equal laxities.

---

## 3. Code Touchpoints

- `src/model/tdg/policy.{h,cpp}`, `graph.{h,cpp}`, `validate.cpp`
- `src/io/tdg_json_reader.cpp`, `json_writers.cpp`, `mermaid_writer.cpp`
- `src/lower/lower.cpp`, `trace.h`
- `src/engine/state_class.{h,cpp}`, `explorer.cpp`
- `src/passes/ext_schedulers/{lock_topology,pip_pcp_srp,edf_fifo_llf,factory}.{h,cpp}`
- `src/verify/path_witness_lp.cpp`, `metrics_timing.cpp`

---

## 4. Acceptance Criteria

- [ ] EDF+SRP passes Baker's classic schedulability and single-stack deadlock-freedom theorems in unit tests and Path-LP verification.
- [ ] MSRP and MPCP reproduce textbook global blocking bounds and multicore priority-ceiling semantics.
- [ ] $D_i > P_i$ job-clock queues verify overlapping EDF/FIFO/LLF workloads identically against concrete trace simulations.
- [ ] $J \ge P$ multi-server jitter matches exact arrival curve $\alpha(\Delta) = \lceil (\Delta + J)/P \rceil$ across periodic and sporadic bindings.
- [ ] Pipelined delayed channels strictly preserve combined occupancy $\le B$ and exact overflow certification.
- [ ] All existing models and benchmarks remain 100% backwards-compatible.
