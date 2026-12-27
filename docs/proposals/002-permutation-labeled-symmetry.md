# RFC-002: Permutation-Labeled Symmetry Quotient Edges (`FiringEdge::sym_perm_id`) & Color-Refinement Automorphism Discovery

- **Status**: Proposed
- **Areas**: `area:verification-lp`, `area:engine-dbm`, `formal-semantics`
- **Related Issues**: `#81`

---

## 1. Problem & Motivation

PrioritizedTPN's `--reduction symmetry` pass (`src/passes/symmetry.{h,cpp}`) canonicalizes each reached state class $v$ to its lexicographically minimal orbit representative $\pi(v)$ under a verified automorphism group $G$. Three architectural gaps currently limit its soundness and scope:

1. **Unlabeled Quotient Edges Break Verification Soundness (`#81`)**: Because `FiringEdge` does not record the canonicalizing permutation $\pi$ applied to the target state, an edge $u \xrightarrow{t} \pi(v)$ carries an unpermuted transition ID $t$ from $u$ while its target holds permuted places/transitions/clocks $\pi(v)$. As proven in `#81`, even raw-DBM dwell DP + orbit pooling is **not** permutation-invariant when $\pi$ swaps a still-pending task into a completing symmetric twin—yielding false `DeadlineVerdict::Meets`. Unlabeled edges also force Path-LP, lower-bound certification, and suspension analysis to be disabled on symmetry quotients.
2. **Narrow Symmetry Eligibility (`src/passes/symmetry.cpp:1077-1097`)**: Periodic/sporadic release subnets are unconditionally pinned, and `TaskSymmetry::apply()` does not permute `ClockKind::Release` or `ClockKind::Laxity` clocks, excluding symmetric periodic and EDF/FIFO/LLF models from symmetry reduction.
3. **Quadratic String-Based Discovery (`src/passes/symmetry.cpp:672-975`)**: `SwapBuilder` performs repeated $O(T^2 P + P^2 T)$ pair scans with string-concatenated signatures, creating noticeable startup overhead on large multi-core topologies.

---

## 2. Proposed Architecture

### 2.1 Permutation-Labeled Quotient Edges

- Extend `engine::FiringEdge` (`src/engine/state_class.h`) with:
  ```cpp
  std::uint16_t sym_perm_id = 0; // 0 == identity permutation
  ```
- Change `StateCanonicalizerFn` (or add a paired canonicalizer hook) to return `{StateClass canonical, std::uint16_t perm_id}`.
- Store the finite permutation table in `TaskSymmetry` (indexed by `perm_id < group_order <= kMaxGroupOrder = 720`), exposing O(1) lookup maps for:
  - `perm_place(perm_id, p)` / `inv_perm_place(perm_id, p)`
  - `perm_transition(perm_id, t)` / `inv_perm_transition(perm_id, t)`
  - `perm_task(perm_id, task_idx)` / `inv_perm_task(perm_id, task_idx)`
  - group composition `compose(perm_a, perm_b)` (precomputed $G \times G$ table or O(N) composition).

### 2.2 Permutation-Lifted DP, Path-LP, Replay & Suspension Analysis

Along any quotient path $v_0 \xrightarrow{t_0, \pi_0} v_1 \xrightarrow{t_1, \pi_1} \dots \xrightarrow{t_{k-1}, \pi_{k-1}} v_k$, let the accumulated coordinate transform be $\Pi_0 = \text{id}$ and $\Pi_{i+1} = \pi_i \circ \Pi_i$:

1. **Lifted Window DP (`metrics_timing.cpp::run_dp`)**:
   - Track `(compact_vertex v, tracked_task_idx tau)` in the DP product graph (at most $|V| \cdot |\text{orbit}(\tau_0)|$ states).
   - Transitioning across edge $e = (v \xrightarrow{t, \pi} v')$:
     - Check completion against $\tau$ at $v$ (`edge_completes_task(tau, v, e)`).
     - Otherwise transport the tracked task identity to $\tau' = \pi(\tau)$ and check `task_pending(tau', v')`.
   - This restores exact permutation-invariant WCRT/BCRT DP over quotient graphs without severing swapped pending jobs.
2. **Lifted Path-LP & Periodic Replay (`path_witness_lp.cpp`, `metrics_timing.cpp`)**:
   - In `build_scg_path_lp` and `verify_periodic_cycle_replay`, remap `exec_expr[u]`, `job_expr[ti]`, and transition/marking predicates across each step's $\pi_i$ (i.e., `next_exec_expr[pi(u)] = cur_exec_expr[u]`, `next_job_expr[pi(ti)] = cur_job_expr[ti]`).
   - Re-enable exact Path-LP WCRT/BCRT, lower-bound certification (`lb_valid = true`), lock contention metrics, and certified deadlock/overflow verification on symmetry quotients.
3. **Lifted Suspension Analysis (`metrics_suspension.cpp`)**:
   - Transport the tracked execution transition $t \mapsto \pi(t)$ across quotient edges in both prefix BFS and episode DFS, eliminating the need to exclude tasks with `max_suspension` from symmetry orbits.

### 2.3 Extended Symmetry Group Support (`src/passes/symmetry.cpp`)

- **Job-Clock Permutation**: Permute `ClockVar::task` for `ClockKind::Release` and `ClockKind::Laxity` in `TaskSymmetry::apply()` (including remapping `release_clock_of_task`, `laxity_clock_of_task`, DBM rows/columns, and `frozen_clocks`), lifting the job-clock symmetry restriction in `explorer.cpp:2349`.
- **Periodic/Sporadic Subnets**: Match periodic/sporadic release places and transitions (`_period`, `_fire`, `_offset`, `_jitter`) when period, offset, jitter, and sporadic flags agree, unlocking symmetry reduction on periodic multi-core workloads.

### 2.4 Color-Refinement Automorphism Discovery (`SwapBuilder`)

- Replace repeated string-key scans in `SwapBuilder` with CSR pre/post adjacency and integer **1-WL color refinement**:
  1. Assign initial integer colors from structural invariants (place capacity/saturate/initial tokens/lock kind; transition interval/priority/core-class/suspendable/recovery).
  2. Iteratively refine colors via sorted neighbor color multisets (hashed with 64-bit deterministic mixing + exact tie-break verification) until partition stabilization.
  3. Restrict generator search (`SwapBuilder` candidate pairs) exclusively to same-color cells, verifying exact net/trace isomorphism on each candidate generator.

---

## 3. Code Touchpoints

- `src/engine/state_class.h`, `src/engine/zone_graph.{h,cpp}`, `src/engine/explorer.cpp`
- `src/passes/symmetry.{h,cpp}`
- `src/verify/workflows.cpp`, `metrics.{h,cpp}`, `metrics_timing.cpp`, `metrics_suspension.cpp`, `path_witness_lp.cpp`

---

## 4. Acceptance Criteria

- [ ] `FiringEdge` stores `sym_perm_id`; `TaskSymmetry` returns canonical states with their permutation IDs and exposes O(1) permutation lookups.
- [ ] `run_dp`, `evaluate_window_lp`, `build_scg_path_lp`, `verify_periodic_cycle_replay`, and `compute_suspension_metrics` lift identities across `sym_perm_id`.
- [ ] All counterexamples from `#81` (symmetric multi-core lock contention swapping pending jobs) match `--reduction none` WCRT, BCRT, deadlock, and schedulability verdicts bit-for-bit.
- [ ] Symmetric periodic and EDF/FIFO/LLF models reduce cleanly with identical verdicts to `--reduction none`.
- [ ] Automorphism discovery benchmarks demonstrate clear speedup on `benchmarks/scalability --group symmetry`.
